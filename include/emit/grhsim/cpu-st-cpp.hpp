#ifndef WOLVRIX_EMIT_GRHSIM_CPU_ST_CPP_HPP
#define WOLVRIX_EMIT_GRHSIM_CPU_ST_CPP_HPP

#include "core/emit.hpp"

namespace wolvrix::lib::emit {

// Consumes the ordinary GRH design and the current session's CommitSchedule.
class GrhSimCpuStCpp final : public core::Emit {
public:
    using core::Emit::Emit;
    static constexpr std::string_view id = "grhsim-cpu-st-cpp";
private:
    core::EmitResult emitImpl(const core::Design& design,
                        std::span<const core::Graph* const> tops,
                        const core::EmitOptions& options) override;
};

}
#endif
