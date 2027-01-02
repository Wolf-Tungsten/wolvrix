#ifndef WOLVRIX_EMIT_GRHSIM_EMIT_RUNTIME_TEXT_HPP
#define WOLVRIX_EMIT_GRHSIM_EMIT_RUNTIME_TEXT_HPP

#include <string>
#include <string_view>

namespace wolvrix::lib::transform::emit {

inline constexpr std::string_view runtimeOptions = R"GRHSIM(
#ifndef WOLVRIX_GRHSIM_RUNTIME_OPTIONS_HPP
#define WOLVRIX_GRHSIM_RUNTIME_OPTIONS_HPP

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace grh_runtime {

struct ScheduleOptions {
    enum class Dispatch { Local, Split, Global };
    enum class Reduction { Central, OutOfOrder, Butterfly };
    bool pin = true;
    bool locality = true;
    bool topologyDebug = false;
    std::optional<bool> freeze;
    bool joinOoo = true;
    Dispatch dispatch = Dispatch::Local;
    std::uint32_t workerBareSpins = 64;
    std::uint32_t sparseInlineMaxLanes = 16;
    std::optional<std::uint32_t> oooWindow;
    std::uint32_t barrierBareSpins = 64;
    std::optional<std::uint32_t> localBareSpins;
    unsigned progressStripes = 0;
    std::optional<std::uint32_t> persistentAsyncP3;
    bool autoOoo = true;
    std::uint32_t autoOooMinWork = 15000;
    std::optional<bool> earlyTickets;
    bool ccdWorkDonate = false;
    std::uint32_t donateMinTicks = 800;
    std::uint32_t donateMaxSlots = 6;
    std::uint32_t warmupSamples = 32;
    bool hierProfile = false;
    bool fastDispatch = true;
    bool prefetchIncoming = false;
    bool b1OooGather = true;
    bool b1TreeBcast = false;
    std::optional<bool> b1AllToAll;
    bool b1LocalOnly = true;
    bool b1PrereqMask = true;
    bool b2LeaderOnly = true;
    bool b2DstFilter = true;
    bool b2LightLeader = true;
    std::optional<bool> streamingShadowDrain;
    std::optional<Reduction> b2Reduce;
    std::optional<bool> streaming;
    std::optional<std::uint32_t> refillPenalty;
    bool fuseNba = true;
    std::uint32_t crossCcdPriorityBonus = 300;
    bool allowCrossCcd = false;
    std::optional<std::uint32_t> topThreads;
    std::optional<std::uint32_t> sparseThreads;
    std::string taskPath;
    const bool* taskSample = nullptr; // Optional per-eval gate owned by the profile recorder.
    std::uint32_t taskWarmup = 0;
    std::uint32_t taskStride = 1;
    std::uint32_t taskWindow = 0;
    std::string frontierPath;
    std::uint32_t frontierDetail = 0;
    std::uint32_t frontierWarmup = 0;
    std::uint32_t frontierStride = 127;
    std::uint32_t frontierMax = 4096;
    bool dumpSchedSummary = false;
};

struct SampleOptions {
    std::string path;
    std::uint64_t start = 0;
    std::uint64_t length = 0;
    std::uint64_t count = 1;
    std::optional<std::uint64_t> interval;
    std::uint32_t evalsPerCycle = 1;
};

struct CountOptions {
    std::string path;
    std::uint64_t offset = 0;
    std::uint64_t evalsPerCycle = 1;
};

struct WaveformOptions {
    int timescale = -9;
    const char* scope = nullptr;
    const char* (*portName)(const char*) = nullptr;
};


struct RuntimeOptions {
    bool hugePages = true;
    ScheduleOptions schedule;
    SampleOptions sample;
    CountOptions counts;
    std::string instancePath;
    std::vector<std::string> plusargs;
    std::string scopePrefixToStrip;
};

inline ScheduleOptions applySchedulePlusargs(ScheduleOptions opts, const std::vector<std::string>& plusargs)
{
    for (const auto& raw : plusargs) {
        std::string_view sv = raw;
        if (!sv.empty() && sv.front() == '+') sv.remove_prefix(1);
        auto parseU32 = [](std::string_view s, std::uint32_t& out) -> bool {
            if (s.empty()) return false;
            std::uint64_t v = 0;
            for (char ch : s) {
                if (ch < '0' || ch > '9') return false;
                v = v * 10ULL + static_cast<std::uint64_t>(ch - '0');
                if (v > UINT32_MAX) return false;
            }
            out = static_cast<std::uint32_t>(v);
            return true;
        };
        std::uint32_t v = 0;
        if (sv.starts_with("grhsim-task-cal=")) {
            opts.taskPath = std::string(sv.substr(16));
        } else if (sv.starts_with("grhsim-task-cal-warmup=") && parseU32(sv.substr(23), v)) {
            opts.taskWarmup = v;
        } else if (sv.starts_with("grhsim-task-cal-stride=") && parseU32(sv.substr(23), v) && v > 0) {
            opts.taskStride = v;
        } else if (sv.starts_with("grhsim-task-cal-window=") && parseU32(sv.substr(23), v)) {
            opts.taskWindow = v;
        }
    }
    return opts;
}

}
#endif
)GRHSIM";

inline constexpr std::string_view logicDpiHeader = R"GRHSIM(
#ifndef WOLVRIX_GRHSIM_LOGIC_DPI_HPP
#define WOLVRIX_GRHSIM_LOGIC_DPI_HPP
namespace grh_runtime {

template<std::size_t Width, std::size_t Count, class Bits>
void dpiLogicPack(std::array<t_vpi_vecval, Count>& words, const Bits& bits)
{
    static_assert(Count == (Width + 31) / 32 && sizeof(Bits) * 8 >= 2 * Width);
    for (std::size_t i = 0; i < Count; ++i) {
        words[i].aval = static_cast<std::uint32_t>(bits >> (i * 32));
        words[i].bval = static_cast<std::uint32_t>(bits >> (Width + i * 32));
    }
    if constexpr (Width % 32) {
        words.back().aval &= (1u << (Width % 32)) - 1;
        words.back().bval &= (1u << (Width % 32)) - 1;
    }
}

template<std::size_t Width, std::size_t Count, class Bits>
void dpiLogicUnpack(Bits& bits, const std::array<t_vpi_vecval, Count>& words)
{
    static_assert(Count == (Width + 31) / 32 && sizeof(Bits) * 8 >= 2 * Width);
    bits = 0;
    for (std::size_t i = 0; i < Count; ++i) {
        const auto mask = i + 1 == Count && Width % 32 ? (1u << (Width % 32)) - 1 : ~0u;
        bits |= static_cast<Bits>(words[i].aval & mask) << (i * 32);
        bits |= static_cast<Bits>(words[i].bval & mask) << (Width + i * 32);
    }
}

} // namespace grh_runtime
#endif
)GRHSIM";

inline constexpr std::string_view runtimeHeader = R"GRHSIM(
#ifndef WOLVRIX_GRHSIM_GENERATED_RUNTIME_HPP
#define WOLVRIX_GRHSIM_GENERATED_RUNTIME_HPP

#ifndef __clang__
#error "GRHSIM generated models require Clang. Build with CXX=clang++."
#endif

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <limits>
#include <map>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <atomic>
#if (defined(__x86_64__) || defined(__i386__)) && (defined(__AVX512BW__) || defined(__AVX2__))
#include <immintrin.h>
#endif
#if GRHSIM_SIM_THREADS > 1
#include <chrono>
#include <condition_variable>
#include <exception>
#include <mutex>
#include <thread>
#if defined(__linux__)
#include <pthread.h>
#include <sched.h>
#endif

#endif

#if defined(__clang__)
#if __has_feature(thread_sanitizer)
#define GRHSIM_TSAN 1
#else
#define GRHSIM_TSAN 0
#endif
#else
#define GRHSIM_TSAN 0
#endif

#ifndef GRHSIM_ENABLE_SPARSE_COMMIT
#define GRHSIM_ENABLE_SPARSE_COMMIT 0
#endif

#ifndef GRHSIM_HIER_ISLANDS
#define GRHSIM_HIER_ISLANDS GRHSIM_SIM_GROUPS
#endif
#ifndef GRHSIM_HIER_ISLAND_LANES
#define GRHSIM_HIER_ISLAND_LANES GRHSIM_SIM_GROUP_CORES
#endif

namespace grh_runtime {

template<std::size_t Width, class Scalar>
[[gnu::noinline]] void wideShiftLeft(Scalar& destination, const Scalar& source, unsigned amount)
{
    destination = amount < Width ? source << amount : 0;
}

template <bool Parallel, bool DirectLocalOr = false>
struct Sync {
    static std::uint8_t loadByte(const std::uint8_t& b) {
        if constexpr (!Parallel) return b;
        else return std::atomic_ref<const std::uint8_t>(b).load(std::memory_order_relaxed);
    }
    // A drained strip and its destination bytes have one exclusive owner.
    // The destination can be unaligned, and adjacent bytes may belong to another task.
    template<std::size_t Bytes>
    static void drain(std::uint8_t* dst, std::uint8_t* src, std::uint8_t* second = nullptr) {
        if constexpr (Bytes <= sizeof(std::uint64_t)) {
            std::uint64_t left = 0, right = 0, active = 0;
            std::memcpy(&left, src, Bytes);
            if (second) std::memcpy(&right, second, Bytes);
            if (left | right) {
                std::memcpy(&active, dst, Bytes);
                active |= left | right;
                std::memcpy(dst, &active, Bytes);
                if (left) std::memset(src, 0, Bytes);
                if (right) std::memset(second, 0, Bytes);
            }
            return;
        }
#if GRHSIM_SIM_THREADS > 1 && defined(__AVX512BW__)
        // Suppress writes to clean bytes, including the partial last line.
        for (std::size_t i = 0; i < Bytes; i += 64) {
            const auto valid = UINT64_MAX >> (64 - std::min<std::size_t>(64, Bytes - i));
            const auto left = _mm512_maskz_loadu_epi8(valid, src + i);
            const auto right = second ? _mm512_maskz_loadu_epi8(valid, second + i) : _mm512_setzero_si512();
            const auto bits = _mm512_or_si512(left, right);
            const auto dirty = _mm512_cmpneq_epi8_mask(bits, _mm512_setzero_si512());
            if (dirty) {
                const auto active = _mm512_maskz_loadu_epi8(valid, dst + i);
                _mm512_mask_storeu_epi8(dst + i, dirty, _mm512_or_si512(active, bits));
                _mm512_mask_storeu_epi8(src + i, _mm512_test_epi8_mask(left, left), _mm512_setzero_si512());
                if (second)
                    _mm512_mask_storeu_epi8(second + i, _mm512_test_epi8_mask(right, right), _mm512_setzero_si512());
            }
        }
#else
        const auto merge = [=]<typename Word>(std::size_t offset) {
            Word bits;
            std::memcpy(&bits, src + offset, sizeof(bits));
            if (bits) {
                Word active;
                std::memcpy(&active, dst + offset, sizeof(active));
                active |= bits;
                std::memcpy(dst + offset, &active, sizeof(active));
                std::memset(src + offset, 0, sizeof(bits));
            }
        };
        for (std::size_t i = 0; i < Bytes / 8; ++i)
            merge.template operator()<std::uint64_t>(8 * i);
        if constexpr (Bytes & 4) merge.template operator()<std::uint32_t>(Bytes & ~std::size_t{7});
        if constexpr (Bytes & 2) merge.template operator()<std::uint16_t>(Bytes & ~std::size_t{3});
        if constexpr (Bytes & 1) merge.template operator()<std::uint8_t>(Bytes - 1);
        if (second) drain<Bytes>(dst, second);
#endif
    }
    static void clearByte(std::uint8_t& b, std::uint8_t mask) {
        if constexpr (!Parallel) b &= ~mask;
        // A full-byte owner cannot overlap a producer for any bit.
        else if (mask == 0xff) std::atomic_ref(b).store(0, std::memory_order_relaxed);
        else std::atomic_ref(b).fetch_and(static_cast<std::uint8_t>(~mask), std::memory_order_relaxed);
    }
    // Producers cannot overlap the consumer's clear of these bits.
    static std::uint8_t orByte(std::uint8_t& b, std::uint8_t v) {
        if constexpr (!Parallel) {
#if GRHSIM_SIM_GROUPS > 1
            if (!v) return b;
#endif
            const auto old = b;
            b |= v;
            return old;
        } else {
            if (!v) return 0;
            auto ref = std::atomic_ref(b);
#if GRHSIM_SIM_GROUPS > 1
            // Multi-CCD: read-before-RMW avoids ~218-tick cross-CCD RFOs.
            // Single-CCD (8T) or HierStateCut island-local DirectLocalOr: skip extra branch & load inside shared L3.
            if constexpr (!DirectLocalOr) {
                const auto old = ref.load(std::memory_order_relaxed);
                if ((old & v) == v) return old;
            }
#endif
            return ref.fetch_or(v, std::memory_order_relaxed);
        }
    }
    // P-RouteCoalesce: coalesced non-atomic 2/4/8-byte OR into contiguous active_[] or grh_incoming_[] runs.
    template<std::size_t Bytes>
    [[gnu::always_inline]] static void orRun(std::uint8_t* dst, std::uint64_t bits) noexcept {
        static_assert(!Parallel && (Bytes == 2 || Bytes == 4 || Bytes == 8));
        using Word = std::conditional_t<Bytes == 8, std::uint64_t,
                     std::conditional_t<Bytes == 4, std::uint32_t, std::uint16_t>>;
        const auto v = static_cast<Word>(bits);
#if GRHSIM_SIM_GROUPS > 1
        if (!v) return;
#endif
        Word cur;
        std::memcpy(&cur, dst, Bytes);
        cur |= v;
        std::memcpy(dst, &cur, Bytes);
    }
    static bool orBackwardByte(std::uint8_t& b, std::uint8_t v, std::uint8_t back) {
        if constexpr (!Parallel) {
            const bool hit = (v & ~b & back) != 0;
            b |= v;
            return hit;
        } else {
            if (!v) return false;
            const auto old = std::atomic_ref(b).fetch_or(v, std::memory_order_relaxed);
            return (v & ~old & back) != 0;
        }
    }
    static void setFlag(bool& f) {
        if constexpr (!Parallel) f = true;
        else {
            auto ref = std::atomic_ref(f);
            if (!ref.load(std::memory_order_relaxed)) ref.store(true, std::memory_order_relaxed);
        }
    }
    static void orFlag(bool& f, bool cond) {
        if constexpr (!Parallel) f |= cond;
        else if (cond) setFlag(f);
    }
    static void orDirty(std::uint64_t& w, std::uint64_t mask) {
        if constexpr (!Parallel) w |= mask;
        else if (mask) {
            auto ref = std::atomic_ref(w);
            if ((ref.load(std::memory_order_relaxed) & mask) != mask)
                ref.fetch_or(mask, std::memory_order_relaxed);
        }
    }
};

#if GRHSIM_SIM_THREADS > 1
class ThreadPool {
public:
    using FnPtr = bool (*)(void*, std::uint32_t);
    using HierFastFn = bool (*)(void*, std::uint32_t, std::uint64_t, std::uint8_t);
    static constexpr std::uint8_t kCmdHierFast = 0x08U;
    static constexpr std::uint8_t kCmdHierSample = 0x01U;
    static constexpr std::uint8_t kCmdHierProfile = 0x02U;
    static constexpr std::uint8_t kCmdHierDump = 0x04U;
    static constexpr std::uint8_t kCmdHierWarmup = 0x10U;
    static constexpr std::uint8_t kCmdHierPrevAsync = 0x20U;
    static constexpr std::uint8_t kCmdHierFlagsMask = 0x37U;
    struct Topology {
        bool valid = false;
        std::uint32_t ccdCount = 1;
        std::vector<std::uint32_t> threadCcd;
        std::vector<std::vector<std::uint32_t>> ccdMembers;
        std::vector<std::uint32_t> ccdLeader;
    };
    struct FusedResult {
        bool again = false;
        bool ranPhase2 = false;
        bool again2 = false;
    };
    struct CommitDecision {
        std::uint64_t requiredCcdMask = 0;
        bool approved = false;
        bool rootOnlyLegal = false;
        std::uint64_t inlineDrainMask = 0;
    };

private:
    static constexpr std::uint32_t DONE = UINT32_MAX;
    static constexpr std::uint32_t kHierDoneBase = 0xfffffff8U;
    static constexpr std::uint32_t kHierDoneAgain = 1U;
    static constexpr std::uint32_t kHierDoneErr = 2U;
    struct alignas(64) ProgressLine {
        std::atomic<std::uint64_t> step{0};
        std::uint64_t mask = 0;
        bool again = false;
#if GRHSIM_ENABLE_SPARSE_COMMIT
        bool commitDirty = false;
#endif
        std::exception_ptr error;
    };
    static_assert(sizeof(ProgressLine) == 64);
    // Keep independent prefixes on separate lines across cache groups.
    // The original line remains the join and exception channel.
    struct alignas(64) Prefix {
        std::atomic<std::uint64_t> stamp{0};
    };
    // Isolate cross-CCD command & result slots on 128B boundaries to prevent Zen-4
    // L2 adjacent-line spatial prefetcher false sharing across 12+ CCDs.
    struct alignas(128) CcdCommand {
        std::atomic<std::uint64_t> command{0};
    };
    static_assert(sizeof(CcdCommand) == 128);
    struct alignas(64) CcdParking {
        std::atomic<std::uint32_t> parked{0};
        mutable std::mutex mutex;
        mutable std::condition_variable wake;
    };
    struct alignas(128) CcdResult {
        std::atomic<std::uint64_t> doneSeq{0};
#if GRHSIM_ENABLE_SPARSE_COMMIT
        std::uint64_t dirtyLaneMask = 0;
#endif
        bool again = false;
        std::uint32_t firstErrorLane = UINT32_MAX;
        std::exception_ptr firstError{};
    };
    static_assert(sizeof(CcdResult) == 128);
    struct alignas(128) CcdLocalJoin {
        std::atomic<std::uint32_t> arrived{0};
        std::atomic<std::uint32_t> flags{0};
    };
    static_assert(sizeof(CcdLocalJoin) == 128);
    struct alignas(128) GlobalHierJoin {
        std::atomic<std::uint32_t> rem{0};
        std::atomic<std::uint32_t> flags{0};
    };
    static_assert(sizeof(GlobalHierJoin) == 128);
    const ScheduleOptions options_;
    std::vector<ProgressLine> progress_;
    static constexpr std::size_t stepsPerLine = 1;
    std::vector<Prefix> prefixes_;
    std::size_t stride_ = 0;
    std::size_t prefix(std::uint32_t t, std::uint32_t step) const {
        return t * stride_ + (step - 1) / stepsPerLine;
    }
    std::uint32_t observedRelaxed(std::uint32_t t, std::uint32_t step) const {
        const auto stamp = prefixes_[prefix(t, step)].stamp.load(std::memory_order_relaxed);
        return static_cast<std::uint32_t>(stamp >> 32) == static_cast<std::uint32_t>(epoch_)
            ? static_cast<std::uint32_t>(stamp) : 0;
    }
    std::uint32_t observed(std::uint32_t t, std::uint32_t step) const {
        const auto stamp = prefixes_[prefix(t, step)].stamp.load(std::memory_order_acquire);
        return static_cast<std::uint32_t>(stamp >> 32) == static_cast<std::uint32_t>(epoch_)
            ? static_cast<std::uint32_t>(stamp) : 0;
    }
    std::vector<std::thread> workers_;
    unsigned spins_ = 200000;
    unsigned groupSize_ = 0;
    Topology topology_{};
    std::unique_ptr<CcdCommand[]> ccdCmd_;
    std::unique_ptr<CcdCommand[]> ccdSibCmd_;
    CcdCommand globalCmd_{};
    std::unique_ptr<CcdParking[]> ccdPark_;
    std::unique_ptr<CcdResult[]> ccdResult_;
    std::unique_ptr<CcdLocalJoin[]> ccdLocalJoin_;
    GlobalHierJoin globalHierJoin_{};
    alignas(128) std::atomic<std::uint64_t> globalDoneSeq_{0};
    alignas(64) std::atomic<std::uint64_t> lastHierErrSeq_{0};
    alignas(128) std::atomic<std::uint32_t> anyParked_{0};
    // P11D-2 + W14: Isolate read-mostly worker fast-dispatch metadata on its own 128B block
    // (never dirtied in steady state) separate from root-written epoch_ and anyParked_!
    struct alignas(128) FastBinding {
        HierFastFn hierFastFn = nullptr;
        void* hierFastDesc = nullptr;
        bool joinOoo = true;
        bool splitDispatch = false;
        bool globalDispatch = false;
        unsigned workerBareSpins = 64U;
    };
    FastBinding fastBinding_{};
    alignas(128) std::uint64_t epoch_ = 0;
    std::uint64_t generation_ = 0;
    mutable std::uint64_t inFlightFastSeq_ = 0;
    mutable std::uint64_t inFlightDoneCcds_ = 0;
    bool hierAsyncAllowExit_ = false;
    std::shared_ptr<std::atomic<bool>> aliveToken_ = std::make_shared<std::atomic<bool>>(false);
    FnPtr fn_ = nullptr;
    void* self_ = nullptr;
    bool inSession_ = false;
#if GRHSIM_ENABLE_SPARSE_COMMIT
    unsigned sparseInlineMaxLanes_ = 16;
    std::uint64_t lastDirtyLaneMask_ = 0;
#endif
#if defined(__linux__)
    cpu_set_t original_{};
    bool pinned_ = false;
    pthread_t caller_ = pthread_self();
#endif

    static void pause() {
#if defined(__x86_64__) || defined(__i386__)
#if defined(__clang__)
#if __has_feature(thread_sanitizer)
        for (unsigned i = 0; i < 64; ++i) __builtin_ia32_pause();
#endif
#endif
        __builtin_ia32_pause();
#elif defined(__aarch64__)
        __asm__ volatile("yield");
#endif
    }
    void worker(std::uint32_t t);
    std::uint64_t dispatch(std::uint32_t mode, std::uint64_t activeCcdMask);
    void wakeParkedCcds(std::uint64_t activeCcdMask) const;
    void waitLaneDone(std::uint32_t t, std::uint64_t seq) const;
    void waitCcdDone(std::uint32_t ccd, std::uint64_t seq) const;
    void waitCcdDoneAtLeast(std::uint32_t ccd, std::uint64_t targetSeq) const;
    std::uint64_t waitGlobalDoneWord(std::uint64_t targetSeq, unsigned bareSpins = 64U) const;
    [[noreturn]] void rethrowHierSeqError(std::uint64_t targetSeq) const;
    void invokeAndArrive(std::uint32_t t, std::uint64_t seq);
    void invokeHierFastAndArrive(std::uint32_t t, std::uint64_t seq, std::uint8_t flags);

public:
    explicit ThreadPool(std::uint32_t n, const ScheduleOptions& options = {});
    const ScheduleOptions& options() const noexcept { return options_; }
    ~ThreadPool();
    void stop();
    void start();
    unsigned cacheGroupSize() const { return groupSize_; }
    unsigned spins() const { return spins_; }
    std::uint64_t currentEpoch() const noexcept { return epoch_; }
    std::uint64_t generation() const noexcept { return generation_; }
    std::weak_ptr<std::atomic<bool>> aliveToken() const noexcept { return aliveToken_; }
    void installHierFast(HierFastFn fn, void* desc) {
        if (__builtin_expect(fastBinding_.hierFastFn != fn || fastBinding_.hierFastDesc != desc, 0)) {
            quiesceHierFast();
            fastBinding_.hierFastFn = fn;
            fastBinding_.hierFastDesc = desc;
        }
    }
    void setHierFastAsyncExit(bool allowAsync) noexcept { hierAsyncAllowExit_ = allowAsync; }
    bool runHierFast(std::uint8_t flags, std::uint8_t asyncMode = 0U);
    void waitHierFastSeqDone(std::uint64_t targetSeq, unsigned bareSpins = 64U) const noexcept;
    void waitHierFastCcds(std::uint64_t reqCcdMask) const;
    void quiesceHierFast() const;
    std::uint32_t threadCount() const noexcept { return static_cast<std::uint32_t>(progress_.size()); }
    const Topology& topology() const noexcept { return topology_; }
    static void spinPause() noexcept { pause(); }
    void wakeParked(std::uint64_t activeCcdMask) const { wakeParkedCcds(activeCcdMask); }
    bool hasStepPrefixes() const noexcept { return stride_ != 0; }
    std::uint64_t allCcdMask() const noexcept {
        return topology_.ccdCount >= 64 ? ~UINT64_C(0) : ((UINT64_C(1) << topology_.ccdCount) - 1);
    }
    std::uint64_t ccdMaskForThreads(std::size_t activeThreads) const noexcept {
        if (topology_.ccdCount <= 1) return UINT64_C(1);
        const auto limit = std::min<std::size_t>(activeThreads, topology_.threadCcd.size());
        std::uint64_t mask = UINT64_C(1) << topology_.threadCcd[0];
        for (std::size_t t = 0; t < limit; ++t) mask |= UINT64_C(1) << topology_.threadCcd[t];
        return mask;
    }
    std::uint64_t ccdMaskForLaneList(std::span<const std::uint32_t> lanes) const noexcept {
        if (lanes.empty()) return UINT64_C(0);
        if (topology_.ccdCount <= 1) return UINT64_C(1);
        std::uint64_t mask = 0;
        for (const auto lane : lanes) {
            if (lane < topology_.threadCcd.size())
                mask |= UINT64_C(1) << topology_.threadCcd[lane];
        }
        return mask;
    }
#if GRHSIM_ENABLE_SPARSE_COMMIT
    void markLaneCommitDirty(std::uint32_t t) noexcept {
        progress_[t].commitDirty = true;
    }
    unsigned sparseInlineMaxLanes() const noexcept { return sparseInlineMaxLanes_; }
    std::uint64_t lastDirtyLaneMask() const noexcept { return lastDirtyLaneMask_; }
#endif
    void prepareProgress(std::size_t longest) {
        if (!groupSize_) return;
        const auto count = (longest + stepsPerLine - 1) / stepsPerLine;
        if (count <= stride_) return;
        prefixes_ = std::vector<Prefix>(count * progress_.size());
        stride_ = count;
    }
    bool run(std::uint32_t mode, FnPtr fn, void* self, std::uint64_t activeCcdMask = ~UINT64_C(0));
    FusedResult runFused(std::uint32_t mode,
                         FnPtr fn1, void* self1, std::uint64_t activeCcdMask1,
                         FnPtr fn2, void* self2, std::uint64_t activeCcdMask2,
                         bool (*shouldRun2)(void*), void* shouldCtx,
                         CommitDecision (*decide2)(void*, std::uint64_t) = nullptr);
    void publish(std::uint32_t t, std::uint32_t step) {
        auto& stamp = stride_ && step != DONE ? prefixes_[prefix(t, step)].stamp : progress_[t].step;
        stamp.store((epoch_ << 32) | step, std::memory_order_release);
    }
    void finishThread(std::uint32_t t, bool again) {
        progress_[t].again = again;
        progress_[t].step.store((epoch_ << 32) | DONE, std::memory_order_release);
    }
    bool reachedRelaxed(std::uint32_t t, std::uint32_t step) const {
        if (step != DONE && stride_ && observedRelaxed(t, step) >= step) return true;
        const auto seen = progress_[t].step.load(std::memory_order_relaxed);
        return static_cast<std::uint32_t>(seen >> 32) == static_cast<std::uint32_t>(epoch_) &&
               static_cast<std::uint32_t>(seen) >= step;
    }
    bool reached(std::uint32_t t, std::uint32_t step) const {
        if (step != DONE && stride_ && observed(t, step) >= step) return true;
        const auto& line = progress_[t];
        const auto seen = line.step.load(std::memory_order_acquire);
        if (static_cast<std::uint32_t>(seen >> 32) != static_cast<std::uint32_t>(epoch_) ||
            static_cast<std::uint32_t>(seen) < step)
            return false;
        if (static_cast<std::uint32_t>(seen) == DONE && step != DONE && line.error) std::rethrow_exception(line.error);
        return true;
    }
    bool reached(std::uint32_t t, std::uint32_t step, std::uint32_t& cached) const {
        if (cached >= step) return true;
        if (stride_ && step != DONE) {
            // A bypass probe may conservatively miss a completed lane. The
            // blocking path always checks DONE as well, including failures.
#if GRHSIM_TSAN
            if (observedRelaxed(t, step) < step) return false;
#endif
            cached = std::max(cached, observed(t, step));
            return cached >= step;
        }
        const auto& line = progress_[t];
        const auto currentEpoch = static_cast<std::uint32_t>(epoch_);
#if GRHSIM_TSAN
        const auto seenRel = line.step.load(std::memory_order_relaxed);
        if (static_cast<std::uint32_t>(seenRel >> 32) != currentEpoch ||
            static_cast<std::uint32_t>(seenRel) < step)
            return false;
#endif
        const auto seen = line.step.load(std::memory_order_acquire);
        const auto seenStep = static_cast<std::uint32_t>(seen);
        if (static_cast<std::uint32_t>(seen >> 32) != currentEpoch) return false;
        if (seenStep < step) {
            cached = seenStep;
            return false;
        }
        if (seenStep == DONE && step != DONE && line.error) std::rethrow_exception(line.error);
        cached = seenStep;
        return true;
    }
    template<class Ready>
    void waitUntil(Ready ready, std::uint64_t wakeMask = ~UINT64_C(0)) const {
        for (unsigned left = std::min(spins_, 4096U); left; --left) {
            if (ready()) return;
            pause();
        }
        wakeParkedCcds(wakeMask);
        for (unsigned left = spins_; !ready(); ) {
            if (left) { --left; pause(); }
            else std::this_thread::yield();
        }
    }
    // Only the caller may have to resolve a concurrent park on entry.
    // On the second barrier all workers have already seen the command.
    void rendezvous(std::uint32_t t, std::uint32_t step) {
        publish(t, step);
        const auto allMask = allCcdMask();
        for (std::uint32_t i = 0; i < progress_.size(); ++i) {
            if (i == t) continue;
            while (!reachedRelaxed(i, step)) {
                if (!t && step == 1) {
                    const auto c = topology_.threadCcd[i];
                    if (ccdPark_[c].parked.load(std::memory_order_acquire)) {
                        waitFor(i, step);
                        break;
                    }
                }
                pause();
            }
            (void)reached(i, step);
        }
        (void)allMask;
    }
    std::uint64_t rendezvousMask(std::uint32_t t, std::uint32_t step, std::uint64_t mask) {
        progress_[t].mask = mask;
        publish(t, step);
        for (std::uint32_t i = 0; i < progress_.size(); ++i) {
            if (i == t) continue;
            while (!reachedRelaxed(i, step)) pause();
            (void)reached(i, step);
            mask |= progress_[i].mask;
        }
        return mask;
    }
    void waitFor(std::uint32_t t, std::uint32_t step) {
        const auto wakeMask = UINT64_C(1) << topology_.threadCcd[t];
#if GRHSIM_TSAN
        waitUntil([&] { return reachedRelaxed(t, step); }, wakeMask);
        (void)reached(t, step);
#else
        waitUntil([&] { return reached(t, step); }, wakeMask);
#endif
    }
};

struct InterestPage {
    std::uint64_t mask;
    std::uint32_t sender, page, first;
};

struct InterestWord {
    std::uint64_t mask;
    std::uint32_t first;
    std::uint32_t uniform;
};
static_assert(sizeof(InterestWord) == 16);

template<class Bank>
inline bool pullState(const Bank* banks, std::uint8_t* active, std::span<const InterestPage> pages,
                      const InterestWord* words, const std::uint32_t* rows, const std::uint32_t* targets) {
    bool changed = false;
    const auto applyEntry = [&](std::uint32_t entry) noexcept {
        changed = true;
        if (__builtin_expect((entry & 0x80000000U) == 0U, 1)) {
            active[entry >> 8] |= static_cast<std::uint8_t>(entry);
        } else {
            auto index = entry & 0x7fffffffU;
            std::uint32_t target;
            do {
                target = targets[index++];
                active[(target & 0x7fffffffU) >> 8] |= static_cast<std::uint8_t>(target);
            } while (target >> 31);
        }
    };
    for (const auto& page : pages) {
        const auto& bank = banks[page.sender];
        auto wm = bank.summary[page.page] & page.mask;
        while (wm) {
            const auto wBit = wm & -wm;
            const auto w = std::countr_zero(wm);
            const auto wordIdx = page.first + static_cast<std::uint32_t>(std::popcount(page.mask & (wBit - 1)));
            const auto& row = words[wordIdx];
            auto bm = bank.changed[page.page * 64 + w] & row.mask;
            if (bm) {
                if (row.uniform) {
                    applyEntry(row.uniform);
                } else {
                    do {
                        const auto low = bm & -bm;
                        const auto entry = rows[row.first + static_cast<std::uint32_t>(std::popcount(row.mask & (low - 1)))];
                        applyEntry(entry);
                        bm &= bm - 1;
                    } while (bm);
                }
            }
            wm &= wm - 1;
        }
    }
    return changed;
}

// P8D-8: Fast summaryPages == 1 pull helper using L1D-resident packed b2Summaries_ word `wm`
// (never touches exported_changed_[s].summary[0]; goes directly to prefetched changed[w] line!).
inline bool pullStateSummary1(const std::uint64_t* changedWords, std::uint8_t* active,
                              std::uint64_t wm, std::uint64_t pageMask, std::uint32_t pageFirst,
                              const InterestWord* words, const std::uint32_t* rows,
                              const std::uint32_t* targets) noexcept {
    bool changed = false;
    const auto applyEntry = [&](std::uint32_t entry) noexcept {
        changed = true;
        if (__builtin_expect((entry & 0x80000000U) == 0U, 1)) {
            active[entry >> 8] |= static_cast<std::uint8_t>(entry);
        } else {
            auto index = entry & 0x7fffffffU;
            std::uint32_t target;
            do {
                target = targets[index++];
                active[(target & 0x7fffffffU) >> 8] |= static_cast<std::uint8_t>(target);
            } while (target >> 31);
        }
    };
    while (wm) {
        const auto wBit = wm & -wm;
        const auto w = std::countr_zero(wm);
        const auto wordIdx = pageFirst + static_cast<std::uint32_t>(std::popcount(pageMask & (wBit - 1)));
        const auto& row = words[wordIdx];
        auto bm = changedWords[w] & row.mask;
        if (bm) {
            if (row.uniform) {
                applyEntry(row.uniform);
            } else {
                do {
                    const auto low = bm & -bm;
                    const auto entry = rows[row.first + static_cast<std::uint32_t>(std::popcount(row.mask & (low - 1)))];
                    applyEntry(entry);
                    bm &= bm - 1;
                } while (bm);
            }
        }
        wm &= wm - 1;
    }
    return changed;
}

#if GRHSIM_SIM_THREADS > 64
struct SenderMask {
    static constexpr unsigned kWords = (GRHSIM_SIM_THREADS + 63U) / 64U;
    static_assert(kWords >= 2U && kWords <= 4U, "SenderMask supports up to 256 threads");
    std::uint64_t w[kWords]{};
    explicit constexpr operator bool() const noexcept {
        std::uint64_t acc = 0ULL;
        for (unsigned i = 0; i < kWords; ++i) acc |= w[i];
        return acc != 0ULL;
    }
    constexpr SenderMask& operator|=(const SenderMask& o) noexcept {
        for (unsigned i = 0; i < kWords; ++i) w[i] |= o.w[i];
        return *this;
    }
    constexpr SenderMask operator&(const SenderMask& o) const noexcept {
        SenderMask r{};
        for (unsigned i = 0; i < kWords; ++i) r.w[i] = w[i] & o.w[i];
        return r;
    }
    constexpr void set(unsigned b) noexcept { w[b >> 6] |= (UINT64_C(1) << (b & 63U)); }
    constexpr bool test(unsigned b) const noexcept { return (w[b >> 6] & (UINT64_C(1) << (b & 63U))) != 0ULL; }
};
inline constexpr unsigned senderMaskPopcount(const SenderMask& m) noexcept {
    unsigned sum = 0U;
    for (unsigned i = 0; i < SenderMask::kWords; ++i)
        sum += static_cast<unsigned>(__builtin_popcountll(m.w[i]));
    return sum;
}
inline constexpr bool senderMaskTest(const SenderMask& m, unsigned b) noexcept {
    return m.test(b);
}
inline constexpr void senderMaskOrLaneBits(SenderMask& m, unsigned baseLane, std::uint8_t bits) noexcept {
    if (!bits) return;
    const unsigned wi = baseLane >> 6;
    const unsigned sh = baseLane & 63U;
    m.w[wi] |= static_cast<std::uint64_t>(bits) << sh;
    if (sh > 56U && (wi + 1U) < SenderMask::kWords)
        m.w[wi + 1U] |= static_cast<std::uint64_t>(bits) >> (64U - sh);
}
inline unsigned expandSenderMask(const SenderMask& m, unsigned ringShift, std::uint8_t* list) noexcept {
    constexpr unsigned kW = SenderMask::kWords;
    unsigned n = 0;
    const unsigned startW = (ringShift >> 6) % kW;
    const unsigned bitShift = ringShift & 63U;
    for (unsigned step = 0; step < kW; ++step) {
        const unsigned wi = (startW + step >= kW) ? (startW + step - kW) : (startW + step);
        const std::uint64_t v = m.w[wi];
        if (!v) continue;
        const unsigned base = wi << 6;
        if (bitShift == 0U) {
            std::uint64_t cur = v;
            while (cur) {
                list[n++] = static_cast<std::uint8_t>(base + static_cast<unsigned>(std::countr_zero(cur)));
                cur &= cur - 1ULL;
            }
        } else {
            std::uint64_t rm = std::rotr(v, bitShift);
            while (rm) {
                list[n++] = static_cast<std::uint8_t>(base + ((static_cast<unsigned>(std::countr_zero(rm)) + bitShift) & 63U));
                rm &= rm - 1ULL;
            }
        }
    }
    return n;
}
#else
using SenderMask = std::uint64_t;
inline constexpr unsigned senderMaskPopcount(std::uint64_t m) noexcept {
    return static_cast<unsigned>(__builtin_popcountll(m));
}
inline constexpr bool senderMaskTest(std::uint64_t m, unsigned b) noexcept {
    return (m & (UINT64_C(1) << b)) != 0ULL;
}
inline constexpr void senderMaskOrLaneBits(std::uint64_t& m, unsigned baseLane, std::uint8_t bits) noexcept {
    m |= static_cast<std::uint64_t>(bits) << baseLane;
}
inline unsigned expandSenderMask(std::uint64_t m, unsigned ringShift, std::uint8_t* list) noexcept {
    unsigned n = 0;
    if (ringShift == 0U) {
        while (m) {
            list[n++] = static_cast<std::uint8_t>(std::countr_zero(m));
            m &= m - 1ULL;
        }
    } else {
        std::uint64_t rm = std::rotr(m, ringShift);
        while (rm) {
            list[n++] = static_cast<std::uint8_t>((static_cast<unsigned>(std::countr_zero(rm)) + ringShift) & 63U);
            rm &= rm - 1ULL;
        }
    }
    return n;
}
#endif

// P9D-2: Direct single-page (summaryPages == 1) pull with stack sender list,
// configurable deep prefetch distance PrefDist (saturating cross-CCD MSHRs),
// and optional DeferHiCl pass (processes CL0 words 0..6 hot in L1D while prefetching
// remote CL1/CL2/CL3 changed[w >= 7] lines for a zero-stall second pass).
template<unsigned PrefDist = 8U, bool DeferHiCl = true, class Bank>
[[gnu::always_inline]] inline bool pullStateFast(
    const Bank* banks, std::uint8_t* active,
    SenderMask m, unsigned ringShift,
    const std::uint32_t* begin,
    const InterestPage* pages,
    const InterestWord* words,
    const std::uint32_t* rows,
    const std::uint32_t* targets) noexcept {
    constexpr unsigned kCap = GRHSIM_SIM_THREADS;
    std::uint8_t list[kCap];
    const unsigned n = expandSenderMask(m, ringShift, list);
    const unsigned pre = (n < PrefDist) ? n : PrefDist;
    for (unsigned k = 0; k < pre; ++k) {
        __builtin_prefetch(&banks[list[k]], 0, 1);
    }
    constexpr std::size_t bankWords = std::tuple_size_v<decltype(Bank::changed)>;
    bool changed = false;
    if constexpr (!DeferHiCl || bankWords <= 7U) {
        for (unsigned i = 0; i < n; ++i) {
            if (i + PrefDist < n) __builtin_prefetch(&banks[list[i + PrefDist]], 0, 1);
            const unsigned s = list[i];
            const auto& pg = pages[begin[s]];
            const auto& bank = banks[s];
            const auto wm = bank.summary[0] & pg.mask;
            if (wm) {
                changed |= pullStateSummary1(bank.changed.data(), active, wm, pg.mask, pg.first,
                                             words, rows, targets);
            }
        }
    } else {
        struct Defer { std::uint8_t s; std::uint64_t wm; };
        Defer def[kCap];
        unsigned nd = 0;
        for (unsigned i = 0; i < n; ++i) {
            if (i + PrefDist < n) __builtin_prefetch(&banks[list[i + PrefDist]], 0, 1);
            const unsigned s = list[i];
            const auto& pg = pages[begin[s]];
            const auto& bank = banks[s];
            const auto wm = bank.summary[0] & pg.mask;
            if (!wm) continue;
            const auto wmLo = wm & UINT64_C(0x7f);
            const auto wmHi = wm & ~UINT64_C(0x7f);
            if (wmHi) {
                if constexpr (bankWords > 7U)  if (wmHi & (UINT64_C(0xff) << 7))  __builtin_prefetch(&bank.changed[7], 0, 1);
                if constexpr (bankWords > 15U) if (wmHi & (UINT64_C(0xff) << 15)) __builtin_prefetch(&bank.changed[15], 0, 1);
                if constexpr (bankWords > 23U) if (wmHi & (UINT64_C(0xff) << 23)) __builtin_prefetch(&bank.changed[23], 0, 1);
                if constexpr (bankWords > 31U) if (wmHi & (UINT64_C(0xff) << 31)) __builtin_prefetch(&bank.changed[31], 0, 1);
                if constexpr (bankWords > 39U) if (wmHi & (UINT64_C(0xff) << 39)) __builtin_prefetch(&bank.changed[39], 0, 1);
                if constexpr (bankWords > 47U) if (wmHi & (UINT64_C(0xff) << 47)) __builtin_prefetch(&bank.changed[47], 0, 1);
                if constexpr (bankWords > 55U) if (wmHi & (UINT64_C(0xff) << 55)) __builtin_prefetch(&bank.changed[55], 0, 1);
                def[nd++] = {static_cast<std::uint8_t>(s), wmHi};
            }
            if (wmLo) {
                changed |= pullStateSummary1(bank.changed.data(), active, wmLo, pg.mask, pg.first,
                                             words, rows, targets);
            }
        }
        for (unsigned j = 0; j < nd; ++j) {
            const unsigned s = def[j].s;
            const auto& pg = pages[begin[s]];
            changed |= pullStateSummary1(banks[s].changed.data(), active, def[j].wm, pg.mask, pg.first,
                                         words, rows, targets);
        }
    }
    return changed;
}

// P11D-1 + P12D-1/2: Typed pool-pointer shadow copy engine + compact 1-CL DeltaBank +
// selective-anchor value-buffered deferral (100% C++20 UB-free, zero %zmm/EVEX, zero .text bloat).
struct ShadowCopyDesc {
    static constexpr std::uint32_t kAnchorBit = 0x80000000U;
    static constexpr std::uint32_t kBytesMask = 0x7fffffffU;
    std::uint16_t srcPool;
    std::uint16_t dstPool;
    std::uint32_t srcCell;
    std::uint32_t dstCell;
    std::uint32_t elemBytes; // bit 31 = rollbackAnchor, bits [30:0] = byte size
};

struct ShadowCopyPage {
    std::uint64_t mask;
    std::uint32_t sender, page, first;
};

struct ShadowCopyWord {
    std::uint64_t mask;
    std::uint32_t first;
    std::uint32_t pad;
};

struct ShadowDeferVal {
    std::uint64_t val;
    std::uint16_t dstPool;
    std::uint16_t elemBytes;
    std::uint32_t dstCell;
};
static_assert(sizeof(ShadowDeferVal) == 16);

struct alignas(64) ShadowDeferBuf {
    static constexpr std::size_t kInlineDescCap = 512;
    static constexpr std::size_t kInlineValCap = 512;
    static constexpr std::size_t kBigAnchorCap = 128;
    const ShadowCopyDesc* inlineDescs[kInlineDescCap];
    std::size_t inlineDescCount = 0;
    std::vector<const ShadowCopyDesc*> overflowDescs;
    ShadowDeferVal inlineVals[kInlineValCap];
    std::size_t inlineValCount = 0;
    std::vector<ShadowDeferVal> overflowVals;
    const ShadowCopyDesc* bigAnchorDescs[kBigAnchorCap];
    std::size_t bigAnchorCount = 0;
    std::vector<const ShadowCopyDesc*> overflowBigAnchors;

    [[gnu::always_inline]] void pushVal(std::uint16_t dstPool, std::uint32_t dstCell,
                                        std::uint16_t elemBytes, std::uint64_t val) {
        if (__builtin_expect(inlineValCount < kInlineValCap, 1))
            inlineVals[inlineValCount++] = {val, dstPool, elemBytes, dstCell};
        else
            overflowVals.push_back({val, dstPool, elemBytes, dstCell});
    }
    [[gnu::always_inline]] void pushDesc(const ShadowCopyDesc* d) {
        if (__builtin_expect(inlineDescCount < kInlineDescCap, 1))
            inlineDescs[inlineDescCount++] = d;
        else
            overflowDescs.push_back(d);
    }
    [[gnu::always_inline]] void pushBigAnchor(const ShadowCopyDesc* d) {
        if (__builtin_expect(bigAnchorCount < kBigAnchorCap, 1))
            bigAnchorDescs[bigAnchorCount++] = d;
        else
            overflowBigAnchors.push_back(d);
    }
    [[gnu::always_inline]] void push(const ShadowCopyDesc* d) { pushDesc(d); }
    void clearBatch() noexcept {
        inlineDescCount = 0;
        if (__builtin_expect(!overflowDescs.empty(), 0)) overflowDescs.clear();
    }
    void clear() noexcept {
        inlineDescCount = 0;
        inlineValCount = 0;
        bigAnchorCount = 0;
        if (__builtin_expect(!overflowDescs.empty(), 0)) overflowDescs.clear();
        if (__builtin_expect(!overflowVals.empty(), 0)) overflowVals.clear();
        if (__builtin_expect(!overflowBigAnchors.empty(), 0)) overflowBigAnchors.clear();
    }
    bool batchEmpty() const noexcept {
        return inlineDescCount == 0 && overflowDescs.empty();
    }
    bool empty() const noexcept {
        return inlineDescCount == 0 && inlineValCount == 0 && bigAnchorCount == 0 &&
               overflowDescs.empty() && overflowVals.empty() && overflowBigAnchors.empty();
    }
};

[[gnu::always_inline]] inline std::uint64_t loadSmallShadowVal(const void* const* srcPools,
                                                               std::uint16_t srcPool,
                                                               std::uint32_t srcCell,
                                                               std::uint32_t elemBytes) noexcept {
    const auto* src = static_cast<const std::uint8_t*>(srcPools[srcPool]) +
                      static_cast<std::size_t>(srcCell) * elemBytes;
    switch (elemBytes) {
    case 1U: return *src;
    case 2U: { std::uint16_t v; std::memcpy(&v, src, 2); return v; }
    case 4U: { std::uint32_t v; std::memcpy(&v, src, 4); return v; }
    case 8U: { std::uint64_t v; std::memcpy(&v, src, 8); return v; }
    default: { std::uint64_t v = 0; std::memcpy(&v, src, elemBytes); return v; }
    }
}

[[gnu::always_inline]] inline void storeSmallShadowVal(void* const* dstPools,
                                                       std::uint16_t dstPool,
                                                       std::uint32_t dstCell,
                                                       std::uint32_t elemBytes,
                                                       std::uint64_t val) noexcept {
    auto* dst = static_cast<std::uint8_t*>(dstPools[dstPool]) +
                static_cast<std::size_t>(dstCell) * elemBytes;
    switch (elemBytes) {
    case 1U: *dst = static_cast<std::uint8_t>(val); return;
    case 2U: { const auto v = static_cast<std::uint16_t>(val); std::memcpy(dst, &v, 2); return; }
    case 4U: { const auto v = static_cast<std::uint32_t>(val); std::memcpy(dst, &v, 4); return; }
    case 8U: std::memcpy(dst, &val, 8); return;
    default: std::memcpy(dst, &val, elemBytes); return;
    }
}

[[gnu::always_inline]] inline void copyShadowBytes(void* __restrict__ dst,
                                                   const void* __restrict__ src,
                                                   std::uint32_t bytes) noexcept {
    auto* d = static_cast<std::uint8_t*>(dst);
    const auto* s = static_cast<const std::uint8_t*>(src);
    switch (bytes) {
    case 1U: *d = *s; return;
    case 2U: { std::uint16_t v; std::memcpy(&v, s, 2); std::memcpy(d, &v, 2); return; }
    case 4U: { std::uint32_t v; std::memcpy(&v, s, 4); std::memcpy(d, &v, 4); return; }
    case 8U: { std::uint64_t v; std::memcpy(&v, s, 8); std::memcpy(d, &v, 8); return; }
    case 16U: {
        std::uint64_t v0, v1;
        std::memcpy(&v0, s, 8); std::memcpy(&v1, s + 8, 8);
        std::memcpy(d, &v0, 8); std::memcpy(d + 8, &v1, 8);
        return;
    }
    default: break;
    }
    std::uint32_t i = 0;
    for (; i + 8U <= bytes; i += 8U) {
        std::uint64_t v;
        std::memcpy(&v, s + i, 8);
        std::memcpy(d + i, &v, 8);
    }
    for (; i < bytes; ++i) d[i] = s[i];
}

[[gnu::always_inline]] inline void applyShadowCopyDesc(const void* const* srcPools,
                                                       void* const* dstPools,
                                                       const ShadowCopyDesc& e) noexcept {
    const auto bytes = e.elemBytes & ShadowCopyDesc::kBytesMask;
    const auto* src = static_cast<const std::uint8_t*>(srcPools[e.srcPool]) +
                      static_cast<std::size_t>(e.srcCell) * bytes;
    auto* dst = static_cast<std::uint8_t*>(dstPools[e.dstPool]) +
                static_cast<std::size_t>(e.dstCell) * bytes;
    copyShadowBytes(dst, src, bytes);
}

[[gnu::always_inline]] inline void applyShadowRollbackDesc(void* const* srcPoolsMut,
                                                           const void* const* dstPools,
                                                           const ShadowCopyDesc& e) noexcept {
    const auto bytes = e.elemBytes & ShadowCopyDesc::kBytesMask;
    auto* dstCanon = static_cast<std::uint8_t*>(srcPoolsMut[e.srcPool]) +
                     static_cast<std::size_t>(e.srcCell) * bytes;
    const auto* srcAnchor = static_cast<const std::uint8_t*>(dstPools[e.dstPool]) +
                            static_cast<std::size_t>(e.dstCell) * bytes;
    copyShadowBytes(dstCanon, srcAnchor, bytes);
}

// W15 Opt 1A: Streaming per-batch 2-pass MSHR shadow drain.
// Preserves Pass-1 prefetch + Pass-2 lookahead-8 pipeline while hiding early-CCD remote loads
// inside slack_before_mt4: non-anchors write directly (100% rollback-safe via sync_shadows),
// <=8B anchors pre-load into L1D-local inlineVals[], and >8B anchors defer until globalOk.
inline void drainShadowBatchBuf(const void* const* srcPools,
                                void* const* dstPools,
                                ShadowDeferBuf& buf,
                                bool finalGlobalOk) noexcept {
    const auto drainSpan = [&](const ShadowCopyDesc* const* arr, std::size_t n) noexcept {
        if (finalGlobalOk) {
            for (std::size_t i = 0; i < n; ++i) {
                if (i + 8 < n) {
                    const auto& nxt = *arr[i + 8];
                    const auto nb = nxt.elemBytes & ShadowCopyDesc::kBytesMask;
                    __builtin_prefetch(static_cast<const std::uint8_t*>(srcPools[nxt.srcPool]) +
                                       static_cast<std::size_t>(nxt.srcCell) * nb, 0, 1);
                }
                applyShadowCopyDesc(srcPools, dstPools, *arr[i]);
            }
            return;
        }
        for (std::size_t i = 0; i < n; ++i) {
            if (i + 8 < n) {
                const auto& nxt = *arr[i + 8];
                const auto nb = nxt.elemBytes & ShadowCopyDesc::kBytesMask;
                __builtin_prefetch(static_cast<const std::uint8_t*>(srcPools[nxt.srcPool]) +
                                   static_cast<std::size_t>(nxt.srcCell) * nb, 0, 1);
            }
            const auto& e = *arr[i];
            if ((e.elemBytes & ShadowCopyDesc::kAnchorBit) == 0U) {
                applyShadowCopyDesc(srcPools, dstPools, e);
            } else {
                const auto bytes = e.elemBytes & ShadowCopyDesc::kBytesMask;
                if (bytes <= 8U) {
                    const auto val = loadSmallShadowVal(srcPools, e.srcPool, e.srcCell, bytes);
                    buf.pushVal(e.dstPool, e.dstCell, static_cast<std::uint16_t>(bytes), val);
                } else {
                    buf.pushBigAnchor(&e);
                }
            }
        }
    };
    if (buf.inlineDescCount) drainSpan(buf.inlineDescs, buf.inlineDescCount);
    if (__builtin_expect(!buf.overflowDescs.empty(), 0))
        drainSpan(buf.overflowDescs.data(), buf.overflowDescs.size());
    buf.clearBatch();
}

inline void flushShadowDeferBuf(const void* const* srcPools,
                                void* const* dstPools,
                                const ShadowDeferBuf& buf) noexcept {
    const std::size_t nVal = buf.inlineValCount;
    for (std::size_t i = 0; i < nVal; ++i) {
        const auto& v = buf.inlineVals[i];
        storeSmallShadowVal(dstPools, v.dstPool, v.dstCell, v.elemBytes, v.val);
    }
    if (__builtin_expect(!buf.overflowVals.empty(), 0)) {
        for (const auto& v : buf.overflowVals)
            storeSmallShadowVal(dstPools, v.dstPool, v.dstCell, v.elemBytes, v.val);
    }
    const auto flushDescSpan = [&](const ShadowCopyDesc* const* arr, std::size_t n) noexcept {
        for (std::size_t i = 0; i < n; ++i) {
            if (i + 8 < n) {
                const auto& nxt = *arr[i + 8];
                const auto nb = nxt.elemBytes & ShadowCopyDesc::kBytesMask;
                __builtin_prefetch(static_cast<const std::uint8_t*>(srcPools[nxt.srcPool]) +
                                   static_cast<std::size_t>(nxt.srcCell) * nb, 0, 1);
            }
            applyShadowCopyDesc(srcPools, dstPools, *arr[i]);
        }
    };
    if (buf.bigAnchorCount) flushDescSpan(buf.bigAnchorDescs, buf.bigAnchorCount);
    if (__builtin_expect(!buf.overflowBigAnchors.empty(), 0))
        flushDescSpan(buf.overflowBigAnchors.data(), buf.overflowBigAnchors.size());
    if (buf.inlineDescCount) flushDescSpan(buf.inlineDescs, buf.inlineDescCount);
    if (__builtin_expect(!buf.overflowDescs.empty(), 0))
        flushDescSpan(buf.overflowDescs.data(), buf.overflowDescs.size());
}

[[gnu::always_inline]] inline void applyShadowCopyWord(
    std::uint64_t bits, const ShadowCopyWord& cw,
    const ShadowCopyDesc* descs,
    const void* const* srcPools, void* const* dstPools,
    ShadowDeferBuf* deferBuf,
    std::uint64_t packedMask = 0ULL,
    std::uint32_t deltaBase = 0U,
    const std::uint64_t* deltaVals = nullptr) noexcept {
    auto cm = bits & cw.mask;
    if (!cm) return;
    while (cm) {
        const auto b = static_cast<unsigned>(std::countr_zero(cm));
        const auto bitMask = UINT64_C(1) << b;
        const auto rank = static_cast<std::uint32_t>(std::popcount(cw.mask & (bitMask - 1ULL)));
        const auto& e = descs[cw.first + rank];
        const auto bytes = e.elemBytes & ShadowCopyDesc::kBytesMask;
        if (packedMask & bitMask) {
            const auto dIdx = deltaBase + static_cast<std::uint32_t>(std::popcount(packedMask & (bitMask - 1ULL)));
            const auto val = deltaVals[dIdx];
            const bool deferAnchor = (deferBuf != nullptr) && ((e.elemBytes & ShadowCopyDesc::kAnchorBit) != 0U);
            if (deferAnchor) {
                deferBuf->pushVal(e.dstPool, e.dstCell, static_cast<std::uint16_t>(bytes), val);
            } else {
                storeSmallShadowVal(dstPools, e.dstPool, e.dstCell, bytes, val);
            }
        } else if (deferBuf) {
            // M12B: Preserve universal 2-pass MSHR prefetch+flush pipeline for ALL remote canonical reads!
            const auto* src = static_cast<const std::uint8_t*>(srcPools[e.srcPool]) +
                              static_cast<std::size_t>(e.srcCell) * bytes;
            __builtin_prefetch(src, 0, 1);
            deferBuf->pushDesc(&e);
        } else {
            applyShadowCopyDesc(srcPools, dstPools, e);
        }
        cm &= cm - 1ULL;
    }
}

template<class DeltaBankT = void>
[[gnu::always_inline]] inline bool pullStateShadowSummary1(
    const std::uint64_t* changedPtr, std::uint8_t* active,
    const void* const* srcPools, void* const* dstPools,
    ShadowDeferBuf* deferBuf,
    std::uint64_t wm,
    std::uint64_t wakePgMask, std::uint32_t wakePgFirst,
    const InterestWord* wakeWords, const std::uint32_t* wakeRows, const std::uint32_t* wakeTargets,
    std::uint64_t copyPgMask, std::uint32_t copyPgFirst,
    const ShadowCopyWord* copyWords, const ShadowCopyDesc* copyDescs,
    const DeltaBankT* deltaBank = nullptr,
    const std::uint64_t* deltaEligible = nullptr) noexcept {
    bool changed = false;
    const auto applyWake = [&](std::uint32_t entry) noexcept {
        changed = true;
        if (__builtin_expect((entry & 0x80000000U) == 0U, 1)) {
            active[entry >> 8] |= static_cast<std::uint8_t>(entry);
        } else {
            auto index = entry & 0x7fffffffU;
            std::uint32_t target;
            do {
                target = wakeTargets[index++];
                active[(target & 0x7fffffffU) >> 8] |= static_cast<std::uint8_t>(target);
            } while (target >> 31);
        }
    };
    std::uint64_t packedWords = 0ULL;
    if constexpr (!std::is_void_v<DeltaBankT>) {
        if (deltaBank && (wm & copyPgMask)) packedWords = deltaBank->packedWords;
    }
    while (wm) {
        const auto w = static_cast<unsigned>(std::countr_zero(wm));
        const auto wBit = UINT64_C(1) << w;
        const auto bits = changedPtr[w];
        if (wakePgMask & wBit) {
            const auto wRank = static_cast<std::uint32_t>(std::popcount(wakePgMask & (wBit - 1ULL)));
            const auto& entry = wakeWords[wakePgFirst + wRank];
            auto wb = bits & entry.mask;
            if (wb) {
                if (entry.uniform) {
                    applyWake(entry.uniform);
                } else {
                    while (wb) {
                        const auto bit = static_cast<unsigned>(std::countr_zero(wb));
                        const auto rank = static_cast<std::uint32_t>(std::popcount(entry.mask & ((UINT64_C(1) << bit) - 1ULL)));
                        applyWake(wakeRows[entry.first + rank]);
                        wb &= wb - 1ULL;
                    }
                }
            }
        }
        if (copyPgMask & wBit) {
            const auto cRank = static_cast<std::uint32_t>(std::popcount(copyPgMask & (wBit - 1ULL)));
            if constexpr (!std::is_void_v<DeltaBankT>) {
                if (packedWords & wBit) {
                    const auto pMask = bits & deltaEligible[w];
                    applyShadowCopyWord(bits, copyWords[copyPgFirst + cRank], copyDescs,
                                        srcPools, dstPools, deferBuf,
                                        pMask, deltaBank->base[w], deltaBank->vals.data());
                } else {
                    applyShadowCopyWord(bits, copyWords[copyPgFirst + cRank], copyDescs,
                                        srcPools, dstPools, deferBuf);
                }
            } else {
                applyShadowCopyWord(bits, copyWords[copyPgFirst + cRank], copyDescs,
                                    srcPools, dstPools, deferBuf);
            }
        }
        wm &= wm - 1ULL;
    }
    return changed;
}

template<unsigned PrefDist = 8U, bool DeferHiCl = true, class Bank, class DeltaBankT = void, class EligibleArr = void>
[[gnu::always_inline]] inline bool pullStateShadowFastDelta(
    const Bank* banks, std::uint8_t* active,
    const void* const* srcPools, void* const* dstPools,
    ShadowDeferBuf* deferBuf,
    SenderMask m, unsigned ringShift,
    const std::uint32_t* wakeBegin, const InterestPage* wakePages,
    const InterestWord* wakeWords, const std::uint32_t* wakeRows, const std::uint32_t* wakeTargets,
    const std::uint32_t* copyBegin, const ShadowCopyPage* copyPages,
    const ShadowCopyWord* copyWords, const ShadowCopyDesc* copyDescs,
    const DeltaBankT* deltas = nullptr,
    const EligibleArr* deltaEligible = nullptr) noexcept {
    constexpr unsigned kCap = GRHSIM_SIM_THREADS;
    std::uint8_t list[kCap];
    const unsigned n = expandSenderMask(m, ringShift, list);
    const auto prefSender = [&](unsigned s) noexcept {
        __builtin_prefetch(&banks[s], 0, 1);
        if constexpr (!std::is_void_v<DeltaBankT>) {
            if (deltas && copyBegin[s] < copyBegin[s + 1]) __builtin_prefetch(&deltas[s], 0, 1);
        }
    };
    const unsigned pre = (n < PrefDist) ? n : PrefDist;
    for (unsigned k = 0; k < pre; ++k) prefSender(list[k]);
    constexpr std::size_t bankWords = std::tuple_size_v<decltype(Bank::changed)>;
    bool changed = false;
    const auto wakeInfo = [&](unsigned s, std::uint64_t& wMask, std::uint32_t& wFirst) noexcept {
        const auto wb = wakeBegin[s];
        if (wb < wakeBegin[s + 1]) {
            wMask = wakePages[wb].mask;
            wFirst = wakePages[wb].first;
        } else {
            wMask = 0ULL;
            wFirst = 0U;
        }
    };
    const auto copyInfo = [&](unsigned s, std::uint64_t& cMask, std::uint32_t& cFirst) noexcept {
        const auto cb = copyBegin[s];
        if (cb < copyBegin[s + 1]) {
            cMask = copyPages[cb].mask;
            cFirst = copyPages[cb].first;
        } else {
            cMask = 0ULL;
            cFirst = 0U;
        }
    };
    const auto getDelta = [&](unsigned s) noexcept -> const DeltaBankT* {
        if constexpr (!std::is_void_v<DeltaBankT>) return deltas ? &deltas[s] : nullptr;
        else return nullptr;
    };
    const auto getElig = [&](unsigned s) noexcept -> const std::uint64_t* {
        if constexpr (!std::is_void_v<EligibleArr>) return deltaEligible ? deltaEligible[s].data() : nullptr;
        else return nullptr;
    };
    if constexpr (!DeferHiCl || bankWords <= 7U) {
        for (unsigned i = 0; i < n; ++i) {
            if (i + PrefDist < n) prefSender(list[i + PrefDist]);
            const unsigned s = list[i];
            std::uint64_t wMask, cMask;
            std::uint32_t wFirst, cFirst;
            wakeInfo(s, wMask, wFirst);
            copyInfo(s, cMask, cFirst);
            const auto& bank = banks[s];
            const auto wm = bank.summary[0] & (wMask | cMask);
            if (wm) {
                changed |= pullStateShadowSummary1<DeltaBankT>(
                    bank.changed.data(), active, srcPools, dstPools, deferBuf, wm,
                    wMask, wFirst, wakeWords, wakeRows, wakeTargets,
                    cMask, cFirst, copyWords, copyDescs, getDelta(s), getElig(s));
            }
        }
    } else {
        struct Defer { std::uint8_t s; std::uint64_t wm; };
        Defer def[kCap];
        unsigned nd = 0;
        for (unsigned i = 0; i < n; ++i) {
            if (i + PrefDist < n) prefSender(list[i + PrefDist]);
            const unsigned s = list[i];
            std::uint64_t wMask, cMask;
            std::uint32_t wFirst, cFirst;
            wakeInfo(s, wMask, wFirst);
            copyInfo(s, cMask, cFirst);
            const auto& bank = banks[s];
            const auto wm = bank.summary[0] & (wMask | cMask);
            if (!wm) continue;
            const auto wmLo = wm & UINT64_C(0x7f);
            const auto wmHi = wm & ~UINT64_C(0x7f);
            if (wmHi) {
                if constexpr (bankWords > 7U)  if (wmHi & (UINT64_C(0xff) << 7))  __builtin_prefetch(&bank.changed[7], 0, 1);
                if constexpr (bankWords > 15U) if (wmHi & (UINT64_C(0xff) << 15)) __builtin_prefetch(&bank.changed[15], 0, 1);
                if constexpr (bankWords > 23U) if (wmHi & (UINT64_C(0xff) << 23)) __builtin_prefetch(&bank.changed[23], 0, 1);
                if constexpr (bankWords > 31U) if (wmHi & (UINT64_C(0xff) << 31)) __builtin_prefetch(&bank.changed[31], 0, 1);
                if constexpr (bankWords > 39U) if (wmHi & (UINT64_C(0xff) << 39)) __builtin_prefetch(&bank.changed[39], 0, 1);
                if constexpr (bankWords > 47U) if (wmHi & (UINT64_C(0xff) << 47)) __builtin_prefetch(&bank.changed[47], 0, 1);
                if constexpr (bankWords > 55U) if (wmHi & (UINT64_C(0xff) << 55)) __builtin_prefetch(&bank.changed[55], 0, 1);
                def[nd++] = {static_cast<std::uint8_t>(s), wmHi};
            }
            if (wmLo) {
                changed |= pullStateShadowSummary1<DeltaBankT>(
                    bank.changed.data(), active, srcPools, dstPools, deferBuf, wmLo,
                    wMask, wFirst, wakeWords, wakeRows, wakeTargets,
                    cMask, cFirst, copyWords, copyDescs, getDelta(s), getElig(s));
            }
        }
        for (unsigned j = 0; j < nd; ++j) {
            const unsigned s = def[j].s;
            std::uint64_t wMask, cMask;
            std::uint32_t wFirst, cFirst;
            wakeInfo(s, wMask, wFirst);
            copyInfo(s, cMask, cFirst);
            changed |= pullStateShadowSummary1<DeltaBankT>(
                banks[s].changed.data(), active, srcPools, dstPools, deferBuf, def[j].wm,
                wMask, wFirst, wakeWords, wakeRows, wakeTargets,
                cMask, cFirst, copyWords, copyDescs, getDelta(s), getElig(s));
        }
    }
    return changed;
}

template<unsigned PrefDist = 8U, bool DeferHiCl = true, class Bank>
[[gnu::always_inline]] inline bool pullStateShadowFast(
    const Bank* banks, std::uint8_t* active,
    const void* const* srcPools, void* const* dstPools,
    ShadowDeferBuf* deferBuf,
    SenderMask m, unsigned ringShift,
    const std::uint32_t* wakeBegin, const InterestPage* wakePages,
    const InterestWord* wakeWords, const std::uint32_t* wakeRows, const std::uint32_t* wakeTargets,
    const std::uint32_t* copyBegin, const ShadowCopyPage* copyPages,
    const ShadowCopyWord* copyWords, const ShadowCopyDesc* copyDescs) noexcept {
    return pullStateShadowFastDelta<PrefDist, DeferHiCl, Bank, void, void>(
        banks, active, srcPools, dstPools, deferBuf, m, ringShift,
        wakeBegin, wakePages, wakeWords, wakeRows, wakeTargets,
        copyBegin, copyPages, copyWords, copyDescs, nullptr, nullptr);
}

template<class Bank>
inline void pullShadowPages(const Bank* banks,
                            const void* const* srcPools, void* const* dstPools,
                            ShadowDeferBuf* deferBuf,
                            std::span<const ShadowCopyPage> pages,
                            const ShadowCopyWord* words,
                            const ShadowCopyDesc* descs) noexcept {
    for (const auto& pg : pages) {
        const auto& bank = banks[pg.sender];
        auto wm = bank.summary[pg.page] & pg.mask;
        while (wm) {
            const auto bit = static_cast<unsigned>(std::countr_zero(wm));
            const auto rank = static_cast<std::uint32_t>(std::popcount(pg.mask & ((UINT64_C(1) << bit) - 1ULL)));
            applyShadowCopyWord(bank.changed[pg.page * 64U + bit], words[pg.first + rank],
                                descs, srcPools, dstPools, deferBuf);
            wm &= wm - 1ULL;
        }
    }
}

template<std::size_t DeltaCap, class T, class Publish>
inline void commitScalarRunDelta(T* q, const T* d, std::uint64_t* dirty, std::size_t begin,
                                 std::size_t count, const Publish& publish,
                                 std::uint8_t* deltaBase, std::uint64_t* deltaVals,
                                 std::uint64_t& packedWords, std::uint32_t& deltaN,
                                 bool& deltaOverflow,
                                 const std::uint64_t* deltaEligible = nullptr) {
    const auto end = begin + count;
    for (auto w = begin / 64; w < (end + 63) / 64; ++w) {
        auto bits = dirty[w];
        if (!bits) continue;
        if (w * 64 < begin) bits &= UINT64_MAX << (begin % 64);
        if (w * 64 + 64 > end) bits &= UINT64_MAX >> (64 - end % 64);
        dirty[w] &= ~bits;
        std::uint64_t changed = 0;
        if constexpr (sizeof(T) <= 8) {
            const std::uint64_t eligW = deltaEligible ? deltaEligible[w] : ~UINT64_C(0);
            std::uint64_t tmpVals[64];
            std::uint32_t tmpN = 0;
            for (; bits; bits &= bits - 1) {
                const auto bit = std::countr_zero(bits);
                const auto index = 64 * w + bit - begin;
                if (d[index] != q[index]) {
                    const auto v = d[index];
                    q[index] = v;
                    const auto bMask = UINT64_C(1) << bit;
                    changed |= bMask;
                    if (eligW & bMask) {
                        std::uint64_t raw = 0;
                        std::memcpy(&raw, &v, sizeof(T));
                        tmpVals[tmpN++] = raw;
                    }
                }
            }
            if (changed) {
                if (tmpN > 0U) {
                    const auto wBit = UINT64_C(1) << w;
                    if (__builtin_expect(!deltaOverflow && deltaN + tmpN <= DeltaCap, 1)) {
                        if (!(packedWords & wBit)) {
                            deltaBase[w] = static_cast<std::uint8_t>(deltaN);
                            packedWords |= wBit;
                        }
                        for (std::uint32_t k = 0; k < tmpN; ++k) deltaVals[deltaN++] = tmpVals[k];
                    } else {
                        packedWords &= ~wBit;
                        deltaOverflow = true;
                    }
                }
                publish(w, changed);
            }
        } else {
            for (; bits; bits &= bits - 1) {
                const auto bit = std::countr_zero(bits);
                const auto index = 64 * w + bit - begin;
                if (d[index] != q[index]) {
                    q[index] = d[index];
                    changed |= UINT64_C(1) << bit;
                }
            }
            if (changed) publish(w, changed);
        }
    }
}

template<class T, class Publish>
inline void commitScalarRun(T* q, const T* d, std::uint64_t* dirty, std::size_t begin,
                            std::size_t count, const Publish& publish) {
    const auto end = begin + count;
    for (auto w = begin / 64; w < (end + 63) / 64; ++w) {
        auto bits = dirty[w];
        if (!bits) continue;
        if (w * 64 < begin) bits &= UINT64_MAX << (begin % 64);
        if (w * 64 + 64 > end) bits &= UINT64_MAX >> (64 - end % 64);
        dirty[w] &= ~bits;
        std::uint64_t changed = 0;
        for (; bits; bits &= bits - 1) {
            const auto bit = std::countr_zero(bits);
            const auto index = 64 * w + bit - begin;
            if (d[index] != q[index]) {
                q[index] = d[index];
                changed |= UINT64_C(1) << bit;
            }
        }
        if (changed) publish(w, changed);
    }
}

class ComputePlan {
public:
    enum class Mode { Fast, Slow, Sparse, Top };
    struct Task {
        static constexpr std::uint32_t kFixedHomeBit = UINT32_C(1) << 31;
        bool (*call)(void*);
        std::uint32_t home;
        std::uint32_t end; // Cumulative number of predecessor indices.
    };

    static constexpr std::uint64_t updatedCost(std::uint64_t previous, std::uint64_t sample) {
        // Compute windows leave at least 127 timings after trimming.
        const auto cost = previous ? (3 * previous + sample) / 4 : sample;
        return cost ? cost : 1;
    }

    using Commit = bool (*)(void*, std::uint32_t);
    ComputePlan() = default;
    ~ComputePlan();
    ComputePlan(const ComputePlan&) = delete;
    ComputePlan& operator=(const ComputePlan&) = delete;
    bool run(ThreadPool& pool, void* self, std::uint64_t eval, std::span<const Task> tasks,
             std::span<const std::uint32_t> predecessors, Commit commit = nullptr) {
        if (commit)
            return runFused(pool, self, eval, tasks, predecessors, Mode::Fast, false, commit,
                            pool.allCcdMask(), nullptr);
        return run(pool, self, eval, tasks, predecessors, Mode::Fast, false);
    }
    bool run(ThreadPool& pool, void* self, std::uint64_t eval, std::span<const Task> tasks,
             std::span<const std::uint32_t> predecessors, Mode mode, bool freezeSchedule = false);
    bool runFused(ThreadPool& pool, void* self, std::uint64_t eval, std::span<const Task> tasks,
                  std::span<const std::uint32_t> predecessors, Mode mode, bool freezeSchedule,
                  Commit commit, std::uint64_t commitCcdMask, bool (*shouldCommit)(void*),
                  ThreadPool::CommitDecision (*decideCommit)(void*, std::uint64_t) = nullptr);
    bool sparseCommitReady(ThreadPool& pool, Mode mode, bool freezeSchedule) {
        initPolicy(pool, mode, freezeSchedule);
        return fuseNba_ && !singleCcd_ && pool.threadCount() == GRHSIM_SIM_THREADS;
    }

private:
    struct Wait {
        std::uint32_t lane, step;
    };
    struct Step {
        bool (*call)(void*);
        std::uint32_t end, id, inputEnd;
        std::uint16_t localDeps;
        bool publish = false;
        std::uint64_t ticks = 0, peak = 0;
    };
    struct alignas(64) Lane {
        std::vector<Step> steps;
        std::vector<Wait> waits, inputs;
    };
    struct alignas(64) TaskDumpLane {
        std::vector<std::uint64_t> ticks;
        std::vector<std::uint64_t> calls;
    };
    struct TaskDumpRecord {
        std::uint32_t window = 0;
        std::uint32_t mode = 0;
        std::uint32_t island = 0;
        std::uint32_t task = 0;
        std::uint32_t executionLane = 0;
        std::uint64_t invocations = 0;
        std::uint64_t sampledCalls = 0;
        std::uint64_t computeTicks = 0;
        std::uint64_t guestCycles = 0;
    };

#if GRHSIM_SIM_GROUPS > 1
    static constexpr unsigned frames = 8;
    using Timings = std::array<std::uint64_t, frames>;
    std::vector<Timings> timings_;
#else
    using Timings = std::uint64_t;
#endif
    struct Context {
        ThreadPool& pool;
        void* self;
        Lane* lanes;
        std::uint32_t oooWindow = 12;
        TaskDumpLane* dumpLane = nullptr;
#if GRHSIM_SIM_GROUPS > 1
        Timings* timings = nullptr;
        unsigned frame = 0;
#endif
    };
    template<bool Sample>
    static bool execute(void* ptr, std::uint32_t t);
    static bool runSerial(void* self, std::span<const Task> tasks) {
        bool again = false;
        for (const auto& task : tasks) again |= task.call(self);
        return again;
    }

    std::vector<Lane> lanes_;
    std::size_t longest_ = 0;
    std::vector<std::uint64_t> estimates_;
    static constexpr std::uint64_t sampleInterval = 16384;
    std::uint64_t nextSample_ = 512;
    std::uint64_t invocations_ = 0;
    std::uint32_t samples_ = 0;
    std::uint32_t window_ = 256;
    std::uint32_t recalCount_ = 0;
    bool initialized_ = false;
    bool allowCrossCcd_ = false;
    bool singleCcd_ = false;
    bool adaptiveSerial_ = false;
    bool serialSelected_ = false;
    bool fuseNba_ = true;
    std::uint32_t oooWindow_ = 12;
    std::uint32_t xccdPriorityBonus_ = 300U;
    std::uint64_t activeCcdMask_ = ~UINT64_C(0);
    std::uint64_t nextProbe_ = 0;
    std::uint32_t probeRemaining_ = 0;
    std::vector<std::uint64_t> serialProbeTicks_;
    std::vector<std::uint64_t> parallelProbeTicks_;
    bool dumpTasksEnabled_ = false;
    bool frozenPolicy_ = false;
    std::string dumpTasksPath_;
    std::uint32_t dumpMode_ = 0;
    std::uint32_t dumpWindow_ = 0;
    std::uint32_t dumpStride_ = 1;
    std::uint64_t dumpWarmup_ = 0;
    std::uint64_t dumpWindowInvLimit_ = 0;
    std::uint64_t dumpWindowInvocations_ = 0;
    std::uint64_t dumpWindowStartEval_ = 0;
    std::uint64_t dumpLastEval_ = 0;
    std::uint64_t dumpSchedFingerprint_ = 0;
    std::vector<TaskDumpLane> dumpLanes_;
    std::vector<TaskDumpRecord> dumpRecords_;

    void flushDumpWindow();
    void initPolicy(const ThreadPool& pool, Mode mode, bool freezeSchedule);
    void schedule(const ThreadPool& pool, std::span<const Task> tasks,
                  std::span<const std::uint32_t> predecessors);
};

class Runtime;

class StateCutPlan {
public:
    struct Slice {
        bool (*boxes)(void*);
        bool (*commit)(void*, std::uint64_t&);
        bool (*pull)(void*, std::uint64_t);
    };
    bool run(ThreadPool& pool, Runtime& runtime, void* self, std::span<const Slice> slices,
             const std::uint64_t* traffic);

private:
    static constexpr unsigned threads = GRHSIM_SIM_THREADS;
    static constexpr unsigned groups = GRHSIM_SIM_GROUPS;
    static constexpr unsigned cores = GRHSIM_SIM_GROUP_CORES;
    static constexpr unsigned limit = 64;
    struct alignas(64) Queue {
        alignas(64) std::atomic<std::uint32_t> cursor{0};
        alignas(64) std::uint8_t ids[limit]{};
        unsigned count = 0;
    };
    struct alignas(64) Cost { std::uint64_t ticks = 0; };
    struct Context {
        ThreadPool& pool;
        Runtime& runtime;
        void* self;
        StateCutPlan& plan;
        std::span<const Slice> slices;
    };
    std::array<Queue, groups> queues_;
    std::array<Cost, limit> costs_{};
    std::array<std::uint8_t, threads> primary_{};
    std::array<std::uint8_t, limit> group_{};
    std::uint64_t sampleTick_ = 0;
    void schedule(unsigned n, const std::uint64_t* traffic);
    template<bool Sample>
    static bool execute(void* ptr, std::uint32_t t);
};

// 2-Level Hierarchical RepCut Plan: I autonomous logical islands x B local lanes
// mapped onto P physical CCDs x L physical lanes (I*B == P*L == T, B divides L).
// Zero intra-cycle cross-island waits; 2 hierarchical physical-CCD barriers per cycle
// (Barrier 1: Gather-Replay-Release, Barrier 2: Gather-OR-Release for 64-bit active_senders;
// when P == 1, inter-CCD hops are bypassed while keeping full T-worker L3-local gather/release).
class HierStateCutPlan {
public:
    struct Task {
        static constexpr auto kFixedHomeBit = ComputePlan::Task::kFixedHomeBit;
        static constexpr std::uint32_t kDonatableBit = UINT32_C(1) << 30;
        static constexpr std::uint32_t kHomeMask = ~(kFixedHomeBit | kDonatableBit);
        bool (*call)(void*);
        std::uint32_t home, end;
        std::uint16_t earlyTicket = UINT16_MAX;
    };
    using CommitLocalFn = bool (*)(void*, std::uint32_t);
    using CommitExportFn = bool (*)(void*, std::uint32_t, SenderMask&);
    using CommitExportDstFn = bool (*)(void*, std::uint32_t, SenderMask&, std::uint64_t&);
    using CommitExportSummaryFn = bool (*)(void*, std::uint32_t, SenderMask&, std::uint64_t&);
    using PullFn = void (*)(void*, std::uint32_t, SenderMask);
    using PullWithSummaryFn = void (*)(void*, std::uint32_t, SenderMask, const std::uint64_t*);
    using ReplayGateFn = bool (*)(void*);
    using RoundDirtyFn = bool (*)(void*, std::uint32_t) noexcept;
    using PullDeferFn = void (*)(void*, std::uint32_t, SenderMask, ShadowDeferBuf*);
    using DrainBatchFn = void (*)(void*, ShadowDeferBuf&, bool) noexcept;
    using FlushShadowsFn = void (*)(void*, const ShadowDeferBuf&) noexcept;
    using RollbackFn = void (*)(void*) noexcept;
    using RoundFlagsMaskFn = std::uint8_t (*)(void*, std::uint32_t) noexcept;

    struct ShadowHooks {
        bool b1LocalEligible;
        PullDeferFn pullDefer;
        FlushShadowsFn flushShadows;
        RollbackFn rollbackExports;
        RollbackFn discardStaged;
        CommitExportDstFn commitExportsDst;
        const std::uint8_t* b1PrereqMask;
        DrainBatchFn drainShadowBatch;
        RoundFlagsMaskFn roundFlagsMask;
    };

    struct IslandSpec {
        std::span<const Task> tasks;
        std::span<const std::uint32_t> preds;
    };

    HierStateCutPlan() = default;
    ~HierStateCutPlan();
    HierStateCutPlan(const HierStateCutPlan&) = delete;
    HierStateCutPlan& operator=(const HierStateCutPlan&) = delete;

    bool run(ThreadPool& pool, Runtime& runtime, void* self, std::uint64_t eval,
             std::span<const IslandSpec> islands, bool freezeSchedule,
             CommitLocalFn commitLocalNba, CommitExportFn commitExports,
             PullFn pullTargets, ReplayGateFn replayGate = nullptr,
             RoundDirtyFn roundDirty = nullptr, std::uint32_t mode = 0U,
             CommitExportSummaryFn commitExportsSummary = nullptr,
             PullWithSummaryFn pullTargetsSummary = nullptr,
             ShadowHooks shadowHooks = {});

    std::uint64_t lastRoundDirtyMask() const noexcept { return lastRoundDirtyMask_; }
    bool lastAborted() const noexcept { return lastAborted_; }

    void bindSources(std::span<const std::uint8_t> input,
                     std::span<const std::span<const std::size_t>> islandOffsets) {
        if (islandOffsets.size() != logicalIslands) return;
        bool changed = false;
        for (unsigned isl = 0; isl < logicalIslands; ++isl) {
            auto& plan = islands_[isl];
            if (plan.input_.data() != input.data() ||
                plan.offsets_.data() != islandOffsets[isl].data()) {
                plan.input_ = input;
                plan.offsets_ = islandOffsets[isl];
                changed = true;
            }
        }
        if (changed && islands_[0].built_ && prefetchIncoming_) {
            for (unsigned isl = 0; isl < logicalIslands; ++isl)
                islands_[isl].linkSources(islands_[isl].activeBuf_);
        }
    }

private:
    static constexpr unsigned threads = GRHSIM_SIM_THREADS;
    static constexpr unsigned physGroups = (GRHSIM_SIM_GROUPS > 0 ? GRHSIM_SIM_GROUPS : 1);
    static constexpr unsigned physCores = (GRHSIM_SIM_GROUP_CORES > 0 ? GRHSIM_SIM_GROUP_CORES : threads);
    static constexpr unsigned logicalIslands = (GRHSIM_HIER_ISLANDS > 0 ? GRHSIM_HIER_ISLANDS : physGroups);
    static constexpr unsigned islandLanes = (GRHSIM_HIER_ISLAND_LANES > 0 ? GRHSIM_HIER_ISLAND_LANES : physCores);
    static constexpr std::uint32_t kCancelStep = UINT32_MAX;

    static void spinPoll(unsigned& spins, unsigned bareLimit) noexcept {
#if GRHSIM_TSAN
        (void)spins;
        (void)bareLimit;
        ThreadPool::spinPause();
        return;
#endif
        if (spins < bareLimit) {
            ++spins;
            return;
        }
        ThreadPool::spinPause();
    }

    static constexpr unsigned kMaxTicketsPerIsland = 16;
    static constexpr std::uint8_t kNoTicket = UINT8_MAX;
    static constexpr unsigned kMaxDonatePerIsland = 8;
    static constexpr std::uint8_t kNoDonate = 0x7fU;
    static_assert(islandLanes <= 256);
    struct LocalWait {
        std::uint16_t step;
        std::uint8_t lane, earlyTicket;
    };
    static_assert(sizeof(LocalWait) == 4);
    struct HotLocalStep {
        bool (*call)(void*);
        std::uint16_t end;
        std::uint16_t inputEnd;
        std::uint16_t localDeps;
        std::uint8_t publishDonate; // bit 7: publish flag; bits [6:0]: donateSlot (kNoDonate = none)
        std::uint8_t earlyTicket;
        bool shouldPublish() const noexcept { return (publishDonate & 0x80U) != 0U; }
        void setPublish() noexcept { publishDonate |= 0x80U; }
        std::uint8_t donateSlot() const noexcept { return publishDonate & 0x7fU; }
        void setDonateSlot(std::uint8_t s) noexcept {
            publishDonate = static_cast<std::uint8_t>((publishDonate & 0x80U) | (s & 0x7fU));
        }
    };
    static_assert(sizeof(HotLocalStep) == 16);
    struct alignas(128) DonateSlot {
        // Packed 64-bit state: epochShift | stateBits
        // 0 = unclaimed/stale epoch, 1 = claimed by owner, 2 = claimed by helper, 3 = done by helper.
        std::atomic<std::uint64_t> state{0};
        bool again = false;
        std::uint64_t helperTicks = 0;
        std::exception_ptr error{};
        bool (*call)(void*) = nullptr;
        std::uint16_t ownerLane = 0;
        std::uint16_t ownerStep = 0;
        std::uint16_t ownerReqStep = 0;
        std::uint16_t inputBegin = 0;
        std::uint16_t inputEnd = 0;
        std::uint8_t earlyTicket = kNoTicket;
    };
    static_assert(sizeof(DonateSlot) == 128);
    struct ColdLocalStep {
        std::uint32_t id = 0;
        std::uint64_t ticks = 0;
        std::uint64_t peak = 0;
    };
    struct ScanStats {
        std::uint64_t ticks = 0;
        std::uint32_t probes = 0;
        bool enabled = false;
    };
    struct LaneP1Stats {
        ScanStats scan{};
        std::uint64_t bodyTicks = 0;
        std::uint64_t blockedTicks = 0;
        std::uint32_t waitCount = 0;
    };
    struct FrontierSample {
        std::uint64_t eval = 0;
        std::uint64_t r0 = 0;
        std::uint64_t r1 = 0;
        struct Lane {
            std::uint64_t t0 = 0, t1 = 0, t2 = 0, t3 = 0, t4 = 0, t5 = 0;
            std::uint64_t bodyTicks = 0, blockedTicks = 0;
            std::uint32_t waitCount = 0;
            ScanStats scan{};
        };
        std::array<Lane, threads> lanes{};
    };
    struct alignas(64) LocalLane {
        std::vector<HotLocalStep> steps;
        std::vector<ColdLocalStep> cold;
        std::vector<LocalWait> waits, inputs;
        std::vector<const std::uint8_t*> nextSources;
        std::vector<std::uint64_t> dumpTicks;
        std::vector<std::uint64_t> dumpCalls;
        // Single-lane writes during calibration. Trim one interrupt-heavy
        // sample per window, just as we do for task bodies.
        std::uint64_t blocked = 0, peakBlocked = 0;
    };
    struct alignas(64) LocalProgress {
        std::atomic<std::uint64_t> step{0};
    };
    struct alignas(128) IslandLocalPlan {
        std::array<std::array<LocalLane, islandLanes>, 2> lanes_{};
        std::array<std::array<LocalProgress, 8>, islandLanes> progress_{};
        unsigned stripeMask_ = 0;
        std::array<LocalProgress, kMaxTicketsPerIsland> tickets_{};
        std::array<DonateSlot, kMaxDonatePerIsland> donateSlots_{};
        std::vector<LocalWait> donateInputs_;
        std::uint32_t donateCount_ = 0;
        std::vector<std::uint64_t> estimates_;
        std::span<const std::uint8_t> input_{};
        std::span<const std::size_t> offsets_{};
        unsigned activeBuf_ = 0;
        std::uint32_t autoOooWindow_ = 0;
        bool autoOooEnabled_ = false;
        bool hasTickets_ = false;
        bool built_ = false;
        bool compilerHomes_ = true;
        unsigned accepted_ = 0, rejected_ = 0, transitions_ = 0, holdRounds_ = 0;

        void selectWindow(std::uint64_t body, std::uint64_t blocked, std::uint64_t coarse) noexcept {
            if (holdRounds_ || !body) return;
            // Samples run in order. Short bodies need greater stall pressure
            // to amortize a scan. Separate entry/exit bands for both depths.
            const auto stall = 100 * blocked / (body + blocked);
            const bool wide = autoOooWindow_ == 8U;
            const bool scanning = autoOooWindow_ != 0U;
            const bool canScan = body >= (scanning ? coarse * 4 / 5 : coarse);
            const bool canWide = body >= (wide ? coarse : coarse * 6 / 5);
            const auto next = canWide && stall >= (wide ? 17U : 25U)
                ? 8U : canScan && stall >= (scanning ? 31U : 41U) ? 4U : 0U;
            if (next == autoOooWindow_) return;
            autoOooWindow_ = next;
            ++transitions_;
            holdRounds_ = 2;
        }

        void linkSources(unsigned buf) {
            for (auto& lane : lanes_[buf]) {
                if (offsets_.empty() || input_.empty()) {
                    lane.nextSources.clear();
                    continue;
                }
                lane.nextSources.assign(lane.steps.size(), nullptr);
                for (std::size_t pos = 1; pos < lane.cold.size(); ++pos) {
                    const auto id = lane.cold[pos].id;
                    if (id < offsets_.size()) {
                        const auto off = offsets_[id];
                        if (off < input_.size()) lane.nextSources[pos - 1] = &input_[off];
                    }
                }
            }
        }

        void resetProgress() noexcept {
            for (auto& row : progress_)
                for (auto& p : row) p.step.store(0, std::memory_order_relaxed);
            for (auto& p : tickets_) p.step.store(0, std::memory_order_relaxed);
            for (auto& d : donateSlots_) d.state.store(0, std::memory_order_relaxed);
        }
        void clearDonations() noexcept {
            donateCount_ = 0;
            donateInputs_.clear();
            for (auto& lane : lanes_[activeBuf_])
                for (auto& s : lane.steps) s.setDonateSlot(kNoDonate);
        }
        void publishLocal(std::uint32_t l, std::uint64_t epochShift, std::uint32_t step) noexcept {
            if (__builtin_expect(step == kCancelStep, 0)) {
                for (auto& slot : progress_[l]) slot.step.store(epochShift | step, std::memory_order_release);
            } else {
                progress_[l][step & stripeMask_].step.store(epochShift | step, std::memory_order_release);
            }
        }
        void publishTicket(const HotLocalStep& step, std::uint64_t epochShift) noexcept {
            // Keep zero reserved for reset, even at a fast-dispatch epoch wrap.
            if (step.earlyTicket != kNoTicket)
                tickets_[step.earlyTicket].step.store(epochShift | 1ULL, std::memory_order_release);
        }
        bool reachedLocal(LocalWait wait, std::uint64_t epochShift,
                          std::uint32_t& known, bool& cancelled) const noexcept {
            const auto [want, l, ticket] = wait;
            if (ticket != kNoTicket) {
                // A ticket proves only this body. Never advance the cached lane prefix.
                if (tickets_[ticket].step.load(std::memory_order_acquire) == (epochShift | 1ULL)) return true;
                cancelled = progress_[l][0].step.load(std::memory_order_acquire) == (epochShift | kCancelStep);
                return cancelled;
            }
            if (known >= want) return true;
            const auto raw = progress_[l][want & stripeMask_].step.load(std::memory_order_acquire);
            if ((raw & ~UINT64_C(0xffffffff)) != epochShift) return false;
            const auto cur = static_cast<std::uint32_t>(raw);
            if (cur == kCancelStep) {
                cancelled = true;
                return true;
            }
            known = cur;
            return cur >= want;
        }
        bool waitLocal(LocalWait wait, std::uint64_t epochShift,
                       std::uint32_t& known, unsigned bareSpins) const noexcept {
            const auto [want, l, ticket] = wait;
            unsigned spins = 0;
            if (ticket != kNoTicket) {
                const auto target = epochShift | 1ULL;
                const auto cancelVal = epochShift | static_cast<std::uint64_t>(kCancelStep);
                unsigned cancelTick = 0;
                for (;;) {
                    if (tickets_[ticket].step.load(std::memory_order_relaxed) == target) {
                        (void)tickets_[ticket].step.load(std::memory_order_acquire);
                        return true;
                    }
                    if ((++cancelTick & 63U) == 0U) {
                        if (progress_[l][0].step.load(std::memory_order_relaxed) == cancelVal) {
                            (void)progress_[l][0].step.load(std::memory_order_acquire);
                            return false;
                        }
                    }
                    spinPoll(spins, bareSpins);
                }
            }
            for (;;) {
                const auto raw = progress_[l][want & stripeMask_].step.load(std::memory_order_relaxed);
                if ((raw & ~UINT64_C(0xffffffff)) == epochShift) {
                    const auto cur = static_cast<std::uint32_t>(raw);
                    if (cur == kCancelStep || cur >= want) {
                        const auto acq = progress_[l][want & stripeMask_].step.load(std::memory_order_acquire);
                        const auto acqCur = static_cast<std::uint32_t>(acq);
                        if (acqCur == kCancelStep) return false;
                        known = acqCur;
                        return true;
                    }
                }
                spinPoll(spins, bareSpins);
            }
        }
#if defined(__GNUC__) || defined(__clang__)
        __attribute__((noinline, cold))
#endif
        bool waitLocalSlowNoTicket(std::uint16_t want, std::uint8_t wl, std::uint64_t epochShift,
                                   std::uint32_t& known, unsigned bareSpins) const noexcept {
            unsigned spins = 0;
            for (;;) {
                const auto raw = progress_[wl][want & stripeMask_].step.load(std::memory_order_relaxed);
                if ((raw & ~UINT64_C(0xffffffff)) == epochShift) {
                    const auto cur = static_cast<std::uint32_t>(raw);
                    if (cur == kCancelStep || cur >= want) {
                        const auto acq = progress_[wl][want & stripeMask_].step.load(std::memory_order_acquire);
                        const auto acqCur = static_cast<std::uint32_t>(acq);
                        if (acqCur == kCancelStep) return false;
                        known = acqCur;
                        return true;
                    }
                }
                spinPoll(spins, bareSpins);
            }
        }
#if defined(__GNUC__) || defined(__clang__)
        __attribute__((noinline, cold))
#endif
        bool waitLocalSlow(LocalWait wait, std::uint64_t epochShift,
                           std::uint32_t& known, unsigned bareSpins) const noexcept {
            if (wait.earlyTicket == kNoTicket)
                return waitLocalSlowNoTicket(wait.step, wait.lane, epochShift, known, bareSpins);
            return waitLocal(wait, epochShift, known, bareSpins);
        }
        bool reachedNoTicketMasked(std::uint16_t want, std::uint8_t wl, std::uint64_t epochShift,
                                   std::uint32_t& known, std::uint64_t& polledMask,
                                   bool& cancelled) const noexcept {
            if (known >= want) return true;
            if (wl < 64U) {
                const auto lbit = UINT64_C(1) << wl;
                if (polledMask & lbit) return false;
                polledMask |= lbit;
            }
            const auto raw = progress_[wl][want & stripeMask_].step.load(std::memory_order_acquire);
            if ((raw & ~UINT64_C(0xffffffff)) != epochShift) return false;
            const auto cur = static_cast<std::uint32_t>(raw);
            if (__builtin_expect(cur == kCancelStep, 0)) {
                cancelled = true;
                return true;
            }
            known = cur;
            return cur >= want;
        }
        bool reachedMasked(LocalWait wait, std::uint64_t epochShift,
                           std::uint32_t& known, std::uint64_t& polledMask,
                           bool& cancelled) const noexcept {
            if (wait.earlyTicket != kNoTicket)
                return tickets_[wait.earlyTicket].step.load(std::memory_order_acquire) == (epochShift | 1ULL);
            return reachedNoTicketMasked(wait.step, wait.lane, epochShift, known, polledMask, cancelled);
        }
        void drainOwnedDonations(std::uint32_t l, std::uint64_t epochShift, unsigned bareSpins) noexcept {
            const auto nDon = donateCount_;
            for (std::uint32_t s = 0; s < nDon; ++s) {
                auto& slot = donateSlots_[s];
                if (slot.ownerLane != l) continue;
                auto cur = slot.state.load(std::memory_order_acquire);
                if ((cur & ~UINT64_C(3)) != epochShift) {
                    if (slot.state.compare_exchange_strong(cur, epochShift | 1ULL,
                                                           std::memory_order_acq_rel,
                                                           std::memory_order_acquire)) {
                        continue;
                    }
                }
                if ((cur & ~UINT64_C(3)) == epochShift && (cur & UINT64_C(3)) == 2ULL) {
                    unsigned spins = 0;
                    while (slot.state.load(std::memory_order_relaxed) != (epochShift | 3ULL))
                        spinPoll(spins, bareSpins);
                    (void)slot.state.load(std::memory_order_acquire);
                }
            }
        }
        bool tryHelpDonate(void* self, std::uint32_t l, std::uint64_t epochShift,
                           std::array<std::uint32_t, islandLanes>& known,
                           bool needTime, bool oneOnly) noexcept;
        bool buildDonateSlots(const IslandSpec& spec, std::uint64_t minTicks,
                              std::uint32_t maxSlots, bool compilerTaggedOnly);
        bool scheduleLocal(const IslandSpec& spec, std::uint32_t samples, unsigned dstBuf, const ScheduleOptions& options);
#if defined(__GNUC__) || defined(__clang__)
        __attribute__((noinline))
#endif
        bool execLocalInOrderNoTicket(void* self, std::uint32_t l, std::uint64_t epochShift,
                                      unsigned localBareSpins) noexcept(false);
#if defined(__GNUC__) || defined(__clang__)
        __attribute__((noinline))
#endif
        bool execLocalOooNoTicket(void* self, std::uint32_t l, std::uint64_t epochShift,
                                  std::uint32_t oooWindow, unsigned localBareSpins) noexcept(false);
#if defined(__GNUC__) || defined(__clang__)
        __attribute__((noinline))
#endif
        bool execLocalOooTickets(void* self, std::uint32_t l, std::uint64_t epochShift,
                                 std::uint32_t oooWindow, unsigned localBareSpins) noexcept(false);
        template<bool Sample>
        bool executeLocal(void* self, std::uint32_t l, std::uint64_t epochShift,
                          std::uint32_t oooWindow, unsigned localBareSpins,
                          bool dumpTasks, LaneP1Stats* p1Stats = nullptr) noexcept(false);
    };

    enum class B1Decision : std::uint64_t {
        Commit = 1,
        AbortExit = 2,
        AbortError = 3
    };

    struct alignas(64) B1LaneArrive {
        std::atomic<std::uint64_t> seq{0};
        std::exception_ptr error{};
        bool p1Exit = false;
    };
    struct alignas(128) B1CcdArrive {
        std::atomic<std::uint64_t> seq{0};
        std::uint32_t firstErr = UINT32_MAX;
    };
    struct alignas(128) B1Release {
        std::atomic<std::uint64_t> packed{0};
    };
    struct alignas(128) B1TreeSlot {
        std::atomic<std::uint64_t> packed{0};
    };
    struct alignas(128) B1AllSlot {
        std::atomic<std::uint64_t> seq{0};
        std::uint32_t firstErr = UINT32_MAX;
        bool deferredExit = false;
    };
    struct alignas(64) P2LocalRel {
        std::atomic<std::uint64_t> seq{0};
        SenderMask activeMask{};
        std::uint32_t firstErr = UINT32_MAX;
        std::uint32_t firstP1Err = UINT32_MAX;
        bool p1Exit = false;
    };
    // Sequence, error indices and 48 receiver masks share the first line.
    // Each mask contains the active sender bits for one group of nearby lanes.
    struct alignas(128) P2PubSlot {
        std::atomic<std::uint64_t> packed{0};
        std::uint32_t firstErr = UINT32_MAX;
        std::uint32_t firstP1Err = UINT32_MAX;
        std::array<std::uint8_t, 48> receiverMask{};
        std::atomic<std::uint64_t> seq{0};
        SenderMask activeMask{};
        std::uint64_t roundDirty = 0;
        bool p1Exit = false;
        bool ccdAgain = false;
        bool needEvent = false;
    };
    struct alignas(64) B2LaneArrive {
        std::atomic<std::uint64_t> seq{0};
        std::uint64_t destinations = 0;
        SenderMask mask{};
        std::uint64_t summary0 = 0;
        std::exception_ptr error{};
        bool laneAgain = false;
    };
    struct alignas(128) B2CcdArrive {
        std::atomic<std::uint64_t> seq{0};
        SenderMask mask{};
        std::uint64_t roundDirty = 0;
        std::uint32_t firstErr = UINT32_MAX;
    };
    struct alignas(128) B2Release {
        std::atomic<std::uint64_t> seq{0};
        SenderMask activeMask{};
        bool failed = false;
    };
    struct alignas(128) ButterflySlot {
        std::atomic<std::uint64_t> seq{0};
        SenderMask mask{};
        std::uint64_t roundDirty = 0;
        std::uint32_t firstErr = UINT32_MAX;
    };
    static constexpr unsigned kBflyRounds =
        (physGroups <= 1U) ? 1U : static_cast<unsigned>(std::bit_width(physGroups - 1U));
    struct alignas(64) LaneProf {
        std::uint64_t p1Ticks = 0;
        std::uint64_t b1Ticks = 0;
        std::uint64_t p2Ticks = 0;
        std::uint64_t b2Ticks = 0;
        std::uint64_t p3Ticks = 0;
        std::uint64_t curT0 = 0, curT1 = 0, curT2 = 0, curT3 = 0, curT4 = 0, curT5 = 0;
        std::uint64_t calT3 = 0;
        LaneP1Stats p1Stats{};
        bool curCompleted = false;
        bool calDone = false;
    };
    struct TaskDumpRecord {
        std::uint32_t window = 0;
        std::uint32_t mode = 0;
        std::uint32_t island = 0;
        std::uint32_t task = 0;
        std::uint32_t executionLane = 0;
        std::uint64_t invocations = 0;
        std::uint64_t sampledCalls = 0;
        std::uint64_t computeTicks = 0;
        std::uint64_t guestCycles = 0;
    };

    struct Context {
        ThreadPool& pool;
        Runtime& runtime;
        void* self;
        HierStateCutPlan& plan;
        std::uint64_t seq;
        std::uint64_t localEpochShift;
        std::uint32_t oooWindow;
        unsigned barrierBareSpins;
        unsigned localBareSpins;
        CommitLocalFn commitLocalNba;
        CommitExportFn commitExports;
        CommitExportSummaryFn commitExportsSummary;
        PullFn pullTargets;
        PullWithSummaryFn pullTargetsSummary;
        ReplayGateFn replayGate;
        RoundDirtyFn roundDirty;
        ShadowHooks shadowHooks;
        bool sampleProfile;
        bool dumpTasks;
        bool warmupCal;
    };

    // P8D-5 + W14: Immutable installed Fast descriptor isolated on 128B boundaries from
    // root-written per-cycle fields (lastRoundDirtyMask_, seq_, profCalls_).
    struct alignas(128) FastDescriptor {
        ThreadPool* pool = nullptr;
        Runtime* runtime = nullptr;
        void* self = nullptr;
        HierStateCutPlan* plan = nullptr;
        CommitLocalFn commitLocalNba = nullptr;
        CommitExportFn commitExports = nullptr;
        CommitExportSummaryFn commitExportsSummary = nullptr;
        PullFn pullTargets = nullptr;
        PullWithSummaryFn pullTargetsSummary = nullptr;
        ReplayGateFn replayGate = nullptr;
        RoundDirtyFn roundDirty = nullptr;
        ShadowHooks shadowHooks{};
        std::uint32_t oooWindow = 12;
        unsigned barrierBareSpins = 64;
        unsigned localBareSpins = 2;
    };

    std::array<IslandLocalPlan, logicalIslands> islands_{};
    std::array<B1LaneArrive, threads> b1Lane_{};
    std::array<B1CcdArrive, physGroups> b1Ccd_{};
    std::array<B1Release, physGroups> b1CcdRel_{};
    std::array<B1TreeSlot, physGroups> b1Tree_{};
    std::array<B1AllSlot, physGroups> b1All_{};
    std::array<B2LaneArrive, threads> b2Lane_{};
    std::array<B2CcdArrive, physGroups> b2Ccd_{};
    std::array<B2Release, physGroups> b2CcdRel_{};
    std::array<P2LocalRel, physGroups> p2Loc_{};
    static constexpr unsigned publicationCopies = physGroups >= 4U ? 4U : physGroups >= 2U ? 2U : 1U;
    std::array<P2PubSlot, physGroups * publicationCopies> p2Pub_{};
    unsigned publicationMask_ = 0;
    std::array<std::array<std::array<ButterflySlot, physGroups>, kBflyRounds>, 2> b2Bfly_{};
    // P8D-8: Packed 512B L1D-resident summary directory (1 exclusive 64B line per 8-core physical CCD).
    alignas(64) std::array<std::uint64_t, ((threads + 7U) & ~7U)> b2Summaries_{};
    FastDescriptor fastDesc_{};
    std::unique_ptr<ShadowDeferBuf[]> deferBufs_;
    alignas(128) std::exception_ptr replayError_{};
    std::uint32_t b1FirstErr_ = UINT32_MAX;
    std::uint32_t b2FirstErr_ = UINT32_MAX;
    std::uint64_t lastRoundDirtyMask_ = 0;

    std::uint64_t seq_ = 0;
    std::uint32_t localEpoch_ = 0;
    std::uint64_t lastPoolSeq_ = 0;
    std::uint64_t lastPoolGen_ = 0;
    static constexpr std::uint64_t sampleInterval = 16384;
    std::uint64_t nextSample_ = 512;
    std::uint32_t samples_ = 0;
    std::uint32_t window_ = 256;
    std::uint32_t oooWindow_ = 0;
    std::uint64_t autoOooMinWork_ = 15000ULL;
    unsigned barrierBareSpins_ = 64U;
    unsigned localBareSpins_ = 2U;
    bool autoOoo_ = true;
    bool initialized_ = false;
    bool frozen_ = false;
    bool profileEnabled_ = false;
    bool fastDispatchEnabled_ = true;
    bool prefetchIncoming_ = false;
    bool fastInstalled_ = false;
    bool b1OooGather_ = true;
    bool b1TreeBcast_ = false;
    bool b1All2All_ = true;
    bool streamingP2P3_ = true;
    bool b1LocalOnly_ = true;
    bool b1PrereqMaskEnabled_ = true;
    bool b2LeaderOnly_ = true;
    bool b2DstFilter_ = true;
    bool streamingShadowDrain_ = false;
    bool b2LightLeader_ = true;
    std::uint8_t asyncP3Mode_ = 2U;
    ThreadPool* asyncPool_ = nullptr;
    std::weak_ptr<std::atomic<bool>> asyncPoolAlive_{};
    bool b2LeaderCalibrated_ = false;
    bool donateEnabled_ = false;
    bool donateCalibrated_ = false;
    bool dumpSchedSummary_ = false;
    std::uint32_t donateMinTicks_ = 800U;
    std::uint32_t donateMaxSlots_ = 6U;
    std::uint32_t warmupCalls_ = 0;
    std::uint32_t warmupSamples_ = 0;
    std::uint32_t warmupTargetSamples_ = 32U;
    std::array<std::uint8_t, physGroups> b2Leader_{};
    std::array<std::uint64_t, threads> b2CalT3RelSum_{};
    bool b1LocalAborted_ = false;
    bool lastAborted_ = false;
    std::uint8_t b2ReduceMode_ = 1U; // 0=central, 1=ooo, 2=butterfly
    std::uint64_t profCalls_ = 0;
    std::uint64_t profSampled_ = 0;
    std::uint64_t profFrontierSampled_ = 0;
    std::uint64_t profActivePopSum_ = 0;
    std::uint64_t profDispFrontier_ = 0;
    std::uint64_t profP1Frontier_ = 0;
    std::uint64_t profB1Frontier_ = 0;
    std::uint64_t profP2Frontier_ = 0;
    std::uint64_t profB2Frontier_ = 0;
    std::uint64_t profP3Frontier_ = 0;
    std::uint64_t profJoinFrontier_ = 0;
    std::uint64_t profTotalFrontier_ = 0;
    std::array<LaneProf, threads> prof_{};

    bool dumpTasksEnabled_ = false;
    std::string dumpTasksPath_;
    std::uint32_t dumpMode_ = 0;
    std::uint32_t dumpWindow_ = 0;
    std::uint32_t dumpStride_ = 1;
    std::uint64_t dumpWarmup_ = 0;
    std::uint64_t dumpWindowInvLimit_ = 0;
    std::uint64_t dumpInvocations_ = 0;
    std::uint64_t dumpWindowInvocations_ = 0;
    std::uint64_t dumpWindowStartEval_ = 0;
    std::uint64_t dumpLastEval_ = 0;
    std::uint64_t dumpSchedFingerprint_ = 0;
    std::vector<TaskDumpRecord> dumpRecords_;
    std::array<std::uint64_t, logicalIslands> dumpIslandP1MaxSum_{};
    std::uint64_t dumpIslandSamples_ = 0;

    bool dumpFrontierEnabled_ = false;
    unsigned frontierDetail_ = 0;
    std::string dumpFrontierPath_;
    std::uint32_t dumpFrontierStride_ = 127;
    std::uint64_t dumpFrontierWarmup_ = 0;
    std::uint32_t dumpFrontierMax_ = 4096;
    std::uint64_t dumpFrontierInvocations_ = 0;
    std::vector<FrontierSample> frontierSamples_;

    void resetBarriersAndProgress() noexcept;
    void flushDumpWindow();
    void updateDumpFingerprint();
    void initPolicy(const ScheduleOptions& options, bool freezeSchedule, std::uint32_t mode);
    B1Decision gatherReplayRelease(ThreadPool& pool, Runtime& runtime, void* self,
                                   ReplayGateFn replayGate, std::uint64_t seq, unsigned bareSpins,
                                   std::uint32_t t, std::uint32_t c, std::uint32_t l);
    bool gatherOrRelease(void* self, RoundDirtyFn roundDirty, std::uint64_t seq, unsigned bareSpins,
                         bool sampleProfile, bool packSummary, std::uint32_t t, std::uint32_t c, std::uint32_t l,
                         SenderMask localMask, std::uint64_t localSummary0,
                         SenderMask& activeMask);
    template<bool Sample>
    bool executeCore(ThreadPool& pool, Runtime& runtime, void* self,
                     std::uint64_t seq, std::uint64_t localEpochShift,
                     std::uint32_t oooWindow, unsigned barrierBareSpins, unsigned localBareSpins,
                     CommitLocalFn commitLocalNba, CommitExportFn commitExports,
                     CommitExportSummaryFn commitExportsSummary,
                     PullFn pullTargets, PullWithSummaryFn pullTargetsSummary,
                     ReplayGateFn replayGate, RoundDirtyFn roundDirty,
                     const ShadowHooks& shadowHooks,
                     bool sampleProfile, bool dumpTasks, bool warmupCal, std::uint32_t t,
                     std::uint64_t prevAsyncSeq = 0ULL);
    template<bool Sample>
    static bool executeHierarchical(void* ptr, std::uint32_t t);
    static bool executeFastEntry(void* desc, std::uint32_t t, std::uint64_t seq, std::uint8_t flags);
};

#endif

} // namespace grh_runtime

// The DPI packed Logic word has the same tag and layout as svdpi.h.
#ifndef VPI_VECVAL
#define VPI_VECVAL
typedef struct t_vpi_vecval {
    std::uint32_t aval;
    std::uint32_t bval;
} s_vpi_vecval, *p_vpi_vecval;
#endif

namespace grh_runtime {

template<class T>
constexpr T udivFast(T lhs, T rhs) noexcept
{
    static_assert(std::is_unsigned_v<T>);
    return (rhs == 0 || lhs < rhs) ? T{0} : static_cast<T>(lhs / rhs);
}

template<class T>
constexpr T umodFast(T lhs, T rhs) noexcept
{
    static_assert(std::is_unsigned_v<T>);
    return rhs == 0 ? T{0} : (lhs < rhs ? lhs : static_cast<T>(lhs % rhs));
}

// Expand the low eight bits into consecutive byte-wide two-state boundaries.
[[gnu::always_inline]] inline bool publishBitBytes(std::uint8_t* dst, std::uint64_t bits) noexcept
{
#if defined(__BMI2__) && defined(__x86_64__)
    const auto expanded = __builtin_ia32_pdep_di(bits, 0x0101010101010101ULL);
#else
    std::uint64_t expanded = 0;
    for (unsigned i = 0; i < 8; ++i) {
        const auto shift = std::endian::native == std::endian::little ? i : 7 - i;
        expanded |= ((bits >> i) & 1ULL) << (8 * shift);
    }
#endif
    std::uint64_t old;
    std::memcpy(&old, dst, sizeof(old));
    std::memcpy(dst, &expanded, sizeof(old));
    return old != expanded;
}

template<class T>
[[gnu::always_inline]] inline std::uint64_t loadBitIntLimb(const T& src, std::size_t byteOffset) noexcept
{
    if (byteOffset >= sizeof(T)) return 0;
    if constexpr (std::endian::native != std::endian::little)
        return static_cast<std::uint64_t>(src >> (byteOffset * 8));
    // A shared row can supply a nonconstant offset. Keep the copy size
    // constant even for the tail by reading the last full word and shifting.
    std::uint64_t word{};
    constexpr auto count = std::min(sizeof(word), sizeof(T));
    const auto start = std::min(byteOffset, sizeof(T) - count);
    std::memcpy(&word, reinterpret_cast<const unsigned char*>(&src) + start, count);
    return word >> ((byteOffset - start) * 8);
}

// Load both ends before either store, including for overlapping source and
// destination. The two words cover the range without reading past its end.
template<std::size_t Bytes>
[[gnu::always_inline]] inline bool updateBytes(void* dst, const void* src)
{
    static_assert(Bytes >= 1 && Bytes <= 16);
    using Word = std::conditional_t<(Bytes >= 8), std::uint64_t,
                 std::conditional_t<(Bytes >= 4), std::uint32_t,
                 std::conditional_t<(Bytes >= 2), std::uint16_t, std::uint8_t>>>;
    using Tail = std::conditional_t<Bytes == 3, std::uint8_t, Word>;
    constexpr auto offset = Bytes - sizeof(Tail);
    Word d0, s0;
    std::memcpy(&d0, dst, sizeof(Word));
    std::memcpy(&s0, src, sizeof(Word));
    if constexpr (Bytes == sizeof(Word)) {
        if (d0 == s0) return false;
    } else {
        Tail d1, s1;
        auto* end = static_cast<std::byte*>(dst) + offset;
        std::memcpy(&d1, end, sizeof(Tail));
        std::memcpy(&s1, static_cast<const std::byte*>(src) + offset, sizeof(Tail));
        if (((d0 ^ s0) | (d1 ^ s1)) == 0) return false;
        std::memcpy(end, &s1, sizeof(Tail));
    }
    std::memcpy(dst, &s0, sizeof(Word));
    return true;
}

// P9D-3: Fast sparse dirty-port scanner for contiguous bool write-log arrays (stride == 1).
// Uses pure AVX2 (32 B/iter, 0 %zmm/EVEX) + 8B SWAR fallback, clearing flags[i] = false
// before invoking fn(i) in exact ascending port order (preserving last-port-wins semantics).
template<typename Fn>
[[gnu::always_inline]] inline void forEachDirtyPort(bool* flags, std::size_t count, Fn&& fn)
{
    static_assert(sizeof(bool) == 1);
    std::size_t i = 0;
#if (defined(__x86_64__) || defined(__i386__)) && defined(__AVX2__)
    const __m256i zero = _mm256_setzero_si256();
    for (; i + 32 <= count; i += 32) {
        const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(flags + i));
        std::uint32_t mask = ~static_cast<std::uint32_t>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(v, zero)));
        if (__builtin_expect(mask != 0U, 0)) {
            do {
                const auto bit = static_cast<std::size_t>(std::countr_zero(mask));
                flags[i + bit] = false;
                fn(i + bit);
                mask &= mask - 1U;
            } while (mask);
        }
    }
#endif
    for (; i + 8 <= count; i += 8) {
        std::uint64_t word;
        std::memcpy(&word, flags + i, 8);
        if (__builtin_expect(word != 0ULL, 0)) {
            for (std::size_t b = 0; b < 8; ++b) {
                if (flags[i + b]) {
                    flags[i + b] = false;
                    fn(i + b);
                }
            }
        }
    }
    for (; i < count; ++i) {
        if (flags[i]) {
            flags[i] = false;
            fn(i);
        }
    }
}

template<std::size_t Count, bool Bitwise = false, class Enable, class Data>
[[gnu::always_inline]] inline constexpr std::uint8_t maskedOrBytes(const Enable* enables, const Data* data)
{
    std::uint8_t result = 0;
    for (std::size_t index = 0; index < Count; ++index) {
        if constexpr (Bitwise)
            result |= static_cast<std::uint8_t>(enables[index]) & static_cast<std::uint8_t>(data[index]);
        else
            result |= enables[index] != 0 ? static_cast<std::uint8_t>(data[index]) : 0;
    }
    return result;
}

template<std::size_t Width, class Word, std::size_t Count, class Bits>
void dpiPack(std::array<Word, Count>& words, const Bits& bits)
{
    static_assert(Count == (Width + 31) / 32 && sizeof(Bits) * 8 >= Width);
    // DPI bit vectors are least-significant word first. Avoid a full-width
    // variable shift per word, and never expose _BitInt padding to the host.
    if constexpr (Width > 64 && std::endian::native == std::endian::little &&
                  std::is_same_v<Word, std::uint32_t>) {
        words.back() = 0;
        std::memcpy(words.data(), &bits, (Width + 7) / 8);
        if constexpr (Width % 32) words.back() &= (1u << (Width % 32)) - 1;
        return;
    }
    for (std::size_t i = 0; i < Count; ++i) {
        const auto word = static_cast<std::uint32_t>(bits >> (i * 32));
        if constexpr (std::is_same_v<Word, t_vpi_vecval>) words[i] = {word, 0};
        else words[i] = word;
    }
}

template<std::size_t Width, class Bits, class Word, std::size_t Count>
void dpiUnpack(Bits& bits, const std::array<Word, Count>& words)
{
    static_assert(Count == (Width + 31) / 32 && sizeof(Bits) * 8 >= Width);
    bits = 0;
    if constexpr (Width > 64 && std::endian::native == std::endian::little &&
                  std::is_same_v<Word, std::uint32_t>) {
        std::memcpy(&bits, words.data(), (Width + 7) / 8);
        return;
    }
    for (std::size_t i = 0; i < Count; ++i) {
        const auto word = [&] {
            if constexpr (std::is_same_v<Word, t_vpi_vecval>)
                return words[i].aval & ~words[i].bval;
            else return words[i];
        }();
        bits |= static_cast<Bits>(word) << (i * 32);
    }
}

// Descriptors borrow values only until the task returns. Deferred effects
// make descriptors when the Output phase reads the converged values.
struct Argument {
    enum class Kind { Bits, String, Real };

    Kind kind;
    const void* data;
    std::size_t width;
    bool isSigned;
    void (*renderBits)(std::string*, const void*, std::size_t, bool, unsigned);
    std::string_view string;
    double real;
};

namespace detail {

template<class T, bool BuiltIn = std::is_integral_v<T>>
struct Unsigned { using type = T; };

template<class T>
struct Unsigned<T, true> {
    using type = std::make_unsigned_t<std::conditional_t<std::is_same_v<T, bool>, unsigned char, T>>;
};

template<class T>
inline constexpr bool nativeWideLittleEndian =
    std::endian::native == std::endian::little && sizeof(T) > sizeof(std::uint64_t) &&
    std::is_trivially_copyable_v<T>;

void renderLittleEndianBits(std::string* out, const void* data, std::size_t width,
                            bool isSigned, unsigned base);
void dumpLittleEndianArray(std::FILE* stream, std::string_view name, const void* data,
                           std::size_t stride, std::size_t size, std::size_t width);

template<class T>
void renderBits(std::string* out, const void* data, std::size_t width, bool isSigned, unsigned base)
{
    if constexpr (nativeWideLittleEndian<T>)
        return renderLittleEndianBits(out, data, width, isSigned, base);

    using U = typename Unsigned<T>::type;
    U value = static_cast<U>(*static_cast<const T*>(data));
    const U top = width ? static_cast<U>(U{1} << (width - 1)) : U{0};
    const U mask = top ? static_cast<U>(top | (top - 1)) : U{0};
    value &= mask;
    const bool negative = base == 10 && isSigned && (value & top);
    if (negative) {
        out->push_back('-');
        value = static_cast<U>(U{0} - value) & mask;
    }
    const auto first = out->size();
    constexpr char digits[] = "0123456789abcdef";
    do {
        out->push_back(digits[static_cast<unsigned>(value % static_cast<U>(base))]);
        value /= static_cast<U>(base);
    } while (value);
    std::reverse(out->begin() + first, out->end());
}

void visitReadmem(std::string_view path, std::size_t count, std::size_t origin, std::size_t start,
                  std::size_t end, const std::function<void(std::size_t, std::string_view)>& visit);

unsigned readmemDigit(char ch, unsigned radix);

template<class T>
void parseReadmem(T* out, std::string_view token, unsigned radix)
{
    T value{};
    bool hasDigit = false;
    for (const auto ch : token) {
        if (ch == '_') continue;
        hasDigit = true;
        // Binary and hexadecimal radices permit an exact one- or four-bit
        // shift even when the destination cannot represent the radix.
        if (radix == 2)
            value = static_cast<T>((value << 1) | readmemDigit(ch, radix));
        else
            value = static_cast<T>((value << 4) | readmemDigit(ch, radix));
    }
    if (!hasDigit) throw std::runtime_error("GRHSIM readmem has an empty data token");
    *out = value;
}

} // namespace detail

template<class T>
Argument arg(const T& value, std::size_t width, bool isSigned)
{
    if constexpr (detail::nativeWideLittleEndian<T>)
        return {Argument::Kind::Bits, &value, width, isSigned, detail::renderLittleEndianBits, {}, 0};
    else
        return {Argument::Kind::Bits, &value, width, isSigned, detail::renderBits<T>, {}, 0};
}

inline Argument arg(std::string_view value)
{
    return {Argument::Kind::String, nullptr, 0, false, nullptr, value, 0};
}

inline Argument arg(double value)
{
    return {Argument::Kind::Real, nullptr, 0, false, nullptr, {}, value};
}

// A task's source layout is immutable. Only the base addresses and the
// caller-owned descriptor buffer belong to an individual evaluation.
struct ArgumentSource {
    std::size_t base;
    std::size_t index;
    std::size_t width;
    bool isSigned;
    void (*load)(Argument*, const void*, std::size_t, std::size_t, bool);
};
// Task arguments are sampled only on the taken path. The caller owns the
// word frame until the runtime has rendered or queued the entire task.
struct TaskWord {
    enum Op : std::uint8_t { Input, State, Local, Copy, Add, Select, Nonzero, Divide, And, Or };
    Op op;
    std::uint8_t width;
    std::uint32_t a, b, c;
};

template<class T>
void loadBitArgument(Argument* out, const void* base, std::size_t index,
                     std::size_t width, bool isSigned)
{
    *out = arg(static_cast<const T*>(base)[index], width, isSigned);
}

template<class T>
void loadStringArgument(Argument* out, const void* base, std::size_t index,
                        std::size_t, bool)
{
    *out = arg(std::string_view(static_cast<const T*>(base)[index]));
}

inline void loadRealArgument(Argument* out, const void* base, std::size_t index,
                             std::size_t, bool)
{
    *out = arg(static_cast<const double*>(base)[index]);
}

void collectArguments(Argument* out, const void* const* bases,
                      const ArgumentSource* sources, std::size_t count);

void dump(std::FILE* stream, std::string_view name, const Argument& value);

inline std::uint64_t wordMask(unsigned width)
{
    return width >= 64 ? UINT64_MAX : (UINT64_C(1) << width) - 1;
}

[[gnu::noinline, gnu::cold]] inline void evaluateTaskWords(std::uint64_t* frame, Argument* arguments,
                       const std::uint64_t* state, const std::uint64_t* storage,
                       const TaskWord* program, std::size_t size,
                       const std::uint32_t* outputs, std::size_t count)
{
    for (std::size_t i = 0; i < size; ++i) {
        auto [op, width, a, b, c] = program[i];
        std::uint64_t word = 0;
        switch (op) {
        case TaskWord::Local: word = frame[i]; break;
        case TaskWord::Input: word = storage[a]; break;
        case TaskWord::State: word = state[a]; break;
        case TaskWord::Copy: word = frame[a]; break;
        case TaskWord::Add: word = frame[a] + frame[b]; break;
        case TaskWord::Select: word = frame[a] ? frame[b] : frame[c]; break;
        case TaskWord::Nonzero: word = frame[a] != 0; break;
        case TaskWord::Divide: word = frame[b] ? frame[a] / frame[b] : 0; break;
        case TaskWord::And: word = frame[a] & frame[b]; break;
        case TaskWord::Or: word = frame[a] | frame[b]; break;
        }
        frame[i] = word & wordMask(width);
    }
    for (std::size_t i = 0; i < count; ++i) {
        const auto slot = outputs[i];
        arguments[i] = arg(frame[slot], program[slot].width, false);
    }
}


template<class Scalar>
std::uint64_t getWord(const Scalar& bits, std::size_t width, std::size_t offset)
{
    if (offset >= width) return 0;
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    if constexpr (sizeof(Scalar) > sizeof(std::uint64_t) &&
                  sizeof(Scalar) % sizeof(std::uint64_t) == 0 &&
                  std::is_trivially_copyable_v<Scalar> && !requires { bits.data(); }) {
        const auto limb = offset / 64;
        const auto shift = static_cast<unsigned>(offset % 64);
        std::uint64_t word = 0;
        const auto* source = reinterpret_cast<const char*>(&bits) + limb * sizeof(word);
        std::memcpy(&word, source, sizeof(word));
        const auto available = std::min<std::size_t>(64, width - offset);
        if (shift && available > 64 - shift) {
            std::uint64_t high = 0;
            std::memcpy(&high, source + sizeof(word), sizeof(high));
            word = (word >> shift) | (high << (64 - shift));
        } else if (shift) {
            word >>= shift;
        }
        return word & wordMask(static_cast<unsigned>(available));
    }
#endif
    return static_cast<std::uint64_t>(bits >> offset) & wordMask(width - offset);
}

template<class Scalar>
std::uint64_t getWord(std::span<const Scalar> cells, std::size_t width, std::size_t offset)
{
    std::uint64_t word = 0;
    auto index = offset / width;
    auto bit = offset % width;
#if defined(__x86_64__) && defined(__BMI2__)
    if constexpr (std::is_same_v<Scalar, std::uint8_t>) {
        if (!bit && width <= 8 && std::has_single_bit(width) &&
            index < cells.size() && cells.size() - index >= 64 / width) {
            const auto mask = 0x0101010101010101ULL * wordMask(width);
            for (std::size_t first = 0; first < 64; first += width * 8, index += 8) {
                std::uint64_t packed;
                std::memcpy(&packed, cells.data() + index, sizeof(packed));
                word |= __builtin_ia32_pext_di(packed, mask) << first;
            }
            return word;
        }
    }
#endif
    for (unsigned first = 0; first < 64 && index < cells.size();) {
        const unsigned count = std::min<std::size_t>(width - bit, 64 - first);
        word |= (getWord(cells[index], width, bit) & wordMask(count)) << first;
        first += count;
        ++index;
        bit = 0;
    }
    return word;
}

template<class Scalar, std::size_t Size>
std::uint64_t getWord(const std::array<Scalar, Size>& cells, std::size_t width, std::size_t offset)
{
    return getWord(std::span<const Scalar>(cells), width, offset);
}

template<class Scalar>
void putWord(Scalar& bits, std::uint64_t word, unsigned count, std::size_t offset)
{
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    if constexpr (sizeof(Scalar) > sizeof(std::uint64_t) &&
                  sizeof(Scalar) % sizeof(std::uint64_t) == 0 &&
                  std::is_trivially_copyable_v<Scalar> && !requires { bits.data(); }) {
        if (count == 64 && offset % 64 == 0) {
            auto* target = reinterpret_cast<char*>(&bits) + offset / 8;
            std::uint64_t old;
            std::memcpy(&old, target, sizeof(old));
            word |= old;
            std::memcpy(target, &word, sizeof(word));
            return;
        }
    }
#endif
    bits |= static_cast<Scalar>(static_cast<Scalar>(word & wordMask(count)) << offset);
}

template<class Scalar>
void putWord(std::span<Scalar> cells, std::size_t width, std::uint64_t word,
             unsigned count, std::size_t offset)
{
    auto index = offset / width;
    auto bit = offset % width;
#if defined(__x86_64__) && defined(__BMI2__)
    if constexpr (std::is_same_v<Scalar, std::uint8_t>) {
        if (!bit && count == 64 && width <= 8 && std::has_single_bit(width)) {
            const auto mask = 0x0101010101010101ULL * wordMask(width);
            for (std::size_t first = 0; first < 64; first += width * 8, index += 8) {
                std::uint64_t packed;
                std::memcpy(&packed, cells.data() + index, sizeof(packed));
                packed |= __builtin_ia32_pdep_di(word >> first, mask);
                std::memcpy(cells.data() + index, &packed, sizeof(packed));
            }
            return;
        }
    }
#endif
    for (unsigned first = 0; first < count;) {
        const unsigned step = std::min<std::size_t>(width - bit, count - first);
        putWord(cells[index], word >> first, step, bit);
        first += step;
        ++index;
        bit = 0;
    }
}

template<class Scalar, std::size_t Size>
void putWord(std::array<Scalar, Size>& cells, std::size_t width, std::uint64_t word,
             unsigned count, std::size_t offset)
{
    putWord(std::span<Scalar>(cells), width, word, count, offset);
}

template<class Scalar>
void putWord(Scalar& bits, std::size_t, std::uint64_t word, unsigned count, std::size_t offset)
{
    putWord(bits, word, count, offset);
}

namespace detail {

template<class Scalar>
Scalar& unwrapSpan(Scalar& value)
{
    return value;
}

template<class Scalar, std::size_t Size>
std::span<Scalar> unwrapSpan(std::array<Scalar, Size>& cells)
{
    return cells;
}

template<class Scalar, std::size_t Size>
std::span<const Scalar> unwrapSpan(const std::array<Scalar, Size>& cells)
{
    return cells;
}

// The width for an array is its element width. Copy packed bit ranges using
// at most one word of scratch, without creating an array-wide integer.
template<class Destination, class Source>
void copyBitsSpan(Destination&& destination, std::size_t destinationWidth, std::size_t destinationOffset,
                  const Source& source, std::size_t sourceWidth, std::size_t sourceOffset,
                  std::size_t count)
{
    for (std::size_t i = 0; i < count; i += 64) {
        const auto word = getWord(source, sourceWidth, sourceOffset + i);
        putWord(destination, destinationWidth, word, std::min<std::size_t>(count - i, 64),
                destinationOffset + i);
    }
}

} // namespace detail

// Inline the extent-dependent wrappers so Clang keeps the shared loops out of them.
template<class Destination, class Source>
[[gnu::always_inline]] inline void copyBits(
    Destination& destination, std::size_t destinationWidth, std::size_t destinationOffset,
    const Source& source, std::size_t sourceWidth, std::size_t sourceOffset, std::size_t count)
{
    detail::copyBitsSpan(detail::unwrapSpan(destination), destinationWidth, destinationOffset,
                         detail::unwrapSpan(source), sourceWidth, sourceOffset, count);
}

// SV permits assigning a packed array to a scalar of the same total width.
// Pack logical bits only: each host array element can carry padding.
template<class Destination, std::size_t Width, std::size_t ElementWidth, class Source>
Destination packState(const Source& source)
{
    Destination result{};
    copyBits(result, Width, 0, source, ElementWidth, 0, Width);
    return result;
}

template<class T, std::size_t Size>
bool any(const std::array<T, Size>& cells)
{
    return std::any_of(cells.begin(), cells.end(), [](const T& cell) { return cell != 0; });
}

template<std::size_t Width, class Scalar>
std::uint64_t stateWord(const Scalar& bits, std::size_t offset)
{
    if (offset >= Width) return 0;
    const auto mask = wordMask(Width - offset);
    if constexpr (Width <= 64 || std::endian::native != std::endian::little) {
        return static_cast<std::uint64_t>(bits >> offset) & mask;
    } else {
        // Clang stores native wide integers in little-endian order here.
        // Exclude the unspecified padding above their declared bit width.
        constexpr auto byteCount = (Width + 7) / 8;
        const auto first = offset / 8;
        const auto shift = offset % 8;
        const auto* bytes = reinterpret_cast<const unsigned char*>(&bits);
        std::uint64_t result = 0;
        if (first + sizeof(result) <= sizeof(Scalar))
            std::memcpy(&result, bytes + first, sizeof(result));
        else
            std::memcpy(&result, bytes + first, std::min(sizeof(result), byteCount - first));
        result >>= shift;
        if (shift && first + sizeof(result) < byteCount)
            result |= std::uint64_t{bytes[first + sizeof(result)]} << (64 - shift);
        return result & mask;
    }
}

template<std::size_t Width, class Scalar>
std::uint64_t stateWord(std::span<const Scalar> cells, std::size_t offset)
{
    std::uint64_t result = 0;
    auto index = offset / Width;
    auto first = offset % Width;
    for (unsigned shift = 0; shift < 64 && index < cells.size(); ) {
        const auto count = std::min<std::size_t>(Width - first, 64 - shift);
        result |= (stateWord<Width>(cells[index], first) & wordMask(count)) << shift;
        shift += count;
        ++index;
        first = 0;
    }
    return result;
}

template<std::size_t Width, class Scalar, std::size_t Size>
std::uint64_t stateWord(const std::array<Scalar, Size>& cells, std::size_t offset)
{
    return stateWord<Width>(std::span<const Scalar>(cells), offset);
}

namespace detail {

template<std::size_t Width, std::size_t DataWidth, std::size_t MaskWidth,
         class Element, class Data, class Mask>
bool stateDiffersSpan(const Element& current, const Data& data, std::size_t dataOffset,
                      const Mask& mask, std::size_t maskOffset)
{
    for (std::size_t bit = 0; bit < Width; bit += 64) {
        auto difference = stateWord<Width>(current, bit) ^ stateWord<DataWidth>(data, dataOffset + bit);
        if constexpr (MaskWidth != 0)
            difference &= stateWord<MaskWidth>(mask, maskOffset + bit);
        if (difference & wordMask(Width - bit)) return true;
    }
    return false;
}

template<class ReadBit>
void dumpPacked(std::FILE* stream, std::string_view name, std::size_t allBits, ReadBit readBit)
{
    std::fwrite(name.data(), 1, name.size(), stream);
    std::fputc('=', stream);
    bool started = false;
    constexpr char digits[] = "0123456789abcdef";
    for (auto top = (allBits + 3) / 4; top > 0; --top) {
        unsigned nibble = 0;
        const auto base = (top - 1) * 4;
        for (unsigned bit = 0; bit < 4 && base + bit < allBits; ++bit)
            nibble |= readBit(base + bit) << bit;
        if (started || nibble != 0) {
            std::fputc(digits[nibble], stream);
            started = true;
        }
    }
    if (!started) std::fputc('0', stream);
    std::fputc('\n', stream);
}

} // namespace detail

template<std::size_t Width, std::size_t DataWidth, std::size_t MaskWidth = 0,
         class Element, class Data, class Mask = std::nullptr_t>
[[gnu::always_inline]] inline bool stateDiffers(
    const Element& current, const Data& data, std::size_t dataOffset,
    const Mask& mask = nullptr, std::size_t maskOffset = 0)
{
    return detail::stateDiffersSpan<Width, DataWidth, MaskWidth>(
        detail::unwrapSpan(current), detail::unwrapSpan(data), dataOffset,
        detail::unwrapSpan(mask), maskOffset);
}

template<class T, std::size_t Size>
void dumpArray(std::FILE* stream, std::string_view name, const std::array<T, Size>& cells,
               std::size_t width)
{
    if constexpr (std::endian::native == std::endian::little && std::is_trivially_copyable_v<T>) {
        detail::dumpLittleEndianArray(stream, name, cells.data(), sizeof(T), Size, width);
    } else {
        detail::dumpPacked(stream, name, width * Size, [&](std::size_t position) {
            return static_cast<unsigned>(cells[position / width] >> (position % width)) & 1u;
        });
    }
}

struct DumpField {
    const char* name;
    std::uint32_t pool;
    std::uint32_t slot;
    std::uint32_t width;
    bool isSigned;
    bool hidden;
    std::uint8_t plane{};
};

// Generated, prefix-compressed descriptors. The current name remains valid
// until the next iteration. Each visitor owns its own cursor.
struct DumpCursor {
    const char* pos;
    const char* end;
    std::string name{};
    bool next(DumpField& field);
};

struct DumpPool {
    const void* base;
    void (*write)(std::FILE*, const void*, const DumpField&);
};

template<class T, std::size_t Size>
DumpPool dumpPool(const std::array<T, Size>& pool)
{
    return {pool.data(), [](std::FILE* stream, const void* base, const DumpField& field) {
        const auto& cell = static_cast<const T*>(base)[field.slot];
        if constexpr (std::is_integral_v<T>) {
            if (field.plane) {
                const auto value = static_cast<std::uint8_t>((cell >> (field.plane - 1)) & 1U);
                dump(stream, field.name, arg(value, 1, false));
                return;
            }
        }
        if constexpr (std::is_same_v<T, double> || std::is_same_v<T, std::string>)
            dump(stream, field.name, arg(cell));
        else if constexpr (requires { dumpArray(stream, field.name, cell, field.width); })
            dumpArray(stream, field.name, cell, field.width);
        else
            dump(stream, field.name, arg(cell, field.width, field.isSigned));
    }};
}

void dumpFields(std::FILE* stream, const DumpPool* pools, DumpCursor& fields);

std::uint64_t nextRandom(std::uint64_t& state) noexcept;

template<class Step>
void fixedPoint(std::size_t limit, std::string_view unit, Step&& iterate)
{
    for (std::size_t round = 0; round < limit; ++round)
        if (!iterate()) return;
    throw std::runtime_error("GRHSIM fixed-point unit did not converge: " + std::string(unit));
}

template<class T>
void readmem(T* memory, std::size_t count, std::string_view path, unsigned radix,
             std::size_t origin = 0, std::size_t start = 0,
             std::size_t end = std::numeric_limits<std::size_t>::max())
{
    if (radix != 2 && radix != 16) throw std::invalid_argument("GRHSIM readmem radix");
    detail::visitReadmem(path, count, origin, start, end, [&](std::size_t index, std::string_view token) {
        detail::parseReadmem(memory + index, token, radix);
    });
}

template<class Value>
Value parsePlusarg(std::string_view text, char format) {
    if constexpr (std::is_same_v<Value, std::string>) {
        return std::string(text);
    } else if constexpr (std::is_same_v<Value, double>) {
        if (text.starts_with('+')) text.remove_prefix(1);
        double result{};
        const auto end = text.data() + text.size();
        const auto parsed = std::from_chars(text.data(), end, result);
        return parsed.ec == std::errc{} && parsed.ptr == end ? result : 0.0;
    } else {
        Value result{};
        if (format == 's') {
            for (unsigned char byte : text) result = result * 256u + byte;
            return result;
        }
        const unsigned base = format == 'b' ? 2 : format == 'o' ? 8 : format == 'd' ? 10 : 16;
        const bool negative = text.starts_with('-');
        if (negative || text.starts_with('+')) text.remove_prefix(1);
        for (char digit : text) {
            if (digit == '_') continue;
            const unsigned value = digit >= '0' && digit <= '9' ? digit - '0' :
                digit >= 'a' && digit <= 'f' ? digit - 'a' + 10 :
                digit >= 'A' && digit <= 'F' ? digit - 'A' + 10 : 16;
            if (value >= base) return {};
            result = result * base + value;
        }
        return negative ? -result : result;
    }
}

class Runtime {
public:
    ~Runtime();
    explicit Runtime(std::string_view scope) : scope_(scope) {}
    void setScope(std::string_view scope, std::string_view prefix = {}) {
        scope_ = scope;
        scopePrefix_ = prefix;
    }
    std::vector<std::string> plusargs;
    std::optional<std::string_view> plusarg(std::string_view prefix) const {
        for (std::string_view arg : plusargs) {
            if (arg.starts_with('+') && arg.substr(1).starts_with(prefix))
                return arg.substr(1 + prefix.size());
        }
        return std::nullopt;
    }
    Runtime(const Runtime&) = delete;
    Runtime& operator=(const Runtime&) = delete;

    void reset();
    void beginEval();
    void endEval();
    std::uint64_t evaluationCount() const { return evaluationCount_; }
    std::uint64_t random() {
#if GRHSIM_SIM_THREADS > 1
        std::lock_guard lock(mutex_);
#endif
        return nextRandom(rng_);
    }
#if GRHSIM_SIM_THREADS > 1
    bool hasDeferredTasks() const { return hasDeferredTasks_.load(std::memory_order_relaxed); }
    bool hasDeferredExit() const { return hasDeferredExit_.load(std::memory_order_relaxed); }
    void setParallelCompute() { parallelCompute_ = true; }
    void cancelParallelCompute() {
        parallelCompute_ = false;
        deferredTasks_.clear();
        hasDeferredTasks_.store(false, std::memory_order_relaxed);
        hasDeferredExit_.store(false, std::memory_order_relaxed);
    }
    void endParallelCompute();
    void taskOrdered(std::uint32_t rank, std::string_view name, std::initializer_list<Argument> arguments,
                     std::string_view subscope = {}) {
        taskArgumentsOrdered(rank, name, {arguments.begin(), arguments.size()}, subscope);
    }
    void taskArgumentsOrdered(std::uint32_t rank, std::string_view name, std::span<const Argument> arguments,
                              std::string_view subscope = {});

#endif
private:
    enum class Kind { Write, Close, Flush, Exit, MonitorOn, MonitorOff };
    struct DeferredTask {
        std::uint32_t rank;
        Kind kind;
        std::uint32_t descriptor;
        std::string text;
        int exitCode;
    };
    void submit(std::uint32_t rank, std::string_view name, std::span<const Argument> arguments, bool defer,
                std::string_view subscope = {});
    void execute(const DeferredTask& task);
#if GRHSIM_SIM_THREADS > 1
    std::mutex mutex_;
    bool parallelCompute_ = false;
    std::atomic<bool> hasDeferredTasks_{false};
    std::atomic<bool> hasDeferredExit_{false};
    std::vector<DeferredTask> deferredTasks_;
#endif
public:

    void strobe(std::function<void()> effect);
    void monitor(std::function<void()> effect);
    void showMonitor(std::string_view name, std::initializer_list<Argument> arguments, std::string_view subscope = {});
    void task(std::string_view name, std::initializer_list<Argument> arguments, std::string_view subscope = {});
    void sformat(std::string* out, std::initializer_list<Argument> arguments, std::string_view subscope = {}) const;
    void showMonitorArguments(std::string_view name, std::span<const Argument> arguments, std::string_view subscope = {});
    void taskArguments(std::string_view name, std::span<const Argument> arguments, std::string_view subscope = {});

    std::uint32_t open(std::string_view path);
    std::uint32_t open(std::string_view path, std::string_view mode);

private:
    void close(std::uint32_t descriptor);
    void closeFiles() noexcept;
    void write(std::uint32_t descriptor, std::string_view text);

    std::string_view relativeScope(std::string_view path) const {
        if (scopePrefix_.empty() || !path.starts_with(scopePrefix_)) return path;
        const auto suffix = path.substr(scopePrefix_.size());
        if (suffix.empty()) return {};
        return suffix.front() == '.' ? suffix.substr(1) : path;
    }

    std::string scope_;
    std::string scopePrefix_;
    std::uint64_t evaluationCount_ = 0;
    std::uint64_t rng_ = UINT64_C(0x9e3779b97f4a7c15);
    bool monitorEnabled_ = true;
    bool monitorPending_ = false;
    std::function<void()> monitor_;
    std::string monitorPrevious_;
    std::vector<std::function<void()>> strobes_;
    std::map<std::uint32_t, std::FILE*> files_;
};

} // namespace grh_runtime

#endif
)GRHSIM";

inline constexpr std::string_view runtimeSource = R"GRHSIM(
#include <bit>
#include <cctype>
#include <charconv>
#include <cstdlib>
#if GRHSIM_SIM_THREADS > 1 && defined(__linux__)
#include <filesystem>
#endif
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <sstream>
#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#endif

namespace grh_runtime {
namespace {

constexpr std::uint32_t standardOutput = 1;
constexpr std::uint32_t standardError = 2;
constexpr std::uint32_t singleFile = UINT32_C(0x80000000);

bool decimalDigit(char ch)
{
    return ch >= '0' && ch <= '9';
}

std::string_view canonicalName(std::string_view name)
{
    if (name.starts_with('$')) name.remove_prefix(1);
    return name;
}

bool isFileOutput(std::string_view name)
{
    return name == "fdisplay" || name == "fwrite" || name == "fstrobe" || name == "fmonitor";
}

std::uint32_t asDescriptor(const Argument& argument)
{
    if (argument.kind != Argument::Kind::Bits)
        throw std::runtime_error("GRHSIM system task requires a numeric file descriptor");
    std::string buffer;
    argument.renderBits(&buffer, argument.data, argument.width, false, 10);
    std::uint32_t descriptor{};
    const auto result = std::from_chars(buffer.data(), buffer.data() + buffer.size(), descriptor);
    if (result.ec != std::errc())
        throw std::runtime_error("GRHSIM invalid file descriptor");
    return descriptor;
}

struct Field {
    char conversion = 'd';
    std::size_t width = 0;
    std::size_t precision = 6;
    bool alignRight = true;
    char fill = ' ';
};

void renderArgument(std::string* out, const Argument& argument, Field field = {})
{
    const auto begin = out->size();
    const auto specifier = static_cast<char>(std::tolower(static_cast<unsigned char>(field.conversion)));
    if (argument.kind == Argument::Kind::String) {
        *out += argument.string;
    } else if (argument.kind == Argument::Kind::Real) {
        std::ostringstream text;
        if (specifier == 'e') text << std::scientific;
        else if (specifier == 'f') text << std::fixed;
        if (field.conversion != specifier) text << std::uppercase;
        text << std::setprecision(static_cast<int>(field.precision));
        text << argument.real;
        *out += text.str();
    } else if (specifier == 'c' || specifier == 's') {
        std::string digitsText;
        argument.renderBits(&digitsText, argument.data, argument.width, false, 16);
        if (digitsText.size() % 2) digitsText.insert(digitsText.begin(), '0');
        const auto first = specifier == 'c' ? digitsText.size() - 2 : 0;
        for (auto index = first; index < digitsText.size(); index += 2) {
            unsigned character{};
            std::from_chars(digitsText.data() + index, digitsText.data() + index + 2, character, 16);
            out->push_back(static_cast<char>(character));
        }
    } else {
        unsigned radix = 10;
        if (specifier == 'b') radix = 2;
        else if (specifier == 'o') radix = 8;
        else if (specifier == 'h' || specifier == 'x') radix = 16;
        const bool signedResult = argument.isSigned && specifier != 'u' && specifier != 't';
        argument.renderBits(out, argument.data, argument.width, signedResult, radix);
        if (radix == 16 && field.conversion != specifier)
            for (auto i = begin; i < out->size(); ++i)
                (*out)[i] = static_cast<char>(std::toupper(static_cast<unsigned char>((*out)[i])));
    }
    const auto rendered = out->size() - begin;
    if (field.width > rendered) {
        auto position = field.alignRight ? begin : out->size();
        const auto fill = field.alignRight ? field.fill : ' ';
        if (fill == '0' && rendered && (*out)[position] == '-') ++position;
        out->insert(position, field.width - rendered, fill);
    }
}

std::size_t fieldNumber(std::string_view* remaining)
{
    std::size_t value = 0;
    while (!remaining->empty() && decimalDigit(remaining->front())) {
        value = value * 10 + static_cast<unsigned>(remaining->front() - '0');
        remaining->remove_prefix(1);
        if (value > 1048576) throw std::runtime_error("GRHSIM display field exceeds its limit");
    }
    return value;
}

Field takeField(std::string_view* remaining)
{
    Field result;
    while (!remaining->empty()) {
        if (remaining->front() == '-') result.alignRight = false;
        else if (remaining->front() == '0') result.fill = '0';
        else break;
        remaining->remove_prefix(1);
    }
    result.width = fieldNumber(remaining);
    if (remaining->starts_with('.')) {
        remaining->remove_prefix(1);
        result.precision = fieldNumber(remaining);
    }
    while (!remaining->empty() && std::string_view("lLz").find(remaining->front()) != std::string_view::npos)
        remaining->remove_prefix(1);
    result.conversion = remaining->empty() ? '%' : remaining->front();
    if (!remaining->empty()) remaining->remove_prefix(1);
    return result;
}

void format(std::string* out, std::span<const Argument> arguments,
            std::string_view scope, std::string_view subscope = {})
{
    if (arguments.empty()) return;
    std::size_t index = 0;
    if (arguments.front().kind == Argument::Kind::String) {
        auto pattern = arguments[index++].string;
        while (!pattern.empty()) {
            const auto percent = pattern.find('%');
            *out += pattern.substr(0, percent);
            if (percent == std::string_view::npos) break;
            pattern.remove_prefix(percent + 1);
            const auto afterPercent = pattern;
            const auto field = takeField(&pattern);
            if (field.conversion == '%') out->push_back('%');
            else if (field.conversion == 'm' || field.conversion == 'M') {
                *out += scope;
                if (!subscope.empty()) {
                    if (!scope.empty()) out->push_back('.');
                    *out += subscope;
                }
            }
            else if (index != arguments.size()) renderArgument(out, arguments[index++], field);
            else {
                out->push_back('%');
                *out += afterPercent.substr(0, afterPercent.size() - pattern.size());
            }
        }
    }
    while (index < arguments.size()) {
        if (!out->empty() && arguments[index].kind != Argument::Kind::String) out->push_back(' ');
        renderArgument(out, arguments[index++]);
    }
}

class ReadmemTokens {
public:
    explicit ReadmemTokens(std::istream& stream) : stream_(stream) {}

    bool next(std::string* token)
    {
        token->clear();
        while (true) {
            const auto c = stream_.get();
            if (c == std::char_traits<char>::eof()) return !token->empty();
            if (std::isspace(static_cast<unsigned char>(c))) {
                if (!token->empty()) return true;
                continue;
            }
            if (c == '/' && (stream_.peek() == '/' || stream_.peek() == '*')) {
                if (stream_.get() == '/') {
                    stream_.ignore(std::numeric_limits<std::streamsize>::max(), '\n');
                } else {
                    bool star = false;
                    while (true) {
                        const auto next = stream_.get();
                        if (next == std::char_traits<char>::eof())
                            throw std::runtime_error("GRHSIM unterminated readmem comment");
                        if (star && next == '/') break;
                        star = next == '*';
                    }
                }
                if (!token->empty()) return true;
                continue;
            }
            token->push_back(static_cast<char>(c));
        }
    }

private:
    std::istream& stream_;
};

std::size_t readAddress(std::string_view text)
{
    std::size_t value = 0;
    bool hasDigit = false;
    for (const auto ch : text) {
        if (ch == '_') continue;
        if (ch == 'x' || ch == 'X' || ch == 'z' || ch == 'Z' || ch == '?')
            throw std::runtime_error("GRHSIM readmem address contains unknown bits");
        const auto digit = detail::readmemDigit(ch, 16);
        if (value > (std::numeric_limits<std::size_t>::max() - digit) / 16)
            throw std::runtime_error("GRHSIM readmem address overflow");
        value = value * 16 + digit;
        hasDigit = true;
    }
    if (!hasDigit) throw std::runtime_error("GRHSIM readmem address is empty");
    return value;
}

} // namespace

void detail::renderLittleEndianBits(std::string* out, const void* data, std::size_t width,
                                    bool isSigned, unsigned base)
{
    if (!width) {
        out->push_back('0');
        return;
    }
    std::array<std::uint64_t, 64> local;
    std::vector<std::uint64_t> extra;
    auto limbs = (width + 63) / 64;
    if (limbs > local.size()) extra.resize(limbs);
    auto* words = extra.empty() ? local.data() : extra.data();
    auto& high = words[limbs - 1];
    high = 0;
    std::memcpy(words, data, (width + 7) / 8);
    const auto mask = wordMask(width - (limbs - 1) * 64);
    high &= mask;
    if (base == 10 && isSigned && ((high >> ((width - 1) % 64)) & 1u)) {
        out->push_back('-');
        bool carry = true;
        for (std::size_t i = 0; i < limbs; ++i) {
            words[i] = ~words[i] + carry;
            carry = carry && words[i] == 0;
        }
        high &= mask;
    }

    const auto first = out->size();
    constexpr char digits[] = "0123456789abcdef";
    do {
        unsigned __int128 remainder = 0;
        for (auto i = limbs; i > 0; --i) {
            const auto dividend = (remainder << 64) | words[i - 1];
            words[i - 1] = static_cast<std::uint64_t>(dividend / base);
            remainder = dividend % base;
        }
        out->push_back(digits[remainder]);
        while (limbs && !words[limbs - 1]) --limbs;
    } while (limbs);
    std::reverse(out->begin() + first, out->end());
}

void detail::dumpLittleEndianArray(std::FILE* stream, std::string_view name, const void* data,
                                   std::size_t stride, std::size_t size, std::size_t width)
{
    const auto* bytes = static_cast<const unsigned char*>(data);
    dumpPacked(stream, name, width * size, [&](std::size_t position) {
        const auto bit = position % width;
        const auto byte = bytes[(position / width) * stride + bit / 8];
        return (byte >> (bit % 8)) & 1u;
    });
}

std::uint64_t nextRandom(std::uint64_t& state) noexcept
{
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    return state;
}

void dump(std::FILE* stream, std::string_view name, const Argument& value)
{
    std::string text(name);
    text.push_back('=');
    renderArgument(&text, value, {'h'});
    text.push_back('\n');
    std::fwrite(text.data(), 1, text.size(), stream);
}

bool DumpCursor::next(DumpField& field)
{
    if (pos == end) return false;
    const auto decode = [&]() {
        std::uint64_t value = 0;
        for (unsigned shift = 0; ; shift += 7) {
            const auto byte = static_cast<unsigned char>(*pos++);
            value |= static_cast<std::uint64_t>(byte & 127U) << shift;
            if (!(byte & 128U)) return value;
        }
    };
    name.resize(decode());
    const auto length = decode();
    name.append(pos, length);
    pos += length;
    field.name = name.c_str();
    field.pool = static_cast<std::uint32_t>(decode());
    field.slot = static_cast<std::uint32_t>(decode());
    const auto bits = decode();
    field.width = static_cast<std::uint32_t>(bits >> 2);
    field.plane = static_cast<std::uint8_t>(bits >> 34);
    field.hidden = (bits & 2U) != 0;
    field.isSigned = (bits & 1U) != 0;
    return true;
}

void dumpFields(std::FILE* stream, const DumpPool* pools, DumpCursor& fields)
{
    DumpField field;
    while (fields.next(field)) {
        const auto& pool = pools[field.pool];
        pool.write(stream, pool.base, field);
    }
}

unsigned detail::readmemDigit(char ch, unsigned radix)
{
    if (ch == 'x' || ch == 'X' || ch == 'z' || ch == 'Z' || ch == '?') return 0;
    unsigned digit = radix;
    if (decimalDigit(ch)) digit = static_cast<unsigned>(ch - '0');
    else if (ch >= 'a' && ch <= 'f') digit = static_cast<unsigned>(ch - 'a' + 10);
    else if (ch >= 'A' && ch <= 'F') digit = static_cast<unsigned>(ch - 'A' + 10);
    if (digit >= radix) throw std::runtime_error("GRHSIM invalid readmem digit");
    return digit;
}

void detail::visitReadmem(std::string_view path, std::size_t count, std::size_t origin,
                         std::size_t start, std::size_t end,
                         const std::function<void(std::size_t, std::string_view)>& visit)
{
    std::ifstream stream{std::string(path)};
    if (!stream) throw std::runtime_error("GRHSIM cannot open readmem file: " + std::string(path));
    ReadmemTokens tokens(stream);
    std::string token;
    auto address = std::max(origin, start);
    bool exhausted = false;
    while (tokens.next(&token)) {
        if (token.starts_with('@')) {
            address = readAddress(std::string_view(token).substr(1));
            exhausted = false;
            continue;
        }
        if (!exhausted && address >= origin && address - origin < count &&
            address >= start && address <= end)
            visit(address - origin, token);
        if (address == std::numeric_limits<std::size_t>::max()) exhausted = true;
        else ++address;
    }
    if (stream.bad()) throw std::runtime_error("GRHSIM cannot read memory file: " + std::string(path));
}

Runtime::~Runtime()
{
    closeFiles();
}

void Runtime::reset()
{
    closeFiles();
    evaluationCount_ = 0;
    rng_ = UINT64_C(0x9e3779b97f4a7c15);
    monitorEnabled_ = true;
    monitorPending_ = false;
    monitor_ = {};
    monitorPrevious_.clear();
    strobes_.clear();
}

void Runtime::beginEval()
{
    ++evaluationCount_;
    strobes_.clear();
}

void Runtime::endEval()
{
    if (monitor_) monitor_();
    auto effects = std::move(strobes_);
    strobes_.clear();
    for (auto& effect : effects) effect();
}

void Runtime::strobe(std::function<void()> effect)
{
    strobes_.push_back(std::move(effect));
}

void Runtime::monitor(std::function<void()> effect)
{
    monitor_ = std::move(effect);
    monitorPending_ = true;
}

void Runtime::showMonitor(std::string_view name, std::initializer_list<Argument> arguments, std::string_view subscope)
{
    showMonitorArguments(name, {arguments.begin(), arguments.size()}, subscope);
}

void Runtime::showMonitorArguments(std::string_view name, std::span<const Argument> arguments, std::string_view subscope)
{
    std::string snapshot;
    for (const auto& argument : arguments) {
        std::string part;
        if (argument.kind == Argument::Kind::Real) {
            part = std::to_string(std::bit_cast<std::uint64_t>(argument.real));
        } else {
            renderArgument(&part, argument, {'h'});
        }
        snapshot += std::to_string(part.size()) + ":" + part;
    }
    if (monitorEnabled_ && (monitorPending_ || monitorPrevious_ != snapshot))
        taskArguments(name, arguments, subscope);
    monitorPrevious_ = std::move(snapshot);
    monitorPending_ = false;
}

void Runtime::sformat(std::string* out, std::initializer_list<Argument> arguments, std::string_view subscope) const
{
    out->clear();
    format(out, arguments, scope_, relativeScope(subscope));
}

void Runtime::task(std::string_view name, std::initializer_list<Argument> arguments, std::string_view subscope)
{
    taskArguments(name, {arguments.begin(), arguments.size()}, subscope);
}

void collectArguments(Argument* out, const void* const* bases,
                      const ArgumentSource* sources, std::size_t count)
{
    for (std::size_t i = 0; i < count; ++i) {
        const auto& source = sources[i];
        source.load(out + i, bases[source.base], source.index, source.width, source.isSigned);
    }
}

void Runtime::taskArguments(std::string_view name, std::span<const Argument> arguments, std::string_view subscope)
{
    submit(0, name, arguments, false, subscope);
}

#if GRHSIM_SIM_THREADS > 1
void Runtime::taskArgumentsOrdered(std::uint32_t rank, std::string_view name, std::span<const Argument> arguments,
                                   std::string_view subscope)
{
    if (!parallelCompute_) return taskArguments(name, arguments, subscope);
    submit(rank, name, arguments, true, subscope);
}

#endif
void Runtime::submit(std::uint32_t rank, std::string_view name, std::span<const Argument> arguments, bool defer,
                     std::string_view subscope)
{
    name = canonicalName(name);
    auto emit = [&](Kind kind, std::uint32_t descriptor = 0, std::string text = {}, int exitCode = 0) {
        DeferredTask task{rank, kind, descriptor, std::move(text), exitCode};
#if GRHSIM_SIM_THREADS > 1
        if (!defer) return execute(task);
        std::lock_guard lock(mutex_);
        deferredTasks_.push_back(std::move(task));
        hasDeferredTasks_.store(true, std::memory_order_relaxed);
        if (kind == Kind::Exit) hasDeferredExit_.store(true, std::memory_order_relaxed);
#else
        (void)defer;
        execute(task);
#endif
    };
    if (name == "monitoroff") return emit(Kind::MonitorOff);
    if (name == "monitoron") return emit(Kind::MonitorOn);
    auto values = arguments;
    auto descriptor = standardOutput;
    if (name == "firrtl_printf") {
        descriptor = singleFile | standardError;
        name = "write";
    }
    if (isFileOutput(name) || name == "fclose" || name == "fflush") {
        if (values.empty())
            throw std::runtime_error("GRHSIM file task has no descriptor");
        descriptor = asDescriptor(values.front());
        values = values.subspan(1);
    }
    if (name == "fclose") return emit(Kind::Close, descriptor);
    if (name == "fflush") return emit(Kind::Flush, descriptor);
    const bool terminal = name == "finish" || name == "stop" || name == "fatal";
    int exitCode = name == "fatal" ? EXIT_FAILURE : EXIT_SUCCESS;
    if (terminal && !values.empty() && values.front().kind == Argument::Kind::Bits) {
        exitCode = static_cast<int>(asDescriptor(values.front()));
        values = values.subspan(1);
    }

    std::string text;
    format(&text, values, scope_, relativeScope(subscope));
    const bool displayed = !terminal || !text.empty();
    if (name == "error" || name == "warning" || name == "info" || name == "fatal") {
        if (displayed) text.insert(0, "[" + std::string(name) + "] ");
        if (name != "info") descriptor = standardError;
    } else if (!terminal && name != "display" && name != "write" && name != "strobe" &&
               name != "monitor" && !isFileOutput(name)) {
        throw std::runtime_error("GRHSIM unsupported system task: " + std::string(name));
    }
    if (displayed) {
        if (name != "write" && name != "fwrite") text.push_back('\n');
    }
    emit(terminal ? Kind::Exit : Kind::Write, descriptor, std::move(text), exitCode);
}

#if GRHSIM_SIM_THREADS > 1
void Runtime::endParallelCompute()
{
    parallelCompute_ = false;
    if (!hasDeferredTasks_.load(std::memory_order_relaxed)) return;
    hasDeferredTasks_.store(false, std::memory_order_relaxed);
    hasDeferredExit_.store(false, std::memory_order_relaxed);
    std::stable_sort(deferredTasks_.begin(), deferredTasks_.end(),
                     [](const auto& a, const auto& b) { return a.rank < b.rank; });
    try {
        for (const auto& task : deferredTasks_) execute(task);
    } catch (...) {
        deferredTasks_.clear();
        throw;
    }
    deferredTasks_.clear();
}

#endif
void Runtime::execute(const DeferredTask& task)
{
    if (task.kind == Kind::MonitorOff || task.kind == Kind::MonitorOn) {
        monitorEnabled_ = task.kind == Kind::MonitorOn;
        if (monitorEnabled_) monitorPending_ = true;
        return;
    }
    const auto descriptor = task.descriptor;
    if (task.kind == Kind::Close) {
        close(descriptor);
        return;
    }
    if (task.kind == Kind::Flush) {
        for (const auto& [fd, file] : files_)
            if ((descriptor & singleFile) ? descriptor == fd : (descriptor & fd) != 0)
                if (std::fflush(file) != 0) throw std::runtime_error("GRHSIM cannot flush task file");
        return;
    }
    if (!task.text.empty()) write(descriptor, task.text);
    if (task.kind == Kind::Exit) {
        closeFiles();
        std::cout.flush();
        std::cerr.flush();
        std::exit(task.exitCode);
    }
}

std::uint32_t Runtime::open(std::string_view path)
{
#if GRHSIM_SIM_THREADS > 1
    std::lock_guard lock(mutex_);
#endif
    for (std::uint32_t descriptor = 4; descriptor < singleFile; descriptor <<= 1) {
        if (files_.contains(descriptor)) continue;
        auto* file = std::fopen(std::string(path).c_str(), "w");
        if (file) files_.emplace(descriptor, file);
        return file ? descriptor : 0;
    }
    return 0;
}

std::uint32_t Runtime::open(std::string_view path, std::string_view mode)
{
#if GRHSIM_SIM_THREADS > 1
    std::lock_guard lock(mutex_);
#endif
    std::uint32_t descriptor = singleFile | 3;
    while (files_.contains(descriptor)) {
        if (descriptor == UINT32_MAX) return 0;
        ++descriptor;
    }
    auto* file = std::fopen(std::string(path).c_str(), std::string(mode).c_str());
    if (!file) return 0;
    files_.emplace(descriptor, file);
    return descriptor;
}

void Runtime::close(std::uint32_t descriptor)
{
    for (auto iter = files_.begin(); iter != files_.end();) {
        const auto fd = iter->first;
        if (fd == descriptor || ((fd & singleFile) == 0 && (descriptor & singleFile) == 0 && (fd & descriptor))) {
            const int result = std::fclose(iter->second);
            iter = files_.erase(iter);
            if (result != 0) throw std::runtime_error("GRHSIM cannot close task file");
        } else {
            ++iter;
        }
    }
}

void Runtime::closeFiles() noexcept
{
    for (const auto& [fd, file] : files_) {
        static_cast<void>(fd);
        std::fclose(file);
    }
    files_.clear();
}

void Runtime::write(std::uint32_t descriptor, std::string_view text)
{
    if (descriptor == (singleFile | standardOutput) ||
        ((descriptor & singleFile) == 0 && (descriptor & standardOutput)))
        std::cout.write(text.data(), static_cast<std::streamsize>(text.size()));
    if (descriptor == (singleFile | standardError) ||
        ((descriptor & singleFile) == 0 && (descriptor & standardError)))
        std::cerr.write(text.data(), static_cast<std::streamsize>(text.size()));
    for (const auto& [fd, file] : files_) {
        const bool selected = descriptor == fd ||
            ((descriptor & singleFile) == 0 && (fd & singleFile) == 0 && (descriptor & fd));
        if (selected && std::fwrite(text.data(), 1, text.size(), file) != text.size())
            throw std::runtime_error("GRHSIM cannot write task file");
    }
}

} // namespace grh_runtime

#if GRHSIM_SIM_THREADS > 1
namespace grh_runtime {

namespace {
#if defined(__linux__)
std::string readSysfsLine(const std::filesystem::path& path)
{
    std::ifstream file(path);
    std::string line;
    if (!std::getline(file, line)) return {};
    return line;
}

std::vector<int> cpuMembers(const std::filesystem::path& path, int cpu, const std::vector<int>& allowed)
{
    const auto line = readSysfsLine(path);
    const auto* cursor = line.data();
    const auto* end = cursor + line.size();
    std::vector<int> members;
    while (cursor < end) {
        unsigned first = 0;
        const auto low = std::from_chars(cursor, end, first);
        if (low.ec != std::errc{}) return {};
        cursor = low.ptr;
        unsigned last = first;
        if (cursor != end && *cursor == '-') {
            const auto high = std::from_chars(cursor + 1, end, last);
            if (high.ec != std::errc{} || last < first) return {};
            cursor = high.ptr;
        }
        for (const auto index : allowed)
            if (first <= static_cast<unsigned>(index) && static_cast<unsigned>(index) <= last)
                members.push_back(index);
        if (cursor == end) break;
        if (*cursor++ != ',' || cursor == end) return {};
    }
    std::sort(members.begin(), members.end());
    members.erase(std::unique(members.begin(), members.end()), members.end());
    if (!std::binary_search(members.begin(), members.end(), cpu)) return {};
    return members;
}

std::vector<int> sharedL3(const std::filesystem::path& root, int cpu, const std::vector<int>& allowed)
{
    std::error_code error;
    std::filesystem::directory_iterator entry(root / "cache", error);
    std::filesystem::path cache;
    for (; !error && entry != std::filesystem::directory_iterator{}; entry.increment(error)) {
        const auto& path = entry->path();
        const auto name = path.filename().string();
        if (!name.starts_with("index") || name.size() == 5 || name.find_first_not_of("0123456789", 5) != name.npos)
            continue;
        const auto level = readSysfsLine(path / "level");
        if (level.empty()) return {};
        if (level != "3") continue;
        const auto type = readSysfsLine(path / "type");
        if (type.empty()) return {};
        if (type != "Unified") continue;
        if (!cache.empty()) return {};
        cache = path;
    }
    if (error || cache.empty()) return {};
    return cpuMembers(cache / "shared_cpu_list", cpu, allowed);
}

bool selectCores(std::vector<int>& cpus, unsigned count)
{
    constexpr unsigned width = GRHSIM_SIM_GROUP_CORES;
    std::vector<std::vector<int>> cores(CPU_SETSIZE), caches(CPU_SETSIZE);
    for (const int cpu : cpus) {
        const std::filesystem::path root("/sys/devices/system/cpu/cpu" + std::to_string(cpu));
        cores[cpu] = cpuMembers(root / "topology/thread_siblings_list", cpu, cpus);
        caches[cpu] = sharedL3(root, cpu, cpus);
    }
    const auto consistent = [](const auto& mapping, int cpu) {
        const auto& members = mapping[cpu];
        return !members.empty() && std::all_of(members.begin(), members.end(),
            [&](int member) { return mapping[member] == members; });
    };
    bool verified = count == GRHSIM_SIM_THREADS && GRHSIM_SIM_GROUPS <= 64;
    std::map<int, std::vector<int>> buckets;
    for (const int cpu : cpus) {
        const auto& core = cores[cpu];
        const auto& cache = caches[cpu];
        const bool knownCore = consistent(cores, cpu);
        const bool knownCache = consistent(caches, cpu);
        if (!knownCore || !knownCache || !std::includes(cache.begin(), cache.end(), core.begin(), core.end()))
            verified = false;
        if (!knownCore || cpu == core.front()) buckets[knownCache ? cache.front() : cpu].push_back(cpu);
    }
    std::vector<int> selected;
    for (const auto& [key, bucket] : buckets)
        if (bucket.size() >= width && selected.size() + width <= count)
            selected.insert(selected.end(), bucket.begin(), bucket.begin() + width);
    verified = verified && selected.size() == count;
    const auto append = [&](const auto& list) {
        for (int cpu : list)
            if (selected.size() < count && std::find(selected.begin(), selected.end(), cpu) == selected.end())
                selected.push_back(cpu);
    };
    for (const auto& [key, bucket] : buckets) append(bucket);
    append(cpus);
    cpus.swap(selected);
    return verified;
}
#endif

} // namespace

ThreadPool::ThreadPool(std::uint32_t n, const ScheduleOptions& options)
    : options_(options), progress_(n)
{
    start();
}

void ThreadPool::start()
{
    if (!workers_.empty()) throw std::logic_error("GRHSIM workers already running");
    const auto n = static_cast<std::uint32_t>(progress_.size());
    epoch_ = 0;
    ++generation_;
    anyParked_.store(0U, std::memory_order_relaxed);
    for (auto& line : progress_) {
        line.step.store(0, std::memory_order_relaxed);
        line.mask = 0;
        line.again = false;
        line.error = {};
    }
    for (auto& line : prefixes_) line.stamp.store(0, std::memory_order_relaxed);
    groupSize_ = 0;
    spins_ = 200000;
    std::vector<int> cpus;
    bool verified = false;
#if defined(__linux__)
    caller_ = pthread_self();
    if (sched_getaffinity(0, sizeof(original_), &original_) == 0) {
        if (static_cast<unsigned>(CPU_COUNT(&original_)) < n) spins_ = 64;
        else if (options_.pin)
            for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu)
                if (CPU_ISSET(cpu, &original_)) cpus.push_back(cpu);
        if (!cpus.empty()) verified = selectCores(cpus, n);
    }
#endif
    topology_ = {};
    topology_.threadCcd.assign(n, 0);
    if (n == GRHSIM_SIM_THREADS && GRHSIM_SIM_GROUPS <= 64) {
        topology_.ccdCount = GRHSIM_SIM_GROUPS;
        for (std::uint32_t lane = 0; lane < n; ++lane)
            topology_.threadCcd[lane] = lane / GRHSIM_SIM_GROUP_CORES;
    }
    topology_.ccdMembers.assign(topology_.ccdCount, {});
    topology_.ccdLeader.assign(topology_.ccdCount, UINT32_MAX);
    for (std::uint32_t t = 0; t < n; ++t) {
        const auto c = topology_.threadCcd[t];
        if (topology_.ccdLeader[c] == UINT32_MAX) topology_.ccdLeader[c] = t;
        topology_.ccdMembers[c].push_back(t);
    }
    ccdCmd_ = std::make_unique<CcdCommand[]>(topology_.ccdCount);
    ccdSibCmd_ = std::make_unique<CcdCommand[]>(topology_.ccdCount);
    ccdPark_ = std::make_unique<CcdParking[]>(topology_.ccdCount);
    ccdResult_ = std::make_unique<CcdResult[]>(topology_.ccdCount);
    ccdLocalJoin_ = std::make_unique<CcdLocalJoin[]>(topology_.ccdCount);
    globalHierJoin_.rem.store(topology_.ccdCount, std::memory_order_relaxed);
    globalHierJoin_.flags.store(0U, std::memory_order_relaxed);
    globalDoneSeq_.store(0ULL, std::memory_order_relaxed);
    lastHierErrSeq_.store(0ULL, std::memory_order_relaxed);
    inFlightFastSeq_ = 0ULL;
    inFlightDoneCcds_ = 0ULL;
    hierAsyncAllowExit_ = false;
    if (aliveToken_) aliveToken_->store(true, std::memory_order_release);
    globalCmd_.command.store(0, std::memory_order_relaxed);
    fastBinding_.joinOoo = options_.joinOoo;
    fastBinding_.splitDispatch = options_.dispatch == ScheduleOptions::Dispatch::Split;
    fastBinding_.globalDispatch = options_.dispatch == ScheduleOptions::Dispatch::Global && topology_.ccdCount == 1;
    fastBinding_.workerBareSpins = options_.workerBareSpins;
#if GRHSIM_ENABLE_SPARSE_COMMIT
    sparseInlineMaxLanes_ = std::min(options_.sparseInlineMaxLanes, 64U);
#endif
    try {
        for (std::uint32_t t = 1; t < n; ++t)
            workers_.emplace_back([this, t] { worker(t); });
    } catch (...) {
        stop();
        throw;
    }
#if defined(__linux__)
    for (std::uint32_t t = 0; t < cpus.size(); ++t) {
        cpu_set_t mask;
        CPU_ZERO(&mask);
        CPU_SET(cpus[t], &mask);
        const auto thread = t ? workers_[t - 1].native_handle() : caller_;
        const int status = pthread_setaffinity_np(thread, sizeof(mask), &mask);
        if (status) {
            cpus[t] = -1;
            verified = false;
        }
        if (!t) pinned_ = status == 0;
    }
#endif
    topology_.valid = verified;
    if (verified && topology_.ccdCount > 1 && options_.locality)
        groupSize_ = GRHSIM_SIM_GROUP_CORES;
    if (options_.topologyDebug) {
        std::ostringstream report;
        report << "grhsim: layout=" << GRHSIM_SIM_GROUPS << 'x' << GRHSIM_SIM_GROUP_CORES
               << " verified=" << verified << " locality_width=" << groupSize_ << " lane_cpus=";
        if (cpus.empty()) report << (!options_.pin ? "disabled" : "unavailable");
        for (std::size_t lane = 0; lane < cpus.size(); ++lane)
            report << (lane ? "," : "") << cpus[lane];
        std::fprintf(stderr, "%s\n", report.str().c_str());
    }
}

ThreadPool::~ThreadPool()
{
    stop();
}

void ThreadPool::stop()
{
    if (!workers_.empty()) {
        try { quiesceHierFast(); } catch (...) {}
        dispatch(0, allCcdMask());
        for (auto& thread : workers_) thread.join();
        workers_.clear();
    }
    if (aliveToken_) aliveToken_->store(false, std::memory_order_release);
#if defined(__linux__)
    if (pinned_ && pthread_equal(caller_, pthread_self()))
        pthread_setaffinity_np(caller_, sizeof(original_), &original_);
    pinned_ = false;
#endif
}

void ThreadPool::wakeParkedCcds(std::uint64_t activeCcdMask) const
{
    const auto mask = activeCcdMask & allCcdMask();
    for (std::uint32_t c = 0; c < topology_.ccdCount; ++c) {
        if (!(mask & (UINT64_C(1) << c))) continue;
        std::lock_guard lock(ccdPark_[c].mutex);
        if (ccdPark_[c].parked.load(std::memory_order_relaxed))
            ccdPark_[c].wake.notify_all();
    }
}

std::uint64_t ThreadPool::dispatch(std::uint32_t mode, std::uint64_t activeCcdMask)
{
    // A prefix can be unused across several schedules, even over wrap.
    if (static_cast<std::uint32_t>(epoch_) == UINT32_MAX) {
        for (auto& line : prefixes_) line.stamp.store(0, std::memory_order_relaxed);
        ++epoch_; // Skip low-32 == 0 so zeroed prefix stamps can never match.
    }
    const auto seq = ++epoch_;
    const auto cmd = (seq << 8) | mode;
    const auto mask = (mode ? (activeCcdMask & allCcdMask()) : allCcdMask());
    const auto ccd0 = topology_.threadCcd[0];
    // Loop 1: under 2-level splitDispatch, wake local CCD-0 siblings FIRST (~40 ticks inside
    // shared L3) before issuing the remote-CCD leader stores (1 remote sharer per CCD!).
    if (fastBinding_.globalDispatch) {
        globalCmd_.command.store(cmd, std::memory_order_release);
    } else if (fastBinding_.splitDispatch) {
        if (mask & (UINT64_C(1) << ccd0)) {
            ccdSibCmd_[ccd0].command.store(cmd, std::memory_order_release);
            if (!mode) ccdCmd_[ccd0].command.store(cmd, std::memory_order_release);
        }
        for (std::uint32_t c = 0; c < topology_.ccdCount; ++c) {
            if (c == ccd0 || !(mask & (UINT64_C(1) << c))) continue;
            ccdCmd_[c].command.store(cmd, std::memory_order_release);
            if (!mode) ccdSibCmd_[c].command.store(cmd, std::memory_order_release);
        }
    } else {
        for (std::uint32_t c = 0; c < topology_.ccdCount; ++c) {
            if (c == ccd0 || !(mask & (UINT64_C(1) << c))) continue;
            ccdCmd_[c].command.store(cmd, std::memory_order_release);
        }
        if (mask & (UINT64_C(1) << ccd0))
            ccdCmd_[ccd0].command.store(cmd, std::memory_order_release);
    }
    // Single stack-local seq_cst fence AFTER pipelining all command stores guarantees
    // formal Dekker visibility against anyParked_.fetch_add(1, seq_cst) with 0 cross-CCD XCHGs!
    std::atomic_thread_fence(std::memory_order_seq_cst);
    // Loop 2: notify any parked workers (skip CcdParking scan when anyParked_ == 0!).
    if (__builtin_expect(!mode || anyParked_.load(std::memory_order_seq_cst) != 0U, 0)) {
        for (std::uint32_t c = 0; c < topology_.ccdCount; ++c) {
            if (!(mask & (UINT64_C(1) << c))) continue;
            if (__builtin_expect(!mode || ccdPark_[c].parked.load(std::memory_order_seq_cst) != 0U, 0)) {
                std::lock_guard lock(ccdPark_[c].mutex);
                ccdPark_[c].wake.notify_all();
            }
        }
    }
    return seq;
}

void ThreadPool::waitLaneDone(std::uint32_t t, std::uint64_t seq) const
{
    const auto goal = (seq << 32) | DONE;
#if !GRHSIM_TSAN
    for (unsigned bare = 0; bare < 64U; ++bare) {
        if (progress_[t].step.load(std::memory_order_relaxed) == goal) {
            (void)progress_[t].step.load(std::memory_order_acquire);
            return;
        }
    }
#endif
    const auto wakeMask = UINT64_C(1) << topology_.threadCcd[t];
    waitUntil([&] { return progress_[t].step.load(std::memory_order_relaxed) == goal; }, wakeMask);
    (void)progress_[t].step.load(std::memory_order_acquire);
}

void ThreadPool::waitCcdDone(std::uint32_t ccd, std::uint64_t seq) const
{
#if !GRHSIM_TSAN
    for (unsigned bare = 0; bare < 64U; ++bare) {
        if ((ccdResult_[ccd].doneSeq.load(std::memory_order_relaxed) >> 2) == seq) {
            (void)ccdResult_[ccd].doneSeq.load(std::memory_order_acquire);
            return;
        }
    }
#endif
    const auto wakeMask = UINT64_C(1) << ccd;
    waitUntil([&] { return (ccdResult_[ccd].doneSeq.load(std::memory_order_relaxed) >> 2) == seq; }, wakeMask);
    (void)ccdResult_[ccd].doneSeq.load(std::memory_order_acquire);
}

void ThreadPool::waitCcdDoneAtLeast(std::uint32_t ccd, std::uint64_t targetSeq) const
{
#if !GRHSIM_TSAN
    for (unsigned bare = 0; bare < 64U; ++bare) {
        if ((ccdResult_[ccd].doneSeq.load(std::memory_order_relaxed) >> 2) >= targetSeq) {
            (void)ccdResult_[ccd].doneSeq.load(std::memory_order_acquire);
            return;
        }
    }
#endif
    const auto wakeMask = UINT64_C(1) << ccd;
    waitUntil([&] { return (ccdResult_[ccd].doneSeq.load(std::memory_order_relaxed) >> 2) >= targetSeq; }, wakeMask);
    (void)ccdResult_[ccd].doneSeq.load(std::memory_order_acquire);
}

void ThreadPool::waitHierFastSeqDone(std::uint64_t targetSeq, unsigned bareSpins) const noexcept
{
    if (topology_.ccdCount <= 1U || targetSeq == 0ULL) return;
    if ((globalDoneSeq_.load(std::memory_order_acquire) >> 2) >= targetSeq) return;
    unsigned spins = 0;
    unsigned wakeSpins = 0;
    const unsigned yieldLimit = std::max(spins_, 4096U);
    while ((globalDoneSeq_.load(std::memory_order_relaxed) >> 2) < targetSeq) {
        if (++wakeSpins == 4096U) {
            wakeParkedCcds(allCcdMask());
            wakeSpins = 0;
        }
#if !GRHSIM_TSAN
        if (spins < bareSpins) {
            ++spins;
        } else if (spins < yieldLimit) {
            ++spins;
            pause();
        } else {
            std::this_thread::yield();
        }
#else
        (void)bareSpins;
        if (++spins < yieldLimit) pause();
        else std::this_thread::yield();
#endif
    }
    (void)globalDoneSeq_.load(std::memory_order_acquire);
}

std::uint64_t ThreadPool::waitGlobalDoneWord(std::uint64_t targetSeq, unsigned bareSpins) const
{
    const auto fastWord = globalDoneSeq_.load(std::memory_order_acquire);
    if ((fastWord >> 2) >= targetSeq) return fastWord;
    waitHierFastSeqDone(targetSeq, bareSpins);
    return globalDoneSeq_.load(std::memory_order_acquire);
}

[[noreturn]] void ThreadPool::rethrowHierSeqError(std::uint64_t targetSeq) const
{
    std::uint32_t firstErr = UINT32_MAX;
    std::exception_ptr errPtr{};
    for (std::uint32_t c = 0; c < topology_.ccdCount; ++c) {
        const auto cw = ccdResult_[c].doneSeq.load(std::memory_order_acquire);
        if ((cw >> 2) == targetSeq && (cw & 2ULL) != 0ULL) {
            if (ccdResult_[c].firstError && ccdResult_[c].firstErrorLane < firstErr) {
                firstErr = ccdResult_[c].firstErrorLane;
                errPtr = ccdResult_[c].firstError;
            }
        }
    }
    if (!errPtr) {
        for (std::uint32_t c = 0; c < topology_.ccdCount; ++c) {
            if (ccdResult_[c].firstError && ccdResult_[c].firstErrorLane < firstErr) {
                firstErr = ccdResult_[c].firstErrorLane;
                errPtr = ccdResult_[c].firstError;
            }
        }
    }
    if (errPtr) std::rethrow_exception(errPtr);
    throw std::runtime_error("GRHSIM HierFast worker exception lost");
}

void ThreadPool::waitHierFastCcds(std::uint64_t reqCcdMask) const
{
    if (inFlightFastSeq_ == 0ULL) return;
    if (topology_.ccdCount <= 1U) {
        quiesceHierFast();
        return;
    }
    const auto target = inFlightFastSeq_;
    const auto doneWord = globalDoneSeq_.load(std::memory_order_acquire);
    if ((doneWord >> 2) >= target) {
        inFlightFastSeq_ = 0ULL;
        inFlightDoneCcds_ = 0ULL;
        if (__builtin_expect(lastHierErrSeq_.load(std::memory_order_acquire) == target, 0))
            rethrowHierSeqError(target);
        return;
    }
    std::uint64_t need = (reqCcdMask & allCcdMask()) & ~inFlightDoneCcds_;
    while (need) {
        const auto c = static_cast<std::uint32_t>(std::countr_zero(need));
        need &= need - 1ULL;
        waitCcdDoneAtLeast(c, target);
        const auto cw = ccdResult_[c].doneSeq.load(std::memory_order_acquire);
        inFlightDoneCcds_ |= (UINT64_C(1) << c);
        if (__builtin_expect((cw >> 2) == target && (cw & 2ULL) != 0ULL, 0)) {
            quiesceHierFast();
            return;
        }
    }
    if (inFlightDoneCcds_ == allCcdMask()) {
        quiesceHierFast();
    }
}

void ThreadPool::quiesceHierFast() const
{
    if (inFlightFastSeq_ == 0ULL) return;
    const auto target = inFlightFastSeq_;
    if (topology_.ccdCount > 1U) {
        (void)waitGlobalDoneWord(target);
    }
    inFlightFastSeq_ = 0ULL;
    inFlightDoneCcds_ = 0ULL;
    if (__builtin_expect(lastHierErrSeq_.load(std::memory_order_acquire) == target, 0))
        rethrowHierSeqError(target);
}

void ThreadPool::invokeAndArrive(std::uint32_t t, std::uint64_t seq)
{
    auto& line = progress_[t];
    line.again = false;
#if GRHSIM_ENABLE_SPARSE_COMMIT
    line.commitDirty = false;
#endif
    if (__builtin_expect(static_cast<bool>(line.error), 0)) line.error = {};
    try {
        line.again = fn_(self_, t);
    } catch (...) {
        line.error = std::current_exception();
        line.again = false;
    }
    line.step.store((seq << 32) | DONE, std::memory_order_release);
    if (topology_.ccdCount <= 1) return;
    const auto c = topology_.threadCcd[t];
    if (topology_.ccdLeader[c] != t) return;
    // Per-CCD leader joins only its <= 7 local-L3 siblings, then publishes 1 line.
    bool ccdAgain = line.again;
#if GRHSIM_ENABLE_SPARSE_COMMIT
    std::uint64_t ccdDirtyLanes = (line.commitDirty && t < 64U) ? (UINT64_C(1) << t) : UINT64_C(0);
#endif
    std::uint32_t firstErr = line.error ? t : UINT32_MAX;
    for (auto m : topology_.ccdMembers[c]) {
        if (m == t) continue;
        waitLaneDone(m, seq);
        ccdAgain |= progress_[m].again;
#if GRHSIM_ENABLE_SPARSE_COMMIT
        if (progress_[m].commitDirty && m < 64U) ccdDirtyLanes |= (UINT64_C(1) << m);
#endif
        if (progress_[m].error && m < firstErr) firstErr = m;
    }
    ccdResult_[c].again = ccdAgain;
#if GRHSIM_ENABLE_SPARSE_COMMIT
    ccdResult_[c].dirtyLaneMask = ccdDirtyLanes;
#endif
    ccdResult_[c].firstErrorLane = firstErr;
    if (t != 0) {
        const auto packed = (seq << 2) | (ccdAgain ? 1ULL : 0ULL) | (firstErr != UINT32_MAX ? 2ULL : 0ULL);
        ccdResult_[c].doneSeq.store(packed, std::memory_order_release);
    }
}

void ThreadPool::invokeHierFastAndArrive(std::uint32_t t, std::uint64_t seq, std::uint8_t flags)
{
    const auto c = topology_.threadCcd[t];
    if (topology_.ccdCount > 1U && (flags & kCmdHierPrevAsync) != 0U) {
        const auto prevSeq = seq - 1ULL;
        if ((ccdResult_[c].doneSeq.load(std::memory_order_acquire) >> 2) < prevSeq) {
            waitCcdDoneAtLeast(c, prevSeq);
        }
    }
    auto& line = progress_[t];
    if (__builtin_expect(static_cast<bool>(line.error), 0)) line.error = {};
    bool res = false;
    bool hasErr = false;
    try {
        res = fastBinding_.hierFastFn(fastBinding_.hierFastDesc, t, seq, flags);
    } catch (...) {
        line.error = std::current_exception();
        res = false;
        hasErr = true;
    }
    if (topology_.ccdCount <= 1U) {
        const auto doneWord = (seq << 32) | kHierDoneBase | (res ? kHierDoneAgain : 0U) | (hasErr ? kHierDoneErr : 0U);
        line.step.store(doneWord, std::memory_order_release);
        return;
    }
    if ((flags & kCmdHierPrevAsync) != 0U) {
        waitHierFastSeqDone(seq - 1ULL, 64U);
    }
    // W15B: 1-hop CcdLocalJoin — the actual last-finishing lane of CCD c directly publishes
    // ccdResult_[c].doneSeq and decrements globalHierJoin_.rem -> globalDoneSeq_!
    if (__builtin_expect(res || hasErr, 0)) {
        ccdLocalJoin_[c].flags.fetch_or((res ? 1U : 0U) | (hasErr ? 2U : 0U), std::memory_order_relaxed);
    }
    const auto memberCount = static_cast<std::uint32_t>(topology_.ccdMembers[c].size());
    if (ccdLocalJoin_[c].arrived.fetch_add(1U, std::memory_order_acq_rel) + 1U != memberCount) {
        return;
    }
    const auto f = ccdLocalJoin_[c].flags.exchange(0U, std::memory_order_relaxed);
    ccdLocalJoin_[c].arrived.store(0U, std::memory_order_relaxed);
    if (__builtin_expect((f & 2U) != 0U, 0)) {
        std::uint32_t firstErr = UINT32_MAX;
        for (const auto m : topology_.ccdMembers[c]) {
            if (progress_[m].error && m < firstErr) firstErr = m;
        }
        ccdResult_[c].firstErrorLane = firstErr;
        ccdResult_[c].firstError = (firstErr != UINT32_MAX) ? progress_[firstErr].error : std::exception_ptr{};
        lastHierErrSeq_.store(seq, std::memory_order_release);
    }
    if (__builtin_expect((f & 3U) != 0U, 0)) {
        globalHierJoin_.flags.fetch_or(f & 3U, std::memory_order_relaxed);
    }
    ccdResult_[c].doneSeq.store((seq << 2) | static_cast<std::uint64_t>(f & 3U), std::memory_order_release);
    if (globalHierJoin_.rem.fetch_sub(1U, std::memory_order_acq_rel) == 1U) {
        const auto gf = globalHierJoin_.flags.exchange(0U, std::memory_order_relaxed);
        globalHierJoin_.rem.store(topology_.ccdCount, std::memory_order_relaxed);
        globalDoneSeq_.store((seq << 2) | static_cast<std::uint64_t>(gf & 3U), std::memory_order_release);
    }
}

bool ThreadPool::runHierFast(std::uint8_t flags, std::uint8_t asyncMode)
{
    std::uint8_t execFlags = static_cast<std::uint8_t>(flags & 0x17U);
    std::uint64_t pendingPrevSeq = 0ULL;
    if (inFlightFastSeq_ != 0ULL) {
        if (topology_.ccdCount <= 1U || asyncMode < 2U ||
            static_cast<std::uint32_t>(epoch_) == UINT32_MAX) {
            quiesceHierFast();
        } else {
            const auto prev = inFlightFastSeq_;
            const auto doneWord = globalDoneSeq_.load(std::memory_order_acquire);
            if ((doneWord >> 2) >= prev) {
                inFlightFastSeq_ = 0ULL;
                inFlightDoneCcds_ = 0ULL;
                if (__builtin_expect(lastHierErrSeq_.load(std::memory_order_acquire) == prev, 0))
                    rethrowHierSeqError(prev);
            } else if (__builtin_expect(lastHierErrSeq_.load(std::memory_order_acquire) == prev, 0)) {
                quiesceHierFast();
            } else {
                execFlags |= kCmdHierPrevAsync;
                pendingPrevSeq = prev;
            }
        }
    }
    hierAsyncAllowExit_ = false;
    const auto mask = allCcdMask();
    const auto seq = dispatch(static_cast<std::uint32_t>(kCmdHierFast | execFlags), mask);
    invokeHierFastAndArrive(0, seq, execFlags);
    if (pendingPrevSeq != 0ULL) {
        (void)waitGlobalDoneWord(pendingPrevSeq);
        inFlightFastSeq_ = 0ULL;
        inFlightDoneCcds_ = 0ULL;
        if (__builtin_expect(lastHierErrSeq_.load(std::memory_order_acquire) == pendingPrevSeq, 0)) {
            if (topology_.ccdCount > 1U) (void)waitGlobalDoneWord(seq);
            rethrowHierSeqError(pendingPrevSeq);
        }
    }
    const auto ccd0 = topology_.threadCcd[0];
    if (topology_.ccdCount <= 1U) {
        bool again = false;
        std::uint32_t firstErr = UINT32_MAX;
        const auto seqLo = seq & UINT64_C(0xffffffff);
        const auto matchHierDone = [seqLo](std::uint64_t raw) noexcept {
            return (raw >> 32) == seqLo && (static_cast<std::uint32_t>(raw) & ~3U) == kHierDoneBase;
        };
        const auto raw0 = progress_[0].step.load(std::memory_order_relaxed);
        again = (raw0 & kHierDoneAgain) != 0ULL;
        if (__builtin_expect((raw0 & kHierDoneErr) != 0ULL, 0)) firstErr = 0;
        for (std::uint32_t t = 1; t < progress_.size(); ++t) {
            std::uint64_t acq = 0;
            const auto wakeMask = UINT64_C(1) << topology_.threadCcd[t];
#if !GRHSIM_TSAN
            bool hit = false;
            for (unsigned bare = 0; bare < 64U; ++bare) {
                if (matchHierDone(progress_[t].step.load(std::memory_order_relaxed))) {
                    acq = progress_[t].step.load(std::memory_order_acquire);
                    hit = true;
                    break;
                }
            }
            if (!hit)
#endif
            {
                waitUntil([&] { return matchHierDone(progress_[t].step.load(std::memory_order_relaxed)); }, wakeMask);
                acq = progress_[t].step.load(std::memory_order_acquire);
            }
            again |= (acq & kHierDoneAgain) != 0ULL;
            if (__builtin_expect((acq & kHierDoneErr) != 0ULL, 0)) {
                if (t < firstErr) firstErr = t;
            }
        }
        if (firstErr != UINT32_MAX) std::rethrow_exception(progress_[firstErr].error);
        return again;
    }
    if (asyncMode >= 1U && hierAsyncAllowExit_) {
        // All P2 results were acquired before the leader allowed overlap.
        // The sparse guard joins each required CCD, including the leader's
        // CCD. The next dispatch joins local receivers before reading them.
        if (asyncMode >= 3U && !progress_[0].error) {
            inFlightFastSeq_ = seq;
            inFlightDoneCcds_ = 0ULL;
            return false;
        }
        waitCcdDoneAtLeast(ccd0, seq);
        const auto ccd0Word = ccdResult_[ccd0].doneSeq.load(std::memory_order_acquire);
        if (__builtin_expect((ccd0Word >> 2) == seq && (ccd0Word & 3ULL) == 0ULL, 1)) {
            inFlightFastSeq_ = seq;
            inFlightDoneCcds_ = (UINT64_C(1) << ccd0);
            return false;
        }
    }
    const auto doneWord = waitGlobalDoneWord(seq);
    if (__builtin_expect((doneWord & 2ULL) != 0ULL || lastHierErrSeq_.load(std::memory_order_acquire) == seq, 0))
        rethrowHierSeqError(seq);
    return (doneWord & 1ULL) != 0ULL;
}

void ThreadPool::worker(std::uint32_t t)
{
    auto idleSpins = spins_;
#if GRHSIM_TSAN
    // Instrumented loads of the same command word serialize in the
    // sanitizer. Park idle workers early, keeping every acquire visible.
    idleSpins = 64;
#endif
    const auto ccd = topology_.threadCcd[t];
    const bool useSplit = fastBinding_.splitDispatch;
    const bool useGlobal = fastBinding_.globalDispatch;
    const unsigned bareSpinLimit = fastBinding_.workerBareSpins;
    const bool isLeader = (topology_.ccdLeader[ccd] == t);
    auto& cmdAtom = useGlobal ? globalCmd_.command
                              : ((useSplit && !isLeader) ? ccdSibCmd_[ccd].command : ccdCmd_[ccd].command);
    auto& park = ccdPark_[ccd];
    std::uint64_t seen = 0;
    for (;;) {
        auto cmd = cmdAtom.load(std::memory_order_relaxed);
        for (unsigned spin = 0; cmd == seen && spin < idleSpins; ++spin) {
#if !GRHSIM_TSAN
            if (spin >= bareSpinLimit) pause();
#else
            (void)bareSpinLimit;
            pause();
#endif
            cmd = cmdAtom.load(std::memory_order_relaxed);
        }
        if (cmd != seen) {
            cmd = cmdAtom.load(std::memory_order_acquire);
        } else {
            std::unique_lock lock(park.mutex);
            park.parked.fetch_add(1, std::memory_order_seq_cst);
            anyParked_.fetch_add(1, std::memory_order_seq_cst);
            park.wake.wait(lock, [&] {
                cmd = cmdAtom.load(std::memory_order_seq_cst);
                return cmd != seen;
            });
            anyParked_.fetch_sub(1, std::memory_order_relaxed);
            park.parked.fetch_sub(1, std::memory_order_relaxed);
        }
        if (useSplit && isLeader) {
            ccdSibCmd_[ccd].command.store(cmd, std::memory_order_seq_cst);
            if (__builtin_expect(park.parked.load(std::memory_order_seq_cst) != 0U, 0)) {
                std::lock_guard lock(park.mutex);
                park.wake.notify_all();
            }
        }
        const auto mode = static_cast<std::uint8_t>(cmd & 255U);
        if (!mode) return;
        seen = cmd;
        if (mode & kCmdHierFast)
            invokeHierFastAndArrive(t, cmd >> 8, static_cast<std::uint8_t>(mode & kCmdHierFlagsMask));
        else
            invokeAndArrive(t, cmd >> 8);
    }
}

bool ThreadPool::run(std::uint32_t mode, FnPtr fn, void* self, std::uint64_t activeCcdMask)
{
    quiesceHierFast();
    const auto mask = (activeCcdMask & allCcdMask()) | (UINT64_C(1) << topology_.threadCcd[0]);
    fn_ = fn;
    self_ = self;
    const auto seq = dispatch(mode, mask);
    invokeAndArrive(0, seq);
    const auto ccd0 = topology_.threadCcd[0];
    if (topology_.ccdCount <= 1) {
        for (std::uint32_t t = 1; t < progress_.size(); ++t) waitLaneDone(t, seq);
    } else {
        for (std::uint32_t c = 0; c < topology_.ccdCount; ++c) {
            if (c == ccd0 || !(mask & (UINT64_C(1) << c))) continue;
            waitCcdDone(c, seq);
        }
    }
    if (inSession_) (void)seq;
    bool again = false;
    std::uint32_t firstErr = UINT32_MAX;
    if (topology_.ccdCount <= 1) {
        for (std::uint32_t t = 0; t < progress_.size(); ++t) {
            again |= progress_[t].again;
            if (progress_[t].error && t < firstErr) firstErr = t;
        }
    } else {
        again = ccdResult_[ccd0].again;
        firstErr = ccdResult_[ccd0].firstErrorLane;
        for (std::uint32_t c = 0; c < topology_.ccdCount; ++c) {
            if (c == ccd0 || !(mask & (UINT64_C(1) << c))) continue;
            again |= ccdResult_[c].again;
            if (ccdResult_[c].firstErrorLane < firstErr) firstErr = ccdResult_[c].firstErrorLane;
        }
    }
    if (firstErr != UINT32_MAX) std::rethrow_exception(progress_[firstErr].error);
    return again;
}

ThreadPool::FusedResult ThreadPool::runFused(std::uint32_t mode,
                                             FnPtr fn1, void* self1, std::uint64_t activeCcdMask1,
                                             FnPtr fn2, void* self2, std::uint64_t activeCcdMask2,
                                             bool (*shouldRun2)(void*), void* shouldCtx,
                                             CommitDecision (*decide2)(void*, std::uint64_t))
{
    quiesceHierFast();
    const auto ccd0 = topology_.threadCcd[0];
    const auto rootBit = UINT64_C(1) << ccd0;
    const auto mask1 = (activeCcdMask1 & allCcdMask()) | rootBit;
    fn_ = fn1;
    self_ = self1;
    const auto seq = dispatch(mode, mask1);
    invokeAndArrive(0, seq);
    if (topology_.ccdCount <= 1) {
        for (std::uint32_t t = 1; t < progress_.size(); ++t) waitLaneDone(t, seq);
    } else {
        for (std::uint32_t c = 0; c < topology_.ccdCount; ++c) {
            if (c == ccd0 || !(mask1 & (UINT64_C(1) << c))) continue;
            waitCcdDone(c, seq);
        }
    }
    if (inSession_) (void)seq;
    bool again1 = false;
    std::uint32_t firstErr1 = UINT32_MAX;
#if GRHSIM_ENABLE_SPARSE_COMMIT
    std::uint64_t dirtyCcdMask = 0;
    std::uint64_t dirtyLaneMask = 0;
#endif
    if (topology_.ccdCount <= 1) {
        for (std::uint32_t t = 0; t < progress_.size(); ++t) {
            again1 |= progress_[t].again;
#if GRHSIM_ENABLE_SPARSE_COMMIT
            if (progress_[t].commitDirty) {
                dirtyCcdMask |= rootBit;
                if (t < 64U) dirtyLaneMask |= (UINT64_C(1) << t);
            }
#endif
            if (progress_[t].error && t < firstErr1) firstErr1 = t;
        }
    } else {
        again1 = ccdResult_[ccd0].again;
        firstErr1 = ccdResult_[ccd0].firstErrorLane;
#if GRHSIM_ENABLE_SPARSE_COMMIT
        if (const auto dm0 = ccdResult_[ccd0].dirtyLaneMask) {
            dirtyCcdMask |= rootBit;
            dirtyLaneMask |= dm0;
        }
#endif
        for (std::uint32_t c = 0; c < topology_.ccdCount; ++c) {
            if (c == ccd0 || !(mask1 & (UINT64_C(1) << c))) continue;
            again1 |= ccdResult_[c].again;
#if GRHSIM_ENABLE_SPARSE_COMMIT
            if (const auto dm = ccdResult_[c].dirtyLaneMask) {
                dirtyCcdMask |= UINT64_C(1) << c;
                dirtyLaneMask |= dm;
            }
#endif
            if (ccdResult_[c].firstErrorLane < firstErr1) firstErr1 = ccdResult_[c].firstErrorLane;
        }
    }
#if GRHSIM_ENABLE_SPARSE_COMMIT
    lastDirtyLaneMask_ = dirtyLaneMask;
#endif
    const std::exception_ptr err1 = (firstErr1 != UINT32_MAX) ? progress_[firstErr1].error : nullptr;
    if (err1) std::rethrow_exception(err1);
    std::uint64_t mask2 = 0;
    std::uint64_t inlineDrainMask2 = 0;
    bool run2 = false;
    bool rootOnly2 = false;
    if (fn2) {
        if (decide2) {
#if GRHSIM_ENABLE_SPARSE_COMMIT
            const auto dec = decide2(shouldCtx, dirtyCcdMask);
#else
            const auto dec = decide2(shouldCtx, UINT64_C(0));
#endif
            if (dec.approved) {
                mask2 = dec.requiredCcdMask & allCcdMask();
                inlineDrainMask2 = dec.inlineDrainMask;
                run2 = (mask2 != 0) || (inlineDrainMask2 != 0);
                rootOnly2 = dec.rootOnlyLegal && (mask2 == rootBit);
            }
        } else if (!shouldRun2 || shouldRun2(shouldCtx)) {
            mask2 = (activeCcdMask2 & allCcdMask()) | rootBit;
            run2 = true;
        }
    }
    if (!run2)
        return {again1, false, false};
    bool again2 = false;
    if (inlineDrainMask2 != 0ULL) {
        std::uint64_t dl = inlineDrainMask2;
        while (dl) {
            const auto lane = static_cast<std::uint32_t>(__builtin_ctzll(dl));
            dl &= dl - 1ULL;
            again2 |= fn2(self2, lane);
        }
    } else if (rootOnly2) {
        again2 = fn2(self2, 0);
    } else {
        fn_ = fn2;
        self_ = self2;
        const auto seq2 = dispatch(4, mask2);
        const bool runRoot = (topology_.ccdCount <= 1) || ((mask2 & rootBit) != 0);
        if (runRoot) invokeAndArrive(0, seq2);
        std::uint32_t firstErr2 = UINT32_MAX;
        if (topology_.ccdCount <= 1) {
            for (std::uint32_t t = 1; t < progress_.size(); ++t) waitLaneDone(t, seq2);
            for (std::uint32_t t = 0; t < progress_.size(); ++t) {
                again2 |= progress_[t].again;
                if (progress_[t].error && t < firstErr2) firstErr2 = t;
            }
        } else {
            if (runRoot) {
                again2 = ccdResult_[ccd0].again;
                firstErr2 = ccdResult_[ccd0].firstErrorLane;
            }
            for (std::uint32_t c = 0; c < topology_.ccdCount; ++c) {
                if (c == ccd0 || !(mask2 & (UINT64_C(1) << c))) continue;
                waitCcdDone(c, seq2);
                again2 |= ccdResult_[c].again;
                if (ccdResult_[c].firstErrorLane < firstErr2) firstErr2 = ccdResult_[c].firstErrorLane;
            }
        }
        if (firstErr2 != UINT32_MAX) std::rethrow_exception(progress_[firstErr2].error);
    }
    return {again1, true, again2};
}

namespace {
std::uint64_t sampleTicks()
{
#if defined(__x86_64__) || defined(__i386__)
    return __rdtsc();
#else
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
#endif
}
} // namespace

template<bool Sample>
bool StateCutPlan::execute(void* ptr, std::uint32_t t)
{
    auto& ctx = *static_cast<Context*>(ptr);
    auto& plan = ctx.plan;
    std::uint8_t ran[limit];
    unsigned count = 0;
    bool again = false;
    const auto eval = [&](unsigned s) {
        const auto boxes = ctx.slices[s].boxes;
        if (!boxes) return;
        ran[count++] = s;
        const auto start = Sample ? sampleTicks() : 0;
        again |= boxes(ctx.self);
        if constexpr (Sample) {
            auto& cost = plan.costs_[s].ticks;
            cost = ComputePlan::updatedCost(cost, sampleTicks() - start);
        }
    };
    eval(plan.primary_[t]);
    for (unsigned i = 0; i < groups; ++i) {
        auto& q = plan.queues_[(t / cores + i) % groups];
        while (q.cursor.load(std::memory_order_relaxed) < q.count) {
            const auto next = q.cursor.fetch_add(1, std::memory_order_relaxed);
            if (next >= q.count) break;
            eval(q.ids[next]);
        }
    }
    ctx.pool.rendezvous(t, 1);
    if (ctx.runtime.hasDeferredExit()) return false;
    std::uint64_t changed = 0;
    for (unsigned i = 0; i < count; ++i)
        again |= ctx.slices[ran[i]].commit(ctx.self, changed);
    const auto active = ctx.pool.rendezvousMask(t, 2, changed);
    if (active) {
        const auto n = ctx.slices.size();
        for (auto r = t * n / threads; r < (t + 1) * n / threads; ++r)
            ctx.slices[r].pull(ctx.self, active);
    }
    return again;
}

void StateCutPlan::schedule(unsigned n, const std::uint64_t* traffic)
{
    const auto cost = [&](unsigned s) { return costs_[s].ticks; };
    std::uint8_t order[limit];
    for (unsigned s = 0; s < n; ++s) order[s] = s;
    std::sort(order, order + n, [&](unsigned a, unsigned b) {
        return cost(a) == cost(b) ? a < b : cost(a) > cost(b);
    });
    if constexpr (groups > 1) {
        std::array<std::uint64_t, groups> load{};
        std::array<unsigned, groups> size{};
        std::uint64_t total = 0;
        for (unsigned s = 0; s < n; ++s) total += cost(s);
        const auto tolerance = total / (100 * groups);
        // Reserve one primary per core. Among similarly loaded groups,
        // prefer traffic already placed there, then the previous home.
        for (unsigned i = 0; i < n; ++i) {
            const auto s = order[i];
            unsigned best = groups;
            const auto affinity = [&](unsigned g) {
                std::uint64_t weight = 0;
                for (unsigned j = 0; j < i; ++j)
                    if (group_[order[j]] == g) weight += traffic[s * n + order[j]];
                return 2 * weight + (group_[s] == g);
            };
            for (unsigned g = 0; g < groups; ++g) {
                if (i < threads && size[g] == cores) continue;
                if (best == groups || load[g] + tolerance < load[best] ||
                    (load[g] <= load[best] + tolerance && affinity(g) > affinity(best))) best = g;
            }
            group_[s] = best;
            load[best] += cost(s);
            ++size[best];
        }
        // Refine the largest gap without taking a group's last primary.
        for (unsigned pass = 0; pass < groups; ++pass) {
            const auto hi = std::max_element(load.begin(), load.end()) - load.begin();
            const auto lo = std::min_element(load.begin(), load.end()) - load.begin();
            const auto gap = load[hi] - load[lo];
            if (gap <= 2 * tolerance) break;
            auto best = gap;
            unsigned a = n, b = n;
            for (unsigned s = 0; s < n; ++s) {
                if (group_[s] != hi) continue;
                for (unsigned r = 0; r < n + (size[hi] > cores); ++r) {
                    if (r < n && group_[r] != lo) continue;
                    const auto other = r < n ? cost(r) : 0;
                    if (cost(s) <= other) continue;
                    const auto d = 2 * (cost(s) - other);
                    const auto left = gap > d ? gap - d : d - gap;
                    if (left < best) { best = left; a = s; b = r; }
                }
            }
            if (a == n) break;
            const auto delta = cost(a) - (b < n ? cost(b) : 0);
            group_[a] = lo;
            if (b < n) group_[b] = hi;
            else { --size[hi]; ++size[lo]; }
            load[hi] -= delta;
            load[lo] += delta;
        }
    }
    // Keep the previous core when a heavy slice is still a primary.
    std::array<unsigned, groups> count{};
    std::array<bool, threads> keep{};
    std::array<bool, limit> pinned{};
    for (auto& q : queues_) q.count = 0;
    for (unsigned i = 0; i < n; ++i) {
        const auto s = order[i];
        const auto g = group_[s];
        auto& q = queues_[g];
        if (count[g]++ >= cores) {
            q.ids[q.count++] = s;
            continue;
        }
        for (auto t = g * cores; t < (g + 1) * cores; ++t)
            if (primary_[t] == s) keep[t] = pinned[s] = true;
    }
    count.fill(0);
    for (unsigned i = 0; i < n; ++i) {
        const auto s = order[i];
        const auto g = group_[s];
        if (count[g]++ >= cores || pinned[s]) continue;
        auto t = g * cores;
        while (keep[t]) ++t;
        primary_[t] = s;
        keep[t] = true;
    }
}

bool StateCutPlan::run(ThreadPool& pool, Runtime& runtime, void* self, std::span<const Slice> slices,
                       const std::uint64_t* traffic)
{
    const auto n = slices.size();
    if (!sampleTick_) {
        for (unsigned s = 0; s < n; ++s) {
            const auto g = group_[s] = s * groups / n;
            auto& q = queues_[g];
            const auto rank = s - (g * n + groups - 1) / groups;
            if (rank < cores) primary_[g * cores + rank] = s;
            else q.ids[q.count++] = s;
        }
    }
    for (auto& q : queues_) q.cursor.store(0, std::memory_order_relaxed);
    Context ctx{pool, runtime, self, *this, slices};
    if (sampleTick_++ & 63) return pool.run(1, execute<false>, &ctx);
    const bool again = pool.run(1, execute<true>, &ctx);
    schedule(n, traffic);
    return again;
}

namespace {
template<class Record>
void writeTaskCalibrationJson(const std::string& basePath, const char* planKind, std::uint32_t mode,
                              unsigned simThreads, unsigned physGroups, unsigned physCores,
                              unsigned logicalIslands, unsigned islandLanes,
                              std::uint32_t oooWindow, bool frozen, std::uint64_t invocations,
                              std::uint32_t sampledWindows, std::uint64_t schedFingerprint,
                              const std::vector<Record>& records,
                              std::span<const std::uint64_t> islandP1MaxSum = {},
                              std::uint64_t islandSamples = 0)
{
    if (basePath.empty() || records.empty()) return;
    const std::string outPath = (mode == 0U) ? basePath : (basePath + ".mode" + std::to_string(mode));
    std::FILE* f = std::fopen(outPath.c_str(), "w");
    if (!f) return;
    std::fprintf(f,
        "{\"schema\":\"grhsim-task-cal-v1\",\"plan\":\"%s\",\"mode\":%u,"
        "\"sim_threads\":%u,\"phys_groups\":%u,\"phys_cores\":%u,"
        "\"logical_islands\":%u,\"island_lanes\":%u,\"ooo_window\":%u,"
        "\"frozen\":%s,\"invocations\":%llu,\"sampled_windows\":%u,"
        "\"schedule_fingerprint\":\"0x%016llx\"",
        planKind, mode, simThreads, physGroups, physCores, logicalIslands, islandLanes,
        oooWindow, frozen ? "true" : "false",
        static_cast<unsigned long long>(invocations), sampledWindows,
        static_cast<unsigned long long>(schedFingerprint));
    if (!islandP1MaxSum.empty() && islandSamples > 0) {
        std::fprintf(f, ",\"islands\":[\n");
        for (std::size_t c = 0; c < islandP1MaxSum.size(); ++c) {
            const double meanP1 = static_cast<double>(islandP1MaxSum[c]) / static_cast<double>(islandSamples);
            std::fprintf(f, "  {\"island\":%zu,\"samples\":%llu,\"p1_max_ticks\":%llu,\"mean_p1_max\":%.3f}%s\n",
                         c, static_cast<unsigned long long>(islandSamples),
                         static_cast<unsigned long long>(islandP1MaxSum[c]), meanP1,
                         (c + 1 < islandP1MaxSum.size()) ? "," : "");
        }
        std::fprintf(f, "]");
    }
    std::fprintf(f, ",\"tasks\":[\n");
    for (std::size_t i = 0; i < records.size(); ++i) {
        const auto& r = records[i];
        std::fprintf(f,
            "  {\"window\":%u,\"mode\":%u,\"island\":%u,\"task\":%u,\"execution_lane\":%u,"
            "\"invocations\":%llu,\"sampled_calls\":%llu,\"compute_ticks\":%llu,\"guest_cycles\":%llu}%s\n",
            r.window, r.mode, r.island, r.task, r.executionLane,
            static_cast<unsigned long long>(r.invocations),
            static_cast<unsigned long long>(r.sampledCalls),
            static_cast<unsigned long long>(r.computeTicks),
            static_cast<unsigned long long>(r.guestCycles),
            (i + 1 < records.size()) ? "," : "");
    }
    std::fprintf(f, "]}\n");
    std::fclose(f);
}
} // namespace

void HierStateCutPlan::updateDumpFingerprint()
{
    std::uint64_t fp = UINT64_C(14695981039346656037);
    const auto mix = [&](std::uint64_t v) {
        fp ^= v;
        fp *= UINT64_C(1099511628211);
    };
    mix(threads);
    mix(logicalIslands);
    mix(islandLanes);
    for (unsigned isl = 0; isl < logicalIslands; ++isl) {
        const auto& lanes = islands_[isl].lanes_[islands_[isl].activeBuf_];
        for (unsigned il = 0; il < islandLanes; ++il) {
            const auto gl = isl * islandLanes + il;
            for (const auto& c : lanes[il].cold) {
                mix((static_cast<std::uint64_t>(isl) << 32) | c.id);
                mix(gl);
            }
        }
    }
    dumpSchedFingerprint_ = fp;
}

void HierStateCutPlan::flushDumpWindow()
{
    if (!dumpTasksEnabled_ || dumpWindowInvocations_ == 0) return;
    const std::uint64_t guestCycles = (dumpLastEval_ >= dumpWindowStartEval_)
        ? (dumpLastEval_ - dumpWindowStartEval_ + 1ULL) : dumpWindowInvocations_;
    bool anySample = false;
    for (unsigned isl = 0; isl < logicalIslands; ++isl) {
        auto& lanes = islands_[isl].lanes_[islands_[isl].activeBuf_];
        for (unsigned il = 0; il < islandLanes; ++il) {
            auto& lane = lanes[il];
            const auto gl = isl * islandLanes + il;
            for (std::size_t s = 0; s < lane.cold.size(); ++s) {
                const auto sc = (s < lane.dumpCalls.size()) ? lane.dumpCalls[s] : 0ULL;
                const auto tk = (s < lane.dumpTicks.size()) ? lane.dumpTicks[s] : 0ULL;
                if (sc == 0ULL) continue;
                anySample = true;
                dumpRecords_.push_back({
                    dumpWindow_, dumpMode_, isl, lane.cold[s].id, gl,
                    dumpWindowInvocations_, sc, tk, guestCycles
                });
                lane.dumpCalls[s] = 0;
                lane.dumpTicks[s] = 0;
            }
        }
    }
    if (anySample) ++dumpWindow_;
    dumpWindowInvocations_ = 0;
    dumpWindowStartEval_ = 0;
}

HierStateCutPlan::~HierStateCutPlan()
{
    if (asyncPool_) {
        if (auto tok = asyncPoolAlive_.lock(); tok && tok->load(std::memory_order_acquire)) {
            try { asyncPool_->quiesceHierFast(); } catch (...) {}
        }
    }
    if (initialized_ && dumpSchedSummary_) {
        updateDumpFingerprint();
        for (unsigned i = 0; i < logicalIslands; ++i) {
            const auto& plan = islands_[i];
            const unsigned ccd = i * islandLanes / physCores;
            std::fprintf(stderr, "[grhsim-sched] mode=%u island=%u auto=%u autoOooWindow=%u "
                         "transitions=%u accepted=%u rejected=%u ccd=%u b2Leader=%u schedule=%016llx\n",
                         dumpMode_, i, unsigned(plan.autoOooEnabled_), plan.autoOooWindow_,
                         plan.transitions_, plan.accepted_, plan.rejected_, ccd, unsigned(b2Leader_[ccd]),
                         static_cast<unsigned long long>(dumpSchedFingerprint_));
        }
    }
    if (dumpFrontierEnabled_ && !frontierSamples_.empty()) {
        const std::string outPath = (dumpMode_ == 0U)
            ? dumpFrontierPath_ : (dumpFrontierPath_ + ".mode" + std::to_string(dumpMode_));
        if (auto* f = std::fopen(outPath.c_str(), "w")) {
            std::fprintf(f, "#GrhFrontierSamples01\tthreads=%u\tislands=%u\tlanes=%u\tphys_ccds=%u\tmode=%u%s\n",
                         threads, logicalIslands, islandLanes, physGroups, dumpMode_,
                         frontierDetail_ == 0 ? "\tdetail=0" : frontierDetail_ == 2 ? "\tdetail=2" : "");
            std::fprintf(f, "sample\teval\tr0\tr1\tlane\tisland\tt0\tt1\tt2\tt3\tt4\tt5\tbody_ticks\tblocked_ticks\twaits%s\n",
                         frontierDetail_ == 2 ? "\tooo_ticks\tooo_scans" : "");
            for (std::size_t s = 0; s < frontierSamples_.size(); ++s) {
                const auto& fs = frontierSamples_[s];
                for (unsigned t = 0; t < threads; ++t) {
                    const auto& ln = fs.lanes[t];
                    std::fprintf(f, "%zu\t%llu\t%llu\t%llu\t%u\t%u\t%llu\t%llu\t%llu\t%llu\t%llu\t%llu\t%llu\t%llu\t%u",
                                 s,
                                 static_cast<unsigned long long>(fs.eval),
                                 static_cast<unsigned long long>(fs.r0),
                                 static_cast<unsigned long long>(fs.r1),
                                 t, t / islandLanes,
                                 static_cast<unsigned long long>(ln.t0),
                                 static_cast<unsigned long long>(ln.t1),
                                 static_cast<unsigned long long>(ln.t2),
                                 static_cast<unsigned long long>(ln.t3),
                                 static_cast<unsigned long long>(ln.t4),
                                 static_cast<unsigned long long>(ln.t5),
                                 static_cast<unsigned long long>(ln.bodyTicks),
                                 static_cast<unsigned long long>(ln.blockedTicks),
                                 ln.waitCount);
                    if (frontierDetail_ == 2)
                        std::fprintf(f, "\t%llu\t%u", static_cast<unsigned long long>(ln.scan.ticks), ln.scan.probes);
                    std::fputc('\n', f);
                }
            }
            std::fclose(f);
        }
    }
    if (dumpTasksEnabled_) {
        flushDumpWindow();
        writeTaskCalibrationJson(
            dumpTasksPath_, "hier", dumpMode_, threads, physGroups, physCores,
            logicalIslands, islandLanes, oooWindow_, frozen_, dumpInvocations_,
            dumpWindow_, dumpSchedFingerprint_, dumpRecords_,
            std::span<const std::uint64_t>(dumpIslandP1MaxSum_.data(), dumpIslandP1MaxSum_.size()),
            dumpIslandSamples_);
    }
    if (!profileEnabled_ || !profSampled_) return;
    const double scale = static_cast<double>(profCalls_) / static_cast<double>(profSampled_);
    std::fprintf(stderr,
        "\n=== GRHSIM HIER-REPCUT PROFILE (%uT = %u islands x %u lanes on %u CCDs x %u cores, calls=%llu sampled=%llu) ===\n",
        threads, logicalIslands, islandLanes, physGroups, physCores,
        static_cast<unsigned long long>(profCalls_),
        static_cast<unsigned long long>(profSampled_));
    double maxIslP1 = 0.0, sumB1 = 0.0, sumP2 = 0.0, sumB2 = 0.0, sumP3 = 0.0;
    for (unsigned isl = 0; isl < logicalIslands; ++isl) {
        double islP1 = 0.0, islP1Max = 0.0, islP2 = 0.0, islP3 = 0.0;
        for (unsigned il = 0; il < islandLanes; ++il) {
            const auto& lp = prof_[isl * islandLanes + il];
            const double p1 = static_cast<double>(lp.p1Ticks) * scale / static_cast<double>(profCalls_);
            islP1 += p1;
            if (p1 > islP1Max) islP1Max = p1;
            islP2 += static_cast<double>(lp.p2Ticks) * scale / static_cast<double>(profCalls_);
            islP3 += static_cast<double>(lp.p3Ticks) * scale / static_cast<double>(profCalls_);
            sumB1 += static_cast<double>(lp.b1Ticks) * scale / static_cast<double>(profCalls_);
            sumP2 += static_cast<double>(lp.p2Ticks) * scale / static_cast<double>(profCalls_);
            sumB2 += static_cast<double>(lp.b2Ticks) * scale / static_cast<double>(profCalls_);
            sumP3 += static_cast<double>(lp.p3Ticks) * scale / static_cast<double>(profCalls_);
        }
        islP1 /= islandLanes;
        islP2 /= islandLanes;
        islP3 /= islandLanes;
        if (islP1 > maxIslP1) maxIslP1 = islP1;
        std::fprintf(stderr, "  Island[%u]: p1_mean=%.0f  p1_max=%.0f  p2_commit=%.0f  p3_pull=%.0f t/c\n",
                     isl, islP1, islP1Max, islP2, islP3);
    }
    std::fprintf(stderr,
        "  Lane-avg: max_isl_p1=%.0f  b1=%.0f  p2_commit=%.0f  b2=%.0f  p3_pull=%.0f  avg_active_senders=%.1f\n",
        maxIslP1, sumB1 / threads, sumP2 / threads, sumB2 / threads, sumP3 / threads,
        static_cast<double>(profActivePopSum_) / static_cast<double>(profSampled_));
    if (profFrontierSampled_) {
        const double invF = 1.0 / static_cast<double>(profFrontierSampled_);
        std::fprintf(stderr,
            "  Additive-Frontier (exact sum=total, n=%llu): disp=%.0f  p1=%.0f  b1=%.0f  p2=%.0f  b2=%.0f  p3=%.0f  join=%.0f  total=%.0f t/c\n",
            static_cast<unsigned long long>(profFrontierSampled_),
            profDispFrontier_ * invF, profP1Frontier_ * invF, profB1Frontier_ * invF,
            profP2Frontier_ * invF, profB2Frontier_ * invF, profP3Frontier_ * invF,
            profJoinFrontier_ * invF, profTotalFrontier_ * invF);
    }
}

void HierStateCutPlan::resetBarriersAndProgress() noexcept
{
    for (auto& isl : islands_) isl.resetProgress();
    for (auto& x : b1Lane_) x.seq.store(0, std::memory_order_relaxed);
    for (auto& x : b1Ccd_) x.seq.store(0, std::memory_order_relaxed);
    for (auto& x : b1CcdRel_) x.packed.store(0, std::memory_order_relaxed);
    for (auto& x : b1Tree_) x.packed.store(0, std::memory_order_relaxed);
    for (auto& x : b1All_) x.seq.store(0, std::memory_order_relaxed);
    for (auto& x : b2Lane_) x.seq.store(0, std::memory_order_relaxed);
    for (auto& x : b2Ccd_) x.seq.store(0, std::memory_order_relaxed);
    for (auto& x : b2CcdRel_) x.seq.store(0, std::memory_order_relaxed);
    for (auto& x : p2Loc_) x.seq.store(0, std::memory_order_relaxed);
    for (auto& x : p2Pub_) {
        x.packed.store(0, std::memory_order_relaxed);
        x.seq.store(0, std::memory_order_relaxed);
    }
    for (auto& buf : b2Bfly_)
        for (auto& round : buf)
            for (auto& slot : round) slot.seq.store(0, std::memory_order_relaxed);
    seq_ = 0ULL;
    localEpoch_ = 0U;
}

void HierStateCutPlan::initPolicy(const ScheduleOptions& options, bool freezeSchedule, std::uint32_t mode)
{
    if (initialized_) return;
    initialized_ = true;
    deferBufs_ = std::make_unique<ShadowDeferBuf[]>(threads);
    frozen_ = options.freeze.value_or(freezeSchedule);
    if (frozen_) nextSample_ = UINT64_MAX;
    const bool hasExplicitOoo = options.oooWindow.has_value();
    autoOoo_ = !hasExplicitOoo && options.autoOoo;
    oooWindow_ = hasExplicitOoo ? std::min(12U, *options.oooWindow) : (autoOoo_ ? 0U : 12U);
    autoOooMinWork_ = options.autoOooMinWork;
    barrierBareSpins_ = options.barrierBareSpins;
    const bool fixedFast = freezeSchedule && frozen_ && mode == 0U;
    publicationMask_ = fixedFast && physCores <= 8U && physGroups >= 2U ? publicationCopies - 1U : 0U;
    localBareSpins_ = options.localBareSpins.value_or(fixedFast ? 16U : 2U);
    const auto stripes = options.progressStripes ? options.progressStripes : (fixedFast ? 4U : 1U);
    for (auto& island : islands_) island.stripeMask_ = stripes >= 8 ? 7 : stripes >= 4 ? 3 : stripes >= 2 ? 1 : 0;
    profileEnabled_ = options.hierProfile;
    fastDispatchEnabled_ = options.fastDispatch;
    prefetchIncoming_ = options.prefetchIncoming;
    b1OooGather_ = options.b1OooGather;
    b1TreeBcast_ = options.b1TreeBcast;
    b1All2All_ = options.b1AllToAll.value_or(!b1TreeBcast_);
    b2ReduceMode_ = static_cast<std::uint8_t>(options.b2Reduce.value_or(ScheduleOptions::Reduction::OutOfOrder));
    streamingP2P3_ = options.streaming.value_or(!options.b2Reduce);
    b1LocalOnly_ = options.b1LocalOnly;
    b1PrereqMaskEnabled_ = options.b1PrereqMask;
    b2LeaderOnly_ = options.b2LeaderOnly;
    b2DstFilter_ = options.b2DstFilter;
    streamingShadowDrain_ = options.streamingShadowDrain.value_or(fixedFast);
    b2LightLeader_ = options.b2LightLeader;
    asyncP3Mode_ = static_cast<std::uint8_t>(std::min(3U, options.persistentAsyncP3.value_or(fixedFast ? 3U : 2U)));
    donateEnabled_ = options.ccdWorkDonate;
    donateMinTicks_ = options.donateMinTicks;
    donateMaxSlots_ = std::min<std::uint32_t>(kMaxDonatePerIsland, options.donateMaxSlots);
    warmupTargetSamples_ = std::max<std::uint32_t>(4U, options.warmupSamples);
    dumpSchedSummary_ = options.dumpSchedSummary;
    b2Leader_.fill(0U);
    b2CalT3RelSum_.fill(0ULL);
    if constexpr (physGroups <= 1U || physCores <= 1U || physCores > 8U) {
        b2LeaderCalibrated_ = true;
    } else if (!b2LeaderOnly_ || !b2LightLeader_) {
        b2LeaderCalibrated_ = true;
    }
    if (!donateEnabled_ || islandLanes <= 1U || donateMaxSlots_ == 0U) {
        donateCalibrated_ = true;
    }
    dumpMode_ = mode;
    if (!options.taskPath.empty()) {
        dumpTasksEnabled_ = true;
        dumpTasksPath_ = options.taskPath;
        dumpWarmup_ = options.taskWarmup;
        dumpStride_ = std::max(1U, options.taskStride);
        dumpWindowInvLimit_ = options.taskWindow;
    }
    if (!options.frontierPath.empty()) {
        dumpFrontierEnabled_ = true;
        frontierDetail_ = std::min(2U, options.frontierDetail);
        dumpFrontierPath_ = options.frontierPath;
        dumpFrontierWarmup_ = options.frontierWarmup;
        dumpFrontierStride_ = std::max(1U, options.frontierStride);
        dumpFrontierMax_ = std::max(1U, options.frontierMax);
    }
}

bool HierStateCutPlan::IslandLocalPlan::scheduleLocal(const IslandSpec& spec, std::uint32_t samples, unsigned dstBuf, const ScheduleOptions& options)
{
    using Id = std::uint32_t;
    const bool hasExplicitOoo = options.oooWindow.has_value();
    const bool autoOoo = !hasExplicitOoo && options.autoOoo;
    const std::uint64_t autoOooMinWork = options.autoOooMinWork;
    const std::uint32_t explicitOooWindow = hasExplicitOoo ? std::min(12U, *options.oooWindow) : 12U;
    const bool enableTickets = options.earlyTickets.value_or(options.ccdWorkDonate);
    const auto tasks = spec.tasks;
    const auto predecessors = spec.preds;
    const auto n = static_cast<Id>(tasks.size());
    auto& dstLanes = lanes_[dstBuf];
    for (auto& lane : dstLanes) {
        lane.steps.clear();
        lane.cold.clear();
        lane.waits.clear();
        lane.inputs.clear();
        lane.dumpTicks.clear();
        lane.dumpCalls.clear();
    }
    if (n == 0) {
        if (!samples) {
            autoOooEnabled_ = autoOoo;
            autoOooWindow_ = autoOoo ? 0U : explicitOooWindow;
            hasTickets_ = false;
        }
        built_ = true;
        return true;
    }
    if (n >= 65535U) throw std::length_error("HierStateCutPlan island task count exceeds uint16_t step index");
    const auto rawHome = [](std::uint32_t h) noexcept -> Id { return h & Task::kHomeMask; };
    const auto inputs = [&](Id id) {
        const auto begin = id ? tasks[id - 1].end : 0;
        return predecessors.subspan(begin, tasks[id].end - begin);
    };
    struct Node {
        std::uint64_t cost = 0, bottom = 0, top = 0, finish = 0;
        Id thread = 0, step = 0, rank = 0;
        bool fixed = false;
        std::uint8_t ticket = kNoTicket;
    };
    std::array<bool, kMaxTicketsPerIsland> used{};
    std::vector<Node> nodes(n);
    std::vector<Id> order(n);
    for (Id i = 0; i < n; ++i) {
        order[i] = i;
        const auto h = rawHome(tasks[i].home);
        if (h >= islandLanes) throw std::logic_error("Invalid HierStateCutPlan local task home");
        nodes[i].fixed = (tasks[i].home & Task::kFixedHomeBit) != 0;
        nodes[i].thread = h;
        const auto ticket = tasks[i].earlyTicket;
        if (enableTickets && ticket != UINT16_MAX) {
            if (ticket >= used.size() || used[ticket]) throw std::logic_error("Invalid island early ticket");
            used[ticket] = true;
            nodes[i].ticket = static_cast<std::uint8_t>(ticket);
        }
    }
    using Progress = std::array<Id, islandLanes>;
    std::vector<Progress> published(n);
    std::array<Progress, islandLanes> known{};
    std::vector<Id> pred;
    const auto appendStep = [&](Id i) {
        auto& node = nodes[i];
        auto& lane = dstLanes[node.thread];
        auto& progress = known[node.thread];
        Progress prefix{};
        if (lane.cold.size() > 12) prefix = published[lane.cold[lane.cold.size() - 13].id];
        std::uint16_t localDeps = 0;
        for (auto p : pred) {
            const auto& src = nodes[p];
            if (src.thread == node.thread) {
                const auto distance = lane.steps.size() + 1 - src.step;
                if (distance <= 12) localDeps |= static_cast<std::uint16_t>(1U << (12 - distance));
                continue;
            }
            const LocalWait wait{static_cast<std::uint16_t>(src.step),
                                 static_cast<std::uint8_t>(src.thread), src.ticket};
            // Neither the OOO input filter nor transitive wait reduction may
            // infer a lane prefix (or its ancestors) from a single completion.
            if (prefix[src.thread] < src.step) {
                lane.inputs.push_back(wait);
                if (src.ticket == kNoTicket) prefix[src.thread] = src.step;
            }
            if (progress[src.thread] >= src.step) continue;
            lane.waits.push_back(wait);
            dstLanes[src.thread].steps[src.step - 1].setPublish();
            if (src.ticket != kNoTicket) continue;
            for (Id k = 0; k < islandLanes; ++k)
                progress[k] = std::max(progress[k], published[p][k]);
        }
        if (lane.waits.size() > 65535U || lane.inputs.size() > 65535U)
            throw std::length_error("HierStateCutPlan local wait/input table exceeds uint16_t index");
        node.step = ++progress[node.thread];
        published[i] = progress;
        lane.steps.push_back({tasks[i].call, static_cast<std::uint16_t>(lane.waits.size()),
                              static_cast<std::uint16_t>(lane.inputs.size()), localDeps, kNoDonate, node.ticket});
        lane.cold.push_back({i, 0ULL, 0ULL});
    };
    if (samples) {
        estimates_.resize(n, 0);
        auto& srcLanes = lanes_[activeBuf_];
        std::vector<Id> curLane(n, 0);
        std::vector<Id> lanePrev(n, UINT32_MAX);
        std::vector<Id> laneNext(n, UINT32_MAX);
        for (Id l = 0; l < islandLanes; ++l) {
            Id prevId = UINT32_MAX;
            for (const auto& c : srcLanes[l].cold) {
                curLane[c.id] = l;
                lanePrev[c.id] = prevId;
                if (prevId != UINT32_MAX) laneNext[prevId] = c.id;
                prevId = c.id;
                const auto sample = (samples > 1) ? (c.ticks - c.peak) / (samples - 1) : c.ticks;
                auto& estimate = estimates_[c.id];
                // W16: Phase-adaptive EMA (tracks >=1.5x phase shifts 2x faster while staying smooth in steady state).
                if (estimate == 0) {
                    estimate = sample ? sample : 1ULL;
                } else if (sample * 2ULL >= estimate * 3ULL || estimate * 2ULL >= sample * 3ULL) {
                    estimate = std::max<std::uint64_t>(1ULL, (estimate + sample) / 2ULL);
                } else {
                    estimate = ComputePlan::updatedCost(estimate, sample);
                }
                nodes[c.id].cost = estimate;
            }
        }
        // Calibrated Zen-4 shared-L3 intra-CCD transfer (120t), wait (80t), and smooth home affinity
        // (replaces the prior 30% fixedCount cliff with smooth ramp 70..120).
        constexpr unsigned transfer = 120U;
        constexpr unsigned waitPenalty = 80U;
        Id fixedCount = 0;
        for (Id i = 0; i < n; ++i)
            if (nodes[i].fixed) ++fixedCount;
        const unsigned smoothRefill = 70U + std::min<unsigned>(50U, (fixedCount * 100U) / std::max<Id>(1U, n));
        const unsigned refillPenalty = options.refillPenalty.value_or(smoothRefill);
        for (Id i = 0; i < n; ++i) {
            for (auto p : inputs(i))
                nodes[i].top = std::max(nodes[i].top, nodes[p].top + nodes[p].cost);
        }
        for (auto i = n; i-- > 0;) {
            nodes[i].bottom += nodes[i].cost;
            for (auto p : inputs(i))
                nodes[p].bottom = std::max(nodes[p].bottom, nodes[i].bottom);
        }
        // P8D-4: Exact Kahn topological replay of activeBuf_ lane sequences + semantic predecessors
        // (fixes prior bug that iterated raw task IDs instead of actual reordered lane order).
        std::uint64_t curMakespan = 0;
        {
            std::vector<Id> inDeg(n, 0);
            std::vector<std::vector<Id>> succ(n);
            for (Id i = 0; i < n; ++i) {
                const auto row = inputs(i);
                inDeg[i] = static_cast<Id>(row.size()) + (lanePrev[i] != UINT32_MAX ? 1U : 0U);
                for (auto p : row) succ[p].push_back(i);
            }
            std::vector<Id> ready;
            ready.reserve(n);
            for (Id i = 0; i < n; ++i)
                if (inDeg[i] == 0) ready.push_back(i);
            std::vector<std::uint64_t> curStart(n, 0);
            std::vector<std::uint64_t> curFin(n, 0);
            for (std::size_t head = 0; head < ready.size(); ++head) {
                const auto u = ready[head];
                const auto fin = curStart[u] + std::max<std::uint64_t>(nodes[u].cost, 16U);
                curFin[u] = fin;
                if (fin > curMakespan) curMakespan = fin;
                for (auto v : succ[u]) {
                    const auto arr = fin + (curLane[u] == curLane[v] ? 0U : transfer);
                    if (arr > curStart[v]) curStart[v] = arr;
                    if (--inDeg[v] == 0) ready.push_back(v);
                }
                if (laneNext[u] != UINT32_MAX) {
                    const auto v = laneNext[u];
                    if (fin > curStart[v]) curStart[v] = fin;
                    if (--inDeg[v] == 0) ready.push_back(v);
                }
            }
        }
        std::sort(order.begin(), order.end(), [&](Id a, Id b) {
            const auto left = 4 * nodes[a].bottom + nodes[b].top;
            const auto right = 4 * nodes[b].bottom + nodes[a].top;
            return left == right ? a < b : left > right;
        });
        std::array<std::uint64_t, islandLanes> available{};
        Id rank = 0;
        for (auto i : order) {
            auto& node = nodes[i];
            node.rank = rank++;
            const auto row = inputs(i);
            pred.assign(row.begin(), row.end());
            std::sort(pred.begin(), pred.end(), [&](Id a, Id b) {
                return nodes[a].finish == nodes[b].finish
                    ? (nodes[a].rank > nodes[b].rank)
                    : (nodes[a].finish > nodes[b].finish);
            });
            std::uint64_t best = UINT64_MAX;
            const auto home = node.thread;
            const auto evalLane = [&](Id t) {
                auto start = available[t];
                auto progress = known[t];
                unsigned waits = 0;
                for (auto p : pred) {
                    const auto& source = nodes[p];
                    start = std::max(start, source.finish + (source.thread == t ? 0 : transfer));
                    if (progress[source.thread] < source.step) {
                        ++waits;
                        if (source.ticket != kNoTicket) continue;
                        for (Id k = 0; k < islandLanes; ++k)
                            progress[k] = std::max(progress[k], published[p][k]);
                    }
                }
                const auto refill = (home == t) ? 0U : refillPenalty;
                const auto score = start + refill + waitPenalty * waits;
                if (score < best) {
                    best = score;
                    node.thread = t;
                    node.finish = start + std::max<std::uint64_t>(node.cost, 16U);
                }
            };
            if (node.fixed) {
                evalLane(home);
            } else {
                for (Id t = 0; t < islandLanes; ++t) evalLane(t);
            }
            available[node.thread] = node.finish;
            appendStep(i);
        }
        for (auto& lane : dstLanes) {
            lane.dumpTicks.assign(lane.steps.size(), 0ULL);
            lane.dumpCalls.assign(lane.steps.size(), 0ULL);
        }
        std::uint64_t newMakespan = 0;
        for (Id t = 0; t < islandLanes; ++t)
            if (available[t] > newMakespan) newMakespan = available[t];
        built_ = true;
        // Consume the window even on rejection. Workers are quiescent here.
        std::uint64_t waitTicks = 0;
        for (auto& lane : srcLanes) {
            waitTicks += lane.blocked - (samples > 1 ? lane.peakBlocked : 0);
            lane.blocked = lane.peakBlocked = 0;
        }
        if (holdRounds_) --holdRounds_;
        // Adopt recalibrated schedule only if predicted makespan strictly improves by >= 5%.
        if (curMakespan > 0 && newMakespan * 100ULL >= curMakespan * 95ULL) {
            ++rejected_;
            for (auto& lane : srcLanes)
                for (auto& c : lane.cold) { c.ticks = 0; c.peak = 0; }
            return false;
        }
        ++accepted_;
        if (autoOoo) {
            std::uint64_t body = 0;
            for (const auto& node : nodes) body += node.cost;
            selectWindow(body / islandLanes, waitTicks / islandLanes / (samples > 1 ? samples - 1 : 1),
                         autoOooMinWork);
        }
        // A migrated reader invalidates the static mask. Only an accepted
        // schedule changes this policy, at the quiescent buffer swap.
        hasTickets_ = false;
        for (Id i = 0; i < n; ++i) {
            if (nodes[i].ticket != kNoTicket) { hasTickets_ = true; break; }
        }
        compilerHomes_ = true;
        for (Id i = 0; i < n; ++i)
            if (nodes[i].thread != rawHome(tasks[i].home)) compilerHomes_ = false;
        return true;
    }

    // Initial / frozen schedule: preserve exact compiler-assigned local homes & topological order.
    autoOooEnabled_ = autoOoo;
    autoOooWindow_ = autoOoo ? 0U : explicitOooWindow;
    hasTickets_ = false;
    for (Id i = 0; i < n; ++i) {
        if (nodes[i].ticket != kNoTicket) { hasTickets_ = true; break; }
    }
    Id rank = 0;
    for (auto i : order) {
        auto& node = nodes[i];
        node.rank = rank++;
        const auto row = inputs(i);
        pred.assign(row.begin(), row.end());
        std::sort(pred.begin(), pred.end(), [&](Id a, Id b) { return nodes[a].rank > nodes[b].rank; });
        appendStep(i);
    }
    for (auto& lane : dstLanes) {
        lane.dumpTicks.assign(lane.steps.size(), 0ULL);
        lane.dumpCalls.assign(lane.steps.size(), 0ULL);
    }
    built_ = true;
    return true;
}

bool HierStateCutPlan::IslandLocalPlan::tryHelpDonate(
    void* self, std::uint32_t l, std::uint64_t epochShift,
    std::array<std::uint32_t, islandLanes>& known,
    bool needTime, bool oneOnly) noexcept
{
    const auto nDon = donateCount_;
    bool helpedAny = false;
    for (std::uint32_t s = 0; s < nDon; ++s) {
        auto& slot = donateSlots_[s];
        if (slot.ownerLane == l) continue;
        auto cur = slot.state.load(std::memory_order_relaxed);
        if ((cur & ~UINT64_C(3)) == epochShift) continue;
        // Check owner cancellation before claiming.
        const auto ownerRaw = progress_[slot.ownerLane][0].step.load(std::memory_order_relaxed);
        if (ownerRaw == (epochShift | kCancelStep)) continue;
        bool ready = true;
        if (slot.ownerReqStep > 0U) {
            bool cancelled = false;
            if (!reachedLocal({slot.ownerReqStep, static_cast<std::uint8_t>(slot.ownerLane), kNoTicket},
                              epochShift, known[slot.ownerLane], cancelled) || cancelled) {
                ready = false;
            }
        }
        if (ready) {
            for (std::uint16_t k = slot.inputBegin; k < slot.inputEnd; ++k) {
                const auto inp = donateInputs_[k];
                bool cancelled = false;
                if (!reachedLocal(inp, epochShift, known[inp.lane], cancelled) || cancelled) {
                    ready = false;
                    break;
                }
            }
        }
        if (!ready) continue;
        if (!slot.state.compare_exchange_strong(cur, epochShift | 2ULL,
                                                std::memory_order_acq_rel,
                                                std::memory_order_relaxed)) {
            continue;
        }
        slot.again = false;
        slot.helperTicks = 0;
        if (__builtin_expect(static_cast<bool>(slot.error), 0)) slot.error = {};
        const auto ht0 = needTime ? sampleTicks() : 0;
        try {
            slot.again = slot.call(self);
            if (slot.earlyTicket != kNoTicket)
                tickets_[slot.earlyTicket].step.store(epochShift | 1ULL, std::memory_order_release);
        } catch (...) {
            slot.error = std::current_exception();
        }
        if (needTime) slot.helperTicks = sampleTicks() - ht0;
        slot.state.store(epochShift | 3ULL, std::memory_order_release);
        helpedAny = true;
        if (oneOnly) return true;
    }
    return helpedAny;
}

bool HierStateCutPlan::IslandLocalPlan::buildDonateSlots(
    const IslandSpec& spec, std::uint64_t minTicks, std::uint32_t maxSlots, bool compilerTaggedOnly)
{
    clearDonations();
    if (islandLanes <= 1U || maxSlots == 0U || spec.tasks.empty()) return false;
    const auto tasks = spec.tasks;
    const auto preds = spec.preds;
    const auto n = static_cast<std::uint32_t>(tasks.size());
    auto& activeLanes = lanes_[activeBuf_];

    // Map task id -> (lane, 0-based step index) in activeBuf_.
    std::vector<std::uint16_t> taskLane(n, UINT16_MAX);
    std::vector<std::uint16_t> taskStep(n, UINT16_MAX);
    std::array<std::uint64_t, islandLanes> laneWork{};
    for (std::uint32_t l = 0; l < islandLanes; ++l) {
        const auto& cold = activeLanes[l].cold;
        for (std::size_t s = 0; s < cold.size(); ++s) {
            const auto id = cold[s].id;
            if (id < n) {
                taskLane[id] = static_cast<std::uint16_t>(l);
                taskStep[id] = static_cast<std::uint16_t>(s);
                if (id < estimates_.size()) laneWork[l] += estimates_[id];
            }
        }
    }
    std::uint64_t meanLaneWork = 0;
    for (auto w : laneWork) meanLaneWork += w;
    meanLaneWork /= islandLanes;

    struct Cand {
        std::uint32_t id;
        std::uint64_t score;
    };
    std::vector<Cand> cands;
    bool anyTagged = false;
    for (std::uint32_t id = 0; id < n; ++id) {
        if (tasks[id].home & Task::kFixedHomeBit) continue;
        if (taskLane[id] == UINT16_MAX) continue;
        const bool tagged = (tasks[id].home & Task::kDonatableBit) != 0U;
        if (tagged) anyTagged = true;
        if (compilerTaggedOnly) {
            if (!tagged) continue;
            const auto est = (id < estimates_.size()) ? estimates_[id] : 1000ULL;
            cands.push_back({id, est});
        } else if (tagged) {
            const auto est = (id < estimates_.size()) ? estimates_[id] : std::max<std::uint64_t>(minTicks, 1000ULL);
            cands.push_back({id, est + 100000ULL});
        } else {
            if (id >= estimates_.size() || estimates_[id] < minTicks) continue;
            // Prioritize heavy movable tasks on overloaded lanes.
            const auto l = taskLane[id];
            const auto bias = (laneWork[l] > meanLaneWork) ? (laneWork[l] - meanLaneWork) / 4ULL : 0ULL;
            cands.push_back({id, estimates_[id] + bias});
        }
    }
    if (cands.empty()) return anyTagged;
    std::sort(cands.begin(), cands.end(), [](const Cand& a, const Cand& b) {
        return a.score != b.score ? a.score > b.score : a.id < b.id;
    });
    const auto cap = std::min<std::size_t>({cands.size(), static_cast<std::size_t>(maxSlots),
                                            static_cast<std::size_t>(kMaxDonatePerIsland)});
    for (std::size_t ci = 0; ci < cap; ++ci) {
        const auto id = cands[ci].id;
        const auto l = taskLane[id];
        const auto st = taskStep[id];
        const auto pBegin = id ? tasks[id - 1].end : 0U;
        const auto pEnd = tasks[id].end;
        std::uint16_t ownerReq = 0U;
        const auto inBegin = static_cast<std::uint16_t>(donateInputs_.size());
        for (std::uint32_t pi = pBegin; pi < pEnd; ++pi) {
            const auto p = preds[pi];
            if (p >= n || taskLane[p] == UINT16_MAX) continue;
            const auto pl = taskLane[p];
            const auto ps = static_cast<std::uint16_t>(taskStep[p] + 1U); // 1-based step
            if (pl == l) {
                if (ps > ownerReq) ownerReq = ps;
            } else {
                const auto pTicket = activeLanes[pl].steps[taskStep[p]].earlyTicket;
                donateInputs_.push_back({ps, static_cast<std::uint8_t>(pl), pTicket});
                if (pTicket == kNoTicket) activeLanes[pl].steps[taskStep[p]].setPublish();
            }
        }
        if (ownerReq > 0U) activeLanes[l].steps[ownerReq - 1U].setPublish();
        const auto sIdx = donateCount_++;
        auto& slot = donateSlots_[sIdx];
        slot.state.store(0, std::memory_order_relaxed);
        slot.again = false;
        slot.helperTicks = 0;
        if (slot.error) slot.error = {};
        slot.call = tasks[id].call;
        slot.ownerLane = l;
        slot.ownerStep = st;
        slot.ownerReqStep = ownerReq;
        slot.inputBegin = inBegin;
        slot.inputEnd = static_cast<std::uint16_t>(donateInputs_.size());
        slot.earlyTicket = activeLanes[l].steps[st].earlyTicket;
        activeLanes[l].steps[st].setDonateSlot(static_cast<std::uint8_t>(sIdx));
    }
    return donateCount_ > 0U;
}

bool HierStateCutPlan::IslandLocalPlan::execLocalInOrderNoTicket(
    void* self, std::uint32_t l, std::uint64_t epochShift, unsigned localBareSpins)
{
    const auto& lane = lanes_[activeBuf_][l];
    const auto nSteps = lane.steps.size();
    if (nSteps == 0) return false;
    const auto* steps = lane.steps.data();
    const auto* waits = lane.waits.data();
    std::array<std::uint32_t, islandLanes> known{};
    std::uint32_t cursor = 0;
    bool again = false;
    try {
        for (std::size_t i = 0; i < nSteps; ++i) {
            const auto& step = steps[i];
            const auto wEnd = step.end;
            while (cursor < wEnd) {
                const auto wait = waits[cursor++];
                const auto wl = wait.lane;
                if (__builtin_expect(known[wl] >= wait.step, 1)) continue;
                const auto raw = progress_[wl][wait.step & stripeMask_].step.load(std::memory_order_acquire);
                if ((raw & ~UINT64_C(0xffffffff)) == epochShift) {
                    const auto cur = static_cast<std::uint32_t>(raw);
                    if (__builtin_expect(cur == kCancelStep, 0)) {
                        publishLocal(l, epochShift, kCancelStep);
                        return false;
                    }
                    known[wl] = cur;
                    if (cur >= wait.step) continue;
                }
                if (__builtin_expect(!waitLocalSlowNoTicket(wait.step, wl, epochShift, known[wl], localBareSpins), 0)) {
                    publishLocal(l, epochShift, kCancelStep);
                    return false;
                }
            }
            again |= step.call(self);
            if (step.shouldPublish())
                publishLocal(l, epochShift, static_cast<std::uint32_t>(i + 1));
        }
    } catch (...) {
        publishLocal(l, epochShift, kCancelStep);
        throw;
    }
    return again;
}

bool HierStateCutPlan::IslandLocalPlan::execLocalOooNoTicket(
    void* self, std::uint32_t l, std::uint64_t epochShift,
    std::uint32_t oooWindow, unsigned localBareSpins)
{
    const auto& lane = lanes_[activeBuf_][l];
    const auto nSteps = lane.steps.size();
    if (nSteps == 0) return false;
    const auto* steps = lane.steps.data();
    const auto* waits = lane.waits.data();
    const auto* inputs = lane.inputs.data();
    std::array<std::uint32_t, islandLanes> known{};
    std::uint32_t cursor = 0;
    std::uint32_t completed = 0;
    bool again = false;
    try {
        for (std::size_t i = 0; i < nSteps; ++i, completed >>= 1) {
            const auto& step = steps[i];
            if (completed & 1U) {
                cursor = step.end;
                if (step.shouldPublish())
                    publishLocal(l, epochShift, static_cast<std::uint32_t>(i + 1));
                continue;
            }
            const auto wEnd = step.end;
            while (cursor < wEnd) {
                const auto wait = waits[cursor++];
                const auto wl = wait.lane;
                if (__builtin_expect(known[wl] >= wait.step, 1)) continue;
                {
                    const auto raw = progress_[wl][wait.step & stripeMask_].step.load(std::memory_order_acquire);
                    if ((raw & ~UINT64_C(0xffffffff)) == epochShift) {
                        const auto cur = static_cast<std::uint32_t>(raw);
                        if (__builtin_expect(cur == kCancelStep, 0)) {
                            publishLocal(l, epochShift, kCancelStep);
                            return false;
                        }
                        known[wl] = cur;
                        if (cur >= wait.step) continue;
                    }
                }
                const auto stop = std::min(i + 1 + static_cast<std::size_t>(oooWindow), nSteps);
                std::uint64_t polledMask = (wl < 64U) ? (UINT64_C(1) << wl) : 0ULL;
                bool waitReady = false;
                for (auto j = i + 1; j < stop; ++j) {
                    const auto bit = 1U << (j - i);
                    if (completed & bit) continue;
                    const auto& cand = steps[j];
                    if ((cand.localDeps >> (12 - (j - i))) & ~completed) continue;
                    auto k = steps[j - 1].inputEnd;
                    const auto kEnd = cand.inputEnd;
                    while (k < kEnd) {
                        const auto inp = inputs[k];
                        bool inCancel = false;
                        if (!reachedNoTicketMasked(inp.step, inp.lane, epochShift,
                                                   known[inp.lane], polledMask, inCancel))
                            break;
                        if (__builtin_expect(inCancel, 0)) {
                            publishLocal(l, epochShift, kCancelStep);
                            return false;
                        }
                        ++k;
                    }
                    if (k != kEnd) continue;
                    again |= cand.call(self);
                    completed |= bit;
                    const auto raw = progress_[wl][wait.step & stripeMask_].step.load(std::memory_order_acquire);
                    if ((raw & ~UINT64_C(0xffffffff)) == epochShift) {
                        const auto cur = static_cast<std::uint32_t>(raw);
                        if (__builtin_expect(cur == kCancelStep, 0)) {
                            publishLocal(l, epochShift, kCancelStep);
                            return false;
                        }
                        known[wl] = cur;
                        if (cur >= wait.step) {
                            waitReady = true;
                            break;
                        }
                    }
                    polledMask = (wl < 64U) ? (UINT64_C(1) << wl) : 0ULL;
                }
                if (!waitReady) {
                    if (__builtin_expect(!waitLocalSlowNoTicket(wait.step, wl, epochShift, known[wl], localBareSpins), 0)) {
                        publishLocal(l, epochShift, kCancelStep);
                        return false;
                    }
                }
            }
            again |= step.call(self);
            if (step.shouldPublish())
                publishLocal(l, epochShift, static_cast<std::uint32_t>(i + 1));
        }
    } catch (...) {
        publishLocal(l, epochShift, kCancelStep);
        throw;
    }
    return again;
}

bool HierStateCutPlan::IslandLocalPlan::execLocalOooTickets(
    void* self, std::uint32_t l, std::uint64_t epochShift,
    std::uint32_t oooWindow, unsigned localBareSpins)
{
    const auto& lane = lanes_[activeBuf_][l];
    const auto nSteps = lane.steps.size();
    if (nSteps == 0) return false;
    const auto* steps = lane.steps.data();
    const auto* waits = lane.waits.data();
    const auto* inputs = lane.inputs.data();
    std::array<std::uint32_t, islandLanes> known{};
    std::uint32_t cursor = 0;
    std::uint32_t completed = 0;
    bool again = false;
    try {
        for (std::size_t i = 0; i < nSteps; ++i, completed >>= 1) {
            const auto& step = steps[i];
            if (completed & 1U) {
                cursor = step.end;
                if (step.shouldPublish())
                    publishLocal(l, epochShift, static_cast<std::uint32_t>(i + 1));
                continue;
            }
            const auto wEnd = step.end;
            while (cursor < wEnd) {
                const auto wait = waits[cursor++];
                bool cancelled = false;
                if (__builtin_expect(reachedLocal(wait, epochShift, known[wait.lane], cancelled), 1)) {
                    if (__builtin_expect(cancelled, 0)) {
                        publishLocal(l, epochShift, kCancelStep);
                        return false;
                    }
                    continue;
                }
                bool waitReady = false;
                if (oooWindow) {
                    const auto stop = std::min(i + 1 + static_cast<std::size_t>(oooWindow), nSteps);
                    std::uint64_t polledMask = (wait.earlyTicket == kNoTicket && wait.lane < 64U)
                        ? (UINT64_C(1) << wait.lane) : 0ULL;
                    for (auto j = i + 1; j < stop; ++j) {
                        const auto bit = 1U << (j - i);
                        if (completed & bit) continue;
                        const auto& cand = steps[j];
                        if ((cand.localDeps >> (12 - (j - i))) & ~completed) continue;
                        auto k = steps[j - 1].inputEnd;
                        const auto kEnd = cand.inputEnd;
                        while (k < kEnd) {
                            const auto inp = inputs[k];
                            bool inCancel = false;
                            if (!reachedMasked(inp, epochShift, known[inp.lane], polledMask, inCancel))
                                break;
                            if (__builtin_expect(inCancel, 0)) {
                                publishLocal(l, epochShift, kCancelStep);
                                return false;
                            }
                            ++k;
                        }
                        if (k != kEnd) continue;
                        again |= cand.call(self);
                        publishTicket(cand, epochShift);
                        completed |= bit;
                        if (reachedLocal(wait, epochShift, known[wait.lane], cancelled)) {
                            if (__builtin_expect(cancelled, 0)) {
                                publishLocal(l, epochShift, kCancelStep);
                                return false;
                            }
                            waitReady = true;
                            break;
                        }
                        polledMask = (wait.earlyTicket == kNoTicket && wait.lane < 64U)
                            ? (UINT64_C(1) << wait.lane) : 0ULL;
                    }
                }
                if (!waitReady) {
                    if (__builtin_expect(!waitLocalSlow(wait, epochShift, known[wait.lane], localBareSpins), 0)) {
                        publishLocal(l, epochShift, kCancelStep);
                        return false;
                    }
                }
            }
            again |= step.call(self);
            publishTicket(step, epochShift);
            if (step.shouldPublish())
                publishLocal(l, epochShift, static_cast<std::uint32_t>(i + 1));
        }
    } catch (...) {
        publishLocal(l, epochShift, kCancelStep);
        throw;
    }
    return again;
}

template<bool Sample>
bool HierStateCutPlan::IslandLocalPlan::executeLocal(void* self, std::uint32_t l, std::uint64_t epochShift,
                                                     std::uint32_t oooWindow, unsigned localBareSpins,
                                                     bool dumpTasks, LaneP1Stats* p1Stats)
{
    auto& lane = lanes_[activeBuf_][l];
    const bool hasDonate = (!Sample) && (donateCount_ > 0U);
    const std::uint32_t effOooWindow = autoOooEnabled_ ? autoOooWindow_ : oooWindow;
    if constexpr (!Sample) {
        if (__builtin_expect(!dumpTasks && p1Stats == nullptr && !hasDonate && lane.nextSources.empty(), 1)) {
            if (!hasTickets_) {
                if (effOooWindow == 0U)
                    return execLocalInOrderNoTicket(self, l, epochShift, localBareSpins);
                return execLocalOooNoTicket(self, l, epochShift, effOooWindow, localBareSpins);
            }
            return execLocalOooTickets(self, l, epochShift, effOooWindow, localBareSpins);
        }
    }
    std::array<std::uint32_t, islandLanes> known{};
    if (lane.steps.empty()) {
        if constexpr (!Sample) {
            if (hasDonate) (void)tryHelpDonate(self, l, epochShift, known, false, false);
        }
        return false;
    }
    std::uint64_t sampleBlocked = 0;
    std::uint32_t cursor = 0;
    bool again = false;
    std::uint32_t completed = 0;
    const auto finishCancel = [&]() noexcept {
        publishLocal(l, epochShift, kCancelStep);
        if constexpr (!Sample) {
            if (hasDonate) drainOwnedDonations(l, epochShift, localBareSpins);
        }
    };
    const auto consumeDonateOwner = [&](const HotLocalStep& st, std::size_t stepIdx,
                                        bool nonBlocking) -> bool {
        auto& slot = donateSlots_[st.donateSlot()];
        auto cur = slot.state.load(std::memory_order_relaxed);
        if ((cur & ~UINT64_C(3)) != epochShift) {
            if (slot.state.compare_exchange_strong(cur, epochShift | 1ULL,
                                                   std::memory_order_relaxed,
                                                   std::memory_order_acquire)) {
                const bool needTime = __builtin_expect(dumpTasks || p1Stats != nullptr, 0);
                const auto tStart = needTime ? sampleTicks() : 0;
                again |= st.call(self);
                publishTicket(st, epochShift);
                if (needTime) {
                    const auto el = sampleTicks() - tStart;
                    if (dumpTasks) {
                        lane.dumpTicks[stepIdx] += el;
                        ++lane.dumpCalls[stepIdx];
                    }
                    if (p1Stats) p1Stats->bodyTicks += el;
                }
                return true;
            }
        }
        // Helper claimed it (state == epochShift | 2 or 3).
        if (nonBlocking) {
            if (slot.state.load(std::memory_order_relaxed) != (epochShift | 3ULL)) return false;
            (void)slot.state.load(std::memory_order_acquire);
        } else {
            unsigned spins = 0;
            while (slot.state.load(std::memory_order_relaxed) != (epochShift | 3ULL))
                spinPoll(spins, localBareSpins);
            (void)slot.state.load(std::memory_order_acquire);
        }
        if (__builtin_expect(static_cast<bool>(slot.error), 0)) {
            auto err = std::move(slot.error);
            slot.error = {};
            std::rethrow_exception(err);
        }
        again |= slot.again;
        if (__builtin_expect(dumpTasks, 0)) {
            lane.dumpTicks[stepIdx] += slot.helperTicks;
            ++lane.dumpCalls[stepIdx];
        }
        return true;
    };
    try {
        for (std::size_t i = 0; i < lane.steps.size(); ++i, completed >>= 1) {
            const auto& step = lane.steps[i];
#if defined(__GNUC__) || defined(__clang__)
            if constexpr (!Sample) {
                if (!lane.nextSources.empty()) {
                    if (const auto* nextSrc = lane.nextSources[i]) __builtin_prefetch(nextSrc, 0, 3);
                }
            }
#endif
            if (completed & 1U) {
                cursor = step.end;
                if (step.shouldPublish()) publishLocal(l, epochShift, static_cast<std::uint32_t>(i + 1));
                continue;
            }
            while (cursor < step.end) {
                const auto wait = lane.waits[cursor++];
                bool cancelled = false;
                if (reachedLocal(wait, epochShift, known[wait.lane], cancelled)) {
                    if (cancelled) {
                        finishCancel();
                        return false;
                    }
                    continue;
                }
                bool waitReady = false;
                if constexpr (!Sample) {
                    if (effOooWindow) {
                        const bool detail = p1Stats && p1Stats->scan.enabled;
                        const auto body0 = detail ? p1Stats->bodyTicks : 0;
                        const auto scan0 = detail ? sampleTicks() : 0;
                        const auto stop = std::min(i + 1 + static_cast<std::size_t>(effOooWindow), lane.steps.size());
                        std::uint64_t polledMask = (wait.earlyTicket == kNoTicket && wait.lane < 64U)
                            ? (UINT64_C(1) << wait.lane) : 0ULL;
                        for (auto j = i + 1; j < stop; ++j) {
                            const auto bit = 1U << (j - i);
                            if (completed & bit) continue;
                            const auto& candidate = lane.steps[j];
                            if ((candidate.localDeps >> (12 - (j - i))) & ~completed) continue;
                            auto k = lane.steps[j - 1].inputEnd;
                            while (k < candidate.inputEnd) {
                                const auto input = lane.inputs[k];
                                bool inCancel = false;
                                if (!reachedMasked(input, epochShift, known[input.lane], polledMask, inCancel))
                                    break;
                                if (inCancel) {
                                    finishCancel();
                                    return false;
                                }
                                ++k;
                            }
                            if (k != candidate.inputEnd) continue;
                            if (__builtin_expect(hasDonate && candidate.donateSlot() != kNoDonate, 0)) {
                                if (!consumeDonateOwner(candidate, j, /*nonBlocking=*/true))
                                    continue;
                            } else {
                                const bool timeCand = __builtin_expect(dumpTasks || p1Stats != nullptr, 0);
                                const auto dt0 = timeCand ? sampleTicks() : 0;
                                again |= candidate.call(self);
                                publishTicket(candidate, epochShift);
                                if (timeCand) {
                                    const auto el = sampleTicks() - dt0;
                                    if (dumpTasks) {
                                        lane.dumpTicks[j] += el;
                                        ++lane.dumpCalls[j];
                                    }
                                    if (p1Stats) p1Stats->bodyTicks += el;
                                }
                            }
                            completed |= bit;
                            if (reachedLocal(wait, epochShift, known[wait.lane], cancelled)) {
                                if (cancelled) {
                                    finishCancel();
                                    return false;
                                }
                                waitReady = true;
                                break;
                            }
                            polledMask = (wait.earlyTicket == kNoTicket && wait.lane < 64U)
                                ? (UINT64_C(1) << wait.lane) : 0ULL;
                        }
                        if (detail) {
                            const auto elapsed = sampleTicks() - scan0;
                            const auto nested = p1Stats->bodyTicks - body0;
                            if (elapsed >= nested) p1Stats->scan.ticks += elapsed - nested;
                            ++p1Stats->scan.probes;
                        }
                    }
                    // Astra §2C: Trigger cooperative donation only after static OOO window is exhausted.
                    if (hasDonate && !waitReady) {
                        if (reachedLocal(wait, epochShift, known[wait.lane], cancelled)) {
                            if (cancelled) {
                                finishCancel();
                                return false;
                            }
                            waitReady = true;
                        } else {
                            (void)tryHelpDonate(self, l, epochShift, known, dumpTasks, /*oneOnly=*/true);
                            if (reachedLocal(wait, epochShift, known[wait.lane], cancelled)) {
                                if (cancelled) {
                                    finishCancel();
                                    return false;
                                }
                                waitReady = true;
                            }
                        }
                    }
                }
                if (!waitReady) {
                    const auto wt0 = (Sample || __builtin_expect(p1Stats != nullptr, 0)) ? sampleTicks() : 0;
                    const bool okWait = waitLocal(wait, epochShift, known[wait.lane], localBareSpins);
                    if (Sample || __builtin_expect(p1Stats != nullptr, 0)) {
                        const auto elapsed = sampleTicks() - wt0;
                        if constexpr (Sample) sampleBlocked += elapsed;
                        if (p1Stats) {
                            p1Stats->blockedTicks += elapsed;
                            ++p1Stats->waitCount;
                        }
                    }
                    if (!okWait) {
                        finishCancel();
                        return false;
                    }
                }
            }
            if (!(completed & 1)) {
                if constexpr (!Sample) {
                    if (__builtin_expect(hasDonate && step.donateSlot() != kNoDonate, 0)) {
                        (void)consumeDonateOwner(step, i, /*nonBlocking=*/false);
                    } else {
                        const bool needTime = __builtin_expect(dumpTasks || p1Stats != nullptr, 0);
                        const auto start = needTime ? sampleTicks() : 0;
                        again |= step.call(self);
                        publishTicket(step, epochShift);
                        if (needTime) {
                            const auto elapsed = sampleTicks() - start;
                            if (__builtin_expect(dumpTasks, 0)) {
                                lane.dumpTicks[i] += elapsed;
                                ++lane.dumpCalls[i];
                            }
                            if (__builtin_expect(p1Stats != nullptr, 0)) {
                                p1Stats->bodyTicks += elapsed;
                            }
                        }
                    }
                } else {
                    const auto start = sampleTicks();
                    again |= step.call(self);
                    publishTicket(step, epochShift);
                    const auto elapsed = sampleTicks() - start;
                    auto& c = lane.cold[i];
                    c.ticks += elapsed;
                    c.peak = std::max(c.peak, elapsed);
                    if (__builtin_expect(dumpTasks, 0)) {
                        lane.dumpTicks[i] += elapsed;
                        ++lane.dumpCalls[i];
                    }
                    if (__builtin_expect(p1Stats != nullptr, 0)) {
                        p1Stats->bodyTicks += elapsed;
                    }
                }
            }
            if (step.shouldPublish()) publishLocal(l, epochShift, static_cast<std::uint32_t>(i + 1));
        }
        if constexpr (Sample) {
            lane.blocked += sampleBlocked;
            lane.peakBlocked = std::max(lane.peakBlocked, sampleBlocked);
        } else {
            if (hasDonate) (void)tryHelpDonate(self, l, epochShift, known, dumpTasks, /*oneOnly=*/false);
        }
    } catch (...) {
        finishCancel();
        throw;
    }
    return again;
}

HierStateCutPlan::B1Decision HierStateCutPlan::gatherReplayRelease(
    ThreadPool& pool, Runtime& runtime, void* self, ReplayGateFn replayGate,
    std::uint64_t seq, unsigned bareSpins, std::uint32_t t, std::uint32_t c, std::uint32_t l)
{
    // Step 1: lane t publishes Phase-1 completion (release; shifted << 2 uniformly with useB1Local).
    b1Lane_[t].seq.store(seq << 2, std::memory_order_release);

    if (l != 0) {
        // Non-leader polls ONLY its physical CCD-local release line (L3-local).
        std::uint64_t packed = 0;
        unsigned spins = 0;
        for (;;) {
            packed = b1CcdRel_[c].packed.load(std::memory_order_relaxed);
            if ((packed >> 2) == seq) {
                packed = b1CcdRel_[c].packed.load(std::memory_order_acquire);
                break;
            }
            spinPoll(spins, bareSpins);
        }
        return static_cast<B1Decision>(packed & 3ULL);
    }

    // Step 2: Physical CCD leader gathers its <= (physCores-1) local siblings (L3-local).
    std::uint32_t firstErr = b1Lane_[t].error ? t : UINT32_MAX;
    const auto base = c * physCores;
    const auto end = std::min<std::uint32_t>(base + physCores, threads);
    const auto span = end - base;
    if (b1OooGather_ && span > 2U && span <= 64U) {
        std::uint64_t pending = ((span >= 64U) ? ~UINT64_C(0) : ((UINT64_C(1) << span) - 1ULL)) & ~UINT64_C(1);
        std::uint32_t wakeSpins = 0;
        unsigned spins = 0;
        while (pending) {
            std::uint64_t scan = pending;
            bool progressed = false;
            while (scan) {
                const auto off = static_cast<std::uint32_t>(std::countr_zero(scan));
                scan &= scan - 1ULL;
                const auto m = base + off;
                if ((b1Lane_[m].seq.load(std::memory_order_relaxed) >> 2) == seq) {
                    (void)b1Lane_[m].seq.load(std::memory_order_acquire);
                    if (b1Lane_[m].error && m < firstErr) firstErr = m;
                    pending &= ~(UINT64_C(1) << off);
                    progressed = true;
                }
            }
            if (!pending) break;
            if (!progressed) {
                if (t == 0 && ++wakeSpins == 4096U) {
                    pool.wakeParked(pool.allCcdMask());
                    wakeSpins = 0;
                }
                spinPoll(spins, bareSpins);
            } else {
                spins = 0;
            }
        }
    } else {
        for (std::uint32_t m = base + 1; m < end; ++m) {
            std::uint32_t wakeSpins = 0;
            unsigned spins = 0;
            while ((b1Lane_[m].seq.load(std::memory_order_relaxed) >> 2) != seq) {
                if (t == 0 && ++wakeSpins == 4096U) {
                    pool.wakeParked(pool.allCcdMask());
                    wakeSpins = 0;
                }
                spinPoll(spins, bareSpins);
            }
            (void)b1Lane_[m].seq.load(std::memory_order_acquire);
            if (b1Lane_[m].error && m < firstErr) firstErr = m;
        }
    }

    constexpr unsigned activeCcds = (threads + physCores - 1U) / physCores;
    if constexpr (physGroups > 1) {
        if (b1All2All_ && !replayGate && activeCcds >= 2U && activeCcds <= 64U) {
            // P10D-2: 1-hop parallel all-to-all B1 across physical CCD leaders (when replayGate == nullptr).
            // Enforces full global p1->p2 barrier (eliminating WAR hazards on exported grh_state_*) while
            // replacing Thread-0's 2-hop gather+broadcast fanout with 1 parallel cross-CCD hop + L3-local release.
            auto& mySlot = b1All_[c];
            const bool myExit = runtime.hasDeferredExit();
            mySlot.firstErr = firstErr;
            mySlot.deferredExit = myExit;
            mySlot.seq.store(seq, std::memory_order_release);

            std::uint32_t globErr = firstErr;
            bool globExit = myExit;
            constexpr std::uint64_t allCcdBits = (activeCcds >= 64U) ? ~UINT64_C(0) : ((UINT64_C(1) << (activeCcds & 63U)) - 1ULL);
            std::uint64_t pending = allCcdBits & ~(UINT64_C(1) << c);
            std::uint32_t wakeSpins = 0;
            unsigned spins = 0;
            while (pending) {
                std::uint64_t scan = pending;
                bool progressed = false;
                while (scan) {
                    const auto rc = static_cast<std::uint32_t>(std::countr_zero(scan));
                    scan &= scan - 1ULL;
                    if (b1All_[rc].seq.load(std::memory_order_relaxed) == seq) {
                        (void)b1All_[rc].seq.load(std::memory_order_acquire);
                        if (b1All_[rc].firstErr < globErr) globErr = b1All_[rc].firstErr;
                        globExit |= b1All_[rc].deferredExit;
                        pending &= ~(UINT64_C(1) << rc);
                        progressed = true;
                    }
                }
                if (!pending) break;
                if (!progressed) {
                    if (t == 0 && ++wakeSpins == 4096U) {
                        pool.wakeParked(pool.allCcdMask());
                        wakeSpins = 0;
                    }
                    spinPoll(spins, bareSpins);
                } else {
                    spins = 0;
                }
            }
            const B1Decision decision = (globErr != UINT32_MAX) ? B1Decision::AbortError
                                      : globExit ? B1Decision::AbortExit
                                      : B1Decision::Commit;
            if (c == 0) {
                b1FirstErr_ = globErr;
                if (__builtin_expect(static_cast<bool>(replayError_), 0)) replayError_ = {};
            }
            const auto packed = (seq << 2) | static_cast<std::uint64_t>(decision);
            b1CcdRel_[c].packed.store(packed, std::memory_order_release);
            return decision;
        }
        if (c != 0) {
            b1Ccd_[c].firstErr = firstErr;
            b1Ccd_[c].seq.store(seq, std::memory_order_release);
            std::uint64_t packed = 0;
            unsigned spins = 0;
            if (b1TreeBcast_) {
                // Selectable binomial tree broadcast on dedicated 1-to-1 b1Tree_[c] slots.
                for (;;) {
                    packed = b1Tree_[c].packed.load(std::memory_order_relaxed);
                    if ((packed >> 2) == seq) {
                        packed = b1Tree_[c].packed.load(std::memory_order_acquire);
                        break;
                    }
                    spinPoll(spins, bareSpins);
                }
                const unsigned tz = static_cast<unsigned>(std::countr_zero(c));
                for (unsigned step = tz; step-- > 0;) {
                    const unsigned child = c | (1U << step);
                    if (child < activeCcds)
                        b1Tree_[child].packed.store(packed, std::memory_order_release);
                }
                b1CcdRel_[c].packed.store(packed, std::memory_order_release);
            } else {
                // Default 1-hop direct broadcast: remote CCD leader polls b1CcdRel_[c] written by Thread 0.
                for (;;) {
                    packed = b1CcdRel_[c].packed.load(std::memory_order_relaxed);
                    if ((packed >> 2) == seq) {
                        packed = b1CcdRel_[c].packed.load(std::memory_order_acquire);
                        break;
                    }
                    spinPoll(spins, bareSpins);
                }
            }
            return static_cast<B1Decision>(packed & 3ULL);
        }

        // Step 3: Thread 0 (CCD 0 leader) gathers all remote physical CCD leaders.
        if (b1OooGather_ && activeCcds > 2U && activeCcds <= 64U) {
            std::uint64_t pending = (~UINT64_C(0) >> (64U - activeCcds)) & ~UINT64_C(1);
            std::uint32_t wakeSpins = 0;
            unsigned spins = 0;
            while (pending) {
                std::uint64_t scan = pending;
                bool progressed = false;
                while (scan) {
                    const auto rc = static_cast<std::uint32_t>(std::countr_zero(scan));
                    scan &= scan - 1ULL;
                    if (b1Ccd_[rc].seq.load(std::memory_order_relaxed) == seq) {
                        (void)b1Ccd_[rc].seq.load(std::memory_order_acquire);
                        if (b1Ccd_[rc].firstErr < firstErr) firstErr = b1Ccd_[rc].firstErr;
                        pending &= ~(UINT64_C(1) << rc);
                        progressed = true;
                    }
                }
                if (!pending) break;
                if (!progressed) {
                    if (++wakeSpins == 4096U) {
                        pool.wakeParked(pool.allCcdMask());
                        wakeSpins = 0;
                    }
                    spinPoll(spins, bareSpins);
                } else {
                    spins = 0;
                }
            }
        } else {
            for (std::uint32_t rc = 1; rc < activeCcds; ++rc) {
                std::uint32_t wakeSpins = 0;
                unsigned spins = 0;
                while (b1Ccd_[rc].seq.load(std::memory_order_relaxed) != seq) {
                    if (++wakeSpins == 4096U) {
                        pool.wakeParked(pool.allCcdMask());
                        wakeSpins = 0;
                    }
                    spinPoll(spins, bareSpins);
                }
                (void)b1Ccd_[rc].seq.load(std::memory_order_acquire);
                if (b1Ccd_[rc].firstErr < firstErr) firstErr = b1Ccd_[rc].firstErr;
            }
        }
    }

    // All lanes are strictly quiescent! Resolve exceptions & ordered replay gate BEFORE commit.
    b1FirstErr_ = firstErr;
    if (__builtin_expect(static_cast<bool>(replayError_), 0)) replayError_ = {};
    B1Decision decision = B1Decision::Commit;
    if (firstErr != UINT32_MAX) {
        decision = B1Decision::AbortError;
    } else if (runtime.hasDeferredExit()) {
        decision = B1Decision::AbortExit;
    } else if (replayGate) {
        try {
            if (!replayGate(self)) decision = B1Decision::AbortExit;
        } catch (...) {
            replayError_ = std::current_exception();
            decision = B1Decision::AbortError;
        }
    }
    const auto packed = (seq << 2) | static_cast<std::uint64_t>(decision);
    if constexpr (physGroups > 1) {
        if (b1TreeBcast_) {
            unsigned bit = 1U;
            while ((bit << 1) < activeCcds) bit <<= 1;
            for (; bit > 0U; bit >>= 1) {
                if (bit < activeCcds) b1Tree_[bit].packed.store(packed, std::memory_order_release);
            }
        } else {
            for (std::uint32_t rc = 1; rc < activeCcds; ++rc)
                b1CcdRel_[rc].packed.store(packed, std::memory_order_release);
        }
    }
    b1CcdRel_[0].packed.store(packed, std::memory_order_release);
    return decision;
}

bool HierStateCutPlan::gatherOrRelease(
    void* self, RoundDirtyFn roundDirty, std::uint64_t seq, unsigned bareSpins,
    bool sampleProfile, bool packSummary, std::uint32_t t, std::uint32_t c, std::uint32_t l,
    SenderMask localMask, std::uint64_t localSummary0, SenderMask& activeMask)
{
    b2Lane_[t].mask = localMask;
    if (__builtin_expect(packSummary, 0)) b2Lane_[t].summary0 = localSummary0;
    b2Lane_[t].seq.store(seq << 19, std::memory_order_release);

    if (l != 0) {
        unsigned spins = 0;
        while (b2CcdRel_[c].seq.load(std::memory_order_relaxed) != seq) spinPoll(spins, bareSpins);
        (void)b2CcdRel_[c].seq.load(std::memory_order_acquire);
        activeMask = b2CcdRel_[c].activeMask;
        return !b2CcdRel_[c].failed;
    }

    SenderMask ccdMask = localMask;
    std::uint32_t firstErr = b2Lane_[t].error ? t : UINT32_MAX;
    const auto base = c * physCores;
    const auto end = std::min<std::uint32_t>(base + physCores, threads);
    if (__builtin_expect(packSummary, 0)) b2Summaries_[base] = localSummary0;
    const auto span = end - base;
    if (b2ReduceMode_ != 0U && span > 2U && span <= 64U) {
        std::uint64_t pending = ((span >= 64U) ? ~UINT64_C(0) : ((UINT64_C(1) << span) - 1ULL)) & ~UINT64_C(1);
        unsigned spins = 0;
        while (pending) {
            std::uint64_t scan = pending;
            bool progressed = false;
            while (scan) {
                const auto off = static_cast<std::uint32_t>(std::countr_zero(scan));
                scan &= scan - 1ULL;
                const auto m = base + off;
                if ((b2Lane_[m].seq.load(std::memory_order_relaxed) >> 19) == seq) {
                    (void)b2Lane_[m].seq.load(std::memory_order_acquire);
                    ccdMask |= b2Lane_[m].mask;
                    if (__builtin_expect(packSummary, 0)) b2Summaries_[m] = b2Lane_[m].summary0;
                    if (b2Lane_[m].error && m < firstErr) firstErr = m;
                    pending &= ~(UINT64_C(1) << off);
                    progressed = true;
                }
            }
            if (!pending) break;
            if (!progressed) spinPoll(spins, bareSpins);
            else spins = 0;
        }
    } else {
        for (std::uint32_t m = base + 1; m < end; ++m) {
            unsigned spins = 0;
            while ((b2Lane_[m].seq.load(std::memory_order_relaxed) >> 19) != seq) spinPoll(spins, bareSpins);
            (void)b2Lane_[m].seq.load(std::memory_order_acquire);
            ccdMask |= b2Lane_[m].mask;
            if (__builtin_expect(packSummary, 0)) b2Summaries_[m] = b2Lane_[m].summary0;
            if (b2Lane_[m].error && m < firstErr) firstErr = m;
        }
    }
    // All local siblings in physical CCD c have completed Phase 1 + Phase 2 (release-acquire):
    // CCD leader checks physical CCD-local round_flags_[c] (noexcept).
    const std::uint64_t ccdRoundDirty =
        (!roundDirty || roundDirty(self, c)) ? (UINT64_C(1) << c) : 0ULL;

    SenderMask globMask = ccdMask;
    std::uint64_t globRoundDirty = ccdRoundDirty;
    constexpr unsigned activeCcds = (threads + physCores - 1U) / physCores;
    if constexpr (physGroups > 1) {
        if (b2ReduceMode_ == 2U && activeCcds >= 2U) {
            // Selectable dissemination/butterfly all-reduce: ceil(log2(P)) parallel rounds,
            // double-buffered by (seq & 1) for zero overwrite risk, pure L3-local release.
            const unsigned buf = static_cast<unsigned>(seq & 1ULL);
            unsigned k = 0;
            for (unsigned dist = 1U; dist < activeCcds; dist <<= 1, ++k) {
                auto& mySlot = b2Bfly_[buf][k][c];
                mySlot.mask = globMask;
                mySlot.roundDirty = globRoundDirty;
                mySlot.firstErr = firstErr;
                mySlot.seq.store(seq, std::memory_order_release);

                const unsigned src = (c + activeCcds - dist) % activeCcds;
                const auto& peerSlot = b2Bfly_[buf][k][src];
                unsigned spins = 0;
                while (peerSlot.seq.load(std::memory_order_relaxed) != seq) spinPoll(spins, bareSpins);
                (void)peerSlot.seq.load(std::memory_order_acquire);
                globMask |= peerSlot.mask;
                globRoundDirty |= peerSlot.roundDirty;
                if (peerSlot.firstErr < firstErr) firstErr = peerSlot.firstErr;
            }
            const bool failed = (firstErr != UINT32_MAX);
            if (c == 0) {
                b2FirstErr_ = firstErr;
                lastRoundDirtyMask_ = globRoundDirty;
                if (sampleProfile) profActivePopSum_ += static_cast<std::uint64_t>(senderMaskPopcount(globMask));
            }
            b2CcdRel_[c].activeMask = globMask;
            b2CcdRel_[c].failed = failed;
            b2CcdRel_[c].seq.store(seq, std::memory_order_release);
            activeMask = globMask;
            return !failed;
        }

        if (c != 0) {
            b2Ccd_[c].mask = ccdMask;
            b2Ccd_[c].roundDirty = ccdRoundDirty;
            b2Ccd_[c].firstErr = firstErr;
            b2Ccd_[c].seq.store(seq, std::memory_order_release);
            unsigned spins = 0;
            while (b2CcdRel_[c].seq.load(std::memory_order_relaxed) != seq) spinPoll(spins, bareSpins);
            (void)b2CcdRel_[c].seq.load(std::memory_order_acquire);
            activeMask = b2CcdRel_[c].activeMask;
            return !b2CcdRel_[c].failed;
        }

        if (b2ReduceMode_ == 1U && activeCcds > 2U && activeCcds <= 64U) {
            std::uint64_t pending = (~UINT64_C(0) >> (64U - activeCcds)) & ~UINT64_C(1);
            unsigned spins = 0;
            while (pending) {
                std::uint64_t scan = pending;
                bool progressed = false;
                while (scan) {
                    const auto rc = static_cast<std::uint32_t>(std::countr_zero(scan));
                    scan &= scan - 1ULL;
                    if (b2Ccd_[rc].seq.load(std::memory_order_relaxed) == seq) {
                        (void)b2Ccd_[rc].seq.load(std::memory_order_acquire);
                        globMask |= b2Ccd_[rc].mask;
                        globRoundDirty |= b2Ccd_[rc].roundDirty;
                        if (b2Ccd_[rc].firstErr < firstErr) firstErr = b2Ccd_[rc].firstErr;
                        pending &= ~(UINT64_C(1) << rc);
                        progressed = true;
                    }
                }
                if (!pending) break;
                if (!progressed) spinPoll(spins, bareSpins);
                else spins = 0;
            }
        } else {
            for (std::uint32_t rc = 1; rc < activeCcds; ++rc) {
                unsigned spins = 0;
                while (b2Ccd_[rc].seq.load(std::memory_order_relaxed) != seq) spinPoll(spins, bareSpins);
                (void)b2Ccd_[rc].seq.load(std::memory_order_acquire);
                globMask |= b2Ccd_[rc].mask;
                globRoundDirty |= b2Ccd_[rc].roundDirty;
                if (b2Ccd_[rc].firstErr < firstErr) firstErr = b2Ccd_[rc].firstErr;
            }
        }
    }
    b2FirstErr_ = firstErr;
    lastRoundDirtyMask_ = globRoundDirty;
    const bool failed = (firstErr != UINT32_MAX);
    // Pipelined remote-first direct per-CCD broadcast (skipped at compile time when P == 1).
    if constexpr (physGroups > 1) {
        for (std::uint32_t rc = 1; rc < activeCcds; ++rc) {
            b2CcdRel_[rc].activeMask = globMask;
            b2CcdRel_[rc].failed = failed;
            b2CcdRel_[rc].seq.store(seq, std::memory_order_release);
        }
    }
    b2CcdRel_[0].activeMask = globMask;
    b2CcdRel_[0].failed = failed;
    b2CcdRel_[0].seq.store(seq, std::memory_order_release);
    if (sampleProfile) profActivePopSum_ += static_cast<std::uint64_t>(senderMaskPopcount(globMask));
    activeMask = globMask;
    return !failed;
}

template<bool Sample>
bool HierStateCutPlan::executeCore(
    ThreadPool& pool, Runtime& runtime, void* self,
    std::uint64_t seq, std::uint64_t localEpochShift,
    std::uint32_t oooWindow, unsigned barrierBareSpins, unsigned localBareSpins,
    CommitLocalFn commitLocalNba, CommitExportFn commitExports,
    CommitExportSummaryFn commitExportsSummary,
    PullFn pullTargets, PullWithSummaryFn pullTargetsSummary,
    ReplayGateFn replayGate, RoundDirtyFn roundDirty,
    const ShadowHooks& shadowHooks,
    bool sampleProfile, bool dumpTasks, bool warmupCal, std::uint32_t t,
    std::uint64_t prevAsyncSeq)
{
    const auto isl = t / islandLanes;
    const auto il = t % islandLanes;
    const auto c = t / physCores;
    const auto l = t % physCores;
    const bool prof = sampleProfile;
    const bool trackP1 = prof && dumpFrontierEnabled_ && frontierDetail_ != 0;

    if (__builtin_expect(static_cast<bool>(b1Lane_[t].error), 0)) b1Lane_[t].error = {};
    if (__builtin_expect(static_cast<bool>(b2Lane_[t].error), 0)) b2Lane_[t].error = {};
    if (prof) {
        prof_[t].curCompleted = false;
        if (trackP1) {
            prof_[t].p1Stats = {};
            prof_[t].p1Stats.scan.enabled = frontierDetail_ == 2;
        }
    }
    if (__builtin_expect(warmupCal, 0)) prof_[t].calDone = false;

    const auto t0 = prof ? sampleTicks() : 0;
    bool again = false;
    try {
        again = islands_[isl].template executeLocal<Sample>(
            self, il, localEpochShift, oooWindow, localBareSpins, dumpTasks,
            trackP1 ? &prof_[t].p1Stats : nullptr);
    } catch (...) {
        b1Lane_[t].error = std::current_exception();
        again = false;
    }
    const auto t1 = prof ? sampleTicks() : 0;

    constexpr unsigned activeCcds = (threads + physCores - 1U) / physCores;
    const bool useB1Local = (physGroups > 1) && b1LocalOnly_ && shadowHooks.b1LocalEligible &&
        shadowHooks.pullDefer && shadowHooks.flushShadows && shadowHooks.rollbackExports &&
        streamingP2P3_ && !replayGate && !commitLocalNba && !pullTargetsSummary &&
        activeCcds >= 2U && activeCcds <= 64U;

    if constexpr (physGroups > 1) {
        if (useB1Local) {
            // P11D-1 + P12D-2/3 + W14: Single-word packed 1-hop local all-to-all B1 & B2 +
            // single-word packed 128B-isolated p2Pub_ + persistent per-lane ShadowDeferBuf +
            // per-batch streaming shadow drain (non-anchors direct + <=8B anchors pre-read in slack)!
            // Publish P1 status even on cancellation. Only prerequisites gate speculative P2.
            const bool myP1Exit = runtime.hasDeferredExit();
            const bool myP1Err = static_cast<bool>(b1Lane_[t].error);
            const auto b1Word = (seq << 2) | (myP1Exit ? 2ULL : 0ULL) | (myP1Err ? 1ULL : 0ULL);
            b1Lane_[t].seq.store(b1Word, std::memory_order_release);

            std::uint32_t localP1Err = myP1Err ? t : UINT32_MAX;
            bool localP1Exit = myP1Exit;
            const auto base = c * physCores;
            const auto end = std::min<std::uint32_t>(base + physCores, threads);
            const auto allSib = (end - base >= 64U)
                ? ~UINT64_C(0) : ((UINT64_C(1) << ((end - base) & 63U)) - 1ULL);
            std::uint64_t prereq = allSib;
            if constexpr (physCores <= 8U) {
                if (b1PrereqMaskEnabled_ && shadowHooks.b1PrereqMask && islands_[isl].compilerHomes_)
                    prereq &= shadowHooks.b1PrereqMask[t];
            }
            const auto gatherP1 = [&](std::uint64_t pend) {
                std::uint32_t wakeSpins = 0;
                unsigned spins = 0;
                while (pend) {
                    std::uint64_t sc = pend;
                    bool progressed = false;
                    while (sc) {
                        const auto off = static_cast<std::uint32_t>(std::countr_zero(sc));
                        sc &= sc - 1ULL;
                        const auto m = base + off;
                        const auto raw = b1Lane_[m].seq.load(std::memory_order_relaxed);
                        if ((raw >> 2) == seq) {
                            const auto acq = b1Lane_[m].seq.load(std::memory_order_acquire);
                            if (__builtin_expect((acq & 3ULL) != 0ULL, 0)) {
                                if ((acq & 1ULL) && m < localP1Err) localP1Err = m;
                                if (acq & 2ULL) localP1Exit = true;
                            }
                            pend &= ~(UINT64_C(1) << off);
                            progressed = true;
                        }
                    }
                    if (!pend) break;
                    if (!progressed) {
                        if (l == 0 && ++wakeSpins == 4096U) { pool.wakeParked(pool.allCcdMask()); wakeSpins = 0; }
                        spinPoll(spins, barrierBareSpins);
                    } else {
                        spins = 0;
                    }
                }
            };
            if (end - base <= 64U) {
                gatherP1(prereq & ~(UINT64_C(1) << (l & 63U)));
            } else {
                for (std::uint32_t m = base; m < end; ++m) {
                    if (m == t) continue;
                    std::uint32_t wakeSpins = 0;
                    unsigned spins = 0;
                    while ((b1Lane_[m].seq.load(std::memory_order_relaxed) >> 2) != seq) {
                        if (l == 0 && ++wakeSpins == 4096U) { pool.wakeParked(pool.allCcdMask()); wakeSpins = 0; }
                        spinPoll(spins, barrierBareSpins);
                    }
                    const auto acq = b1Lane_[m].seq.load(std::memory_order_acquire);
                    if (__builtin_expect((acq & 3ULL) != 0ULL, 0)) {
                        if ((acq & 1ULL) && m < localP1Err) localP1Err = m;
                        if (acq & 2ULL) localP1Exit = true;
                    }
                }
            }
            const bool localOk = (localP1Err == UINT32_MAX) && !localP1Exit;
            if (prevAsyncSeq != 0ULL) {
                // Mode 2 cross-cycle safety: ensure ALL remote CCDs finished P3(seq-1) reading
                // canonical srcPools and exported_changed_ BEFORE any lane commits P2(seq)!
                pool.waitHierFastSeqDone(prevAsyncSeq, barrierBareSpins);
            }
            const auto t2 = prof ? sampleTicks() : 0;

            // Step 2: Speculative P2 after all canonical readers and staging writers finish.
            SenderMask localChanged{};
            std::uint64_t localDstCcds = 0U;
            const bool useDstFilter = (physGroups > 1U && physGroups <= 16U) && b2DstFilter_ && (shadowHooks.commitExportsDst != nullptr);
            if (localOk) {
                try {
                    if (useDstFilter) {
                        again |= shadowHooks.commitExportsDst(self, t, localChanged, localDstCcds);
                    } else if (commitExports) {
                        again |= commitExports(self, t, localChanged);
                        localDstCcds = 0xffffU;
                    }
                } catch (...) {
                    b2Lane_[t].error = std::current_exception();
                    localChanged = SenderMask{};
                    localDstCcds = 0U;
                }
            } else {
                again = false;
            }
            const auto t3 = (prof || warmupCal) ? sampleTicks() : 0;
            if (__builtin_expect(warmupCal, 0)) {
                prof_[t].calT3 = t3;
                prof_[t].calDone = true;
            }

            // W14.3 + W15: Adaptive Lightest-P2 B2 Leader + bit-level dst-CCD filter in CL0!
            // Non-leader lanes publish 1 atomic word and immediately start draining ready remote CCDs in P3.
            constexpr std::uint64_t allCcdBits = (activeCcds >= 64U) ? ~UINT64_C(0) : ((UINT64_C(1) << (activeCcds & 63U)) - 1ULL);
            SenderMask readyMask{};
            SenderMask totalActive{};
            std::uint32_t localFirstP2Err = b2Lane_[t].error ? t : UINT32_MAX;
            std::uint64_t localRoundDirty = 0;
            bool localCcdAgain = false;
            bool localNeedEvent = false;
            std::uint64_t pendingCcds = allCcdBits & ~(UINT64_C(1) << c);
            const std::uint32_t b2Lead = (physCores <= 8U && b2LeaderOnly_ && b2LightLeader_) ? b2Leader_[c] : 0U;
            const bool isB2Leader = (l == b2Lead);
            if constexpr (physCores <= 8U) {
                const bool myActive = localOk && senderMaskTest(localChanged, t);
                const bool myAgain = localOk && again;
                // Bit 0 summarizes *this lane's* failure/exit in either phase.
                // Acquire of B2 also orders the earlier B1 status and exception.
                const bool myFailure = myP1Err || myP1Exit || static_cast<bool>(b2Lane_[t].error);
                const auto myDstBits = myActive ? localDstCcds : 0ULL;
                b2Lane_[t].destinations = myDstBits;
                constexpr auto stride = (threads + 47U) / 48U;
                constexpr auto bucketCount = (threads + stride - 1) / stride;
                const auto bucket = t / stride;
                const auto b2Word = (seq << 19) |
                                    (myAgain ? 4ULL : 0ULL) |
                                    (myActive ? 2ULL : 0ULL) |
                                    (myFailure ? 1ULL : 0ULL);
                b2Lane_[t].seq.store(b2Word, std::memory_order_release);

                const bool doLocalGather = isB2Leader || !b2LeaderOnly_;
                if (doLocalGather) {
                    localCcdAgain = myAgain;
                    std::uint8_t localCcdBits = myActive ? static_cast<std::uint8_t>(1U << l) : 0U;
                    std::uint8_t dstMasks[bucketCount]{};
                    if constexpr (physGroups <= 16U) {
                        if (useDstFilter && myActive) {
                            const auto selfBit = static_cast<std::uint8_t>(1U << l);
                            auto dm = myDstBits & ((UINT64_C(1) << bucketCount) - 1);
                            while (dm) {
                                const auto d = static_cast<unsigned>(std::countr_zero(dm));
                                dstMasks[d] |= selfBit;
                                dm &= dm - 1;
                            }
                        }
                    }
                    const auto absorbLane = [&](std::uint32_t off, std::uint32_t m, std::uint64_t acq) noexcept {
                        if (acq & 4ULL) localCcdAgain = true;
                        if (acq & 2ULL) {
                            const auto lb = static_cast<std::uint8_t>(1U << off);
                            localCcdBits |= lb;
                            if constexpr (physGroups <= 16U) {
                                if (useDstFilter) {
                                    auto dm = b2Lane_[m].destinations & ((UINT64_C(1) << bucketCount) - 1);
                                    while (dm) {
                                        const auto d = static_cast<unsigned>(std::countr_zero(dm));
                                        dstMasks[d] |= lb;
                                        dm &= dm - 1;
                                    }
                                }
                            }
                        }
                        if (__builtin_expect((acq & 1ULL) != 0ULL, 0)) {
                            const auto status = b1Lane_[m].seq.load(std::memory_order_relaxed);
                            if ((status & 1ULL) && m < localP1Err) localP1Err = m;
                            if (status & 2ULL) localP1Exit = true;
                            if (b2Lane_[m].error && m < localFirstP2Err) localFirstP2Err = m;
                        }
                    };
                    if ((end - base) > 2U) {
                        const std::uint64_t allSib = ((UINT64_C(1) << (end - base)) - 1ULL);
                        std::uint64_t pend = allSib & ~(UINT64_C(1) << l);
                        unsigned spins = 0;
                        while (pend) {
                            std::uint64_t sc = pend;
                            bool progressed = false;
                            while (sc) {
                                const auto off = static_cast<std::uint32_t>(std::countr_zero(sc));
                                sc &= sc - 1ULL;
                                const auto m = base + off;
                                const auto raw = b2Lane_[m].seq.load(std::memory_order_relaxed);
                                if ((raw >> 19) == seq) {
                                    const auto acq = b2Lane_[m].seq.load(std::memory_order_acquire);
                                    absorbLane(off, m, acq);
                                    pend &= ~(UINT64_C(1) << off);
                                    progressed = true;
                                }
                            }
                            if (!pend) break;
                            if (!progressed) spinPoll(spins, barrierBareSpins);
                            else spins = 0;
                        }
                    } else {
                        for (std::uint32_t m = base; m < end; ++m) {
                            if (m == t) continue;
                            unsigned spins = 0;
                            while ((b2Lane_[m].seq.load(std::memory_order_relaxed) >> 19) != seq)
                                spinPoll(spins, barrierBareSpins);
                            const auto acq = b2Lane_[m].seq.load(std::memory_order_acquire);
                            absorbLane(m - base, m, acq);
                        }
                    }
                    const std::uint8_t mySelfPullBits = (physGroups <= 16U && useDstFilter) ? dstMasks[bucket] : localCcdBits;
                    senderMaskOrLaneBits(readyMask, base, mySelfPullBits);
                    if (t == 0) senderMaskOrLaneBits(totalActive, base, localCcdBits);
                    if (isB2Leader || t == 0) {
                        const bool ccdP1Ok = (localP1Err == UINT32_MAX) && !localP1Exit;
                        if (shadowHooks.roundFlagsMask) {
                            const std::uint8_t rMask = ccdP1Ok ? shadowHooks.roundFlagsMask(self, c) : 0U;
                            localRoundDirty = (rMask & 1U) ? (UINT64_C(1) << c) : 0ULL;
                            localNeedEvent = (rMask & 2U) != 0U;
                        } else {
                            const bool dirty = ccdP1Ok && (!roundDirty || roundDirty(self, c));
                            localRoundDirty = dirty ? (UINT64_C(1) << c) : 0ULL;
                            localNeedEvent = dirty;
                        }
                    }
                    if (isB2Leader) {
                        const bool hasP1Err = (localP1Err != UINT32_MAX);
                        const bool hasP2Err = (localFirstP2Err != UINT32_MAX);
                        const std::uint64_t pubWord =
                            (seq << 14) |
                            (static_cast<std::uint64_t>(localCcdBits) << 6) |
                            (localCcdAgain ? 32ULL : 0ULL) |
                            (localNeedEvent ? 16ULL : 0ULL) |
                            (localRoundDirty ? 8ULL : 0ULL) |
                            (localP1Exit ? 4ULL : 0ULL) |
                            (hasP1Err ? 2ULL : 0ULL) |
                            (hasP2Err ? 1ULL : 0ULL);
                        // Spread waiting CCDs across independent cache lines with the same commit status.
                        for (unsigned i = 0; i <= publicationMask_; ++i) {
                            auto& pub = p2Pub_[i * physGroups + c];
                            if (__builtin_expect(hasP1Err || hasP2Err, 0)) {
                                pub.firstP1Err = localP1Err;
                                pub.firstErr = localFirstP2Err;
                            }
                            if constexpr (physGroups <= 16U) {
                                if (useDstFilter) std::memcpy(pub.receiverMask.data(), dstMasks, bucketCount);
                            }
                            pub.packed.store(pubWord, std::memory_order_release);
                        }
                    }
                } else {
                    // P3 may overwrite a sibling's P1 activation bytes or remote
                    // shadows. Acquire remaining P1 lanes *after* publishing B2,
                    // without waiting for their commits. Own CCD publication
                    // carries the full leader reduction, including late failures.
                    gatherP1(allSib & ~prereq);
                    pendingCcds = allCcdBits;
                }
            } else {
                b2Lane_[t].mask = localOk ? localChanged : SenderMask{};
                b2Lane_[t].laneAgain = localOk && again;
                b2Lane_[t].seq.store(seq << 19, std::memory_order_release);
                readyMask = localOk ? localChanged : SenderMask{};
                localCcdAgain = localOk && again;
                for (std::uint32_t m = base; m < end; ++m) {
                    if (m == t) continue;
                    unsigned spins = 0;
                    while ((b2Lane_[m].seq.load(std::memory_order_relaxed) >> 19) != seq)
                        spinPoll(spins, barrierBareSpins);
                    (void)b2Lane_[m].seq.load(std::memory_order_acquire);
                    readyMask |= b2Lane_[m].mask;
                    localCcdAgain |= b2Lane_[m].laneAgain;
                    if (b2Lane_[m].error && m < localFirstP2Err) localFirstP2Err = m;
                }
                if (t == 0) totalActive = readyMask;
                if (l == 0) {
                    if (shadowHooks.roundFlagsMask) {
                        const std::uint8_t rMask = localOk ? shadowHooks.roundFlagsMask(self, c) : 0U;
                        localRoundDirty = (rMask & 1U) ? (UINT64_C(1) << c) : 0ULL;
                        localNeedEvent = (rMask & 2U) != 0U;
                    } else {
                        const bool dirty = localOk && (!roundDirty || roundDirty(self, c));
                        localRoundDirty = dirty ? (UINT64_C(1) << c) : 0ULL;
                        localNeedEvent = dirty;
                    }
                    auto& pub = p2Pub_[c];
                    pub.activeMask = readyMask;
                    pub.roundDirty = localRoundDirty;
                    pub.firstErr = localFirstP2Err;
                    pub.firstP1Err = localP1Err;
                    pub.p1Exit = localP1Exit;
                    pub.ccdAgain = localCcdAgain;
                    pub.needEvent = localNeedEvent;
                    pub.seq.store(seq, std::memory_order_release);
                }
            }
            const auto t4 = prof ? sampleTicks() : 0;

            // Step 3: Streaming P3 with persistent per-lane ShadowDeferBuf + dst-CCD filtered masks!
            auto& deferBuf = deferBufs_[t];
            deferBuf.clear();
            std::uint32_t firstP1Err = localP1Err;
            bool anyP1Exit = localP1Exit;
            std::uint32_t firstP2Err = localFirstP2Err;
            std::uint64_t globRoundDirty = (t == 0) ? localRoundDirty : 0ULL;
            bool globalAgain = (t == 0) ? localCcdAgain : false;
            bool anyNeedEvent = (t == 0) ? localNeedEvent : false;
            const auto pollRemotePub = [&](std::uint32_t rc, SenderMask& dstMask) noexcept -> bool {
                if constexpr (physCores <= 8U) {
                    const auto& pub = p2Pub_[(c & publicationMask_) * physGroups + rc];
                    const auto raw = pub.packed.load(std::memory_order_relaxed);
                    if ((raw >> 14) != seq) return false;
                    const auto acq = pub.packed.load(std::memory_order_acquire);
                    if (__builtin_expect((acq & 7ULL) != 0ULL, 0)) {
                        if (acq & 4ULL) anyP1Exit = true;
                        if ((acq & 2ULL) && pub.firstP1Err < firstP1Err) firstP1Err = pub.firstP1Err;
                        if ((acq & 1ULL) && pub.firstErr < firstP2Err) firstP2Err = pub.firstErr;
                    }
                    if (t == 0) {
                        if (acq & 8ULL) globRoundDirty |= (UINT64_C(1) << rc);
                        if (acq & 16ULL) anyNeedEvent = true;
                        if (acq & 32ULL) globalAgain = true;
                    }
                    const auto rawBits = static_cast<std::uint8_t>((acq >> 6) & 0xffULL);
                    std::uint8_t pullBits = rawBits;
                    if constexpr (physGroups <= 16U) {
                        if (useDstFilter) pullBits = pub.receiverMask[t / ((threads + 47U) / 48U)];
                    }
                    if (pullBits) senderMaskOrLaneBits(dstMask, rc * physCores, pullBits);
                    if (t == 0 && rawBits) senderMaskOrLaneBits(totalActive, rc * physCores, rawBits);
                    return true;
                } else {
                    if (p2Pub_[rc].seq.load(std::memory_order_relaxed) != seq) return false;
                    (void)p2Pub_[rc].seq.load(std::memory_order_acquire);
                    if (p2Pub_[rc].firstP1Err < firstP1Err) firstP1Err = p2Pub_[rc].firstP1Err;
                    anyP1Exit |= p2Pub_[rc].p1Exit;
                    if (p2Pub_[rc].firstErr < firstP2Err) firstP2Err = p2Pub_[rc].firstErr;
                    if (t == 0) {
                        globRoundDirty |= p2Pub_[rc].roundDirty;
                        globalAgain |= p2Pub_[rc].ccdAgain;
                        anyNeedEvent |= p2Pub_[rc].needEvent;
                    }
                    const auto am = p2Pub_[rc].activeMask;
                    dstMask |= am;
                    if (t == 0) totalActive |= am;
                    return true;
                }
            };
            {
                std::uint64_t sc = pendingCcds;
                while (sc) {
                    const auto rc = static_cast<std::uint32_t>(std::countr_zero(sc));
                    sc &= sc - 1ULL;
                    if (pollRemotePub(rc, readyMask))
                        pendingCcds &= ~(UINT64_C(1) << rc);
                }
            }
            const bool doStreamDrain = streamingShadowDrain_ && (shadowHooks.drainShadowBatch != nullptr);
            if (readyMask && firstP1Err == UINT32_MAX && !anyP1Exit && firstP2Err == UINT32_MAX) {
                shadowHooks.pullDefer(self, t, readyMask, &deferBuf);
                if (doStreamDrain && !deferBuf.batchEmpty())
                    shadowHooks.drainShadowBatch(self, deferBuf, pendingCcds == 0ULL);
            }
            std::uint32_t wakeSpins = 0;
            while (pendingCcds) {
                SenderMask batchMask{};
                std::uint64_t sc = pendingCcds;
                bool progressed = false;
                while (sc) {
                    const auto rc = static_cast<std::uint32_t>(std::countr_zero(sc));
                    sc &= sc - 1ULL;
                    if (pollRemotePub(rc, batchMask)) {
                        pendingCcds &= ~(UINT64_C(1) << rc);
                        progressed = true;
                    }
                }
                if (batchMask && firstP1Err == UINT32_MAX && !anyP1Exit && firstP2Err == UINT32_MAX) {
                    shadowHooks.pullDefer(self, t, batchMask, &deferBuf);
                    if (doStreamDrain && !deferBuf.batchEmpty())
                        shadowHooks.drainShadowBatch(self, deferBuf, pendingCcds == 0ULL);
                    wakeSpins = 0;
                } else if (!progressed) {
                    if (isB2Leader && ++wakeSpins == 4096U) { pool.wakeParked(pool.allCcdMask()); wakeSpins = 0; }
                    ThreadPool::spinPause();
                } else {
                    wakeSpins = 0;
                }
            }
            const bool globalOk = (firstP1Err == UINT32_MAX) && !anyP1Exit && (firstP2Err == UINT32_MAX);
            if (__builtin_expect(globalOk, 1)) {
                if (t == 0) {
                    b1LocalAborted_ = false;
                    lastRoundDirtyMask_ = globRoundDirty;
                    if (prof) profActivePopSum_ += static_cast<std::uint64_t>(senderMaskPopcount(totalActive));
                    const bool allowAsync =
                        (asyncP3Mode_ >= 1U) &&
                        (shadowHooks.roundFlagsMask != nullptr) &&
                        !Sample && !sampleProfile && !warmupCal && !dumpTasks &&
                        !globalAgain && !anyNeedEvent && !runtime.hasDeferredTasks();
                    pool.setHierFastAsyncExit(allowAsync);
                }
                if (!deferBuf.empty()) shadowHooks.flushShadows(self, deferBuf);
            } else {
                // Abort/exit/exception: rollback anchors remain 100% intact for quiescent root rollback!
                deferBuf.clear();
                again = false;
                if (t == 0) {
                    b1LocalAborted_ = true;
                    lastAborted_ = true;
                    b1FirstErr_ = firstP1Err;
                    b2FirstErr_ = firstP2Err;
                    lastRoundDirtyMask_ = 0ULL;
                }
            }
            const auto t5 = prof ? sampleTicks() : 0;
            if (prof) {
                auto& lp = prof_[t];
                lp.p1Ticks += t1 - t0;
                lp.b1Ticks += t2 - t1;
                lp.p2Ticks += t3 - t2;
                lp.b2Ticks += t4 - t3;
                lp.p3Ticks += t5 - t4;
                lp.curT0 = t0;
                lp.curT1 = t1;
                lp.curT2 = t2;
                lp.curT3 = t3;
                lp.curT4 = t4;
                lp.curT5 = t5;
                lp.curCompleted = true;
            }
            return again;
        }
    }

    if (prevAsyncSeq != 0ULL) {
        pool.waitHierFastSeqDone(prevAsyncSeq, barrierBareSpins);
    }
    const auto decision = gatherReplayRelease(pool, runtime, self, replayGate, seq, barrierBareSpins, t, c, l);
    const auto t2 = prof ? sampleTicks() : 0;
    if (decision != B1Decision::Commit) {
        if (t == 0) {
            lastAborted_ = true;
            lastRoundDirtyMask_ = 0ULL;
        }
        if (prof) {
            prof_[t].p1Ticks += t1 - t0;
            prof_[t].b1Ticks += t2 - t1;
        }
        return false;
    }

    SenderMask localChanged{};
    std::uint64_t localSummary0 = 0;
    try {
        if (commitLocalNba) again |= commitLocalNba(self, t);
        if (commitExportsSummary) again |= commitExportsSummary(self, t, localChanged, localSummary0);
        else if (commitExports) again |= commitExports(self, t, localChanged);
    } catch (...) {
        b2Lane_[t].error = std::current_exception();
        localChanged = SenderMask{};
        localSummary0 = 0;
    }
    const auto t3 = prof ? sampleTicks() : 0;

    std::uint64_t t4 = 0;
    if constexpr (physGroups > 1) {
        if (streamingP2P3_ && !pullTargetsSummary && activeCcds >= 2U && activeCcds <= 64U) {
            // P10D-1: Lock-free streaming per-CCD p2 -> batched p3_pull (eliminates cross-CCD b2!).
            // Step A: Pure L3-local intra-CCD p2 gather + separate p2Loc_[c] (L3-local) and p2Pub_[c] (remote).
            b2Lane_[t].mask = localChanged;
            b2Lane_[t].seq.store(seq << 19, std::memory_order_release);

            SenderMask localCcdMask{};
            std::uint64_t localRoundDirty = 0;
            std::uint32_t localFirstErr = UINT32_MAX;
            if (l == 0) {
                localCcdMask = localChanged;
                localFirstErr = b2Lane_[t].error ? t : UINT32_MAX;
                const auto base = c * physCores;
                const auto end = std::min<std::uint32_t>(base + physCores, threads);
                if ((end - base) > 2U && (end - base) <= 64U) {
                    const std::uint64_t allSib = ((end - base) >= 64U)
                        ? ~UINT64_C(0) : ((UINT64_C(1) << ((end - base) & 63U)) - 1ULL);
                    std::uint64_t pend = allSib & ~UINT64_C(1);
                    unsigned spins = 0;
                    while (pend) {
                        std::uint64_t sc = pend;
                        bool progressed = false;
                        while (sc) {
                            const auto off = static_cast<std::uint32_t>(std::countr_zero(sc));
                            sc &= sc - 1ULL;
                            const auto m = base + off;
                            if ((b2Lane_[m].seq.load(std::memory_order_relaxed) >> 19) == seq) {
                                (void)b2Lane_[m].seq.load(std::memory_order_acquire);
                                localCcdMask |= b2Lane_[m].mask;
                                if (b2Lane_[m].error && m < localFirstErr) localFirstErr = m;
                                pend &= ~(UINT64_C(1) << off);
                                progressed = true;
                            }
                        }
                        if (!pend) break;
                        if (!progressed) spinPoll(spins, barrierBareSpins);
                        else spins = 0;
                    }
                } else {
                    for (std::uint32_t m = base + 1; m < end; ++m) {
                        unsigned spins = 0;
                        while ((b2Lane_[m].seq.load(std::memory_order_relaxed) >> 19) != seq) spinPoll(spins, barrierBareSpins);
                        (void)b2Lane_[m].seq.load(std::memory_order_acquire);
                        localCcdMask |= b2Lane_[m].mask;
                        if (b2Lane_[m].error && m < localFirstErr) localFirstErr = m;
                    }
                }
                // Release L3-local siblings FIRST (dedicated p2Loc_[c], zero remote readers!).
                auto& loc = p2Loc_[c];
                loc.activeMask = localCcdMask;
                loc.firstErr = localFirstErr;
                loc.seq.store(seq, std::memory_order_release);

                localRoundDirty = (!roundDirty || roundDirty(self, c)) ? (UINT64_C(1) << c) : 0ULL;
                auto& pub = p2Pub_[c];
                pub.activeMask = localCcdMask;
                pub.roundDirty = localRoundDirty;
                pub.firstErr = localFirstErr;
                pub.seq.store(seq, std::memory_order_release);
            } else {
                unsigned spins = 0;
                while (p2Loc_[c].seq.load(std::memory_order_relaxed) != seq) spinPoll(spins, barrierBareSpins);
                (void)p2Loc_[c].seq.load(std::memory_order_acquire);
                localCcdMask = p2Loc_[c].activeMask;
                localFirstErr = p2Loc_[c].firstErr;
            }
            t4 = prof ? sampleTicks() : 0;

            // Step B: Streaming batched p3_pull across physical CCDs as they finish p2!
            std::uint32_t firstErr = localFirstErr;
            std::uint64_t globRoundDirty = (t == 0) ? localRoundDirty : 0ULL;
            SenderMask totalActive = localCcdMask;
            constexpr std::uint64_t allCcdBits = (activeCcds >= 64U) ? ~UINT64_C(0) : ((UINT64_C(1) << (activeCcds & 63U)) - 1ULL);
            std::uint64_t pendingCcds = allCcdBits & ~(UINT64_C(1) << c);
            SenderMask readyMask = localCcdMask;
            {
                std::uint64_t sc = pendingCcds;
                while (sc) {
                    const auto rc = static_cast<std::uint32_t>(std::countr_zero(sc));
                    sc &= sc - 1ULL;
                    if (p2Pub_[rc].seq.load(std::memory_order_relaxed) == seq) {
                        (void)p2Pub_[rc].seq.load(std::memory_order_acquire);
                        if (p2Pub_[rc].firstErr < firstErr) firstErr = p2Pub_[rc].firstErr;
                        if (t == 0) globRoundDirty |= p2Pub_[rc].roundDirty;
                        const auto am = p2Pub_[rc].activeMask;
                        readyMask |= am;
                        totalActive |= am;
                        pendingCcds &= ~(UINT64_C(1) << rc);
                    }
                }
            }
            if (readyMask && firstErr == UINT32_MAX && pullTargets) {
                pullTargets(self, t, readyMask);
            }
            while (pendingCcds) {
                SenderMask batchMask{};
                std::uint64_t sc = pendingCcds;
                bool progressed = false;
                while (sc) {
                    const auto rc = static_cast<std::uint32_t>(std::countr_zero(sc));
                    sc &= sc - 1ULL;
                    if (p2Pub_[rc].seq.load(std::memory_order_relaxed) == seq) {
                        (void)p2Pub_[rc].seq.load(std::memory_order_acquire);
                        if (p2Pub_[rc].firstErr < firstErr) firstErr = p2Pub_[rc].firstErr;
                        if (t == 0) globRoundDirty |= p2Pub_[rc].roundDirty;
                        const auto am = p2Pub_[rc].activeMask;
                        batchMask |= am;
                        totalActive |= am;
                        pendingCcds &= ~(UINT64_C(1) << rc);
                        progressed = true;
                    }
                }
                if (batchMask && firstErr == UINT32_MAX && pullTargets) {
                    pullTargets(self, t, batchMask);
                } else if (!progressed) {
                    ThreadPool::spinPause();
                }
            }
            if (t == 0) {
                b2FirstErr_ = firstErr;
                lastRoundDirtyMask_ = globRoundDirty;
                if (prof) profActivePopSum_ += static_cast<std::uint64_t>(senderMaskPopcount(totalActive));
            }
        } else {
            SenderMask activeMask{};
            const bool packSummary = (pullTargetsSummary != nullptr);
            const bool ok2 = gatherOrRelease(self, roundDirty, seq, barrierBareSpins, prof, packSummary, t, c, l,
                                             localChanged, localSummary0, activeMask);
            t4 = prof ? sampleTicks() : 0;

            if (ok2 && activeMask) {
                if (pullTargetsSummary) pullTargetsSummary(self, t, activeMask, b2Summaries_.data());
                else if (pullTargets) pullTargets(self, t, activeMask);
            }
        }
    } else {
        SenderMask activeMask{};
        const bool packSummary = (pullTargetsSummary != nullptr);
        const bool ok2 = gatherOrRelease(self, roundDirty, seq, barrierBareSpins, prof, packSummary, t, c, l,
                                         localChanged, localSummary0, activeMask);
        t4 = prof ? sampleTicks() : 0;

        if (ok2 && activeMask) {
            if (pullTargetsSummary) pullTargetsSummary(self, t, activeMask, b2Summaries_.data());
            else if (pullTargets) pullTargets(self, t, activeMask);
        }
    }
    const auto t5 = prof ? sampleTicks() : 0;

    if (prof) {
        auto& lp = prof_[t];
        lp.p1Ticks += t1 - t0;
        lp.b1Ticks += t2 - t1;
        lp.p2Ticks += t3 - t2;
        lp.b2Ticks += t4 - t3;
        lp.p3Ticks += t5 - t4;
        lp.curT0 = t0;
        lp.curT1 = t1;
        lp.curT2 = t2;
        lp.curT3 = t3;
        lp.curT4 = t4;
        lp.curT5 = t5;
        lp.curCompleted = true;
    }
    return again;
}

template<bool Sample>
bool HierStateCutPlan::executeHierarchical(void* ptr, std::uint32_t t)
{
    auto& ctx = *static_cast<Context*>(ptr);
    return ctx.plan.template executeCore<Sample>(
        ctx.pool, ctx.runtime, ctx.self, ctx.seq, ctx.localEpochShift,
        ctx.oooWindow, ctx.barrierBareSpins, ctx.localBareSpins,
        ctx.commitLocalNba, ctx.commitExports, ctx.commitExportsSummary,
        ctx.pullTargets, ctx.pullTargetsSummary,
        ctx.replayGate, ctx.roundDirty, ctx.shadowHooks, ctx.sampleProfile, ctx.dumpTasks, ctx.warmupCal, t);
}

bool HierStateCutPlan::executeFastEntry(void* descPtr, std::uint32_t t, std::uint64_t seq, std::uint8_t flags)
{
    const auto& d = *static_cast<const FastDescriptor*>(descPtr);
    const auto barSeq = seq & UINT64_C(0xffffffff);
    const auto localEpochShift = barSeq << 32;
    const bool sampleProf = (flags & ThreadPool::kCmdHierProfile) != 0U;
    const bool doDump = (flags & ThreadPool::kCmdHierDump) != 0U;
    const bool warmupCal = (flags & ThreadPool::kCmdHierWarmup) != 0U;
    const std::uint64_t prevAsyncSeq =
        ((flags & ThreadPool::kCmdHierPrevAsync) != 0U) ? (seq - 1ULL) : 0ULL;
    if (__builtin_expect((flags & ThreadPool::kCmdHierSample) == 0U, 1)) {
        return d.plan->template executeCore<false>(
            *d.pool, *d.runtime, d.self, barSeq, localEpochShift,
            d.oooWindow, d.barrierBareSpins, d.localBareSpins,
            d.commitLocalNba, d.commitExports, d.commitExportsSummary,
            d.pullTargets, d.pullTargetsSummary,
            d.replayGate, d.roundDirty, d.shadowHooks, sampleProf, doDump, warmupCal, t, prevAsyncSeq);
    }
    return d.plan->template executeCore<true>(
        *d.pool, *d.runtime, d.self, barSeq, localEpochShift,
        d.oooWindow, d.barrierBareSpins, d.localBareSpins,
        d.commitLocalNba, d.commitExports, d.commitExportsSummary,
        d.pullTargets, d.pullTargetsSummary,
        d.replayGate, d.roundDirty, d.shadowHooks, sampleProf, doDump, warmupCal, t, prevAsyncSeq);
}

bool HierStateCutPlan::run(ThreadPool& pool, Runtime& runtime, void* self, std::uint64_t eval,
                           std::span<const IslandSpec> islands, bool freezeSchedule,
                           CommitLocalFn commitLocalNba, CommitExportFn commitExports,
                           PullFn pullTargets, ReplayGateFn replayGate,
                           RoundDirtyFn roundDirty, std::uint32_t mode,
                           CommitExportSummaryFn commitExportsSummary,
                           PullWithSummaryFn pullTargetsSummary,
                           ShadowHooks shadowHooks)
{
    initPolicy(pool.options(), freezeSchedule, mode);
    if (islands.size() != logicalIslands) throw std::logic_error("HierStateCutPlan island count mismatch");
    if (!islands_[0].built_) {
        bool anyCompilerDonate = false;
        for (unsigned isl = 0; isl < logicalIslands; ++isl) {
            islands_[isl].scheduleLocal(islands[isl], 0, 0, pool.options());
            islands_[isl].activeBuf_ = 0;
            if (prefetchIncoming_) islands_[isl].linkSources(0);
            if (donateEnabled_ && islandLanes > 1U && donateMaxSlots_ > 0U) {
                anyCompilerDonate |= islands_[isl].buildDonateSlots(
                    islands[isl], donateMinTicks_, donateMaxSlots_, /*compilerTaggedOnly=*/true);
            }
        }
        if (anyCompilerDonate) donateCalibrated_ = true;
        if (dumpTasksEnabled_) updateDumpFingerprint();
    }
    bool sampleFrontier = false;
    if (dumpFrontierEnabled_ && eval >= dumpFrontierWarmup_ &&
        frontierSamples_.size() < dumpFrontierMax_) {
        sampleFrontier = ((dumpFrontierInvocations_++ % dumpFrontierStride_) == 0ULL);
    }
    bool doDump = false;
    if (dumpTasksEnabled_) {
        ++dumpInvocations_;
        const auto* gate = pool.options().taskSample;
        if (eval >= dumpWarmup_ && (!gate || *gate)) {
            if (dumpWindowInvocations_ == 0) dumpWindowStartEval_ = eval;
            dumpLastEval_ = eval;
            doDump = ((dumpWindowInvocations_++ % dumpStride_) == 0ULL);
        }
    }
    const bool sampleProf = (profileEnabled_ && ((profCalls_++ % 127ULL) == 0ULL)) || sampleFrontier || doDump;
    if (sampleProf && profileEnabled_) ++profSampled_;
    b1FirstErr_ = UINT32_MAX;
    b2FirstErr_ = UINT32_MAX;
    b1LocalAborted_ = false;
    lastAborted_ = false;
    if (__builtin_expect(static_cast<bool>(replayError_), 0)) replayError_ = {};
    lastRoundDirtyMask_ = (physGroups >= 64U) ? ~UINT64_C(0) : ((UINT64_C(1) << (physGroups & 63U)) - 1ULL);

    const bool needB2Cal = !frozen_ && !b2LeaderCalibrated_ && shadowHooks.b1LocalEligible &&
        shadowHooks.pullDefer && shadowHooks.flushShadows && shadowHooks.rollbackExports &&
        streamingP2P3_ && !replayGate && !commitLocalNba && !pullTargetsSummary && b1LocalOnly_;
    const bool needDonateCal = !frozen_ && !donateCalibrated_ && donateEnabled_ && (islandLanes > 1U) && (donateMaxSlots_ > 0U);
    bool doWarmupB2 = false;
    bool doWarmupDonate = false;
    if (__builtin_expect(needB2Cal || needDonateCal, 0)) {
        const auto wc = warmupCalls_++;
        if (wc >= 8U && ((wc & 1U) == 0U)) {
            doWarmupB2 = needB2Cal;
            doWarmupDonate = needDonateCal;
        }
    }
    const bool doSample = (!frozen_ && eval >= nextSample_) || doWarmupDonate;
    const bool useFast = fastDispatchEnabled_ && (mode == 0U) && (pool.threadCount() == threads);
    const auto r0 = sampleProf ? sampleTicks() : 0;
    bool again = false;
    if (useFast) {
        // Quiescently reset barriers/progress if ThreadPool restarted (LightSSS stop/start) or 32-bit epoch wraps.
        const auto curPoolEpoch = pool.currentEpoch();
        const auto curPoolGen = pool.generation();
        if (__builtin_expect(curPoolGen != lastPoolGen_ || curPoolEpoch < lastPoolSeq_ ||
                             (curPoolEpoch >> 32) != (lastPoolSeq_ >> 32) ||
                             static_cast<std::uint32_t>(curPoolEpoch) == UINT32_MAX, 0)) {
            pool.quiesceHierFast();
            resetBarriersAndProgress();
            lastPoolGen_ = curPoolGen;
        }
        if (__builtin_expect(!fastInstalled_ || fastDesc_.pool != &pool || fastDesc_.runtime != &runtime ||
                             fastDesc_.self != self || fastDesc_.commitLocalNba != commitLocalNba ||
                             fastDesc_.commitExports != commitExports ||
                             fastDesc_.commitExportsSummary != commitExportsSummary ||
                             fastDesc_.pullTargets != pullTargets ||
                             fastDesc_.pullTargetsSummary != pullTargetsSummary ||
                             fastDesc_.replayGate != replayGate || fastDesc_.roundDirty != roundDirty ||
                             fastDesc_.shadowHooks.b1LocalEligible != shadowHooks.b1LocalEligible ||
                             fastDesc_.shadowHooks.pullDefer != shadowHooks.pullDefer ||
                             fastDesc_.shadowHooks.flushShadows != shadowHooks.flushShadows ||
                             fastDesc_.shadowHooks.rollbackExports != shadowHooks.rollbackExports ||
                             fastDesc_.shadowHooks.discardStaged != shadowHooks.discardStaged ||
                             fastDesc_.shadowHooks.b1PrereqMask != shadowHooks.b1PrereqMask ||
                             fastDesc_.shadowHooks.commitExportsDst != shadowHooks.commitExportsDst ||
                             fastDesc_.shadowHooks.drainShadowBatch != shadowHooks.drainShadowBatch ||
                             fastDesc_.shadowHooks.roundFlagsMask != shadowHooks.roundFlagsMask, 0)) {
            pool.quiesceHierFast();
            fastDesc_ = {&pool, &runtime, self, this, commitLocalNba, commitExports,
                         commitExportsSummary, pullTargets, pullTargetsSummary,
                         replayGate, roundDirty, shadowHooks, oooWindow_, barrierBareSpins_, localBareSpins_};
            asyncPool_ = &pool;
            asyncPoolAlive_ = pool.aliveToken();
            fastInstalled_ = true;
        }
        pool.installHierFast(&executeFastEntry, &fastDesc_);
        const std::uint8_t flags =
            (doSample ? ThreadPool::kCmdHierSample : 0U) |
            (sampleProf ? ThreadPool::kCmdHierProfile : 0U) |
            (doDump ? ThreadPool::kCmdHierDump : 0U) |
            (doWarmupB2 ? ThreadPool::kCmdHierWarmup : 0U);
        const std::uint8_t runAsyncMode = (sampleProf || doDump) ? 0U : asyncP3Mode_;
        again = pool.runHierFast(flags, runAsyncMode);
        lastPoolSeq_ = pool.currentEpoch();
    } else {
        pool.quiesceHierFast();
        if (lastPoolSeq_ != 0ULL) {
            resetBarriersAndProgress();
            lastPoolSeq_ = 0ULL;
        }
        if (++localEpoch_ == 0U) {
            for (auto& isl : islands_) isl.resetProgress();
            localEpoch_ = 1U;
        }
        // P8D-2 + W14.3: 44-bit sequence wrap quiescent reset for packed B1/B2/p2Pub slots.
        if (++seq_ >= (UINT64_C(1) << 44)) {
            resetBarriersAndProgress();
            seq_ = 1ULL;
            localEpoch_ = 1U;
        }
        const auto seq = seq_;
        const auto localEpochShift = static_cast<std::uint64_t>(localEpoch_) << 32;
        Context ctx{pool, runtime, self, *this, seq, localEpochShift, oooWindow_,
                    barrierBareSpins_, localBareSpins_,
                    commitLocalNba, commitExports, commitExportsSummary,
                    pullTargets, pullTargetsSummary, replayGate, roundDirty, shadowHooks,
                    sampleProf, doDump, doWarmupB2};
        if (!doSample) {
            again = pool.run(1, executeHierarchical<false>, &ctx, pool.allCcdMask());
        } else {
            again = pool.run(1, executeHierarchical<true>, &ctx, pool.allCcdMask());
        }
    }
    const auto r1 = sampleProf ? sampleTicks() : 0;
    if (sampleProf) {
        bool allDone = true;
        std::uint64_t f0 = r0, f1 = r0, f2 = r0, f3 = r0, f4 = r0, f5 = r0;
        for (unsigned t = 0; t < threads; ++t) {
            const auto& lp = prof_[t];
            if (!lp.curCompleted) { allDone = false; break; }
            if (lp.curT0 > f0) f0 = lp.curT0;
            if (lp.curT1 > f1) f1 = lp.curT1;
            if (lp.curT2 > f2) f2 = lp.curT2;
            if (lp.curT3 > f3) f3 = lp.curT3;
            if (lp.curT4 > f4) f4 = lp.curT4;
            if (lp.curT5 > f5) f5 = lp.curT5;
        }
        if (allDone && r1 >= f5) {
            if (doDump) {
                for (unsigned isl = 0; isl < logicalIslands; ++isl) {
                    std::uint64_t islMax = 0;
                    for (unsigned il = 0; il < islandLanes; ++il) {
                        const auto& lp = prof_[isl * islandLanes + il];
                        const std::uint64_t p1 = (lp.curT1 >= lp.curT0) ? (lp.curT1 - lp.curT0) : 0ULL;
                        if (p1 > islMax) islMax = p1;
                    }
                    dumpIslandP1MaxSum_[isl] += islMax;
                }
                ++dumpIslandSamples_;
            }
            if (profileEnabled_) {
                if (f1 < f0) f1 = f0;
                if (f2 < f1) f2 = f1;
                if (f3 < f2) f3 = f2;
                if (f4 < f3) f4 = f3;
                if (f5 < f4) f5 = f4;
                profDispFrontier_ += (f0 - r0);
                profP1Frontier_ += (f1 - f0);
                profB1Frontier_ += (f2 - f1);
                profP2Frontier_ += (f3 - f2);
                profB2Frontier_ += (f4 - f3);
                profP3Frontier_ += (f5 - f4);
                profJoinFrontier_ += (r1 - f5);
                profTotalFrontier_ += (r1 - r0);
                ++profFrontierSampled_;
            }
            if (sampleFrontier) {
                FrontierSample fs{};
                fs.eval = eval;
                fs.r0 = r0;
                fs.r1 = r1;
                for (unsigned t = 0; t < threads; ++t) {
                    const auto& lp = prof_[t];
                    fs.lanes[t] = {lp.curT0, lp.curT1, lp.curT2, lp.curT3, lp.curT4, lp.curT5,
                                   lp.p1Stats.bodyTicks, lp.p1Stats.blockedTicks, lp.p1Stats.waitCount, lp.p1Stats.scan};
                }
                frontierSamples_.push_back(fs);
            }
        }
    }
    bool didRollback = false;
    if (__builtin_expect(b1LocalAborted_, 0)) {
        b1LocalAborted_ = false;
        lastAborted_ = true;
        if (shadowHooks.rollbackExports) shadowHooks.rollbackExports(self);
        else if (shadowHooks.discardStaged) shadowHooks.discardStaged(self);
        didRollback = true;
        again = false;
    }
    const bool anyAbort = (b1FirstErr_ != UINT32_MAX) || static_cast<bool>(replayError_) ||
                          (b2FirstErr_ != UINT32_MAX) || runtime.hasDeferredExit();
    if (__builtin_expect(anyAbort && !didRollback, 0)) {
        if (shadowHooks.discardStaged) shadowHooks.discardStaged(self);
    }
    if (b1FirstErr_ != UINT32_MAX) {
        lastAborted_ = true;
        std::rethrow_exception(b1Lane_[b1FirstErr_].error);
    }
    if (replayError_) {
        lastAborted_ = true;
        std::rethrow_exception(replayError_);
    }
    if (b2FirstErr_ != UINT32_MAX) {
        lastAborted_ = true;
        std::rethrow_exception(b2Lane_[b2FirstErr_].error);
    }

    if (__builtin_expect(doWarmupB2 || doWarmupDonate, 0)) {
        if (doWarmupB2) {
            constexpr unsigned activeCcds = (threads + physCores - 1U) / physCores;
            for (unsigned cc = 0; cc < activeCcds; ++cc) {
                const auto base = cc * physCores;
                const auto end = std::min<unsigned>(base + physCores, threads);
                std::uint64_t minT3 = UINT64_MAX;
                bool allOk = true;
                for (unsigned m = base; m < end; ++m) {
                    if (!prof_[m].calDone) { allOk = false; break; }
                    if (prof_[m].calT3 < minT3) minT3 = prof_[m].calT3;
                }
                if (allOk && minT3 != UINT64_MAX) {
                    for (unsigned m = base; m < end; ++m)
                        b2CalT3RelSum_[m] += (prof_[m].calT3 - minT3);
                }
            }
        }
        if (++warmupSamples_ >= warmupTargetSamples_) {
            if (doWarmupB2) {
                constexpr unsigned activeCcds = (threads + physCores - 1U) / physCores;
                for (unsigned cc = 0; cc < activeCcds; ++cc) {
                    const auto base = cc * physCores;
                    const auto end = std::min<unsigned>(base + physCores, threads);
                    std::uint32_t bestL = 0U;
                    std::uint64_t bestSum = b2CalT3RelSum_[base];
                    for (unsigned m = base + 1U; m < end; ++m) {
                        if (b2CalT3RelSum_[m] < bestSum) {
                            bestSum = b2CalT3RelSum_[m];
                            bestL = m - base;
                        }
                    }
                    b2Leader_[cc] = static_cast<std::uint8_t>(bestL);
                }
                b2LeaderCalibrated_ = true;
            }
            if (doWarmupDonate) {
                const auto ws = warmupSamples_;
                for (unsigned isl = 0; isl < logicalIslands; ++isl) {
                    auto& plan = islands_[isl];
                    const auto nTasks = islands[isl].tasks.size();
                    plan.estimates_.resize(nTasks, 0ULL);
                    auto& activeLanes = plan.lanes_[plan.activeBuf_];
                    for (unsigned il = 0; il < islandLanes; ++il) {
                        activeLanes[il].blocked = activeLanes[il].peakBlocked = 0;
                        for (auto& c : activeLanes[il].cold) {
                            const auto sample = (ws > 1U) ? (c.ticks - c.peak) / (ws - 1U) : c.ticks;
                            if (c.id < nTasks) plan.estimates_[c.id] = ComputePlan::updatedCost(plan.estimates_[c.id], sample);
                            c.ticks = 0;
                            c.peak = 0;
                        }
                    }
                    (void)plan.buildDonateSlots(islands[isl], donateMinTicks_, donateMaxSlots_, /*compilerTaggedOnly=*/false);
                }
                donateCalibrated_ = true;
            }
        }
    }
    if (!frozen_ && eval >= nextSample_ && ++samples_ == window_) {
        // Quiescent double-buffered local schedule rebuild for all I islands (never migrates fixed owners).
        pool.quiesceHierFast();
        bool anySwapped = false;
        for (unsigned isl = 0; isl < logicalIslands; ++isl) {
            const unsigned nextBuf = 1U - islands_[isl].activeBuf_;
            if (islands_[isl].scheduleLocal(islands[isl], samples_, nextBuf, pool.options())) {
                if (!anySwapped && dumpTasksEnabled_) flushDumpWindow();
                islands_[isl].activeBuf_ = nextBuf;
                if (prefetchIncoming_) islands_[isl].linkSources(nextBuf);
                if (donateEnabled_ && islandLanes > 1U && donateMaxSlots_ > 0U)
                    (void)islands_[isl].buildDonateSlots(islands[isl], donateMinTicks_, donateMaxSlots_, false);
                anySwapped = true;
            }
        }
        if (anySwapped && dumpTasksEnabled_) updateDumpFingerprint();
        samples_ = 0;
        window_ = 128;
        nextSample_ = eval + sampleInterval;
    }
    if (__builtin_expect(dumpTasksEnabled_ && dumpWindowInvLimit_ > 0U &&
                         dumpWindowInvocations_ >= dumpWindowInvLimit_, 0)) {
        pool.quiesceHierFast();
        flushDumpWindow();
    }
    return again;
}

void ComputePlan::flushDumpWindow()
{
    if (!dumpTasksEnabled_ || dumpWindowInvocations_ == 0 || dumpLanes_.size() != lanes_.size()) return;
    const std::uint64_t guestCycles = (dumpLastEval_ >= dumpWindowStartEval_)
        ? (dumpLastEval_ - dumpWindowStartEval_ + 1ULL) : dumpWindowInvocations_;
    bool anySample = false;
    for (std::uint32_t t = 0; t < lanes_.size(); ++t) {
        const auto& lane = lanes_[t];
        auto& dl = dumpLanes_[t];
        const auto lim = std::min(lane.steps.size(), dl.calls.size());
        for (std::size_t s = 0; s < lim; ++s) {
            const auto sc = dl.calls[s];
            const auto tk = dl.ticks[s];
            if (sc == 0ULL) continue;
            anySample = true;
            dumpRecords_.push_back({
                dumpWindow_, dumpMode_, 0U, lane.steps[s].id, t,
                dumpWindowInvocations_, sc, tk, guestCycles
            });
            dl.calls[s] = 0;
            dl.ticks[s] = 0;
        }
    }
    if (anySample) ++dumpWindow_;
    dumpWindowInvocations_ = 0;
    dumpWindowStartEval_ = 0;
}

ComputePlan::~ComputePlan()
{
    if (!dumpTasksEnabled_) return;
    flushDumpWindow();
    constexpr unsigned physG = (GRHSIM_SIM_GROUPS > 0 ? GRHSIM_SIM_GROUPS : 1);
    constexpr unsigned physL = (GRHSIM_SIM_GROUP_CORES > 0 ? GRHSIM_SIM_GROUP_CORES : GRHSIM_SIM_THREADS);
    writeTaskCalibrationJson(
        dumpTasksPath_, "compute", dumpMode_, GRHSIM_SIM_THREADS, physG, physL,
        1U, GRHSIM_SIM_THREADS, oooWindow_, frozenPolicy_, invocations_,
        dumpWindow_, dumpSchedFingerprint_, dumpRecords_);
}

void ComputePlan::initPolicy(const ThreadPool& pool, Mode mode, bool freezeSchedule)
{
    if (initialized_) return;
    initialized_ = true;
    const auto& topo = pool.topology();
    const auto& options = pool.options();
    frozenPolicy_ = options.freeze.value_or(freezeSchedule);
    if (frozenPolicy_) nextSample_ = UINT64_MAX;
    fuseNba_ = options.fuseNba;
    oooWindow_ = std::min(12U, options.oooWindow.value_or(12U));
    xccdPriorityBonus_ = options.crossCcdPriorityBonus;
    dumpMode_ = mode == Mode::Fast ? 0U : mode == Mode::Slow ? 1U : mode == Mode::Sparse ? 2U : 3U;
    if (!options.taskPath.empty()) {
        dumpTasksEnabled_ = true;
        dumpTasksPath_ = options.taskPath;
        dumpWarmup_ = options.taskWarmup;
        dumpStride_ = std::max(1U, options.taskStride);
        dumpWindowInvLimit_ = options.taskWindow;
    }
    allowCrossCcd_ = options.allowCrossCcd;
    activeCcdMask_ = pool.allCcdMask();
    singleCcd_ = false;
    if (mode == Mode::Top || mode == Mode::Sparse) {
        const auto requested = mode == Mode::Top ? options.topThreads : options.sparseThreads;
        if (requested) {
            const auto req = *requested;
            serialSelected_ = (req == 1U);
            adaptiveSerial_ = false;
            singleCcd_ = (req > 1U && req <= GRHSIM_SIM_GROUP_CORES);
        } else {
            // Adaptive serial vs CCD-0 parallel (preferring serial unless parallel wins >= 5%):
            // zero 8T regression while unlocking parallel CCD-0 Top/Sparse on 64T!
            adaptiveSerial_ = true;
            serialSelected_ = (mode == Mode::Top);
            singleCcd_ = true;
            nextProbe_ = 16;
            probeRemaining_ = 0;
        }
    }
    if (singleCcd_) activeCcdMask_ = UINT64_C(1) << topo.threadCcd[0];
}

void ComputePlan::schedule(const ThreadPool& pool, std::span<const Task> tasks,
                           std::span<const std::uint32_t> predecessors)
{
    using Id = std::uint32_t;
    const auto n = tasks.size();
    constexpr auto threads = GRHSIM_SIM_THREADS;
    const auto& topo = pool.topology();
    const auto groupSize = pool.cacheGroupSize();
    const auto ccd0 = topo.threadCcd[0];
    const auto& ccd0Members = topo.ccdMembers[ccd0];
    const auto rawHome = [](std::uint32_t h) noexcept -> Id { return h & ~Task::kFixedHomeBit; };
    bool anyEmptyCcd = false;
    const bool useLocality = groupSize && !singleCcd_;
    if (useLocality) {
        std::uint64_t usedCcds = 0;
        for (Id i = 0; i < n; ++i)
            usedCcds |= UINT64_C(1) << topo.threadCcd[rawHome(tasks[i].home) % threads];
        anyEmptyCcd = (usedCcds != pool.allCcdMask());
    }
    const bool lockCcd = useLocality && !allowCrossCcd_ && !anyEmptyCcd;
    const auto inputs = [&](Id id) {
        const auto begin = id ? tasks[id - 1].end : 0;
        return predecessors.subspan(begin, tasks[id].end - begin);
    };
    const auto remote = [&](Id a, Id b) {
        return useLocality && topo.threadCcd[a] != topo.threadCcd[b];
    };
    // Calibrated Zen-4 L3-shared intra-CCD transfer (60t) vs cross-CCD (750t) on multi-CCD
    // prevents intra-CCD chains from piling onto one straggler lane while keeping 8T identical to v0.5.0.
    const unsigned transfer = useLocality ? 60U : 150U;
    const unsigned remoteTransfer = 750U;
    const unsigned waitPenalty = useLocality ? 25U : 50U;
    std::array<Id, threads> placement{};
    for (Id i = 0; i < threads; ++i) placement[i] = i;
    if (groupSize && !lockCcd && !singleCcd_) {
        // Permute entire lanes only when cross-CCD migration is explicitly enabled.
        std::vector<std::array<Id, threads>> edges(threads);
        for (Id i = 0; i < n; ++i) {
            const auto a = rawHome(tasks[i].home);
            for (auto p : inputs(i)) {
                const auto b = rawHome(tasks[p].home);
                if (a == b) continue;
                ++edges[a][b];
                ++edges[b][a];
            }
        }
        auto best = 0LL;
        do {
            best = 0;
            Id left = 0, right = 0;
            for (Id a = 0; a < threads; ++a) {
                for (Id b = a + 1; b < threads; ++b) {
                    if (!remote(placement[a], placement[b])) continue;
                    long long gain = 0;
                    for (Id c = 0; c < threads; ++c) {
                        if (c == a || c == b) continue;
                        const int delta = int(remote(placement[a], placement[c])) -
                                          int(remote(placement[b], placement[c]));
                        gain += delta * (static_cast<long long>(edges[a][c]) - edges[b][c]);
                    }
                    if (gain > best) {
                        best = gain;
                        left = a;
                        right = b;
                    }
                }
            }
            if (best) std::swap(placement[left], placement[right]);
        } while (best);
    }
    struct Node {
        std::uint64_t cost = 0, bottom = 0, top = 0;
        Timings finish{};
        Id thread, step, rank;
        bool fixed = false;
    };
    std::vector<Node> nodes(n);
    std::vector<Id> order(n);
    std::vector<Id> ccdTasks(topo.ccdCount, 0);
    for (Id i = 0; i < n; ++i) {
        order[i] = i;
        const auto h = rawHome(tasks[i].home);
        if (h >= threads) throw std::logic_error("Invalid ComputePlan task home");
        nodes[i].fixed = (tasks[i].home & Task::kFixedHomeBit) != 0;
        if (nodes[i].fixed && !singleCcd_)
            nodes[i].thread = h;
        else if (singleCcd_)
            nodes[i].thread = ccd0Members[h % ccd0Members.size()];
        else
            nodes[i].thread = placement[h];
        ++ccdTasks[topo.threadCcd[nodes[i].thread]];
    }
    if (dumpTasksEnabled_) flushDumpWindow();
    lanes_.resize(threads);
    if (samples_) estimates_.resize(n);
    for (auto& lane : lanes_) {
        for (const auto& step : lane.steps) {
            // Drop a single spike per task before blending with its previous
            // estimate. Both windows have at least two observations.
            const auto sample = (step.ticks - step.peak) / (samples_ - 1);
            auto& estimate = estimates_[step.id];
            estimate = updatedCost(estimate, sample);
            nodes[step.id].cost = estimate;
        }
        lane.steps.clear();
        lane.waits.clear();
        lane.inputs.clear();
    }
    if (samples_) {
        if (groupSize && !lockCcd && !singleCcd_) {
            // Only rebalance across CCDs when explicitly enabled.
            const auto groups = threads / groupSize;
            std::vector<std::uint64_t> load(groups);
            std::uint64_t total = 0;
            for (Id i = 0; i < n; ++i) {
                load[nodes[i].thread / groupSize] += nodes[i].cost;
                total += nodes[i].cost;
            }
            const auto target = (total + groups - 1) / groups;
            std::vector<int> delta;
            for (;;) {
                const Id from = std::max_element(load.begin(), load.end()) - load.begin();
                const Id to = std::min_element(load.begin(), load.end()) - load.begin();
                const auto gap = load[from] - load[to];
                if (gap <= target / 4) break;
                delta.assign(n, 0);
                const auto contribution = [&](Id i) {
                    const auto group = nodes[i].thread / groupSize;
                    return (group == from) - (group == to);
                };
                for (Id i = 0; i < n; ++i) {
                    for (auto p : inputs(i)) {
                        delta[i] += contribution(p);
                        delta[p] += contribution(i);
                    }
                }
                Id best = n;
                double price = 0;
                for (Id i = 0; i < n; ++i) {
                    const auto cost = nodes[i].cost;
                    if (nodes[i].fixed || nodes[i].thread / groupSize != from || cost > gap * 3 / 4) continue;
                    const auto gain = std::min(gap - cost, cost);
                    const auto score = (std::max(0, delta[i]) + 1.0) / gain;
                    if (best == n || score < price) {
                        best = i;
                        price = score;
                    }
                }
                if (best == n) break;
                auto& node = nodes[best];
                node.thread = to * groupSize + node.thread % groupSize;
                load[from] -= node.cost;
                load[to] += node.cost;
            }
        }
        // Charge remote publication while preserving hard CCD ownership.
        // Along every edge bottom decreases strictly and top increases.
        for (Id i = 0; i < n; ++i) {
            for (auto p : inputs(i))
                nodes[i].top = std::max(nodes[i].top, nodes[p].top + nodes[p].cost);
        }
        std::vector<std::uint64_t> remoteCcdMask;
        std::vector<Id> remoteOutEdges;
        const bool useXccdPriority = (useLocality && xccdPriorityBonus_ != 0U);
        if (useXccdPriority) {
            remoteCcdMask.assign(n, 0);
            remoteOutEdges.assign(n, 0);
            for (Id i = 0; i < n; ++i) {
                const auto ci = topo.threadCcd[nodes[i].thread];
                for (auto p : inputs(i)) {
                    if (topo.threadCcd[nodes[p].thread] != ci) {
                        remoteCcdMask[p] |= (UINT64_C(1) << ci);
                        ++remoteOutEdges[p];
                    }
                }
            }
        }
        for (auto i = n; i-- > 0;) {
            std::uint64_t xccdBonus = 0;
            if (useXccdPriority && remoteOutEdges[i]) {
                const auto remCcds = static_cast<std::uint64_t>(__builtin_popcountll(remoteCcdMask[i]));
                const auto remOuts = static_cast<std::uint64_t>(std::min<Id>(remoteOutEdges[i], 16U));
                xccdBonus = remCcds * xccdPriorityBonus_ + (remOuts * xccdPriorityBonus_) / 4U;
            }
            nodes[i].bottom += nodes[i].cost + xccdBonus;
            for (auto p : inputs(i))
                nodes[p].bottom = std::max(nodes[p].bottom, nodes[i].bottom +
                    (remote(nodes[p].thread, nodes[i].thread) ? remoteTransfer : 0));
        }
        std::sort(order.begin(), order.end(), [&](Id a, Id b) {
            // Compare 4 * bottom - top without unsigned subtraction.
            const auto left = 4 * nodes[a].bottom + nodes[b].top;
            const auto right = 4 * nodes[b].bottom + nodes[a].top;
            return left == right ? a < b : left > right;
        });
    }

    using Progress = std::array<Id, threads>;
    std::vector<Progress> published(n);
    std::array<Progress, threads> known{};
    std::array<Timings, threads> available{};
    std::vector<Id> pred;
    Id rank = 0;
    for (auto i : order) {
        auto& node = nodes[i];
        node.rank = rank++;
        const auto row = inputs(i);
        pred.assign(row.begin(), row.end());
        std::sort(pred.begin(), pred.end(), [&](Id a, Id b) { return nodes[a].rank > nodes[b].rank; });
        if (samples_) {
            std::uint64_t best = UINT64_MAX;
            const auto home = node.thread;
            const auto homeCcd = singleCcd_ ? ccd0 : topo.threadCcd[home];
            const auto ccdSize = std::max<std::size_t>(1, topo.ccdMembers[homeCcd].size());
            const auto ccdStepCap = (ccdTasks[homeCcd] * 5U) / (4U * ccdSize) + 4U;
#if GRHSIM_SIM_GROUPS > 1
            Timings duration;
            const auto floorCost = useLocality
                ? std::max<std::uint64_t>(node.cost, 32U) : node.cost;
            duration.fill(floorCost);
            if (groupSize && !singleCcd_) {
                for (unsigned frame = 0; frame < frames; ++frame) {
                    const auto ticks = std::min(timings_[i][frame], 3 * node.cost);
                    const auto d = std::max<std::uint64_t>(1, (ticks + node.cost) / 2);
                    duration[frame] = (topo.ccdCount > 1) ? std::max<std::uint64_t>(d, 32U) : d;
                }
            }
#endif
            const auto evalLane = [&](Id t) {
                auto start = available[t];
                auto progress = known[t];
                unsigned waits = 0;
                for (auto p : pred) {
                    const auto& source = nodes[p];
#if GRHSIM_SIM_GROUPS > 1
                    const auto delay = source.thread == t ? 0 : remote(source.thread, t) ? remoteTransfer : transfer;
                    for (unsigned frame = 0; frame < frames; ++frame)
                        start[frame] = std::max(start[frame], source.finish[frame] + delay);
#else
                    start = std::max(start, source.finish + (source.thread == t ? 0 : remote(source.thread, t) ? remoteTransfer : transfer));
#endif
                    if (progress[source.thread] < source.step) {
                        waits += remote(source.thread, t) ? 5 : 1;
                        for (Id k = 0; k < threads; ++k)
                            progress[k] = std::max(progress[k], published[p][k]);
                    }
                }
                const auto refill = home == t ? 0 : transfer / 3;
                const auto steps = lanes_[t].steps.size();
                const std::uint64_t spreadPenalty = (useLocality && steps >= ccdStepCap)
                    ? static_cast<std::uint64_t>(steps - ccdStepCap + 1) * 200U : 0U;
#if GRHSIM_SIM_GROUPS > 1
                std::uint64_t score = frames * (refill + waitPenalty * waits + spreadPenalty);
                for (auto tick : start) score += tick;
#else
                const auto score = start + refill + waitPenalty * waits + spreadPenalty;
#endif
                if (score < best) {
                    best = score;
                    node.thread = t;
#if GRHSIM_SIM_GROUPS > 1
                    for (unsigned frame = 0; frame < frames; ++frame)
                        node.finish[frame] = start[frame] + duration[frame];
#else
                    node.finish = start + node.cost;
#endif
                }
            };
            if (node.fixed) {
                evalLane(home);
            } else if (singleCcd_) {
                for (auto t : ccd0Members) evalLane(t);
            } else if (lockCcd) {
                for (auto t : topo.ccdMembers[homeCcd]) evalLane(t);
            } else {
                for (Id t = 0; t < threads; ++t) {
                    if (remote(home, t)) continue;
                    evalLane(t);
                }
            }
            available[node.thread] = node.finish;
        }

        // Each wait inherits just the producer's progress at publication.
        auto& lane = lanes_[node.thread];
        auto& progress = known[node.thread];
        // Even the earliest bypass of this step has completed that prefix.
        // Test only the furthest required step on each remote lane.
        Progress prefix{};
        if (lane.steps.size() > 12) prefix = published[lane.steps[lane.steps.size() - 13].id];
        std::uint16_t localDeps = 0;
        for (auto p : pred) {
            const auto& src = nodes[p];
            if (src.thread == node.thread) {
                // Bit 11 denotes the immediately preceding step.
                const auto distance = lane.steps.size() + 1 - src.step;
                if (distance <= 12) localDeps |= 1U << (12 - distance);
                continue;
            }
            if (prefix[src.thread] < src.step) {
                lane.inputs.push_back({src.thread, src.step});
                prefix[src.thread] = src.step;
            }
            if (progress[src.thread] >= src.step) continue;
            lane.waits.push_back({src.thread, src.step});
            lanes_[src.thread].steps[src.step - 1].publish = true;
            for (Id t = 0; t < threads; ++t)
                progress[t] = std::max(progress[t], published[p][t]);
        }
        node.step = ++progress[node.thread];
        published[i] = progress;
        lane.steps.push_back({tasks[i].call, static_cast<Id>(lane.waits.size()), i,
                              static_cast<Id>(lane.inputs.size()), localDeps});
    }
    longest_ = 0;
    for (const auto& lane : lanes_) longest_ = std::max(longest_, lane.steps.size());
    if (dumpTasksEnabled_) {
        dumpLanes_.resize(threads);
        std::uint64_t fp = UINT64_C(14695981039346656037);
        for (Id t = 0; t < threads; ++t) {
            dumpLanes_[t].ticks.assign(lanes_[t].steps.size(), 0ULL);
            dumpLanes_[t].calls.assign(lanes_[t].steps.size(), 0ULL);
            for (const auto& st : lanes_[t].steps) {
                fp ^= (static_cast<std::uint64_t>(t) << 32) | st.id;
                fp *= UINT64_C(1099511628211);
            }
        }
        dumpSchedFingerprint_ = fp;
    }
    if (!singleCcd_) {
        std::uint64_t mask = UINT64_C(1) << ccd0;
        for (Id t = 0; t < threads; ++t)
            if (!lanes_[t].steps.empty()) mask |= (UINT64_C(1) << topo.threadCcd[t]);
        activeCcdMask_ = mask;
    }
}

template<bool Sample>
bool ComputePlan::execute(void* ptr, std::uint32_t t)
{
    auto& ctx = *static_cast<Context*>(ptr);
    auto& lane = ctx.lanes[t];
    if (lane.steps.empty()) return false;
    std::array<std::uint32_t, GRHSIM_SIM_THREADS> known{};
    std::uint32_t cursor = 0;
    bool again = false;
    // A later step can use idle time, but only the contiguous prefix may
    // publish progress. Its normal waits still run when it reaches the front.
    std::uint32_t completed = 0;
    const auto oooWin = ctx.oooWindow;
    for (std::size_t i = 0; i < lane.steps.size(); ++i, completed >>= 1) {
        auto& step = lane.steps[i];
        while (cursor < step.end) {
            const auto wait = lane.waits[cursor++];
            if (ctx.pool.reached(wait.lane, wait.step, known[wait.lane])) continue;
            if constexpr (!Sample) {
                if (oooWin) {
                    const auto stop = std::min(i + 1 + static_cast<std::size_t>(oooWin), lane.steps.size());
                    for (auto j = i + 1; j < stop; ++j) {
                        const auto bit = 1U << (j - i);
                        if (completed & bit) continue;
                        // The reduced waits can depend on earlier steps in this
                        // lane. Check all graph predecessors before bypassing them.
                        const auto& candidate = lane.steps[j];
                        if ((candidate.localDeps >> (12 - (j - i))) & ~completed) continue;
                        auto k = lane.steps[j - 1].inputEnd;
                        while (k < candidate.inputEnd) {
                            const auto input = lane.inputs[k];
                            if (!ctx.pool.reached(input.lane, input.step, known[input.lane])) break;
                            ++k;
                        }
                        if (k != candidate.inputEnd) continue;
                        const auto _dt0 = __builtin_expect(ctx.dumpLane != nullptr, 0) ? sampleTicks() : 0;
                        again |= candidate.call(ctx.self);
                        if (__builtin_expect(ctx.dumpLane != nullptr, 0)) {
                            ctx.dumpLane[t].ticks[j] += sampleTicks() - _dt0;
                            ++ctx.dumpLane[t].calls[j];
                        }
                        completed |= bit;
                        if (ctx.pool.reached(wait.lane, wait.step, known[wait.lane])) break;
                    }
                }
            }
            if (!ctx.pool.reached(wait.lane, wait.step, known[wait.lane])) {
                ctx.pool.waitFor(wait.lane, wait.step);
                known[wait.lane] = std::max(known[wait.lane], wait.step);
            }
        }
        if (!(completed & 1)) {
            const bool _needTime = Sample || __builtin_expect(ctx.dumpLane != nullptr, 0);
            const auto start = _needTime ? sampleTicks() : 0;
            again |= step.call(ctx.self);
            if (_needTime) {
                const auto elapsed = sampleTicks() - start;
                if constexpr (Sample) {
                    step.ticks += elapsed;
#if GRHSIM_SIM_GROUPS > 1
                    if (ctx.timings) ctx.timings[step.id][ctx.frame] = elapsed;
#endif
                    step.peak = std::max(step.peak, elapsed);
                }
                if (__builtin_expect(ctx.dumpLane != nullptr, 0)) {
                    ctx.dumpLane[t].ticks[i] += elapsed;
                    ++ctx.dumpLane[t].calls[i];
                }
            }
        }
        if (step.publish) ctx.pool.publish(t, static_cast<std::uint32_t>(i + 1));
    }
    return again;
}

bool ComputePlan::run(ThreadPool& pool, void* self, std::uint64_t eval, std::span<const Task> tasks,
                      std::span<const std::uint32_t> predecessors, Mode mode, bool freezeSchedule)
{
    initPolicy(pool, mode, freezeSchedule);
    ++invocations_;
    const auto runParallel = [&] {
        if (lanes_.empty()) schedule(pool, tasks, predecessors);
        pool.prepareProgress(longest_);
        TaskDumpLane* dumpPtr = nullptr;
        if (dumpTasksEnabled_ && eval >= dumpWarmup_) {
            if (dumpWindowInvocations_ == 0) dumpWindowStartEval_ = eval;
            dumpLastEval_ = eval;
            if ((dumpWindowInvocations_++ % dumpStride_) == 0ULL) dumpPtr = dumpLanes_.data();
        }
        Context context{pool, self, lanes_.data(), oooWindow_, dumpPtr};
        if (eval < nextSample_) {
            const bool again = pool.run(1, execute<false>, &context, activeCcdMask_);
            if (__builtin_expect(dumpTasksEnabled_ && dumpWindowInvLimit_ > 0U &&
                                 dumpWindowInvocations_ >= dumpWindowInvLimit_, 0)) {
                flushDumpWindow();
            }
            return again;
        }
#if GRHSIM_SIM_GROUPS > 1
        if (pool.cacheGroupSize() && !singleCcd_ && samples_ + frames >= window_) {
            timings_.resize(tasks.size());
            context.timings = timings_.data();
            context.frame = samples_ + frames - window_;
        }
#endif
        const bool again = pool.run(1, execute<true>, &context, activeCcdMask_);
        if (++samples_ == window_) {
            schedule(pool, tasks, predecessors);
            samples_ = 0;
            window_ = 128;
            ++recalCount_;
            nextSample_ = eval + ((pool.cacheGroupSize() && recalCount_ == 1) ? 4096U : sampleInterval);
        } else if (__builtin_expect(dumpTasksEnabled_ && dumpWindowInvLimit_ > 0U &&
                                    dumpWindowInvocations_ >= dumpWindowInvLimit_, 0)) {
            flushDumpWindow();
        }
        return again;
    };
    if (adaptiveSerial_) {
        if (!probeRemaining_ && invocations_ >= nextProbe_) {
            probeRemaining_ = 64;
            serialProbeTicks_.clear();
            parallelProbeTicks_.clear();
            serialProbeTicks_.reserve(32);
            parallelProbeTicks_.reserve(32);
        }
        if (probeRemaining_) {
            const bool trySerial = (probeRemaining_ & 1U) != 0;
            --probeRemaining_;
            const auto t0 = sampleTicks();
            const bool again = trySerial ? runSerial(self, tasks) : runParallel();
            const auto dt = sampleTicks() - t0;
            if (trySerial) serialProbeTicks_.push_back(dt);
            else parallelProbeTicks_.push_back(dt);
            if (!probeRemaining_) {
                auto median = [](std::vector<std::uint64_t>& v) {
                    if (v.empty()) return std::uint64_t{0};
                    const auto mid = v.size() / 2;
                    std::nth_element(v.begin(), v.begin() + mid, v.end());
                    return v[mid];
                };
                const auto sMed = median(serialProbeTicks_);
                const auto pMed = median(parallelProbeTicks_);
                // Prefer serial unless parallel is at least 5% faster.
                serialSelected_ = !(pMed * 20 < sMed * 19);
                nextProbe_ = invocations_ + 32768;
            }
            return again;
        }
    }
    if (serialSelected_) return runSerial(self, tasks);
    return runParallel();
}

bool ComputePlan::runFused(ThreadPool& pool, void* self, std::uint64_t eval, std::span<const Task> tasks,
                           std::span<const std::uint32_t> predecessors, Mode mode, bool freezeSchedule,
                           Commit commit, std::uint64_t commitCcdMask, bool (*shouldCommit)(void*),
                           ThreadPool::CommitDecision (*decideCommit)(void*, std::uint64_t))
{
    initPolicy(pool, mode, freezeSchedule);
    if (!fuseNba_ || !commit) return run(pool, self, eval, tasks, predecessors, mode, freezeSchedule);
    ++invocations_;
    if (lanes_.empty()) schedule(pool, tasks, predecessors);
    pool.prepareProgress(longest_);
    TaskDumpLane* dumpPtr = nullptr;
    if (dumpTasksEnabled_ && eval >= dumpWarmup_) {
        if (dumpWindowInvocations_ == 0) dumpWindowStartEval_ = eval;
        dumpLastEval_ = eval;
        if ((dumpWindowInvocations_++ % dumpStride_) == 0ULL) dumpPtr = dumpLanes_.data();
    }
    Context context{pool, self, lanes_.data(), oooWindow_, dumpPtr};
    const bool sampling = (eval >= nextSample_);
#if GRHSIM_SIM_GROUPS > 1
    if (sampling && pool.cacheGroupSize() && !singleCcd_ && samples_ + frames >= window_) {
        timings_.resize(tasks.size());
        context.timings = timings_.data();
        context.frame = samples_ + frames - window_;
    }
#endif
    const auto fn1 = sampling ? execute<true> : execute<false>;
    const auto res = pool.runFused(1, fn1, &context, activeCcdMask_,
                                   commit, self, commitCcdMask, shouldCommit, self, decideCommit);
    if (sampling && ++samples_ == window_) {
        schedule(pool, tasks, predecessors);
        samples_ = 0;
        window_ = 128;
        ++recalCount_;
        nextSample_ = eval + ((pool.cacheGroupSize() && recalCount_ == 1) ? 4096U : sampleInterval);
    } else if (__builtin_expect(dumpTasksEnabled_ && dumpWindowInvLimit_ > 0U &&
                                dumpWindowInvocations_ >= dumpWindowInvLimit_, 0)) {
        flushDumpWindow();
    }
    return res.again || res.again2;
}

} // namespace grh_runtime
#endif
)GRHSIM";

} // namespace wolvrix::lib::transform::emit

#endif
