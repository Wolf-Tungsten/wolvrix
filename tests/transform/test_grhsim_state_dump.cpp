#include "grhsim_dump.hpp"
#include "grhsim_dump_runtime.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <string_view>

namespace {
bool checkDumpCursor()
{
    using namespace std::string_literals;
    const std::string prefix(129, 'x');
    // Two 130-byte names share 129 bytes. The second record changes
    // pool, slot, width and signedness across varint boundaries.
    const auto bytes = "\0\x82\x01"s + prefix + "a\0\0\x04"s +
                       "\x81\x01\x01" "b\x80\x01\x81\x80\x01\x87\x02"s;
    grh_runtime::DumpCursor first{bytes.data(), bytes.data() + bytes.size()};
    auto independent = first;
    grh_runtime::DumpField field{}, saved{};
    if (!first.next(field) || !independent.next(saved) || field.name != prefix + "a" ||
        field.pool || field.slot || field.width != 1 || field.isSigned || field.hidden) return false;
    return first.next(field) && field.name == prefix + "b" && saved.name == prefix + "a" &&
           field.pool == 128 && field.slot == 16385 && field.width == 65 && field.isSigned && field.hidden &&
           !first.next(field);
}

template<std::size_t Bytes>
bool checkUpdates()
{
    for (int shift : {-1, 0, 1}) {
        std::array<unsigned char, Bytes + 4> data{};
        for (std::size_t i = 0; i < data.size(); ++i) data[i] = static_cast<unsigned char>(i);
        auto expected = data;
        auto* dst = data.data() + 2;
        const auto* src = dst + shift;
        std::memmove(expected.data() + 2, expected.data() + 2 + shift, Bytes);
        if (grh_runtime::updateBytes<Bytes>(dst, src) != (shift != 0) || data != expected) return false;
        for (std::size_t i = 0; i < Bytes; ++i) {
            dst[i] ^= 1;
            if (!grh_runtime::updateBytes<Bytes>(dst, expected.data() + 2) || data != expected ||
                grh_runtime::updateBytes<Bytes>(dst, expected.data() + 2)) return false;
        }
    }
    if constexpr (Bytes < 16) return checkUpdates<Bytes + 1>();
    return true;
}

#if defined(__BITINT_MAXWIDTH__) && __BITINT_MAXWIDTH__ >= 128
template<unsigned Width>
bool checkWords()
{
    using Bits = unsigned _BitInt(Width);
    constexpr auto value = static_cast<Bits>(0xf0123456789abcdeULL) |
        (static_cast<Bits>(0x89abcdef01234567ULL) << 64);
    for (unsigned offset = 0; offset < Width; ++offset) {
        if (grh_runtime::getWord(value, Width, offset) != static_cast<std::uint64_t>(value >> offset))
            return false;
    }
    return grh_runtime::getWord(value, Width, Width) == 0;
}
#endif

#if defined(__BITINT_MAXWIDTH__) && __BITINT_MAXWIDTH__ >= 4096
template<unsigned Width>
std::string nativeDigits(unsigned _BitInt(Width) value, bool isSigned, unsigned base)
{
    const bool negative = base == 10 && isSigned && (value >> (Width - 1));
    if (negative) value = -value;
    std::string result;
    do {
        result.push_back("0123456789abcdef"[static_cast<unsigned>(value % base)]);
        value /= base;
    } while (value);
    if (negative) result.push_back('-');
    std::reverse(result.begin(), result.end());
    return result;
}

template<unsigned Width>
bool checkWide()
{
    using Bits = unsigned _BitInt(Width);
    const Bits top = Bits{1} << (Width - 1);
    const Bits pattern = top | (Bits{1} << (Width / 2)) | 0xfedcba9876543210ULL;
    for (const Bits value : std::array<Bits, 7>{0, 1, top - 1, top, top + 1, pattern, ~Bits{0}}) {
        for (const unsigned base : {2, 8, 10, 16}) {
            for (const bool sign : {false, true}) {
                const auto arg = grh_runtime::arg(value, Width, sign);
                const auto expected = "prefix" + nativeDigits<Width>(value, sign, base);
                std::string direct = "prefix", forwarded = "prefix";
                if constexpr (std::endian::native == std::endian::little) {
                    if (arg.renderBits != grh_runtime::detail::renderLittleEndianBits) return false;
                }
                arg.renderBits(&direct, arg.data, arg.width, arg.isSigned, base);
                grh_runtime::detail::renderBits<Bits>(&forwarded, &value, Width, sign, base);
                if (direct != expected || forwarded != expected) {
                    std::cerr << "Rendering failed at width " << Width << " base " << base << '\n';
                    return false;
                }
            }
        }
    }
    // Force both a partial last byte and nonzero bits in the trailing storage.
    constexpr unsigned used = Width % 8 ? Width : Width - 1;
    const Bits clean = pattern & ((Bits{2} << (used - 1)) - 1);
    Bits dirty = clean;
    if constexpr (std::endian::native == std::endian::little) {
        auto* bytes = reinterpret_cast<unsigned char*>(&dirty);
        for (unsigned bit = used; bit < sizeof(Bits) * 8; ++bit)
            bytes[bit / 8] |= 1u << (bit % 8);
        std::string digits;
        grh_runtime::detail::renderLittleEndianBits(&digits, &dirty, used, false, 16);
        if (digits != nativeDigits<Width>(clean, false, 16)) return false;
    }
    for (unsigned i = 0; i <= used; ++i) {
        const auto expected = i == used ? 0 : static_cast<std::uint64_t>(clean >> i);
        if (grh_runtime::stateWord<used>(dirty, i) != expected) return false;
    }
    return !grh_runtime::stateDiffers<used, used>(clean, dirty, 0) &&
           grh_runtime::stateDiffers<used, used>(clean ^ Bits{1}, dirty, 0);
}

bool checkPacked()
{
    std::array<std::uint8_t, 77> cells{};
    for (std::size_t index = 0; index < cells.size(); ++index)
        cells[index] = static_cast<std::uint8_t>(index * 73 + 21);
    for (std::size_t width = 1; width <= 8; ++width) {
        for (std::size_t start = 0; start <= cells.size() * width; ++start) {
            std::uint64_t expected = 0;
            const auto count = std::min<std::size_t>(64, cells.size() * width - start);
            auto updated = cells;
            auto actual = cells;
            constexpr std::uint64_t input = 0xf913ba3471e05526ULL;
            for (std::size_t bit = 0; bit < count; ++bit) {
                const auto index = (start + bit) / width;
                const auto shift = (start + bit) % width;
                expected |= std::uint64_t((cells[index] >> shift) & 1) << bit;
                updated[index] |= ((input >> bit) & 1) << shift;
            }
            grh_runtime::putWord(actual, width, input, count, start);
            if (grh_runtime::getWord(cells, width, start) != expected || actual != updated)
                return false;
        }
    }
    using Packed = unsigned _BitInt(2048);
    Packed original = (Packed{31} << 512) | (Packed{3} << 2045);
    auto changed = original;
    grh_runtime::putWord(changed, 0x7adbc5891234f123ULL, 64, 512);
    if (changed != (original | (Packed{0x7adbc5891234f123ULL} << 512))) return false;
    using Bits = unsigned _BitInt(95);
    using Wide = unsigned _BitInt(285);
    const std::array<Bits, 3> source{~Bits{0}, Bits{1} << 94, 0x123456789abcdefULL};
    const Wide packed = Wide{source[0]} | (Wide{source[1]} << 95) | (Wide{source[2]} << 190);
    if (grh_runtime::packState<Wide, 285, 95>(source) != packed) return false;
    const std::array<std::uint16_t, 4> lanes{0xfe01, 0xfe02, 0xffff, 0xff00};
    if (grh_runtime::packState<std::uint64_t, 36, 9>(lanes) !=
        (1ULL | (2ULL << 9) | (511ULL << 18) | (256ULL << 27))) return false;
    std::array<std::uint16_t, 24> dest{};
    dest.front() = 3;
    grh_runtime::copyBits(dest, 13, 7, source, 95, 61, 230);
    for (unsigned i = 0; i < dest.size(); ++i) {
        const Wide expected = ((packed >> 61) << 7) | 3;
        if (dest[i] != (i * 13 >= 285 ? 0 : static_cast<unsigned>(expected >> (i * 13)) & 8191))
            return false;
    }
    Wide scalar = 0;
    grh_runtime::copyBits(scalar, 285, 0, source, 95, 0, 285);
    if (scalar != packed) return false;
    std::array<Bits, 4> back{};
    grh_runtime::copyBits(back, 95, 0, scalar, 285, 0, 285);
    if (!std::equal(source.begin(), source.end(), back.begin()) || back.back()) return false;
    for (unsigned i = 0; i <= 285; ++i) {
        const auto expected = i == 285 ? 0 : static_cast<std::uint64_t>(packed >> i);
        if (grh_runtime::getWord(source, 95, i) != expected ||
            grh_runtime::stateWord<95>(source, i) != expected) return false;
    }
    const Bits current = static_cast<Bits>(packed >> 63);
    std::array<std::uint16_t, 11> mask{};
    for (unsigned i = 0; i < 95; ++i) {
        const Bits changed = current ^ (Bits{1} << i);
        mask.fill(0xe000); // Padding in each 13-bit mask leaf must be ignored.
        if (grh_runtime::stateDiffers<95, 95>(current, source, 63) ||
            !grh_runtime::stateDiffers<95, 95>(changed, source, 63) ||
            grh_runtime::stateDiffers<95, 95, 13>(changed, source, 63, mask, 17)) return false;
        mask[(i + 17) / 13] |= 1u << ((i + 17) % 13);
        if (!grh_runtime::stateDiffers<95, 95, 13>(changed, source, 63, mask, 17)) return false;
    }
    const auto path = WOLVRIX_GRHSIM_DUMP_FILE;
    auto* stream = std::fopen(path, "wb");
    if (!stream) return false;
    grh_runtime::dumpArray(stream, "wide", source, 95);
    grh_runtime::dumpArray(stream, "narrow", std::array<std::uint8_t, 3>{0xf3, 0xfa, 5}, 3);
    grh_runtime::dumpArray(stream, "zero", std::array<Bits, 2>{}, 95);
    grh_runtime::dumpArray(stream, "empty", std::array<Bits, 0>{}, 95);
    if (std::fclose(stream)) return false;
    std::ifstream input(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>{input}, {}) ==
        "wide=" + nativeDigits<285>(packed, false, 16) + "\nnarrow=153\nzero=0\nempty=0\n";
}

bool checkRenderLimits()
{
    std::string text;
    grh_runtime::detail::renderLittleEndianBits(&text, nullptr, 0, true, 10);
    if (text != "0") return false;
    if constexpr (std::endian::native == std::endian::little) {
        std::array<unsigned char, 513> bytes{};
        bytes.back() = 0xff;
        text.clear();
        grh_runtime::detail::renderLittleEndianBits(&text, bytes.data(), 4097, false, 16);
        if (text != "1" + std::string(1024, '0')) return false;
    }
    return true;
}
#endif

std::string dump(const GrhSIM_dump& model)
{
    const auto path = WOLVRIX_GRHSIM_DUMP_FILE;
    auto* stream = std::fopen(path, "wb");
    if (!stream) return {};
    model.dumpState(stream);
    if (std::fclose(stream)) return {};
    std::ifstream input(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>{input}, {});
}
} // namespace

int main()
{
    if (!checkDumpCursor() || !checkUpdates<1>()) return 1;
#if defined(__BITINT_MAXWIDTH__) && __BITINT_MAXWIDTH__ >= 4096
    if (!checkRenderLimits() || !checkWide<65>() || !checkWide<95>() || !checkWide<128>() ||
        !checkWide<345>() || !checkWide<512>() || !checkWide<4096>() || !checkPacked()) {
        std::cerr << "Incorrect rendering or packed state operation\n";
        return 1;
    }
#endif
#if defined(__BITINT_MAXWIDTH__) && __BITINT_MAXWIDTH__ >= 128
    if (!checkWords<65>() || !checkWords<95>() || !checkWords<128>()) {
        std::cerr << "Incorrect wide word extraction\n";
        return 1;
    }
#endif
    GrhSIM_dump model;
    model.init();
    model.dumpState(nullptr);
    const auto bytes = dump(model);
    // Exact bytes of the per-declaration dump/dumpArray implementation.
    constexpr std::string_view expected{
        "first=1f\nmatrix=a53\nprice=-3.125\nmessage=quoted \"value\"\nsecond=83\nempty=0\n"
#if defined(__BITINT_MAXWIDTH__) && __BITINT_MAXWIDTH__ >= 128
        "wide=10000000000000001\nwide_pair=200000000000000000000000000000003\n"
#endif
#if defined(__BITINT_MAXWIDTH__) && __BITINT_MAXWIDTH__ >= 131073
        "large=abc\n"
#endif
    };
    if (bytes != expected) {
        std::cerr << "Unexpected state dump:\n" << bytes;
        return 1;
    }
    model.eval();
    if (model.perf_counters().evalCount != 0 || dump(model).find("empty=fff\n") == std::string::npos)
        return 1;
    model.init();
    if (dump(model) != bytes) {
        std::cerr << "Repeated init did not restore the state pools\n";
        return 1;
    }
    return 0;
}
