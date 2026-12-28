#pragma once

#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim-partition/partition.hpp"

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string_view>

namespace wolvrix::lib::transform::partition {

// Wave 13 Pillar 2-B deferred LocalNba commit mode under Hierarchical StateCut.
// Default Off preserves the Wave 12 champion schedule and runtime path bit-for-bit.
enum class W13LocalNbaMode : std::uint8_t {
    Off = 0,
    Quiescent = 1,
};

inline bool parseW13BoolEnv(const char* name, bool defaultVal = false) noexcept
{
    const char* raw = std::getenv(name);
    if (!raw || !*raw) return defaultVal;
    const std::string_view sv(raw);
    if (sv == "1" || sv == "true" || sv == "TRUE" || sv == "on" || sv == "ON") return true;
    if (sv == "0" || sv == "false" || sv == "FALSE" || sv == "off" || sv == "OFF") return false;
    return defaultVal;
}

inline std::size_t parseW13SizeEnv(const char* name, std::size_t defaultVal) noexcept
{
    const char* raw = std::getenv(name);
    if (!raw || !*raw) return defaultVal;
    const std::string_view sv(raw);
    std::size_t val = defaultVal;
    if (const auto res = std::from_chars(sv.data(), sv.data() + sv.size(), val);
        res.ec == std::errc{} && res.ptr == sv.data() + sv.size())
        return val;
    return defaultVal;
}

// P2-A toggle: GRHSIM_W13_PHANTOM_WAR (default 1 = verified phantom WAR elimination).
inline bool w13PhantomWarEnabled() noexcept
{
    return parseW13BoolEnv("GRHSIM_W13_PHANTOM_WAR", true);
}

// P2-B toggles: GRHSIM_W13_LOCAL_NBA=off|quiescent (default off),
// GRHSIM_W13_LOCAL_NBA_BUDGET (default 0), GRHSIM_W13_LOCAL_NBA_ISLAND_CAP (default 16).
inline W13LocalNbaMode w13LocalNbaMode() noexcept
{
    const char* raw = std::getenv("GRHSIM_W13_LOCAL_NBA");
    if (!raw || !*raw) return W13LocalNbaMode::Off;
    const std::string_view sv(raw);
    if (sv == "quiescent" || sv == "QUIESCENT") return W13LocalNbaMode::Quiescent;
    return W13LocalNbaMode::Off;
}

inline std::size_t w13LocalNbaBudget() noexcept
{
    return parseW13SizeEnv("GRHSIM_W13_LOCAL_NBA_BUDGET", 0u);
}

inline std::size_t w13LocalNbaIslandCap() noexcept
{
    return parseW13SizeEnv("GRHSIM_W13_LOCAL_NBA_ISLAND_CAP", 16u);
}

// True iff state `s` is a pure hierarchical exported state whose Phase-1 Compute writes
// are exclusively deferred to transfer buffers (grh_pending_* or grh_log_*) and committed
// strictly in Phase 2 (never mutating canonical grh_state_* in Phase 1).
// NOTE: Explicitly requires `row.nba.empty()` so mixed Compute/NBA-suffix states are NEVER
// exempted based on CommitKind alone (Astra §4.1).
inline bool isDeferredExportState(const Schedule& schedule, std::size_t s) noexcept
{
    const auto* cut = schedule.stateCut.get();
    if (!cut || !cut->hierarchical) return false;
    if (s >= schedule.states.size() || s >= cut->exported.size() || s >= cut->commitKind.size())
        return false;
    const auto& row = schedule.states[s];
    const auto kind = cut->commitKind[s];
    return cut->exported[s] &&
           row.nba.empty() &&
           (kind == CommitKind::ExportScalar || kind == CommitKind::ExportArray);
}

// Exact Astra §4.1 planning predicate (2-arg overload without Graph, for callers that
// only inspect Schedule). Returns false only when GRHSIM_W13_PHANTOM_WAR=1 AND state `s`
// is a proven deferred exported state (or has no Compute writers).
inline bool requiresComputeWar(const Schedule& schedule, std::size_t s) noexcept
{
    if (s >= schedule.states.size()) return true;
    const auto& row = schedule.states[s];
    if (row.writers.empty()) return false;
    if (!w13PhantomWarEnabled()) return true;
    return !isDeferredExportState(schedule, s);
}

// Conservative Graph-aware overload (preferred whenever Graph is available):
// In addition to the Schedule predicate, keeps WAR edges for latch declarations
// (`dialect::grh::op::latch`) so transparent latch settling stays conservative until
// dedicated latch tests certify relaxation (Astra §4.1 Corner-Case Audit).
inline bool requiresComputeWar(const core::Graph& graph, const Schedule& schedule, std::size_t s) noexcept
{
    if (s >= schedule.states.size()) return true;
    const auto& row = schedule.states[s];
    if (row.writers.empty()) return false;
    if (!w13PhantomWarEnabled()) return true;
    if (!isDeferredExportState(schedule, s)) return true;
    if (row.declaration && graph.opKind(row.declaration) == dialect::grh::op::latch)
        return true;
    return false;
}

// True iff state `s` is a non-exported hierarchical state fully peeled into `row.nba`
// with no remaining Compute writers (safe for P2-B quiescent deferred commit).
inline bool isPureHierLocalNbaState(const Schedule& schedule, std::size_t s) noexcept
{
    const auto* cut = schedule.stateCut.get();
    if (!cut || !cut->hierarchical) return false;
    if (s >= schedule.states.size() || s >= cut->exported.size() || s >= cut->commitKind.size())
        return false;
    const auto& row = schedule.states[s];
    return !cut->exported[s] &&
           cut->commitKind[s] == CommitKind::LocalNba &&
           row.writers.empty() &&
           !row.nba.empty();
}

// True iff P2-B quiescent deferred LocalNba mode is enabled AND at least one hierarchical
// state has deferred LocalNba writes. Emitter / runtime (@runtime-opt) uses this to:
//   1. Keep b1LocalOnly eligible (`b1LocalEligible = true`),
//   2. Pass `nullptr` for `commitLocalNba` into `HierStateCutPlan::run()`, and
//   3. Execute quiescent deferred LocalNba commits after pool join on global success only.
inline bool isQuiescentLocalNbaActive(const Schedule& schedule) noexcept
{
    const auto* cut = schedule.stateCut.get();
    if (!cut || !cut->hierarchical) return false;
    if (w13LocalNbaMode() != W13LocalNbaMode::Quiescent) return false;
    for (std::size_t s = 0; s < schedule.states.size(); ++s) {
        if (!schedule.states[s].nba.empty()) return true;
    }
    return false;
}

// Authoritative global lane owning a hierarchical LocalNba state (never falls back to CCD-0
// compact placement; always resolves inside the state's owning StateCut island).
inline std::uint32_t hierLocalNbaOwnerLane(const Schedule& schedule, std::size_t s) noexcept
{
    const auto* cut = schedule.stateCut.get();
    if (!cut || !cut->hierarchical || s >= schedule.states.size()) return 0u;
    if (s < cut->commitOwner.size() && cut->commitOwner[s] < cut->transferWorkerCount())
        return cut->commitOwner[s];
    const std::uint32_t ownerIsl = (s < cut->owner.size()) ? cut->owner[s] : 0u;
    const std::uint32_t baseSlot = ownerIsl * cut->lanesPerIsland;
    if (cut->geometry.valid() && baseSlot < cut->geometry.globalLaneOf.size())
        return cut->geometry.globalLaneOf[baseSlot];
    return baseSlot;
}

} // namespace wolvrix::lib::transform::partition
