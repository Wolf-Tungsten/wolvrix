#pragma once

#include <cstdint>

namespace wolvrix::lib::core::detail {

// Optional low-overhead counters for the F17 storage baseline. Counters are
// disabled by default and become active when WOLVRIX_GRH_PROFILE=1 (or when
// explicitly enabled by a profiling harness). They are process-wide because
// graph construction may be distributed across worker threads.
struct GraphProfileStats {
    uint64_t symbolInserts = 0;
    uint64_t attributeWrites = 0;
    uint64_t attributeBytes = 0;
    uint64_t srcLocWrites = 0;
    uint64_t srcLocBytes = 0;
    uint64_t valueAllocations = 0;
    uint64_t operationAllocations = 0;
    uint64_t freezeCount = 0;
    uint64_t thawCount = 0;
};

[[nodiscard]] bool graphProfileEnabled() noexcept;
void setGraphProfileEnabled(bool enabled) noexcept;
void resetGraphProfileStats() noexcept;
[[nodiscard]] GraphProfileStats graphProfileStats() noexcept;

} // namespace wolvrix::lib::core::detail
