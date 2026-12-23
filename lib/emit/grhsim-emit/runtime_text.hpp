#ifndef WOLVRIX_EMIT_GRHSIM_EMIT_RUNTIME_TEXT_HPP
#define WOLVRIX_EMIT_GRHSIM_EMIT_RUNTIME_TEXT_HPP

#include <string>
#include <string_view>

namespace wolvrix::lib::transform::emit {

inline constexpr std::string_view runtimeHeader = R"GRHSIM(
#ifndef WOLVRIX_GRHSIM_GENERATED_RUNTIME_HPP
#define WOLVRIX_GRHSIM_GENERATED_RUNTIME_HPP

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <limits>
#include <map>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <atomic>
#if GRHSIM_SIM_THREADS > 1
#include <chrono>
#include <condition_variable>
#include <exception>
#include <mutex>
#include <thread>
#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#endif
#if defined(__linux__)
#include <pthread.h>
#include <sched.h>
#endif

#endif

namespace grh_runtime {

template <bool Parallel>
struct Sync {
    static std::uint8_t loadByte(const std::uint8_t& b) {
        if constexpr (!Parallel) return b;
        else return std::atomic_ref<const std::uint8_t>(b).load(std::memory_order_relaxed);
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
            const auto old = b;
            b |= v;
            return old;
        } else {
            if (!v) return 0;
            return std::atomic_ref(b).fetch_or(v, std::memory_order_relaxed);
        }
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
    static constexpr std::uint32_t DONE = UINT32_MAX;
    struct alignas(64) ProgressLine {
        std::atomic<std::uint64_t> step{0};
        bool again = false;
        std::exception_ptr error;
    };
    using FnPtr = bool (*)(void*, std::uint32_t);
    std::vector<ProgressLine> progress_;
    std::vector<std::thread> workers_;
    unsigned spins_ = 200000;
    FnPtr fn_ = nullptr;
    void* self_ = nullptr;
    std::uint64_t epoch_ = 0;
    alignas(64) std::atomic<std::uint64_t> command_{0};
    alignas(64) std::atomic<std::uint32_t> parked_{0};
    std::atomic<bool> holdWorkers_{false};
    bool inSession_ = false;
    bool sessionWoken_ = false;
    std::mutex mutex_;
    std::condition_variable wake_;
#if defined(__linux__)
    cpu_set_t original_{};
    bool pinned_ = false;
    pthread_t caller_ = pthread_self();
#endif

    static void pause() {
#if defined(__x86_64__) || defined(__i386__)
        _mm_pause();
#elif defined(__aarch64__)
        __asm__ volatile("yield");
#endif
    }
    void worker(std::uint32_t t);
    void dispatch(std::uint32_t mode);
    void stop();
    void invoke(std::uint32_t t) {
        progress_[t].again = false;
        progress_[t].error = {};
        try {
            finishThread(t, fn_(self_, t));
        } catch (...) {
            progress_[t].error = std::current_exception();
            finishThread(t, false);
        }
    }

public:
    class Session {
        ThreadPool& pool_;
    public:
        explicit Session(ThreadPool& pool) noexcept : pool_(pool) {
            pool_.inSession_ = true;
            pool_.sessionWoken_ = false;
            pool_.holdWorkers_.store(true, std::memory_order_relaxed);
        }
        ~Session() {
            pool_.holdWorkers_.store(false, std::memory_order_relaxed);
            pool_.inSession_ = false;
            pool_.sessionWoken_ = false;
        }
        Session(const Session&) = delete;
        Session& operator=(const Session&) = delete;
    };

    explicit ThreadPool(std::uint32_t n);
    ~ThreadPool();
    bool run(std::uint32_t mode, FnPtr fn, void* self);
    void publish(std::uint32_t t, std::uint32_t step) {
        progress_[t].step.store((epoch_ << 32) | step, std::memory_order_release);
    }
    void finishThread(std::uint32_t t, bool again) {
        progress_[t].again = again;
        publish(t, DONE);
    }
    bool reached(std::uint32_t t, std::uint32_t step) const {
        const auto& line = progress_[t];
        const auto goal = (epoch_ << 32) | step;
        const auto seen = line.step.load(std::memory_order_acquire);
        // At most one epoch apart, including wrap of the low 32 epoch bits.
        if (seen - goal >= (UINT64_C(1) << 63)) return false;
        if (static_cast<std::uint32_t>(seen) == DONE && step != DONE && line.error) std::rethrow_exception(line.error);
        return true;
    }
    bool reached(std::uint32_t t, std::uint32_t step, std::uint32_t& cached) const {
        if (cached >= step) return true;
        const auto& line = progress_[t];
        const auto currentEpoch = static_cast<std::uint32_t>(epoch_);
        const auto goal = (epoch_ << 32) | step;
        const auto seen = line.step.load(std::memory_order_acquire);
        const auto seenStep = static_cast<std::uint32_t>(seen);
        if (seen - goal >= (UINT64_C(1) << 63)) {
            if (static_cast<std::uint32_t>(seen >> 32) == currentEpoch) cached = seenStep;
            return false;
        }
        if (seenStep == DONE && step != DONE && line.error) std::rethrow_exception(line.error);
        cached = static_cast<std::uint32_t>(seen >> 32) == currentEpoch ? seenStep : DONE;
        return true;
    }
    void waitFor(std::uint32_t t, std::uint32_t step) const {
        unsigned left = spins_;
        while (!reached(t, step)) {
            if (left) { --left; pause(); }
            else std::this_thread::yield();
        }
    }
};

class ComputePlan {
public:
    struct Task {
        bool (*call)(void*);
        std::uint32_t home;
        std::uint32_t end; // Cumulative number of predecessor indices.
    };

    static constexpr std::uint64_t updatedCost(std::uint64_t previous, std::uint64_t sample) {
        // Each mean divides a tick sum by at least 64, leaving room for the blend.
        const auto cost = previous ? (3 * previous + sample) / 4 : sample;
        return cost ? cost : 1;
    }

    bool run(ThreadPool& pool, void* self, std::uint64_t eval, std::span<const Task> tasks,
             std::span<const std::uint32_t> predecessors);

private:
    struct Wait {
        std::uint32_t lane, step;
    };
    struct Step {
        bool (*call)(void*);
        std::uint32_t end, publish, id, inputEnd;
        std::uint64_t ticks = 0;
    };
    struct alignas(64) Lane {
        std::vector<Step> steps;
        std::vector<Wait> waits, inputs;
    };

    struct Context {
        ThreadPool& pool;
        void* self;
        Lane* lanes;
    };
    template<bool Sample>
    static bool execute(void* ptr, std::uint32_t t);

    std::vector<Lane> lanes_;
    std::vector<std::uint64_t> estimates_;
    static constexpr std::uint64_t sampleInterval = 65536;
    std::uint64_t nextSample_ = sampleInterval / 2;
    std::uint32_t samples_ = 0;
    std::uint32_t window_ = 256;

    void schedule(std::span<const Task> tasks, std::span<const std::uint32_t> predecessors);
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
        if constexpr (std::is_same_v<T, double> || std::is_same_v<T, std::string>)
            dump(stream, field.name, arg(cell));
        else if constexpr (requires { dumpArray(stream, field.name, cell, field.width); })
            dumpArray(stream, field.name, cell, field.width);
        else
            dump(stream, field.name, arg(cell, field.width, field.isSigned));
    }};
}

void dumpFields(std::FILE* stream, const DumpPool* pools, std::span<const DumpField> fields);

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

class Runtime {
public:
    ~Runtime();
    explicit Runtime(std::string_view scope) : scope_(scope) {}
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
    void setParallelCompute() { parallelCompute_ = true; }
    void cancelParallelCompute() {
        parallelCompute_ = false;
        deferredTasks_.clear();
        hasDeferredTasks_.store(false, std::memory_order_relaxed);
    }
    void endParallelCompute();
    void taskOrdered(std::uint32_t rank, std::string_view name, std::initializer_list<Argument> arguments) {
        taskArgumentsOrdered(rank, name, {arguments.begin(), arguments.size()});
    }
    void taskArgumentsOrdered(std::uint32_t rank, std::string_view name, std::span<const Argument> arguments);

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
    void submit(std::uint32_t rank, std::string_view name, std::span<const Argument> arguments, bool defer);
    void execute(const DeferredTask& task);
#if GRHSIM_SIM_THREADS > 1
    std::mutex mutex_;
    bool parallelCompute_ = false;
    std::atomic<bool> hasDeferredTasks_{false};
    std::vector<DeferredTask> deferredTasks_;
#endif
public:

    void strobe(std::function<void()> effect);
    void monitor(std::function<void()> effect);
    void showMonitor(std::string_view name, std::initializer_list<Argument> arguments);
    void task(std::string_view name, std::initializer_list<Argument> arguments);
    void showMonitorArguments(std::string_view name, std::span<const Argument> arguments);
    void taskArguments(std::string_view name, std::span<const Argument> arguments);

    std::uint32_t open(std::string_view path);
    std::uint32_t open(std::string_view path, std::string_view mode);

private:
    void close(std::uint32_t descriptor);
    void closeFiles() noexcept;
    void write(std::uint32_t descriptor, std::string_view text);

    std::string_view scope_;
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
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <sstream>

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

void format(std::string* out, std::span<const Argument> arguments, std::string_view scope)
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
            else if (field.conversion == 'm') *out += scope;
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

void dumpFields(std::FILE* stream, const DumpPool* pools, std::span<const DumpField> fields)
{
    for (const auto& field : fields) {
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

void Runtime::showMonitor(std::string_view name, std::initializer_list<Argument> arguments)
{
    showMonitorArguments(name, {arguments.begin(), arguments.size()});
}

void Runtime::showMonitorArguments(std::string_view name, std::span<const Argument> arguments)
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
        taskArguments(name, arguments);
    monitorPrevious_ = std::move(snapshot);
    monitorPending_ = false;
}

void Runtime::task(std::string_view name, std::initializer_list<Argument> arguments)
{
    taskArguments(name, {arguments.begin(), arguments.size()});
}

void collectArguments(Argument* out, const void* const* bases,
                      const ArgumentSource* sources, std::size_t count)
{
    for (std::size_t i = 0; i < count; ++i) {
        const auto& source = sources[i];
        source.load(out + i, bases[source.base], source.index, source.width, source.isSigned);
    }
}

void Runtime::taskArguments(std::string_view name, std::span<const Argument> arguments)
{
    submit(0, name, arguments, false);
}

#if GRHSIM_SIM_THREADS > 1
void Runtime::taskArgumentsOrdered(std::uint32_t rank, std::string_view name, std::span<const Argument> arguments)
{
    if (!parallelCompute_) return taskArguments(name, arguments);
    submit(rank, name, arguments, true);
}

#endif
void Runtime::submit(std::uint32_t rank, std::string_view name, std::span<const Argument> arguments, bool defer)
{
    name = canonicalName(name);
    auto emit = [&](Kind kind, std::uint32_t descriptor = 0, std::string text = {}, int exitCode = 0) {
        DeferredTask task{rank, kind, descriptor, std::move(text), exitCode};
#if GRHSIM_SIM_THREADS > 1
        if (!defer) return execute(task);
        std::lock_guard lock(mutex_);
        deferredTasks_.push_back(std::move(task));
        hasDeferredTasks_.store(true, std::memory_order_relaxed);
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
    format(&text, values, scope_);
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

ThreadPool::ThreadPool(std::uint32_t n) : progress_(n)
{
    std::vector<int> cpus;
#if defined(__linux__)
    if (sched_getaffinity(0, sizeof(original_), &original_) == 0) {
        if (static_cast<unsigned>(CPU_COUNT(&original_)) < n) spins_ = 64;
        else if (!std::getenv("GRHSIM_NO_PIN"))
            for (int cpu = 0; cpu < CPU_SETSIZE && cpus.size() < n; ++cpu)
                if (CPU_ISSET(cpu, &original_)) cpus.push_back(cpu);
    }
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
        if (!t) pinned_ = status == 0;
    }
#endif
}

ThreadPool::~ThreadPool()
{
    stop();
#if defined(__linux__)
    if (pinned_ && pthread_equal(caller_, pthread_self()))
        pthread_setaffinity_np(caller_, sizeof(original_), &original_);
#endif
}

void ThreadPool::stop()
{
    dispatch(0);
    for (auto& thread : workers_) thread.join();
}

void ThreadPool::dispatch(std::uint32_t mode)
{
    if (mode && inSession_ && sessionWoken_) {
        command_.store((++epoch_ << 8) | mode, std::memory_order_release);
        return;
    }
    // The two store/load pairs must not both miss each other during parking.
    command_.store((++epoch_ << 8) | mode, std::memory_order_seq_cst);
    if (parked_.load(std::memory_order_seq_cst)) {
        std::lock_guard lock(mutex_);
        wake_.notify_all();
    }
}

void ThreadPool::worker(std::uint32_t t)
{
    std::uint64_t seen = 0;
    for (;;) {
        auto cmd = command_.load(std::memory_order_acquire);
        for (;;) {
            for (unsigned spin = 0; cmd == seen && spin < spins_; ++spin) {
                pause();
                cmd = command_.load(std::memory_order_acquire);
            }
            if (cmd != seen || !holdWorkers_.load(std::memory_order_relaxed)) break;
            if (spins_ <= 64) std::this_thread::yield();
        }
        if (cmd == seen) {
            std::unique_lock lock(mutex_);
            ++parked_;
            wake_.wait(lock, [&] {
                cmd = command_.load(std::memory_order_seq_cst);
                return cmd != seen;
            });
            --parked_;
        }
        if (!(cmd & 255)) return;
        seen = cmd;
        invoke(t);
    }
}

bool ThreadPool::run(std::uint32_t mode, FnPtr fn, void* self)
{
    fn_ = fn;
    self_ = self;
    dispatch(mode);
    invoke(0);
    for (std::uint32_t t = 1; t < progress_.size(); ++t) waitFor(t, DONE);
    if (inSession_) sessionWoken_ = true;
    bool again = false;
    for (const auto& line : progress_) {
        if (line.error) std::rethrow_exception(line.error);
        again |= line.again;
    }
    return again;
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

void ComputePlan::schedule(std::span<const Task> tasks, std::span<const std::uint32_t> predecessors)
{
    using Id = std::uint32_t;
    const auto n = tasks.size();
    constexpr auto threads = GRHSIM_SIM_THREADS;
    const auto inputs = [&](Id id) {
        const auto begin = id ? tasks[id - 1].end : 0;
        return predecessors.subspan(begin, tasks[id].end - begin);
    };
    struct Node {
        std::uint64_t cost = 0, bottom = 0, top = 0, finish = 0;
        Id thread, step, rank;
    };
    std::vector<Node> nodes(n);
    std::vector<Id> order(n);
    for (Id i = 0; i < n; ++i) {
        order[i] = i;
        nodes[i].thread = tasks[i].home;
    }
    lanes_.resize(threads);
    if (samples_) estimates_.resize(n);
    for (auto& lane : lanes_) {
        for (const auto& step : lane.steps) {
            // Short windows can overrepresent an infrequent path. Keep the
            // estimate with the task when the next schedule changes lanes.
            const auto sample = step.ticks / samples_;
            auto& estimate = estimates_[step.id];
            estimate = updatedCost(estimate, sample);
            nodes[step.id].cost = estimate;
        }
        lane.steps.clear();
        lane.waits.clear();
        lane.inputs.clear();
    }
    if (samples_) {
        // Prefer long tails, discounting work that cannot start early.
        // Along every edge bottom decreases strictly and top increases.
        for (Id i = 0; i < n; ++i) {
            for (auto p : inputs(i))
                nodes[i].top = std::max(nodes[i].top, nodes[p].top + nodes[p].cost);
        }
        for (auto i = n; i-- > 0;) {
            nodes[i].bottom += nodes[i].cost;
            for (auto p : inputs(i))
                nodes[p].bottom = std::max(nodes[p].bottom, nodes[i].bottom);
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
    std::array<std::uint64_t, threads> available{};
    std::vector<Id> pred;
    Id rank = 0;
    for (auto i : order) {
        auto& node = nodes[i];
        node.rank = rank++;
        const auto row = inputs(i);
        pred.assign(row.begin(), row.end());
        std::sort(pred.begin(), pred.end(), [&](Id a, Id b) { return nodes[a].rank > nodes[b].rank; });
        if (samples_) {
            constexpr unsigned transfer = 150;
            std::uint64_t best = UINT64_MAX;
            for (Id t = 0; t < threads; ++t) {
                auto start = available[t];
                auto progress = known[t];
                unsigned waits = 0;
                for (auto p : pred) {
                    const auto& source = nodes[p];
                    start = std::max(start, source.finish + (source.thread == t ? 0 : transfer));
                    if (progress[source.thread] < source.step) {
                        ++waits;
                        for (Id k = 0; k < threads; ++k)
                            progress[k] = std::max(progress[k], published[p][k]);
                    }
                }
                const auto score = start + (tasks[i].home == t ? 0 : transfer / 3) + 50 * waits;
                if (score < best) {
                    best = score;
                    node.thread = t;
                    node.finish = start + node.cost;
                }
            }
            available[node.thread] = node.finish;
        }

        // Each wait inherits just the producer's progress at publication.
        auto& lane = lanes_[node.thread];
        auto& progress = known[node.thread];
        for (auto p : pred) {
            const auto& src = nodes[p];
            lane.inputs.push_back({src.thread, src.step});
            if (progress[src.thread] >= src.step) continue;
            lane.waits.push_back({src.thread, src.step});
            lanes_[src.thread].steps[src.step - 1].publish = src.step;
            for (Id t = 0; t < threads; ++t)
                progress[t] = std::max(progress[t], published[p][t]);
        }
        node.step = ++progress[node.thread];
        published[i] = progress;
        lane.steps.push_back({tasks[i].call, static_cast<Id>(lane.waits.size()), 0, i,
                              static_cast<Id>(lane.inputs.size())});
    }
}

template<bool Sample>
bool ComputePlan::execute(void* ptr, std::uint32_t t)
{
    auto& ctx = *static_cast<Context*>(ptr);
    auto& lane = ctx.lanes[t];
    std::array<std::uint32_t, GRHSIM_SIM_THREADS> known{};
    std::uint32_t cursor = 0;
    bool again = false;
    // A later step can use idle time, but only the contiguous prefix may
    // publish progress. Its normal waits still run when it reaches the front.
    std::uint32_t completed = 0;
    for (std::size_t i = 0; i < lane.steps.size(); ++i, completed >>= 1) {
        auto& step = lane.steps[i];
        while (cursor < step.end) {
            const auto wait = lane.waits[cursor++];
            if (ctx.pool.reached(wait.lane, wait.step, known[wait.lane])) continue;
            if constexpr (!Sample) {
                const auto stop = std::min(i + 13, lane.steps.size());
                for (auto j = i + 1; j < stop; ++j) {
                    const auto bit = 1U << (j - i);
                    if (completed & bit) continue;
                    // The reduced waits can depend on earlier steps in this
                    // lane. Check all graph predecessors before bypassing them.
                    const auto& candidate = lane.steps[j];
                    auto k = lane.steps[j - 1].inputEnd;
                    while (k < candidate.inputEnd) {
                        const auto input = lane.inputs[k];
                        const bool ready = input.lane == t
                            ? (input.step <= i ||
                               (input.step > i + 1 && ((completed >> (input.step - 1 - i)) & 1U) != 0))
                            : ctx.pool.reached(input.lane, input.step, known[input.lane]);
                        if (!ready) break;
                        ++k;
                    }
                    if (k != candidate.inputEnd) continue;
                    again |= candidate.call(ctx.self);
                    completed |= bit;
                    if (ctx.pool.reached(wait.lane, wait.step, known[wait.lane])) break;
                }
            }
            if (!ctx.pool.reached(wait.lane, wait.step, known[wait.lane])) {
                ctx.pool.waitFor(wait.lane, wait.step);
                known[wait.lane] = std::max(known[wait.lane], wait.step);
            }
        }
        if (!(completed & 1)) {
            const auto start = Sample ? sampleTicks() : 0;
            again |= step.call(ctx.self);
            if constexpr (Sample) step.ticks += sampleTicks() - start;
        }
        if (step.publish) ctx.pool.publish(t, step.publish);
    }
    return again;
}

bool ComputePlan::run(ThreadPool& pool, void* self, std::uint64_t eval, std::span<const Task> tasks,
                      std::span<const std::uint32_t> predecessors)
{
    if (lanes_.empty()) schedule(tasks, predecessors);
    Context context{pool, self, lanes_.data()};
    if (eval < nextSample_) return pool.run(1, execute<false>, &context);
    const bool again = pool.run(1, execute<true>, &context);
    if (++samples_ == window_) {
        schedule(tasks, predecessors);
        samples_ = 0;
        window_ = 64;
        nextSample_ = eval + sampleInterval;
    }
    return again;
}

} // namespace grh_runtime
#endif
)GRHSIM";

} // namespace wolvrix::lib::transform::emit

#endif
