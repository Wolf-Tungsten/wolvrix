#include "grhsim_dump.hpp"

#include <cstdio>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>

int main()
{
    GrhSIM_dump model;
    model.init();
    model.dumpState(nullptr);
    const auto path = WOLVRIX_GRHSIM_DUMP_FILE;
    auto* stream = std::fopen(path, "wb");
    if (!stream) return 1;
    model.dumpState(stream);
    if (std::fclose(stream)) return 1;
    std::ifstream input(path, std::ios::binary);
    const std::string bytes(std::istreambuf_iterator<char>{input}, {});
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
    return model.perf_counters().evalCount != 0;
}
