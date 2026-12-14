#include "grhsim_dump.hpp"
#include "grhsim_dump_runtime.hpp"

#include <cstdio>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>

namespace {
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
    constexpr auto expected =
        "first=1f\nmatrix=a53\nprice=-3.125\nmessage=quoted \"value\"\nsecond=83\nempty=0\n"
#if defined(__BITINT_MAXWIDTH__) && __BITINT_MAXWIDTH__ >= 128
        "wide=10000000000000001\nwide_pair=200000000000000000000000000000003\n"
#endif
        "large=abc\n";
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
