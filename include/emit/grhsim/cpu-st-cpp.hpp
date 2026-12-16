#ifndef WOLVRIX_EMIT_GRHSIM_CPU_ST_CPP_HPP
#define WOLVRIX_EMIT_GRHSIM_CPU_ST_CPP_HPP

#include "core/emit.hpp"

namespace wolvrix::lib::emit {

class GrhSimCpuCpp : public core::Emit {
protected:
    using core::Emit::Emit;
    core::EmitResult generate(const core::Design&, std::span<const core::Graph* const>,
                              const core::EmitOptions&, bool singleClock);
};

class GrhSimCpuStCpp final : public GrhSimCpuCpp {
public:
    using GrhSimCpuCpp::GrhSimCpuCpp;
    static constexpr std::string_view id = "grhsim-cpu-st-cpp";
    static constexpr std::size_t defaultMaxFunctionLines = 1024;
    static constexpr bool defaultPrivateMuxRegions = true;
    static constexpr int defaultPrivateMuxThreshold = 5;
private:
    core::EmitResult emitImpl(const core::Design& design,
                        std::span<const core::Graph* const> tops,
                        const core::EmitOptions& options) override;
};

class GrhSimSingleClockCpuStCpp final : public GrhSimCpuCpp {
public:
    using GrhSimCpuCpp::GrhSimCpuCpp;
    static constexpr std::string_view id = "grhsim-single-clock-cpu-st-cpp";
    static constexpr std::size_t defaultMaxFunctionLines = 16384;
    static constexpr bool defaultPrivateMuxRegions = false;
    static constexpr int defaultPrivateMuxThreshold = 5;
private:
    core::EmitResult emitImpl(const core::Design& design, std::span<const core::Graph* const> tops,
                              const core::EmitOptions& options) override;
};

}
#endif
