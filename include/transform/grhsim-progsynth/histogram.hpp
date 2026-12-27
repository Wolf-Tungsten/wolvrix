#ifndef WOLVRIX_TRANSFORM_GRHSIM_PROGSYNTH_HISTOGRAM_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_PROGSYNTH_HISTOGRAM_HPP

#include <optional>
#include <string>
#include <string_view>

namespace wolvrix::lib::transform::progsynth {

// P8D-7 <-> P8E-3 contract (System-Architect §3.4):
// Issued by Module D (`emit/skeleton.cpp`) when certifying that cross-row
// `Sync::orByte(active_[idx], mask)` rearm coalescing inside a masked shared
// helper (`!pending && !again`) preserves exact concurrency & observation semantics.
struct RearmCertificate {
    bool valid = false;
    bool fixedIterationMask = false;
    bool oldValueUnused = false;
    bool noIntermediateObservation = false;
    bool noIntermediateDrain = false;
    bool noIntermediateClear = false;
    bool noInterveningRelease = false;
    bool noExceptionalExit = false;
    bool guardsPreserved = false;
    bool atomicProtocolPreserved = false;

    [[nodiscard]] bool isCertified() const noexcept {
        return valid && fixedIterationMask && oldValueUnused &&
               noIntermediateObservation && noIntermediateDrain &&
               noIntermediateClear && noInterveningRelease &&
               noExceptionalExit && guardsPreserved && atomicProtocolPreserved;
    }
};

struct MaskedLoopSpecialization {
    std::string preamble;
    std::string rowBody;
    std::string epilogue;
};

// P3E.2 / P8E-3: Shared Histogram & Counter Specialization (`compute_shared_mask_1329` / `1398` class).
// Invoked from `grhsim-emit/skeleton.cpp::emitSharedHelpers()` on each shared helper
// (with `!helper.pending && !helper.again`).
//
// Formally certifies:
//   1. Sticky outer guard and optional `Sync::orByte(active_[...], ...)` rearm preserved verbatim
//      (never coalesced here; use `trySpecializeSharedMaskedLoop` with a certified `RearmCertificate`).
//   2. N in [3, 8] contiguous 64-bit counters `state[base + 0..N-1]` updated by mutually
//      exclusive half-open bins `[E_j, E_{j+1})` with identical shared update enable / inhibit / gate.
//   3. Exact transition priority `reset > hit (sampled BEFORE clear!) > clear > hold`
//      and exact uint64_t modulo wraparound.
//   4. Exhaustive parameter-row certification across ALL rows of `kSharedParams`:
//      strict monotonicity `E_0 <= E_1 <= ... <= E_N` on every row, and either
//      strictly positive affine (`d > 0`, `E_j = E_0 + j*d`) or `E_N <= 65535` (u16 AVX-512 path).
//   5. Zero `continue`/`return` statements inside the specialized body (`grh_m &= grh_m - 1;` safe).
std::optional<std::string> trySpecializeSharedHistogram(
    std::string_view helperCode,
    std::string_view paramsDecl,
    std::string_view paramsTable,
    const RearmCertificate* rearmCert = nullptr);

// P8E-3: Loop-level specialization for `helper.masked && !helper.pending && !helper.again`.
// Emits `{preamble, rowBody, epilogue}` hoisted around `do { const auto& p = ...; <rowBody>; grh_m &= grh_m - 1; } while (grh_m);`:
//   - Coalesces consecutive same-byte `Sync::orByte(active_[idx], mask)` rearms ONLY when `cert.isCertified()`
//     and `GRHSIM_PROGSYNTH_P8_REARM_COALESCE` is enabled (preserving exact per-row guards & atomic protocol).
//   - Specializes unit-stride / affine histograms (including nested inner-guard `1398` class) and
//     64-bit perf-counter accumulators (`1350`/`1352` class) with loop-invariant reset hoisting.
std::optional<MaskedLoopSpecialization> trySpecializeSharedMaskedLoop(
    std::string_view helperCode,
    std::string_view paramsDecl,
    std::string_view paramsTable,
    bool wideMask,
    const RearmCertificate& cert);

} // namespace wolvrix::lib::transform::progsynth

#endif // WOLVRIX_TRANSFORM_GRHSIM_PROGSYNTH_HISTOGRAM_HPP
