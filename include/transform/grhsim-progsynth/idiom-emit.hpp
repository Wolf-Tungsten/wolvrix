#ifndef WOLVRIX_TRANSFORM_GRHSIM_PROGSYNTH_IDIOM_EMIT_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_PROGSYNTH_IDIOM_EMIT_HPP

#include <cstdint>
#include <cstdlib>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace wolvrix::lib::transform::progsynth {

inline bool progsynthEnvEnabled(const char* name, bool defaultVal = true) noexcept {
    const char* env = std::getenv(name);
    if (!env || env[0] == '\0') return defaultVal;
    return std::string_view(env) != "0";
}

// =============================================================================
// P2.1c: Constant-LUT `oneHotMux` BMI1 / Algebraic Folding
// Eliminates `static constexpr choices[]` .rodata tables & memory loads for:
//   - All identical constants {C, C, ..., C}  -> (m ? C : 0)
//   - Prefix masks {0, 1, 3, 7, ...} (83/187) -> (m ? ((m & -m) - 1) : 0)
//   - One-hot {1, 2, 4, 8, ...}      ( 3/187) -> (m & -m)
//   - Identity {0, 1, 2, 3, ...}              -> (m ? __builtin_ctzll(m) : 0)
// =============================================================================
inline std::optional<std::string> tryEmitFoldedOneHotMuxConst(
    std::string_view selectExpr,
    int selectWidth,
    std::string_view wordType,
    std::string_view zeroExpr,
    std::span<const std::uint64_t> constValues,
    std::span<const std::string> constSpellings)
{
    if (!progsynthEnvEnabled("GRHSIM_PROGSYNTH_FOLD_ONEHOT_LUT", true)) return std::nullopt;
    if (constValues.empty() || selectWidth <= 0 || selectWidth > 64) return std::nullopt;
    const std::size_t n = constValues.size();
    const std::uint64_t selMask = selectWidth == 64 ? ~std::uint64_t{0} : ((std::uint64_t{1} << selectWidth) - 1ULL);
    const std::string mExpr = "(static_cast<std::uint64_t>(" + std::string(selectExpr) + ") & " +
                              std::to_string(selMask) + "ULL)";

    // 1. All constants identical: (m ? C : 0)
    bool allSame = true;
    for (std::size_t i = 1; i < n; ++i) {
        if (constValues[i] != constValues[0]) {
            allSame = false;
            break;
        }
    }
    if (allSame) {
        if (constValues[0] == 0) return std::string(zeroExpr);
        return "(" + mExpr + " ? static_cast<" + std::string(wordType) + ">(" + constSpellings[0] +
               ") : " + std::string(zeroExpr) + ")";
    }

    // 2. Prefix mask: choices[i] == (1ULL << i) - 1  (valid for i < 64)
    if (n <= 64) {
        bool isPrefixMask = true;
        for (std::size_t i = 0; i < n; ++i) {
            const std::uint64_t expected = (i == 64) ? ~std::uint64_t{0} : ((std::uint64_t{1} << i) - 1ULL);
            if (constValues[i] != expected) {
                isPrefixMask = false;
                break;
            }
        }
        if (isPrefixMask) {
            return "([&]() noexcept -> " + std::string(wordType) + " { const std::uint64_t grh_m = " + mExpr +
                   "; return grh_m ? static_cast<" + std::string(wordType) +
                   ">((grh_m & (0ULL - grh_m)) - 1ULL) : " + std::string(zeroExpr) + "; }())";
        }
    }

    // 3. One-hot: choices[i] == (1ULL << i)  (valid for n <= 64; m==0 naturally yields 0!)
    if (n <= 64) {
        bool isOneHot = true;
        for (std::size_t i = 0; i < n; ++i) {
            if (constValues[i] != (std::uint64_t{1} << i)) {
                isOneHot = false;
                break;
            }
        }
        if (isOneHot) {
            return "([&]() noexcept -> " + std::string(wordType) + " { const std::uint64_t grh_m = " + mExpr +
                   "; return static_cast<" + std::string(wordType) + ">(grh_m & (0ULL - grh_m)); }())";
        }
    }

    // 4. Identity: choices[i] == i
    bool isIdentity = true;
    for (std::size_t i = 0; i < n; ++i) {
        if (constValues[i] != i) {
            isIdentity = false;
            break;
        }
    }
    if (isIdentity) {
        return "([&]() noexcept -> " + std::string(wordType) + " { const std::uint64_t grh_m = " + mExpr +
               "; return grh_m ? static_cast<" + std::string(wordType) +
               ">(__builtin_ctzll(grh_m)) : " + std::string(zeroExpr) + "; }())";
    }

    return std::nullopt;
}

// =============================================================================
// P2.1b: Balanced Pairwise Addition Tree for `LocalDiscretePopSum`
// Emits depth-ceil(log2(N)) uint32_t addition tree (4-wide Zen-4 ILP).
// =============================================================================
inline std::string emitBalancedSumRange(std::span<const std::string> terms, std::size_t lo, std::size_t hi) {
    if (lo + 1 == hi)
        return "static_cast<std::uint32_t>((" + terms[lo] + ") & 1U)";
    const std::size_t mid = lo + (hi - lo) / 2;
    return "(" + emitBalancedSumRange(terms, lo, mid) + " + " + emitBalancedSumRange(terms, mid, hi) + ")";
}

inline std::string emitBalancedSumExpr(std::span<const std::string> terms, int resultWidth) {
    if (terms.empty()) return "0U";
    const std::uint64_t mask = resultWidth >= 64 ? ~std::uint64_t{0} : ((std::uint64_t{1} << resultWidth) - 1ULL);
    return "(" + emitBalancedSumRange(terms, 0, terms.size()) + " & " + std::to_string(mask) + "ULL)";
}

// =============================================================================
// P2.1b: Branchless Nested Ternary for `LocalSmallPriority` (N < 8 discrete arms)
// =============================================================================
inline std::string emitSmallPriorityTernaryExpr(
    std::span<const std::string> condExprs,
    std::string_view fallbackExpr,
    std::string_view wordType)
{
    std::string expr = "static_cast<" + std::string(wordType) + ">(" + std::string(fallbackExpr) + ")";
    for (std::size_t i = condExprs.size(); i-- > 0;) {
        expr = "((" + condExprs[i] + ") ? static_cast<" + std::string(wordType) + ">(" +
               std::to_string(i) + "U) : " + expr + ")";
    }
    return expr;
}

// =============================================================================
// Phase-4 Out-of-Line AVX-512 Isolation:
//   - `kProgsynthRuntimeHeader`: Emitted into `grhsim_<Top>_runtime.hpp`.
//     Contains ONLY inline scalar/BMI1 helpers + `extern` declarations of all
//     AVX-512 kernels — ZERO `<immintrin.h>`, ZERO `_mm512_` in ANY model TU!
//     This allows 100% of ALL model TUs (731/731) to compile with uniform
//     `-O3 -march=native -mno-avx512f -mllvm -x86-cmov-converter=false`
//     (full AVX2 + full SLP vectorization enabled, ZERO `-fno-slp-vectorize`!).
//   - `kProgsynthRuntimeSource`: Emitted ONCE into `grhsim_<Top>_runtime.cpp`.
//     Defines all 10 AVX-512 kernels with `__attribute__((target("avx512...")))`
//     so they execute genuine Zen-4 ZMM instructions (`vpternlogd`, `vpermb`,
//     `vptestmb`, `vpaddb`, `vpcmpuw`) regardless of whether `runtime.cpp` is
//     compiled with `-mno-avx512f` or `-fno-slp-vectorize`!
// =============================================================================
inline constexpr std::string_view kProgsynthRuntimeHeader = R"PROGSYNTH(
// --- grhsim-progsynth scalar/BMI1 inline helpers + out-of-line AVX-512 decls ---
inline void grh_progsynth_or_u16(std::uint8_t* __restrict__ dst, std::uint16_t bits) noexcept {
    std::uint16_t cur;
    std::memcpy(&cur, dst, sizeof(cur));
    cur |= bits;
    std::memcpy(dst, &cur, sizeof(cur));
}
inline void grh_progsynth_or_u32(std::uint8_t* __restrict__ dst, std::uint32_t bits) noexcept {
    std::uint32_t cur;
    std::memcpy(&cur, dst, sizeof(cur));
    cur |= bits;
    std::memcpy(dst, &cur, sizeof(cur));
}
inline void grh_progsynth_or_u64(std::uint8_t* __restrict__ dst, std::uint64_t bits) noexcept {
    std::uint64_t cur;
    std::memcpy(&cur, dst, sizeof(cur));
    cur |= bits;
    std::memcpy(dst, &cur, sizeof(cur));
}

// 100% bit-exact Chisel OHToUInt(x) for ALL inputs (zero, one-hot, AND multi-hot!).
inline std::uint8_t grh_progsynth_ohtouint_u32(std::uint32_t x) noexcept {
    if (__builtin_expect((x & (x - 1U)) == 0U, 1))
        return x ? static_cast<std::uint8_t>(__builtin_ctz(x)) : 0U;
    return static_cast<std::uint8_t>(
        (((x & 0xAAAAAAAAU) != 0U) ? 1U : 0U) |
        (((x & 0xCCCCCCCCU) != 0U) ? 2U : 0U) |
        (((x & 0xF0F0F0F0U) != 0U) ? 4U : 0U) |
        (((x & 0xFF00FF00U) != 0U) ? 8U : 0U) |
        (((x & 0xFFFF0000U) != 0U) ? 16U : 0U));
}

inline std::uint8_t grh_progsynth_ohtouint_u64(std::uint64_t x) noexcept {
    if (__builtin_expect((x & (x - 1ULL)) == 0ULL, 1))
        return x ? static_cast<std::uint8_t>(__builtin_ctzll(x)) : 0U;
    return static_cast<std::uint8_t>(
        (((x & 0xAAAAAAAAAAAAAAAAULL) != 0ULL) ? 1U : 0U) |
        (((x & 0xCCCCCCCCCCCCCCCCULL) != 0ULL) ? 2U : 0U) |
        (((x & 0xF0F0F0F0F0F0F0F0ULL) != 0ULL) ? 4U : 0U) |
        (((x & 0xFF00FF00FF00FF00ULL) != 0ULL) ? 8U : 0U) |
        (((x & 0xFFFF0000FFFF0000ULL) != 0ULL) ? 16U : 0U) |
        (((x & 0xFFFFFFFF00000000ULL) != 0ULL) ? 32U : 0U));
}

inline unsigned grh_progsynth_hist_bin_affine(
    std::uint64_t x, std::uint64_t e0, std::uint64_t eLast, std::uint64_t stride, unsigned numBins) noexcept {
    if (x < e0 || x >= eLast) return numBins;
    const std::uint64_t diff = x - e0;
    return (stride == 1ULL) ? static_cast<unsigned>(diff) : static_cast<unsigned>(diff / stride);
}

// Out-of-line AVX-512 kernels (defined ONCE in `<stem>_runtime.cpp`, zero AVX-512 intrinsics in model TUs!).
std::uint64_t grh_progsynth_wide_byte_nz_mask(
    const void* __restrict__ base, std::size_t byteOffset, std::uint32_t count) noexcept;
void grh_progsynth_load_perm_u8(
    const std::uint8_t* __restrict__ base, const std::uint8_t* __restrict__ perm,
    std::uint8_t* __restrict__ dst, std::size_t n) noexcept;
void grh_progsynth_mat_mux1h_u8(
    const std::uint8_t* __restrict__ sels, const std::uint8_t* __restrict__ mat,
    std::uint8_t* __restrict__ out, std::size_t numRows, std::size_t numCols) noexcept;
void grh_progsynth_mat_dot1b_u8(
    const std::uint8_t* __restrict__ sels, const std::uint8_t* __restrict__ mat,
    std::uint8_t* __restrict__ out, std::size_t numRows, std::size_t numCols) noexcept;
void grh_progsynth_mat_shared_data_u8(
    const std::uint8_t* __restrict__ sharedData, const std::uint8_t* __restrict__ selsRowMajor,
    std::uint8_t* __restrict__ out, std::size_t numRows, std::size_t numCols, bool isDot1b) noexcept;
void grh_progsynth_popm_s1_u8(
    const std::uint8_t* const* __restrict__ rowPtrs, const std::uint8_t* __restrict__ sels,
    std::uint8_t* __restrict__ out, std::size_t numTerms, std::size_t numOutputs) noexcept;
void grh_progsynth_popm_i2_u8(
    const std::uint8_t* const* __restrict__ rowPtrs, const std::uint8_t* __restrict__ sels0,
    const std::uint8_t* __restrict__ sels1, std::uint8_t* __restrict__ out,
    std::size_t numTerms, std::size_t halfOutputs) noexcept;
unsigned grh_progsynth_hist_bin_monotonic_u16(
    std::uint64_t x,
    std::uint16_t e0, std::uint16_t e1, std::uint16_t e2, std::uint16_t e3,
    std::uint16_t e4, std::uint16_t e5, std::uint16_t e6, std::uint16_t e7,
    std::uint16_t e8, unsigned numBins) noexcept;
std::uint8_t grh_progsynth_seg_tile_or_u8(
    const std::uint8_t* __restrict__ sels, const std::uint8_t* __restrict__ data,
    std::size_t n, bool invertSel = false) noexcept;
std::uint8_t grh_progsynth_seg_tile_mask64_or_u8(
    std::uint64_t selMask, const std::uint8_t* __restrict__ data, std::size_t n) noexcept;
// P5E: Out-of-line AVX-512 array-loop / row-OR / sparse masked state-write kernels
void grh_progsynth_row_or_u8(
    const std::uint8_t* const* __restrict__ srcs1, std::size_t k1,
    const std::uint8_t* const* __restrict__ srcs2, std::size_t k2,
    const std::uint8_t* __restrict__ mask, std::uint8_t* __restrict__ dst, std::size_t n) noexcept;
std::uint64_t grh_progsynth_masked_zero_u8(
    std::uint8_t* __restrict__ dst, const std::uint8_t* __restrict__ en, std::size_t n) noexcept;
std::uint64_t grh_progsynth_masked_zero_u16(
    std::uint16_t* __restrict__ dst, const std::uint8_t* __restrict__ en, std::size_t n) noexcept;
std::uint64_t grh_progsynth_masked_zero_u32(
    std::uint32_t* __restrict__ dst, const std::uint8_t* __restrict__ en, std::size_t n) noexcept;
std::uint64_t grh_progsynth_masked_zero_u64(
    std::uint64_t* __restrict__ dst, const std::uint8_t* __restrict__ en, std::size_t n) noexcept;
std::uint64_t grh_progsynth_masked_copy_u8(
    std::uint8_t* __restrict__ dst, const std::uint8_t* __restrict__ en,
    const std::uint8_t* __restrict__ val, std::uint8_t valMask, std::size_t n) noexcept;
std::uint64_t grh_progsynth_masked_copy_u16(
    std::uint16_t* __restrict__ dst, const std::uint8_t* __restrict__ en,
    const std::uint16_t* __restrict__ val, std::uint16_t valMask, std::size_t n) noexcept;
std::uint64_t grh_progsynth_masked_copy_u32(
    std::uint32_t* __restrict__ dst, const std::uint8_t* __restrict__ en,
    const std::uint32_t* __restrict__ val, std::uint32_t valMask, std::size_t n) noexcept;
std::uint64_t grh_progsynth_masked_copy_u64(
    std::uint64_t* __restrict__ dst, const std::uint8_t* __restrict__ en,
    const std::uint64_t* __restrict__ val, std::uint64_t valMask, std::size_t n) noexcept;
std::uint64_t grh_progsynth_masked_copy_mod8_u8(
    std::uint8_t* __restrict__ dst, const std::uint8_t* __restrict__ en,
    const std::uint8_t* __restrict__ val8, std::uint8_t valMask, std::size_t n) noexcept;
std::uint64_t grh_progsynth_masked_or_pair_u8(
    std::uint8_t* __restrict__ dst, const std::uint8_t* __restrict__ oldSnap,
    const std::uint8_t* __restrict__ en, const std::uint8_t* __restrict__ pairSrc,
    std::uint8_t valMask, std::size_t n) noexcept;
std::uint64_t grh_progsynth_sparse_zero_k_u8(
    std::uint8_t* __restrict__ dst, const std::uint8_t* __restrict__ en,
    std::size_t n, std::size_t k) noexcept;
std::uint64_t grh_progsynth_sparse_zero_k_u16(
    std::uint16_t* __restrict__ dst, const std::uint8_t* __restrict__ en,
    std::size_t n, std::size_t k) noexcept;
std::uint64_t grh_progsynth_sparse_zero_k_u32(
    std::uint32_t* __restrict__ dst, const std::uint8_t* __restrict__ en,
    std::size_t n, std::size_t k) noexcept;
std::uint64_t grh_progsynth_sparse_zero_k_u64(
    std::uint64_t* __restrict__ dst, const std::uint8_t* __restrict__ en,
    std::size_t n, std::size_t k) noexcept;
std::uint64_t grh_progsynth_sparse_copy_k_u8(
    std::uint8_t* __restrict__ dst, const std::uint8_t* __restrict__ en,
    const std::uint8_t* __restrict__ src, std::uint8_t valMask,
    std::size_t n, std::size_t k) noexcept;
std::uint64_t grh_progsynth_sparse_copy_k_u16(
    std::uint16_t* __restrict__ dst, const std::uint8_t* __restrict__ en,
    const std::uint16_t* __restrict__ src, std::uint16_t valMask,
    std::size_t n, std::size_t k) noexcept;
std::uint64_t grh_progsynth_sparse_copy_k_u32(
    std::uint32_t* __restrict__ dst, const std::uint8_t* __restrict__ en,
    const std::uint32_t* __restrict__ src, std::uint32_t valMask,
    std::size_t n, std::size_t k) noexcept;
std::uint64_t grh_progsynth_sparse_copy_k_u64(
    std::uint64_t* __restrict__ dst, const std::uint8_t* __restrict__ en,
    const std::uint64_t* __restrict__ src, std::uint64_t valMask,
    std::size_t n, std::size_t k) noexcept;
std::uint64_t grh_progsynth_en_mask64(
    const std::uint8_t* __restrict__ en, std::size_t n) noexcept;

inline std::uint64_t grh_progsynth_sparse_zero_k(
    std::uint8_t* __restrict__ d, const std::uint8_t* __restrict__ e, std::size_t n, std::size_t k) noexcept {
    return grh_progsynth_sparse_zero_k_u8(d, e, n, k);
}
inline std::uint64_t grh_progsynth_sparse_zero_k(
    std::uint16_t* __restrict__ d, const std::uint8_t* __restrict__ e, std::size_t n, std::size_t k) noexcept {
    return grh_progsynth_sparse_zero_k_u16(d, e, n, k);
}
inline std::uint64_t grh_progsynth_sparse_zero_k(
    std::uint32_t* __restrict__ d, const std::uint8_t* __restrict__ e, std::size_t n, std::size_t k) noexcept {
    return grh_progsynth_sparse_zero_k_u32(d, e, n, k);
}
inline std::uint64_t grh_progsynth_sparse_zero_k(
    std::uint64_t* __restrict__ d, const std::uint8_t* __restrict__ e, std::size_t n, std::size_t k) noexcept {
    return grh_progsynth_sparse_zero_k_u64(d, e, n, k);
}
template<class T>
inline std::uint64_t grh_progsynth_sparse_zero_k(
    T* __restrict__ d, const std::uint8_t* __restrict__ e, std::size_t n, std::size_t k) noexcept {
    std::uint64_t em = grh_progsynth_en_mask64(e, n);
    if (em == 0ULL) return 0ULL;
    std::uint64_t chg = 0ULL;
    while (em) {
        const unsigned j = static_cast<unsigned>(__builtin_ctzll(em));
        em &= em - 1ULL;
        T* __restrict__ row = d + static_cast<std::size_t>(j) * k;
        bool diff = false;
        for (std::size_t t = 0; t < k; ++t) {
            if (row[t] != static_cast<T>(0)) { diff = true; row[t] = static_cast<T>(0); }
        }
        if (diff) chg |= (1ULL << j);
    }
    return chg;
}
inline std::uint64_t grh_progsynth_sparse_copy_k(
    std::uint8_t* __restrict__ d, const std::uint8_t* __restrict__ e,
    const std::uint8_t* __restrict__ s, std::uint64_t m, std::size_t n, std::size_t k) noexcept {
    return grh_progsynth_sparse_copy_k_u8(d, e, s, static_cast<std::uint8_t>(m), n, k);
}
inline std::uint64_t grh_progsynth_sparse_copy_k(
    std::uint16_t* __restrict__ d, const std::uint8_t* __restrict__ e,
    const std::uint16_t* __restrict__ s, std::uint64_t m, std::size_t n, std::size_t k) noexcept {
    return grh_progsynth_sparse_copy_k_u16(d, e, s, static_cast<std::uint16_t>(m), n, k);
}
inline std::uint64_t grh_progsynth_sparse_copy_k(
    std::uint32_t* __restrict__ d, const std::uint8_t* __restrict__ e,
    const std::uint32_t* __restrict__ s, std::uint64_t m, std::size_t n, std::size_t k) noexcept {
    return grh_progsynth_sparse_copy_k_u32(d, e, s, static_cast<std::uint32_t>(m), n, k);
}
inline std::uint64_t grh_progsynth_sparse_copy_k(
    std::uint64_t* __restrict__ d, const std::uint8_t* __restrict__ e,
    const std::uint64_t* __restrict__ s, std::uint64_t m, std::size_t n, std::size_t k) noexcept {
    return grh_progsynth_sparse_copy_k_u64(d, e, s, m, n, k);
}
template<class DstT, class SrcT>
inline std::uint64_t grh_progsynth_sparse_copy_k(
    DstT* __restrict__ d, const std::uint8_t* __restrict__ e,
    const SrcT* __restrict__ s, std::uint64_t m, std::size_t n, std::size_t k) noexcept {
    std::uint64_t em = grh_progsynth_en_mask64(e, n);
    if (em == 0ULL) return 0ULL;
    std::uint64_t chg = 0ULL;
    while (em) {
        const unsigned j = static_cast<unsigned>(__builtin_ctzll(em));
        em &= em - 1ULL;
        const std::size_t base = static_cast<std::size_t>(j) * k;
        bool diff = false;
        for (std::size_t t = 0; t < k; ++t) {
            const DstT nv = (m == ~std::uint64_t{0})
                ? static_cast<DstT>(s[base + t])
                : static_cast<DstT>(s[base + t] & static_cast<SrcT>(m));
            if (nv != d[base + t]) { diff = true; d[base + t] = nv; }
        }
        if (diff) chg |= (1ULL << j);
    }
    return chg;
}
inline void grh_progsynth_snap_u8(
    std::uint8_t* __restrict__ dst, const std::uint8_t* __restrict__ src, std::size_t n) noexcept {
    std::memcpy(dst, src, n);
}
template<class T>
inline void grh_progsynth_snap_u8(
    std::uint8_t* __restrict__ dst, const T* __restrict__ src, std::size_t n) noexcept {
    for (std::size_t i = 0; i < n; ++i) dst[i] = static_cast<std::uint8_t>(src[i]);
}
// P6E: Table-driven 56-bit struct packer & zero-RFO AVX-512 64-bit unpacker
struct GrhPsPack56Desc {
    std::uint32_t i0;
    std::uint32_t i1;
    std::uint32_t i2;
    std::uint32_t i3;
    std::uint32_t i4;
    std::uint16_t wIdx;
    std::uint16_t wBit;
};
void grh_progsynth_pack56_table(
    const std::uint8_t* __restrict__ s0,
    const std::uint16_t* __restrict__ s16,
    const std::uint64_t* __restrict__ wbnz,
    const GrhPsPack56Desc* __restrict__ desc,
    std::size_t n,
    std::uint8_t* __restrict__ dst) noexcept;
void grh_progsynth_pack56_table(
    const std::uint8_t* __restrict__ s0,
    const std::uint32_t* __restrict__ s32,
    const std::uint64_t* __restrict__ wbnz,
    const GrhPsPack56Desc* __restrict__ desc,
    std::size_t n,
    std::uint8_t* __restrict__ dst) noexcept;
void grh_progsynth_unpack64_bits_u8(
    std::uint64_t bits, std::uint8_t* __restrict__ dst64) noexcept;
template<class T>
inline void grh_progsynth_unpack4x16_u8(
    const T* __restrict__ src4, std::uint8_t* __restrict__ dst64) noexcept {
    const std::uint64_t bits =
        static_cast<std::uint64_t>(static_cast<std::uint16_t>(src4[0])) |
        (static_cast<std::uint64_t>(static_cast<std::uint16_t>(src4[1])) << 16U) |
        (static_cast<std::uint64_t>(static_cast<std::uint16_t>(src4[2])) << 32U) |
        (static_cast<std::uint64_t>(static_cast<std::uint16_t>(src4[3])) << 48U);
    grh_progsynth_unpack64_bits_u8(bits, dst64);
}
// P6E-m6b: Contiguous array-copy, sparse AVX-512 2-bit saturating counter bank & priority-3 gate
inline void grh_progsynth_copy_n(
    std::uint8_t* __restrict__ dst, const std::uint8_t* __restrict__ src, std::size_t n) noexcept {
    std::memcpy(dst, src, n);
}
inline void grh_progsynth_copy_n(
    std::uint16_t* __restrict__ dst, const std::uint16_t* __restrict__ src, std::size_t n) noexcept {
    std::memcpy(dst, src, n * sizeof(std::uint16_t));
}
inline void grh_progsynth_copy_n(
    std::uint32_t* __restrict__ dst, const std::uint32_t* __restrict__ src, std::size_t n) noexcept {
    std::memcpy(dst, src, n * sizeof(std::uint32_t));
}
inline void grh_progsynth_copy_n(
    std::uint64_t* __restrict__ dst, const std::uint64_t* __restrict__ src, std::size_t n) noexcept {
    std::memcpy(dst, src, n * sizeof(std::uint64_t));
}
template<class DstT, class SrcT>
inline void grh_progsynth_copy_n(
    DstT* __restrict__ dst, const SrcT* __restrict__ src, std::size_t n) noexcept {
    for (std::size_t i = 0; i < n; ++i) dst[i] = static_cast<DstT>(src[i]);
}
std::uint8_t grh_progsynth_sat2_update_u8(
    std::uint8_t* __restrict__ cell,
    const std::uint8_t* __restrict__ oldVal,
    const std::uint8_t* __restrict__ en3,
    std::uint8_t step,
    std::uint8_t setVal,
    std::uint8_t mask,
    std::size_t n) noexcept;
void grh_progsynth_prio3_gate_u8(
    std::uint8_t* __restrict__ dst,
    const std::uint8_t* __restrict__ src,
    std::uint8_t gate,
    std::size_t n) noexcept;
void grh_progsynth_prio3_gate_s4_u8(
    std::uint8_t* __restrict__ dst,
    const std::uint8_t* __restrict__ src,
    std::size_t srcGroupStride,
    std::uint8_t gate,
    std::size_t numGroups) noexcept;
// P7E: Type-safe masked_copy overloads (for arbitrary per-CCD grh_storage_<N> pools) + AVX-512 wide bit-pack & reverse copy
inline std::uint64_t grh_progsynth_masked_copy(
    std::uint8_t* __restrict__ d, const std::uint8_t* __restrict__ e,
    const std::uint8_t* __restrict__ v, std::uint64_t m, std::size_t n) noexcept {
    return grh_progsynth_masked_copy_u8(d, e, v, static_cast<std::uint8_t>(m), n);
}
inline std::uint64_t grh_progsynth_masked_copy(
    std::uint16_t* __restrict__ d, const std::uint8_t* __restrict__ e,
    const std::uint16_t* __restrict__ v, std::uint64_t m, std::size_t n) noexcept {
    return grh_progsynth_masked_copy_u16(d, e, v, static_cast<std::uint16_t>(m), n);
}
inline std::uint64_t grh_progsynth_masked_copy(
    std::uint32_t* __restrict__ d, const std::uint8_t* __restrict__ e,
    const std::uint32_t* __restrict__ v, std::uint64_t m, std::size_t n) noexcept {
    return grh_progsynth_masked_copy_u32(d, e, v, static_cast<std::uint32_t>(m), n);
}
inline std::uint64_t grh_progsynth_masked_copy(
    std::uint64_t* __restrict__ d, const std::uint8_t* __restrict__ e,
    const std::uint64_t* __restrict__ v, std::uint64_t m, std::size_t n) noexcept {
    return grh_progsynth_masked_copy_u64(d, e, v, m, n);
}
template<class DstT, class ValT>
inline std::uint64_t grh_progsynth_masked_copy(
    DstT* __restrict__ d, const std::uint8_t* __restrict__ e,
    const ValT* __restrict__ v, std::uint64_t m, std::size_t n) noexcept {
    std::uint64_t em = grh_progsynth_en_mask64(e, n);
    if (em == 0ULL) return 0ULL;
    std::uint64_t chg = 0ULL;
    while (em) {
        const unsigned j = static_cast<unsigned>(__builtin_ctzll(em));
        em &= em - 1ULL;
        const DstT nv = static_cast<DstT>(static_cast<std::uint64_t>(v[j]) & m);
        if (nv != d[j]) { d[j] = nv; chg |= (1ULL << j); }
    }
    return chg;
}
void grh_progsynth_pack_bits_u8(
    const std::uint8_t* __restrict__ srcLo,
    std::size_t numWords,
    bool reverse,
    std::uint64_t* __restrict__ dstWords) noexcept;
template<class T>
inline void grh_progsynth_pack_bits_u8(
    const T* __restrict__ srcLo,
    std::size_t numWords,
    bool reverse,
    std::uint64_t* __restrict__ dstWords) noexcept {
    const std::size_t total = numWords * 64U;
    for (std::size_t w = 0; w < numWords; ++w) {
        const T* __restrict__ p = reverse ? (srcLo + total - (w + 1U) * 64U) : (srcLo + w * 64U);
        std::uint64_t acc = 0ULL;
        for (unsigned k = 0; k < 64U; ++k) {
            acc |= static_cast<std::uint64_t>(reverse ? p[63U - k] : p[k]) << k;
        }
        dstWords[w] = acc;
    }
}
void grh_progsynth_rev_copy_u8(
    std::uint8_t* __restrict__ dst,
    const std::uint8_t* __restrict__ srcLo,
    std::size_t n) noexcept;
template<class DstT, class SrcT>
inline void grh_progsynth_rev_copy_u8(
    DstT* __restrict__ dst,
    const SrcT* __restrict__ srcLo,
    std::size_t n) noexcept {
    for (std::size_t i = 0; i < n; ++i) dst[i] = static_cast<DstT>(srcLo[n - 1U - i]);
}
)PROGSYNTH";

inline constexpr std::string_view kProgsynthRuntimeSource = R"PROGSYNTH(
// --- grhsim-progsynth Out-of-Line Runtime SIMD Kernel Definitions (compiled ONCE in runtime.cpp!) ---
#include <bit>
#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#endif

#if defined(__x86_64__) && ((defined(__AVX512F__) && defined(__AVX512BW__) && defined(__AVX512VL__) && defined(__AVX512DQ__) && defined(__AVX512VBMI__)) || defined(GRHSIM_PROGSYNTH_AVX512_TARGET))
#define GRH_PS_HAVE_AVX512 1
#if defined(__clang__) || defined(__GNUC__)
#define GRH_PS_AVX512_FN __attribute__((target("avx512f,avx512bw,avx512vl,avx512dq,avx512vbmi")))
#else
#define GRH_PS_AVX512_FN
#endif
#else
#define GRH_PS_HAVE_AVX512 0
#define GRH_PS_AVX512_FN
#endif

#if GRH_PS_HAVE_AVX512
GRH_PS_AVX512_FN
static inline std::uint8_t grh_progsynth_hreduce_or_u8_impl(__m512i v) noexcept {
    const __m256i lo256 = _mm512_castsi512_si256(v);
    const __m256i hi256 = _mm512_extracti64x4_epi64(v, 1);
    const __m256i r256 = _mm256_or_si256(lo256, hi256);
    const __m128i lo128 = _mm256_castsi256_si128(r256);
    const __m128i hi128 = _mm256_extracti128_si256(r256, 1);
    const __m128i r128 = _mm_or_si128(lo128, hi128);
    std::uint64_t w = static_cast<std::uint64_t>(_mm_cvtsi128_si64(r128)) |
                      static_cast<std::uint64_t>(_mm_extract_epi64(r128, 1));
    w |= w >> 32;
    w |= w >> 16;
    w |= w >> 8;
    return static_cast<std::uint8_t>(w);
}
#endif

GRH_PS_AVX512_FN
std::uint64_t grh_progsynth_wide_byte_nz_mask(
    const void* __restrict__ base, std::size_t byteOffset, std::uint32_t count) noexcept {
    const auto* p = static_cast<const std::uint8_t*>(base) + byteOffset;
#if GRH_PS_HAVE_AVX512
    const __mmask64 valid = (count >= 64U) ? ~std::uint64_t{0} : ((std::uint64_t{1} << count) - 1ULL);
    const __m512i v = _mm512_maskz_loadu_epi8(valid, p);
    return static_cast<std::uint64_t>(_mm512_test_epi8_mask(v, v));
#else
    std::uint64_t mask = 0;
    for (std::uint32_t i = 0; i < count; ++i)
        mask |= static_cast<std::uint64_t>(p[i] != 0U) << i;
    return mask;
#endif
}

GRH_PS_AVX512_FN
void grh_progsynth_load_perm_u8(
    const std::uint8_t* __restrict__ base,
    const std::uint8_t* __restrict__ perm,
    std::uint8_t* __restrict__ dst,
    std::size_t n) noexcept {
#if GRH_PS_HAVE_AVX512
    if (n <= 64U) {
        const __mmask64 k = (n == 64U) ? ~std::uint64_t{0} : ((std::uint64_t{1} << n) - 1ULL);
        const __m512i vsrc = _mm512_maskz_loadu_epi8(k, base);
        const __m512i vidx = _mm512_maskz_loadu_epi8(k, perm);
        _mm512_mask_storeu_epi8(dst, k, _mm512_permutexvar_epi8(vidx, vsrc));
        return;
    }
#elif defined(__SSSE3__)
    if (n <= 16U) {
        alignas(16) std::uint8_t tmp[16]{};
        alignas(16) std::uint8_t pidx[16]{};
        std::memcpy(tmp, base, n);
        std::memcpy(pidx, perm, n);
        const __m128i shuf = _mm_shuffle_epi8(_mm_load_si128(reinterpret_cast<const __m128i*>(tmp)),
                                              _mm_load_si128(reinterpret_cast<const __m128i*>(pidx)));
        alignas(16) std::uint8_t out[16];
        _mm_store_si128(reinterpret_cast<__m128i*>(out), shuf);
        std::memcpy(dst, out, n);
        return;
    }
#endif
    for (std::size_t i = 0; i < n; ++i) dst[i] = base[perm[i]];
}

GRH_PS_AVX512_FN
void grh_progsynth_mat_mux1h_u8(
    const std::uint8_t* __restrict__ sels,
    const std::uint8_t* __restrict__ mat,
    std::uint8_t* __restrict__ out,
    std::size_t numRows,
    std::size_t numCols) noexcept {
#if GRH_PS_HAVE_AVX512
    if (numCols <= 64U) {
        const __mmask64 colMask = (numCols == 64U) ? ~std::uint64_t{0} : ((std::uint64_t{1} << numCols) - 1ULL);
        __m512i acc0 = _mm512_setzero_si512();
        __m512i acc1 = _mm512_setzero_si512();
        std::size_t r = 0;
        for (; r + 1 < numRows; r += 2) {
            const __m512i m0 = _mm512_set1_epi8(static_cast<char>(0 - static_cast<std::uint8_t>(sels[r] & 1U)));
            const __m512i d0 = _mm512_maskz_loadu_epi8(colMask, mat + r * numCols);
            acc0 = _mm512_ternarylogic_epi32(acc0, m0, d0, 0xF8);
            const __m512i m1 = _mm512_set1_epi8(static_cast<char>(0 - static_cast<std::uint8_t>(sels[r + 1] & 1U)));
            const __m512i d1 = _mm512_maskz_loadu_epi8(colMask, mat + (r + 1) * numCols);
            acc1 = _mm512_ternarylogic_epi32(acc1, m1, d1, 0xF8);
        }
        for (; r < numRows; ++r) {
            const __m512i m0 = _mm512_set1_epi8(static_cast<char>(0 - static_cast<std::uint8_t>(sels[r] & 1U)));
            const __m512i d0 = _mm512_maskz_loadu_epi8(colMask, mat + r * numCols);
            acc0 = _mm512_ternarylogic_epi32(acc0, m0, d0, 0xF8);
        }
        _mm512_mask_storeu_epi8(out, colMask, _mm512_or_si512(acc0, acc1));
        return;
    }
#endif
    for (std::size_t c = 0; c < numCols; ++c) out[c] = 0;
    for (std::size_t r = 0; r < numRows; ++r) {
        const std::uint8_t m = static_cast<std::uint8_t>(0U - static_cast<std::uint8_t>(sels[r] & 1U));
        const std::uint8_t* row = mat + r * numCols;
        for (std::size_t c = 0; c < numCols; ++c) out[c] |= static_cast<std::uint8_t>(row[c] & m);
    }
}

GRH_PS_AVX512_FN
void grh_progsynth_mat_dot1b_u8(
    const std::uint8_t* __restrict__ sels,
    const std::uint8_t* __restrict__ mat,
    std::uint8_t* __restrict__ out,
    std::size_t numRows,
    std::size_t numCols) noexcept {
#if GRH_PS_HAVE_AVX512
    if (numCols <= 64U) {
        const __mmask64 colMask = (numCols == 64U) ? ~std::uint64_t{0} : ((std::uint64_t{1} << numCols) - 1ULL);
        __m512i acc0 = _mm512_setzero_si512();
        __m512i acc1 = _mm512_setzero_si512();
        std::size_t r = 0;
        for (; r + 1 < numRows; r += 2) {
            const __m512i m0 = _mm512_set1_epi8(static_cast<char>(sels[r] & 1U));
            const __m512i d0 = _mm512_maskz_loadu_epi8(colMask, mat + r * numCols);
            acc0 = _mm512_ternarylogic_epi32(acc0, m0, d0, 0xF8);
            const __m512i m1 = _mm512_set1_epi8(static_cast<char>(sels[r + 1] & 1U));
            const __m512i d1 = _mm512_maskz_loadu_epi8(colMask, mat + (r + 1) * numCols);
            acc1 = _mm512_ternarylogic_epi32(acc1, m1, d1, 0xF8);
        }
        for (; r < numRows; ++r) {
            const __m512i m0 = _mm512_set1_epi8(static_cast<char>(sels[r] & 1U));
            const __m512i d0 = _mm512_maskz_loadu_epi8(colMask, mat + r * numCols);
            acc0 = _mm512_ternarylogic_epi32(acc0, m0, d0, 0xF8);
        }
        _mm512_mask_storeu_epi8(out, colMask, _mm512_and_si512(_mm512_or_si512(acc0, acc1), _mm512_set1_epi8(1)));
        return;
    }
#endif
    for (std::size_t c = 0; c < numCols; ++c) out[c] = 0;
    for (std::size_t r = 0; r < numRows; ++r) {
        const std::uint8_t m = static_cast<std::uint8_t>(sels[r] & 1U);
        const std::uint8_t* row = mat + r * numCols;
        for (std::size_t c = 0; c < numCols; ++c) out[c] |= static_cast<std::uint8_t>(row[c] & m);
    }
    for (std::size_t c = 0; c < numCols; ++c) out[c] &= 1U;
}

GRH_PS_AVX512_FN
void grh_progsynth_mat_shared_data_u8(
    const std::uint8_t* __restrict__ sharedData,
    const std::uint8_t* __restrict__ selsRowMajor,
    std::uint8_t* __restrict__ out,
    std::size_t numRows,
    std::size_t numCols,
    bool isDot1b) noexcept {
#if GRH_PS_HAVE_AVX512
    if (numCols <= 64U) {
        const __mmask64 colMask = (numCols == 64U) ? ~std::uint64_t{0} : ((std::uint64_t{1} << numCols) - 1ULL);
        const __m512i zero = _mm512_setzero_si512();
        const __m512i ones = _mm512_set1_epi8(1);
        __m512i acc0 = zero;
        __m512i acc1 = zero;
        std::size_t r = 0;
        for (; r + 1 < numRows; r += 2) {
            const __m512i d0 = _mm512_set1_epi8(static_cast<char>(sharedData[r]));
            const __m512i s0 = _mm512_and_si512(_mm512_maskz_loadu_epi8(colMask, selsRowMajor + r * numCols), ones);
            const __m512i m0 = isDot1b ? s0 : _mm512_sub_epi8(zero, s0);
            acc0 = _mm512_ternarylogic_epi32(acc0, m0, d0, 0xF8);
            const __m512i d1 = _mm512_set1_epi8(static_cast<char>(sharedData[r + 1]));
            const __m512i s1 = _mm512_and_si512(_mm512_maskz_loadu_epi8(colMask, selsRowMajor + (r + 1) * numCols), ones);
            const __m512i m1 = isDot1b ? s1 : _mm512_sub_epi8(zero, s1);
            acc1 = _mm512_ternarylogic_epi32(acc1, m1, d1, 0xF8);
        }
        for (; r < numRows; ++r) {
            const __m512i d0 = _mm512_set1_epi8(static_cast<char>(sharedData[r]));
            const __m512i s0 = _mm512_and_si512(_mm512_maskz_loadu_epi8(colMask, selsRowMajor + r * numCols), ones);
            const __m512i m0 = isDot1b ? s0 : _mm512_sub_epi8(zero, s0);
            acc0 = _mm512_ternarylogic_epi32(acc0, m0, d0, 0xF8);
        }
        __m512i res = _mm512_or_si512(acc0, acc1);
        if (isDot1b) res = _mm512_and_si512(res, ones);
        _mm512_mask_storeu_epi8(out, colMask, res);
        return;
    }
#endif
    for (std::size_t c = 0; c < numCols; ++c) out[c] = 0;
    for (std::size_t r = 0; r < numRows; ++r) {
        const std::uint8_t d = sharedData[r];
        const std::uint8_t* srow = selsRowMajor + r * numCols;
        for (std::size_t c = 0; c < numCols; ++c) {
            const std::uint8_t sb = static_cast<std::uint8_t>(srow[c] & 1U);
            const std::uint8_t m = isDot1b ? sb : static_cast<std::uint8_t>(0U - sb);
            out[c] |= static_cast<std::uint8_t>(d & m);
        }
    }
    if (isDot1b) {
        for (std::size_t c = 0; c < numCols; ++c) out[c] &= 1U;
    }
}

GRH_PS_AVX512_FN
void grh_progsynth_popm_s1_u8(
    const std::uint8_t* const* __restrict__ rowPtrs,
    const std::uint8_t* __restrict__ sels,
    std::uint8_t* __restrict__ out,
    std::size_t numTerms,
    std::size_t numOutputs) noexcept {
#if GRH_PS_HAVE_AVX512
    if (numOutputs <= 64U) {
        const __mmask64 cm = (numOutputs == 64U) ? ~std::uint64_t{0} : ((std::uint64_t{1} << numOutputs) - 1ULL);
        __m512i a0 = _mm512_setzero_si512();
        __m512i a1 = _mm512_setzero_si512();
        __m512i a2 = _mm512_setzero_si512();
        __m512i a3 = _mm512_setzero_si512();
        std::size_t r = 0;
        for (; r + 3 < numTerms; r += 4) {
            a0 = _mm512_add_epi8(a0, _mm512_and_si512(_mm512_maskz_loadu_epi8(cm, rowPtrs[r]),     _mm512_set1_epi8(static_cast<char>(sels[r] & 1U))));
            a1 = _mm512_add_epi8(a1, _mm512_and_si512(_mm512_maskz_loadu_epi8(cm, rowPtrs[r + 1]), _mm512_set1_epi8(static_cast<char>(sels[r + 1] & 1U))));
            a2 = _mm512_add_epi8(a2, _mm512_and_si512(_mm512_maskz_loadu_epi8(cm, rowPtrs[r + 2]), _mm512_set1_epi8(static_cast<char>(sels[r + 2] & 1U))));
            a3 = _mm512_add_epi8(a3, _mm512_and_si512(_mm512_maskz_loadu_epi8(cm, rowPtrs[r + 3]), _mm512_set1_epi8(static_cast<char>(sels[r + 3] & 1U))));
        }
        for (; r < numTerms; ++r) {
            a0 = _mm512_add_epi8(a0, _mm512_and_si512(_mm512_maskz_loadu_epi8(cm, rowPtrs[r]), _mm512_set1_epi8(static_cast<char>(sels[r] & 1U))));
        }
        _mm512_mask_storeu_epi8(out, cm, _mm512_add_epi8(_mm512_add_epi8(a0, a1), _mm512_add_epi8(a2, a3)));
        return;
    }
#endif
    for (std::size_t c = 0; c < numOutputs; ++c) out[c] = 0;
    for (std::size_t r = 0; r < numTerms; ++r) {
        if ((sels[r] & 1U) == 0U) continue;
        const auto* __restrict__ p = rowPtrs[r];
        for (std::size_t c = 0; c < numOutputs; ++c)
            out[c] = static_cast<std::uint8_t>(out[c] + (p[c] & 1U));
    }
}

GRH_PS_AVX512_FN
void grh_progsynth_popm_i2_u8(
    const std::uint8_t* const* __restrict__ rowPtrs,
    const std::uint8_t* __restrict__ sels0,
    const std::uint8_t* __restrict__ sels1,
    std::uint8_t* __restrict__ out,
    std::size_t numTerms,
    std::size_t halfOutputs) noexcept {
    const std::size_t numOutputs = halfOutputs * 2U;
#if GRH_PS_HAVE_AVX512
    if (halfOutputs <= 32U) {
        const __mmask32 hm = (halfOutputs == 32U) ? ~std::uint32_t{0} : ((std::uint32_t{1} << halfOutputs) - 1U);
        const __mmask64 fm = (numOutputs == 64U) ? ~std::uint64_t{0} : ((std::uint64_t{1} << numOutputs) - 1ULL);
        __m512i a0 = _mm512_setzero_si512();
        __m512i a1 = _mm512_setzero_si512();
        __m512i a2 = _mm512_setzero_si512();
        __m512i a3 = _mm512_setzero_si512();
        for (std::size_t r = 0; r < numTerms; ++r) {
            const __m512i d = _mm512_cvtepu8_epi16(_mm256_maskz_loadu_epi8(hm, rowPtrs[r]));
            const __m512i dup = _mm512_or_si512(d, _mm512_slli_epi16(d, 8));
            const __m512i s = _mm512_set1_epi16(static_cast<short>(
                (static_cast<std::uint32_t>(sels0[r]) & 1U) |
                ((static_cast<std::uint32_t>(sels1[r]) & 1U) << 8U)));
            const __m512i prod = _mm512_and_si512(dup, s);
            switch (r & 3U) {
            case 0: a0 = _mm512_add_epi8(a0, prod); break;
            case 1: a1 = _mm512_add_epi8(a1, prod); break;
            case 2: a2 = _mm512_add_epi8(a2, prod); break;
            default: a3 = _mm512_add_epi8(a3, prod); break;
            }
        }
        _mm512_mask_storeu_epi8(out, fm, _mm512_add_epi8(_mm512_add_epi8(a0, a1), _mm512_add_epi8(a2, a3)));
        return;
    }
#endif
    for (std::size_t c = 0; c < numOutputs; ++c) out[c] = 0;
    for (std::size_t r = 0; r < numTerms; ++r) {
        const std::uint8_t s0 = static_cast<std::uint8_t>(sels0[r] & 1U);
        const std::uint8_t s1 = static_cast<std::uint8_t>(sels1[r] & 1U);
        if ((s0 | s1) == 0U) continue;
        const auto* __restrict__ p = rowPtrs[r];
        for (std::size_t c = 0; c < halfOutputs; ++c) {
            const std::uint8_t b = static_cast<std::uint8_t>(p[c] & 1U);
            out[c * 2U] = static_cast<std::uint8_t>(out[c * 2U] + (b & s0));
            out[c * 2U + 1U] = static_cast<std::uint8_t>(out[c * 2U + 1U] + (b & s1));
        }
    }
}

GRH_PS_AVX512_FN
unsigned grh_progsynth_hist_bin_monotonic_u16(
    std::uint64_t x,
    std::uint16_t e0, std::uint16_t e1, std::uint16_t e2, std::uint16_t e3,
    std::uint16_t e4, std::uint16_t e5, std::uint16_t e6, std::uint16_t e7,
    std::uint16_t e8, unsigned numBins) noexcept {
    if (x > 65535ULL) return numBins;
    const std::uint16_t edges[9] = {e0, e1, e2, e3, e4, e5, e6, e7, e8};
    const auto xu = static_cast<std::uint16_t>(x);
#if GRH_PS_HAVE_AVX512
    if (numBins <= 7U) {
        const __m128i vx = _mm_set1_epi16(static_cast<short>(xu));
        const __m128i ve = _mm_setr_epi16(
            static_cast<short>(e0), static_cast<short>(e1),
            static_cast<short>(e2), static_cast<short>(e3),
            static_cast<short>(e4), static_cast<short>(e5),
            static_cast<short>(e6), static_cast<short>(e7));
        const unsigned validMask = (1U << (numBins + 1U)) - 1U;
        const unsigned geMask = static_cast<unsigned>(_mm_cmpge_epu16_mask(vx, ve)) & validMask;
        return static_cast<unsigned>(__builtin_popcount(geMask)) - 1U;
    }
#endif
    for (unsigned j = 0; j < numBins; ++j) {
        if (xu >= edges[j] && xu < edges[j + 1U]) return j;
    }
    return numBins;
}

GRH_PS_AVX512_FN
std::uint8_t grh_progsynth_seg_tile_or_u8(
    const std::uint8_t* __restrict__ sels,
    const std::uint8_t* __restrict__ data,
    std::size_t n,
    bool invertSel) noexcept {
#if GRH_PS_HAVE_AVX512
    const __m512i ones = _mm512_set1_epi8(1);
    __m512i acc0 = _mm512_setzero_si512();
    __m512i acc1 = _mm512_setzero_si512();
    std::size_t i = 0;
    for (; i + 128U <= n; i += 128U) {
        const __m512i s0 = _mm512_loadu_si512(sels + i);
        __mmask64 m0 = _mm512_test_epi8_mask(s0, ones);
        if (invertSel) m0 = ~m0;
        const __m512i d0 = _mm512_maskz_loadu_epi8(m0, data + i);
        acc0 = _mm512_or_si512(acc0, d0);

        const __m512i s1 = _mm512_loadu_si512(sels + i + 64U);
        __mmask64 m1 = _mm512_test_epi8_mask(s1, ones);
        if (invertSel) m1 = ~m1;
        const __m512i d1 = _mm512_maskz_loadu_epi8(m1, data + i + 64U);
        acc1 = _mm512_or_si512(acc1, d1);
    }
    for (; i < n; i += 64U) {
        const std::size_t rem = n - i;
        const __mmask64 valid = (rem >= 64U) ? ~std::uint64_t{0} : ((std::uint64_t{1} << rem) - 1ULL);
        const __m512i s0 = _mm512_maskz_loadu_epi8(valid, sels + i);
        __mmask64 m0 = _mm512_test_epi8_mask(s0, ones);
        if (invertSel) m0 = (~m0) & valid;
        const __m512i d0 = _mm512_maskz_loadu_epi8(m0, data + i);
        acc0 = _mm512_or_si512(acc0, d0);
    }
    return grh_progsynth_hreduce_or_u8_impl(_mm512_or_si512(acc0, acc1));
#else
    std::uint8_t acc = 0;
    const std::uint8_t inv = invertSel ? 1U : 0U;
    for (std::size_t i = 0; i < n; ++i) {
        const std::uint8_t en = static_cast<std::uint8_t>((sels[i] & 1U) ^ inv);
        acc |= static_cast<std::uint8_t>(data[i] & static_cast<std::uint8_t>(0U - en));
    }
    return acc;
#endif
}

GRH_PS_AVX512_FN
std::uint8_t grh_progsynth_seg_tile_mask64_or_u8(
    std::uint64_t selMask,
    const std::uint8_t* __restrict__ data,
    std::size_t n) noexcept {
    const std::uint64_t valid = (n >= 64U) ? ~std::uint64_t{0} : ((std::uint64_t{1} << n) - 1ULL);
    const std::uint64_t m = selMask & valid;
    if (m == 0ULL) return 0U;
    if (__builtin_expect((m & (m - 1ULL)) == 0ULL, 1))
        return data[static_cast<unsigned>(__builtin_ctzll(m))];
#if GRH_PS_HAVE_AVX512
    const __m512i v = _mm512_maskz_loadu_epi8(static_cast<__mmask64>(m), data);
    return grh_progsynth_hreduce_or_u8_impl(v);
#else
    std::uint8_t acc = 0;
    std::uint64_t bits = m;
    while (bits) {
        acc |= data[static_cast<unsigned>(__builtin_ctzll(bits))];
        bits &= bits - 1ULL;
    }
    return acc;
#endif
}

GRH_PS_AVX512_FN
static inline std::uint64_t grh_progsynth_en_mask64_impl(
    const std::uint8_t* __restrict__ en, std::size_t n) noexcept {
    if (n == 0U) return 0ULL;
#if GRH_PS_HAVE_AVX512
    const __mmask64 valid = (n >= 64U) ? ~std::uint64_t{0} : ((std::uint64_t{1} << n) - 1ULL);
    const __m512i v = _mm512_maskz_loadu_epi8(valid, en);
    return static_cast<std::uint64_t>(_mm512_test_epi8_mask(v, v));
#else
    std::uint64_t mask = 0ULL;
    for (std::size_t i = 0; i < n; ++i)
        mask |= static_cast<std::uint64_t>(en[i] != 0U) << i;
    return mask;
#endif
}

GRH_PS_AVX512_FN
void grh_progsynth_row_or_u8(
    const std::uint8_t* const* __restrict__ srcs1,
    std::size_t k1,
    const std::uint8_t* const* __restrict__ srcs2,
    std::size_t k2,
    const std::uint8_t* __restrict__ mask,
    std::uint8_t* __restrict__ dst,
    std::size_t n) noexcept {
#if GRH_PS_HAVE_AVX512
    const __m512i ones = _mm512_set1_epi8(1);
    alignas(64) static constexpr std::uint8_t kEvenIdx[64] = {
         0,  2,  4,  6,  8, 10, 12, 14, 16, 18, 20, 22, 24, 26, 28, 30,
        32, 34, 36, 38, 40, 42, 44, 46, 48, 50, 52, 54, 56, 58, 60, 62,
        64, 66, 68, 70, 72, 74, 76, 78, 80, 82, 84, 86, 88, 90, 92, 94,
        96, 98,100,102,104,106,108,110,112,114,116,118,120,122,124,126
    };
    const __m512i evenIdx = _mm512_load_si512(reinterpret_cast<const void*>(kEvenIdx));
    for (std::size_t i = 0; i < n; i += 64U) {
        const std::size_t rem = n - i;
        const std::size_t chunk = (rem >= 64U) ? 64U : rem;
        const __mmask64 valid = (chunk == 64U) ? ~std::uint64_t{0} : ((std::uint64_t{1} << chunk) - 1ULL);
        __m512i acc0 = _mm512_setzero_si512();
        __m512i acc1 = _mm512_setzero_si512();
        std::size_t t = 0;
        for (; t + 1U < k1; t += 2U) {
            acc0 = _mm512_or_si512(acc0, _mm512_maskz_loadu_epi8(valid, srcs1[t] + i));
            acc1 = _mm512_or_si512(acc1, _mm512_maskz_loadu_epi8(valid, srcs1[t + 1U] + i));
        }
        for (; t < k1; ++t) {
            acc0 = _mm512_or_si512(acc0, _mm512_maskz_loadu_epi8(valid, srcs1[t] + i));
        }
        if (k2 != 0U) {
            const std::size_t loBytes = (chunk > 32U) ? 64U : (chunk * 2U - 1U);
            const __mmask64 validLo = (loBytes >= 64U) ? ~std::uint64_t{0} : ((std::uint64_t{1} << loBytes) - 1ULL);
            const std::size_t hiBytes = (chunk > 32U) ? ((chunk - 32U) * 2U - 1U) : 0U;
            const __mmask64 validHi = (hiBytes >= 64U) ? ~std::uint64_t{0} :
                                      (hiBytes ? ((std::uint64_t{1} << hiBytes) - 1ULL) : 0ULL);
            for (std::size_t u = 0; u < k2; ++u) {
                const std::uint8_t* p = srcs2[u] + i * 2U;
                const __m512i lo = _mm512_maskz_loadu_epi8(validLo, p);
                const __m512i hi = validHi ? _mm512_maskz_loadu_epi8(validHi, p + 64U) : _mm512_setzero_si512();
                const __m512i ev = _mm512_permutex2var_epi8(lo, evenIdx, hi);
                acc0 = _mm512_or_si512(acc0, ev);
            }
        }
        __m512i res = _mm512_min_epu8(_mm512_or_si512(acc0, acc1), ones);
        if (mask) {
            res = _mm512_and_si512(res, _mm512_maskz_loadu_epi8(valid, mask + i));
        }
        _mm512_mask_storeu_epi8(dst + i, valid, res);
    }
#else
    for (std::size_t i = 0; i < n; ++i) {
        std::uint8_t acc = 0U;
        for (std::size_t t = 0; t < k1; ++t) acc |= srcs1[t][i];
        for (std::size_t u = 0; u < k2; ++u) acc |= srcs2[u][i * 2U];
        std::uint8_t b = static_cast<std::uint8_t>(acc != 0U);
        if (mask) b = static_cast<std::uint8_t>(b & mask[i]);
        dst[i] = b;
    }
#endif
}

GRH_PS_AVX512_FN
std::uint64_t grh_progsynth_masked_zero_u8(
    std::uint8_t* __restrict__ dst, const std::uint8_t* __restrict__ en, std::size_t n) noexcept {
    const std::uint64_t em = grh_progsynth_en_mask64_impl(en, n);
    if (em == 0ULL) return 0ULL;
#if GRH_PS_HAVE_AVX512
    const __m512i old = _mm512_maskz_loadu_epi8(static_cast<__mmask64>(em), dst);
    const std::uint64_t chg = static_cast<std::uint64_t>(_mm512_test_epi8_mask(old, old));
    if (chg) _mm512_mask_storeu_epi8(dst, static_cast<__mmask64>(chg), _mm512_setzero_si512());
    return chg;
#else
    std::uint64_t chg = 0ULL;
    for (std::uint64_t bits = em; bits; bits &= bits - 1ULL) {
        const unsigned j = static_cast<unsigned>(__builtin_ctzll(bits));
        if (dst[j] != 0U) { dst[j] = 0U; chg |= (1ULL << j); }
    }
    return chg;
#endif
}

GRH_PS_AVX512_FN
std::uint64_t grh_progsynth_masked_zero_u16(
    std::uint16_t* __restrict__ dst, const std::uint8_t* __restrict__ en, std::size_t n) noexcept {
    std::uint64_t em = grh_progsynth_en_mask64_impl(en, n);
    if (em == 0ULL) return 0ULL;
    std::uint64_t chg = 0ULL;
    while (em) {
        const unsigned j = static_cast<unsigned>(__builtin_ctzll(em));
        em &= em - 1ULL;
        if (dst[j] != 0U) { dst[j] = 0U; chg |= (1ULL << j); }
    }
    return chg;
}

GRH_PS_AVX512_FN
std::uint64_t grh_progsynth_masked_zero_u32(
    std::uint32_t* __restrict__ dst, const std::uint8_t* __restrict__ en, std::size_t n) noexcept {
    std::uint64_t em = grh_progsynth_en_mask64_impl(en, n);
    if (em == 0ULL) return 0ULL;
    std::uint64_t chg = 0ULL;
    while (em) {
        const unsigned j = static_cast<unsigned>(__builtin_ctzll(em));
        em &= em - 1ULL;
        if (dst[j] != 0U) { dst[j] = 0U; chg |= (1ULL << j); }
    }
    return chg;
}

GRH_PS_AVX512_FN
std::uint64_t grh_progsynth_masked_zero_u64(
    std::uint64_t* __restrict__ dst, const std::uint8_t* __restrict__ en, std::size_t n) noexcept {
    std::uint64_t em = grh_progsynth_en_mask64_impl(en, n);
    if (em == 0ULL) return 0ULL;
    std::uint64_t chg = 0ULL;
    while (em) {
        const unsigned j = static_cast<unsigned>(__builtin_ctzll(em));
        em &= em - 1ULL;
        if (dst[j] != 0ULL) { dst[j] = 0ULL; chg |= (1ULL << j); }
    }
    return chg;
}

GRH_PS_AVX512_FN
std::uint64_t grh_progsynth_masked_copy_u8(
    std::uint8_t* __restrict__ dst, const std::uint8_t* __restrict__ en,
    const std::uint8_t* __restrict__ val, std::uint8_t valMask, std::size_t n) noexcept {
    const std::uint64_t em = grh_progsynth_en_mask64_impl(en, n);
    if (em == 0ULL) return 0ULL;
#if GRH_PS_HAVE_AVX512
    const __mmask64 km = static_cast<__mmask64>(em);
    const __m512i old = _mm512_maskz_loadu_epi8(km, dst);
    __m512i nv = _mm512_maskz_loadu_epi8(km, val);
    if (valMask != 0xFFU) nv = _mm512_and_si512(nv, _mm512_set1_epi8(static_cast<char>(valMask)));
    const std::uint64_t chg = static_cast<std::uint64_t>(_mm512_mask_cmpneq_epu8_mask(km, old, nv));
    if (chg) _mm512_mask_storeu_epi8(dst, static_cast<__mmask64>(chg), nv);
    return chg;
#else
    std::uint64_t chg = 0ULL;
    for (std::uint64_t bits = em; bits; bits &= bits - 1ULL) {
        const unsigned j = static_cast<unsigned>(__builtin_ctzll(bits));
        const std::uint8_t nv = static_cast<std::uint8_t>(val[j] & valMask);
        if (nv != dst[j]) { dst[j] = nv; chg |= (1ULL << j); }
    }
    return chg;
#endif
}

GRH_PS_AVX512_FN
std::uint64_t grh_progsynth_masked_copy_u16(
    std::uint16_t* __restrict__ dst, const std::uint8_t* __restrict__ en,
    const std::uint16_t* __restrict__ val, std::uint16_t valMask, std::size_t n) noexcept {
    std::uint64_t em = grh_progsynth_en_mask64_impl(en, n);
    if (em == 0ULL) return 0ULL;
    std::uint64_t chg = 0ULL;
    while (em) {
        const unsigned j = static_cast<unsigned>(__builtin_ctzll(em));
        em &= em - 1ULL;
        const std::uint16_t nv = static_cast<std::uint16_t>(val[j] & valMask);
        if (nv != dst[j]) { dst[j] = nv; chg |= (1ULL << j); }
    }
    return chg;
}

GRH_PS_AVX512_FN
std::uint64_t grh_progsynth_masked_copy_u32(
    std::uint32_t* __restrict__ dst, const std::uint8_t* __restrict__ en,
    const std::uint32_t* __restrict__ val, std::uint32_t valMask, std::size_t n) noexcept {
    std::uint64_t em = grh_progsynth_en_mask64_impl(en, n);
    if (em == 0ULL) return 0ULL;
    std::uint64_t chg = 0ULL;
    while (em) {
        const unsigned j = static_cast<unsigned>(__builtin_ctzll(em));
        em &= em - 1ULL;
        const std::uint32_t nv = val[j] & valMask;
        if (nv != dst[j]) { dst[j] = nv; chg |= (1ULL << j); }
    }
    return chg;
}

GRH_PS_AVX512_FN
std::uint64_t grh_progsynth_masked_copy_u64(
    std::uint64_t* __restrict__ dst, const std::uint8_t* __restrict__ en,
    const std::uint64_t* __restrict__ val, std::uint64_t valMask, std::size_t n) noexcept {
    std::uint64_t em = grh_progsynth_en_mask64_impl(en, n);
    if (em == 0ULL) return 0ULL;
    std::uint64_t chg = 0ULL;
    while (em) {
        const unsigned j = static_cast<unsigned>(__builtin_ctzll(em));
        em &= em - 1ULL;
        const std::uint64_t nv = val[j] & valMask;
        if (nv != dst[j]) { dst[j] = nv; chg |= (1ULL << j); }
    }
    return chg;
}

GRH_PS_AVX512_FN
std::uint64_t grh_progsynth_masked_copy_mod8_u8(
    std::uint8_t* __restrict__ dst, const std::uint8_t* __restrict__ en,
    const std::uint8_t* __restrict__ val8, std::uint8_t valMask, std::size_t n) noexcept {
    const std::uint64_t em = grh_progsynth_en_mask64_impl(en, n);
    if (em == 0ULL) return 0ULL;
#if GRH_PS_HAVE_AVX512
    const __mmask64 km = static_cast<__mmask64>(em);
    std::uint64_t v8 = 0ULL;
    std::memcpy(&v8, val8, sizeof(v8));
    __m512i nv = _mm512_set1_epi64(static_cast<long long>(v8));
    if (valMask != 0xFFU) nv = _mm512_and_si512(nv, _mm512_set1_epi8(static_cast<char>(valMask)));
    const __m512i old = _mm512_maskz_loadu_epi8(km, dst);
    const std::uint64_t chg = static_cast<std::uint64_t>(_mm512_mask_cmpneq_epu8_mask(km, old, nv));
    if (chg) _mm512_mask_storeu_epi8(dst, static_cast<__mmask64>(chg), nv);
    return chg;
#else
    std::uint64_t chg = 0ULL;
    for (std::uint64_t bits = em; bits; bits &= bits - 1ULL) {
        const unsigned j = static_cast<unsigned>(__builtin_ctzll(bits));
        const std::uint8_t nv = static_cast<std::uint8_t>(val8[j & 7U] & valMask);
        if (nv != dst[j]) { dst[j] = nv; chg |= (1ULL << j); }
    }
    return chg;
#endif
}

GRH_PS_AVX512_FN
std::uint64_t grh_progsynth_masked_or_pair_u8(
    std::uint8_t* __restrict__ dst, const std::uint8_t* __restrict__ oldSnap,
    const std::uint8_t* __restrict__ en, const std::uint8_t* __restrict__ pairSrc,
    std::uint8_t valMask, std::size_t n) noexcept {
    std::uint64_t em = grh_progsynth_en_mask64_impl(en, n);
    if (em == 0ULL) return 0ULL;
    std::uint64_t chg = 0ULL;
    while (em) {
        const unsigned j = static_cast<unsigned>(__builtin_ctzll(em));
        em &= em - 1ULL;
        const std::uint8_t p = static_cast<std::uint8_t>(
            static_cast<std::uint32_t>(pairSrc[j * 2U]) |
            (static_cast<std::uint32_t>(pairSrc[j * 2U + 1U]) << 1U));
        const std::uint8_t nv = static_cast<std::uint8_t>((oldSnap[j] | p) & valMask);
        if (nv != dst[j]) { dst[j] = nv; chg |= (1ULL << j); }
    }
    return chg;
}

template<class T>
GRH_PS_AVX512_FN
static inline std::uint64_t grh_progsynth_sparse_zero_k_impl(
    T* __restrict__ dst, const std::uint8_t* __restrict__ en, std::size_t n, std::size_t k) noexcept {
    std::uint64_t em = grh_progsynth_en_mask64_impl(en, n);
    if (em == 0ULL) return 0ULL;
    std::uint64_t chg = 0ULL;
    while (em) {
        const unsigned j = static_cast<unsigned>(__builtin_ctzll(em));
        em &= em - 1ULL;
        T* __restrict__ row = dst + static_cast<std::size_t>(j) * k;
        T diff = 0;
        for (std::size_t t = 0; t < k; ++t) {
            diff |= row[t];
            row[t] = 0;
        }
        if (diff != 0) chg |= (1ULL << j);
    }
    return chg;
}

template<class T>
GRH_PS_AVX512_FN
static inline std::uint64_t grh_progsynth_sparse_copy_k_impl(
    T* __restrict__ dst, const std::uint8_t* __restrict__ en,
    const T* __restrict__ src, T valMask, std::size_t n, std::size_t k) noexcept {
    std::uint64_t em = grh_progsynth_en_mask64_impl(en, n);
    if (em == 0ULL) return 0ULL;
    std::uint64_t chg = 0ULL;
    while (em) {
        const unsigned j = static_cast<unsigned>(__builtin_ctzll(em));
        em &= em - 1ULL;
        const std::size_t base = static_cast<std::size_t>(j) * k;
        T* __restrict__ drow = dst + base;
        const T* __restrict__ srow = src + base;
        T diff = 0;
        for (std::size_t t = 0; t < k; ++t) {
            const T nv = static_cast<T>(srow[t] & valMask);
            diff |= static_cast<T>(nv ^ drow[t]);
            drow[t] = nv;
        }
        if (diff != 0) chg |= (1ULL << j);
    }
    return chg;
}

GRH_PS_AVX512_FN
std::uint64_t grh_progsynth_sparse_zero_k_u8(
    std::uint8_t* __restrict__ dst, const std::uint8_t* __restrict__ en,
    std::size_t n, std::size_t k) noexcept {
    return grh_progsynth_sparse_zero_k_impl(dst, en, n, k);
}
GRH_PS_AVX512_FN
std::uint64_t grh_progsynth_sparse_zero_k_u16(
    std::uint16_t* __restrict__ dst, const std::uint8_t* __restrict__ en,
    std::size_t n, std::size_t k) noexcept {
    return grh_progsynth_sparse_zero_k_impl(dst, en, n, k);
}
GRH_PS_AVX512_FN
std::uint64_t grh_progsynth_sparse_zero_k_u32(
    std::uint32_t* __restrict__ dst, const std::uint8_t* __restrict__ en,
    std::size_t n, std::size_t k) noexcept {
    return grh_progsynth_sparse_zero_k_impl(dst, en, n, k);
}
GRH_PS_AVX512_FN
std::uint64_t grh_progsynth_sparse_zero_k_u64(
    std::uint64_t* __restrict__ dst, const std::uint8_t* __restrict__ en,
    std::size_t n, std::size_t k) noexcept {
    return grh_progsynth_sparse_zero_k_impl(dst, en, n, k);
}
GRH_PS_AVX512_FN
std::uint64_t grh_progsynth_sparse_copy_k_u8(
    std::uint8_t* __restrict__ dst, const std::uint8_t* __restrict__ en,
    const std::uint8_t* __restrict__ src, std::uint8_t valMask,
    std::size_t n, std::size_t k) noexcept {
    return grh_progsynth_sparse_copy_k_impl(dst, en, src, valMask, n, k);
}
GRH_PS_AVX512_FN
std::uint64_t grh_progsynth_sparse_copy_k_u16(
    std::uint16_t* __restrict__ dst, const std::uint8_t* __restrict__ en,
    const std::uint16_t* __restrict__ src, std::uint16_t valMask,
    std::size_t n, std::size_t k) noexcept {
    return grh_progsynth_sparse_copy_k_impl(dst, en, src, valMask, n, k);
}
GRH_PS_AVX512_FN
std::uint64_t grh_progsynth_sparse_copy_k_u32(
    std::uint32_t* __restrict__ dst, const std::uint8_t* __restrict__ en,
    const std::uint32_t* __restrict__ src, std::uint32_t valMask,
    std::size_t n, std::size_t k) noexcept {
    return grh_progsynth_sparse_copy_k_impl(dst, en, src, valMask, n, k);
}
GRH_PS_AVX512_FN
std::uint64_t grh_progsynth_sparse_copy_k_u64(
    std::uint64_t* __restrict__ dst, const std::uint8_t* __restrict__ en,
    const std::uint64_t* __restrict__ src, std::uint64_t valMask,
    std::size_t n, std::size_t k) noexcept {
    return grh_progsynth_sparse_copy_k_impl(dst, en, src, valMask, n, k);
}
GRH_PS_AVX512_FN
std::uint64_t grh_progsynth_en_mask64(
    const std::uint8_t* __restrict__ en, std::size_t n) noexcept {
    return grh_progsynth_en_mask64_impl(en, n);
}

template<class S1T>
static inline void grh_progsynth_pack56_table_impl(
    const std::uint8_t* __restrict__ s0,
    const S1T* __restrict__ s1,
    const std::uint64_t* __restrict__ wbnz,
    const GrhPsPack56Desc* __restrict__ desc,
    std::size_t n,
    std::uint8_t* __restrict__ dst) noexcept {
    if (n == 0U) return;
    if constexpr (std::endian::native == std::endian::little) {
        for (std::size_t i = 0; i + 1U < n; ++i) {
            const auto& d = desc[i];
            const std::uint64_t v =
                static_cast<std::uint64_t>(s0[d.i0]) |
                (static_cast<std::uint64_t>(s1[d.i1]) << 8U) |
                (static_cast<std::uint64_t>(s0[d.i2]) << 24U) |
                (static_cast<std::uint64_t>(s0[d.i3]) << 32U) |
                (static_cast<std::uint64_t>(s0[d.i4]) << 40U) |
                (static_cast<std::uint64_t>((wbnz[d.wIdx] >> d.wBit) & 1ULL) << 48U);
            std::memcpy(dst + i * 7U, &v, 8U);
        }
        {
            const auto& d = desc[n - 1U];
            const std::uint64_t v =
                static_cast<std::uint64_t>(s0[d.i0]) |
                (static_cast<std::uint64_t>(s1[d.i1]) << 8U) |
                (static_cast<std::uint64_t>(s0[d.i2]) << 24U) |
                (static_cast<std::uint64_t>(s0[d.i3]) << 32U) |
                (static_cast<std::uint64_t>(s0[d.i4]) << 40U) |
                (static_cast<std::uint64_t>((wbnz[d.wIdx] >> d.wBit) & 1ULL) << 48U);
            std::memcpy(dst + (n - 1U) * 7U, &v, 7U);
        }
    } else {
        for (std::size_t i = 0; i < n; ++i) {
            const auto& d = desc[i];
            const std::uint16_t v1 = static_cast<std::uint16_t>(s1[d.i1]);
            std::uint8_t* p = dst + i * 7U;
            p[0] = s0[d.i0];
            p[1] = static_cast<std::uint8_t>(v1 & 0xFFU);
            p[2] = static_cast<std::uint8_t>((v1 >> 8U) & 0xFFU);
            p[3] = s0[d.i2];
            p[4] = s0[d.i3];
            p[5] = s0[d.i4];
            p[6] = static_cast<std::uint8_t>((wbnz[d.wIdx] >> d.wBit) & 1ULL);
        }
    }
}

void grh_progsynth_pack56_table(
    const std::uint8_t* __restrict__ s0,
    const std::uint16_t* __restrict__ s16,
    const std::uint64_t* __restrict__ wbnz,
    const GrhPsPack56Desc* __restrict__ desc,
    std::size_t n,
    std::uint8_t* __restrict__ dst) noexcept {
    grh_progsynth_pack56_table_impl(s0, s16, wbnz, desc, n, dst);
}

void grh_progsynth_pack56_table(
    const std::uint8_t* __restrict__ s0,
    const std::uint32_t* __restrict__ s32,
    const std::uint64_t* __restrict__ wbnz,
    const GrhPsPack56Desc* __restrict__ desc,
    std::size_t n,
    std::uint8_t* __restrict__ dst) noexcept {
    grh_progsynth_pack56_table_impl(s0, s32, wbnz, desc, n, dst);
}

GRH_PS_AVX512_FN
void grh_progsynth_unpack64_bits_u8(
    std::uint64_t bits, std::uint8_t* __restrict__ dst64) noexcept {
#if GRH_PS_HAVE_AVX512
    const __m512i nv = _mm512_and_si512(_mm512_movm_epi8(static_cast<__mmask64>(bits)), _mm512_set1_epi8(1));
    const __m512i cur = _mm512_loadu_si512(dst64);
    if (_mm512_cmpneq_epi8_mask(cur, nv) != 0ULL) {
        _mm512_storeu_si512(dst64, nv);
    }
#else
    for (unsigned i = 0; i < 64U; ++i) {
        const std::uint8_t nv = static_cast<std::uint8_t>((bits >> i) & 1ULL);
        if (dst64[i] != nv) dst64[i] = nv;
    }
#endif
}

GRH_PS_AVX512_FN
std::uint8_t grh_progsynth_sat2_update_u8(
    std::uint8_t* __restrict__ cell,
    const std::uint8_t* __restrict__ oldVal,
    const std::uint8_t* __restrict__ en3,
    std::uint8_t step,
    std::uint8_t setVal,
    std::uint8_t mask,
    std::size_t n) noexcept {
    if (n == 0U) return 0U;
    std::uint8_t changed = 0U;
    const std::uint8_t setMasked = static_cast<std::uint8_t>(setVal & mask);
    auto updateOne = [&](std::size_t j) noexcept {
        const std::size_t base = j * 3U;
        const std::uint8_t e0 = en3[base + 0U];
        const std::uint8_t e1 = en3[base + 1U];
        const std::uint8_t e2 = en3[base + 2U];
        if ((e0 | e1 | e2) == 0U) return;
        const std::uint8_t c0 = cell[j];
        const std::uint8_t o = oldVal[j];
        std::uint8_t cur = c0;
        if (e0 != 0U) cur = setMasked;
        if (e1 != 0U) {
            const std::uint8_t dec = (o != 0U)
                ? static_cast<std::uint8_t>((static_cast<std::uint32_t>(o) - static_cast<std::uint32_t>(step)) & mask)
                : o;
            cur = static_cast<std::uint8_t>(dec & mask);
        }
        if (e2 != 0U) {
            const std::uint8_t inc = (o == mask)
                ? o
                : static_cast<std::uint8_t>((static_cast<std::uint32_t>(o) + static_cast<std::uint32_t>(step)) & mask);
            cur = static_cast<std::uint8_t>(inc & mask);
        }
        if (cur != c0) {
            cell[j] = cur;
            changed = 1U;
        }
    };
#if GRH_PS_HAVE_AVX512
    const std::size_t totalBytes = n * 3U;
    const __m512i zero = _mm512_setzero_si512();
    std::size_t lastJ = static_cast<std::size_t>(-1);
    std::size_t off = 0U;
    for (; off + 64U <= totalBytes; off += 64U) {
        const __m512i v = _mm512_loadu_si512(en3 + off);
        std::uint64_t nz = static_cast<std::uint64_t>(_mm512_cmpneq_epi8_mask(v, zero));
        while (nz) {
            const unsigned bit = static_cast<unsigned>(__builtin_ctzll(nz));
            nz &= nz - 1ULL;
            const std::size_t j = (off + bit) / 3U;
            if (j != lastJ) {
                lastJ = j;
                updateOne(j);
            }
        }
    }
    if (off < totalBytes) {
        const std::size_t rem = totalBytes - off;
        const __mmask64 m = (rem >= 64U) ? ~__mmask64{0} : ((__mmask64{1} << rem) - 1U);
        const __m512i v = _mm512_maskz_loadu_epi8(m, en3 + off);
        std::uint64_t nz = static_cast<std::uint64_t>(_mm512_cmpneq_epi8_mask(v, zero)) & static_cast<std::uint64_t>(m);
        while (nz) {
            const unsigned bit = static_cast<unsigned>(__builtin_ctzll(nz));
            nz &= nz - 1ULL;
            const std::size_t j = (off + bit) / 3U;
            if (j != lastJ) {
                lastJ = j;
                updateOne(j);
            }
        }
    }
    return changed;
#else
    for (std::size_t j = 0; j < n; ++j) updateOne(j);
    return changed;
#endif
}

GRH_PS_AVX512_FN
void grh_progsynth_prio3_gate_u8(
    std::uint8_t* __restrict__ dst,
    const std::uint8_t* __restrict__ src,
    std::uint8_t gate,
    std::size_t n) noexcept {
    if (n == 0U) return;
    if (gate == 0U) {
        std::memset(dst, 0, n * 3U);
        return;
    }
    std::size_t i = 0U;
#if GRH_PS_HAVE_AVX512
    const __m512i zero = _mm512_setzero_si512();
    const __mmask64 m48 = (__mmask64{1} << 48U) - 1U;
    for (; i + 16U <= n; i += 16U) {
        const std::size_t off = i * 3U;
        const __m512i v = _mm512_maskz_loadu_epi8(m48, src + off);
        if ((static_cast<std::uint64_t>(_mm512_cmpneq_epi8_mask(v, zero)) & static_cast<std::uint64_t>(m48)) == 0ULL) {
            _mm512_mask_storeu_epi8(dst + off, m48, zero);
            continue;
        }
        for (std::size_t t = 0; t < 16U; ++t) {
            const std::size_t k = off + t * 3U;
            const std::uint8_t a = src[k + 0U];
            const std::uint8_t b = src[k + 1U];
            const std::uint8_t c = src[k + 2U];
            dst[k + 0U] = static_cast<std::uint8_t>(a & gate);
            dst[k + 1U] = static_cast<std::uint8_t>((a == 0U ? 1U : 0U) & b & gate);
            dst[k + 2U] = static_cast<std::uint8_t>(((a | b) == 0U ? 1U : 0U) & c & gate);
        }
    }
#endif
    for (; i < n; ++i) {
        const std::size_t k = i * 3U;
        const std::uint8_t a = src[k + 0U];
        const std::uint8_t b = src[k + 1U];
        const std::uint8_t c = src[k + 2U];
        dst[k + 0U] = static_cast<std::uint8_t>(a & gate);
        dst[k + 1U] = static_cast<std::uint8_t>((a == 0U ? 1U : 0U) & b & gate);
        dst[k + 2U] = static_cast<std::uint8_t>(((a | b) == 0U ? 1U : 0U) & c & gate);
    }
}

GRH_PS_AVX512_FN
void grh_progsynth_prio3_gate_s4_u8(
    std::uint8_t* __restrict__ dst,
    const std::uint8_t* __restrict__ src,
    std::size_t srcGroupStride,
    std::uint8_t gate,
    std::size_t numGroups) noexcept {
    if (numGroups == 0U) return;
    if (gate == 0U) {
        std::memset(dst, 0, numGroups * 12U);
        return;
    }
    for (std::size_t g = 0; g < numGroups; ++g) {
        const std::uint8_t* __restrict__ s = src + g * srcGroupStride;
        std::uint8_t* __restrict__ d = dst + g * 12U;
        std::uint64_t w0 = 0;
        std::uint32_t w1 = 0;
        std::memcpy(&w0, s, 8U);
        std::memcpy(&w1, s + 8U, 4U);
        if ((w0 | static_cast<std::uint64_t>(w1)) == 0ULL) {
            std::memset(d, 0, 12U);
            continue;
        }
        for (std::size_t t = 0; t < 4U; ++t) {
            const std::size_t k = t * 3U;
            const std::uint8_t a = s[k + 0U];
            const std::uint8_t b = s[k + 1U];
            const std::uint8_t c = s[k + 2U];
            d[k + 0U] = static_cast<std::uint8_t>(a & gate);
            d[k + 1U] = static_cast<std::uint8_t>((a == 0U ? 1U : 0U) & b & gate);
            d[k + 2U] = static_cast<std::uint8_t>(((a | b) == 0U ? 1U : 0U) & c & gate);
        }
    }
}

GRH_PS_AVX512_FN
void grh_progsynth_pack_bits_u8(
    const std::uint8_t* __restrict__ srcLo,
    std::size_t numWords,
    bool reverse,
    std::uint64_t* __restrict__ dstWords) noexcept {
    if (numWords == 0U) return;
    const std::size_t totalBytes = numWords * 64U;
#if GRH_PS_HAVE_AVX512
    const __m512i ones = _mm512_set1_epi8(1);
    const __m512i revIdx = _mm512_set_epi8(
         0, 1, 2, 3, 4, 5, 6, 7, 8, 9,10,11,12,13,14,15,
        16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31,
        32,33,34,35,36,37,38,39,40,41,42,43,44,45,46,47,
        48,49,50,51,52,53,54,55,56,57,58,59,60,61,62,63);
    for (std::size_t w = 0; w < numWords; ++w) {
        const std::uint8_t* __restrict__ p = reverse
            ? (srcLo + totalBytes - (w + 1U) * 64U)
            : (srcLo + w * 64U);
        __m512i v = _mm512_loadu_si512(p);
        if (__builtin_expect(_mm512_cmpgt_epu8_mask(v, ones) == 0ULL, 1)) {
            if (reverse) v = _mm512_permutexvar_epi8(revIdx, v);
            dstWords[w] = static_cast<std::uint64_t>(_mm512_test_epi8_mask(v, ones));
        } else {
            std::uint64_t acc = 0ULL;
            for (unsigned k = 0; k < 64U; ++k) {
                const std::uint8_t b = reverse ? p[63U - k] : p[k];
                acc |= static_cast<std::uint64_t>(b) << k;
            }
            dstWords[w] = acc;
        }
    }
#else
    for (std::size_t w = 0; w < numWords; ++w) {
        const std::uint8_t* __restrict__ p = reverse
            ? (srcLo + totalBytes - (w + 1U) * 64U)
            : (srcLo + w * 64U);
        std::uint64_t acc = 0ULL;
        for (unsigned k = 0; k < 64U; ++k) {
            const std::uint8_t b = reverse ? p[63U - k] : p[k];
            acc |= static_cast<std::uint64_t>(b) << k;
        }
        dstWords[w] = acc;
    }
#endif
}

GRH_PS_AVX512_FN
void grh_progsynth_rev_copy_u8(
    std::uint8_t* __restrict__ dst,
    const std::uint8_t* __restrict__ srcLo,
    std::size_t n) noexcept {
    std::size_t i = 0U;
#if GRH_PS_HAVE_AVX512
    const __m512i revIdx = _mm512_set_epi8(
         0, 1, 2, 3, 4, 5, 6, 7, 8, 9,10,11,12,13,14,15,
        16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31,
        32,33,34,35,36,37,38,39,40,41,42,43,44,45,46,47,
        48,49,50,51,52,53,54,55,56,57,58,59,60,61,62,63);
    for (; i + 64U <= n; i += 64U) {
        const __m512i v = _mm512_loadu_si512(srcLo + n - i - 64U);
        _mm512_storeu_si512(dst + i, _mm512_permutexvar_epi8(revIdx, v));
    }
#endif
    for (; i < n; ++i) {
        dst[i] = srcLo[n - 1U - i];
    }
}
#undef GRH_PS_AVX512_FN
#undef GRH_PS_HAVE_AVX512
)PROGSYNTH";

// Legacy alias kept for standalone single-TU unit tests.
inline std::string progsynthAllRuntimeHelpers() {
    std::string s;
    s.reserve(kProgsynthRuntimeHeader.size() + kProgsynthRuntimeSource.size() + 2);
    s += kProgsynthRuntimeHeader;
    s += '\n';
    s += kProgsynthRuntimeSource;
    return s;
}

} // namespace wolvrix::lib::transform::progsynth

#endif // WOLVRIX_TRANSFORM_GRHSIM_PROGSYNTH_IDIOM_EMIT_HPP
