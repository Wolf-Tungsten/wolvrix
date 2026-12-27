#ifndef WOLVRIX_TRANSFORM_GRHSIM_PROGSYNTH_ROUTE_COALESCE_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_PROGSYNTH_ROUTE_COALESCE_HPP

#include <cstddef>
#include <string>
#include <vector>

namespace wolvrix::lib::transform::emit {
struct ModelStatement;
}

namespace wolvrix::lib::transform::progsynth {

struct RouteCoalesceStats {
    std::size_t localOrBytesSeen = 0;
    std::size_t statementsCoalesced = 0;
    std::size_t wordStoresEmitted = 0;
    std::size_t directShiftWordStores = 0;
    std::size_t rmwsSaved = 0;

    RouteCoalesceStats& operator+=(const RouteCoalesceStats& rhs) noexcept {
        localOrBytesSeen += rhs.localOrBytesSeen;
        statementsCoalesced += rhs.statementsCoalesced;
        wordStoresEmitted += rhs.wordStoresEmitted;
        directShiftWordStores += rhs.directShiftWordStores;
        rmwsSaved += rhs.rmwsSaved;
        return *this;
    }
};

// =============================================================================
// P2.3: P-RouteCoalesce (100% TSan-Safe, Zero-Gap Local Activity Coalescing)
//   Coalesces consecutive `grh_runtime::Sync<false>::orByte(buf[idx], expr);`
//   calls within straight-line blocks (kMaxCoalesceGap == 0, strictly contiguous
//   bytes on `grh_incoming_` or `active_`) into 16/32/64-bit `grh_progsynth_or_u*`
//   word RMWs (single `orw`/`orl`/`orq` on Zen 4!).
//   Recognizes consecutive `(var >> (8*s))` byte unpacks of the same uint64_t
//   `grh_active_mask_*` variable to eliminate shifts & casts altogether.
//   NEVER touches atomic `Sync::orByte`, NEVER spans a gap byte, NEVER reorders
//   across any non-`Sync<false>::orByte` statement.
//   Gated by `GRHSIM_PROGSYNTH_ROUTE_COALESCE` (default enabled).
// =============================================================================
RouteCoalesceStats coalesceLocalOrBytesInCode(std::string& code);
RouteCoalesceStats coalesceLocalOrBytesInStatements(std::vector<emit::ModelStatement>& statements);

} // namespace wolvrix::lib::transform::progsynth

#endif // WOLVRIX_TRANSFORM_GRHSIM_PROGSYNTH_ROUTE_COALESCE_HPP
