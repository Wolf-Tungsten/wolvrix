#include "grhsim_top.hpp"

#include <cstdint>
#include <cstdio>
#include <fstream>

namespace {
std::uint32_t sdAddress = 0;
}

#ifdef GRHSIM_TEST_LEGACY_EVENT
using SdArg = std::int32_t;
#else
using SdArg = std::uint32_t;
#endif

extern "C" void sd_setaddr(SdArg address) {
    sdAddress = static_cast<std::uint32_t>(address);
    std::printf("DPI sd_setaddr %u\n", sdAddress);
}

extern "C" void sd_read(SdArg* result) {
    *result = static_cast<SdArg>(std::uint32_t{0x81abcde0} + sdAddress);
    sdAddress += 4;
    std::puts("DPI sd_read");
}

int main() {
    GrhSIM_top model;
    model.init();
    std::ifstream stream("inputs.txt");
    for (unsigned eval, clk, enable, enableNext, testEnable, reset, set, read, address;
         stream >> eval >> clk >> enable >> enableNext >> testEnable >> reset >> set >> read >> address;) {
        model.clk = clk;
        model.enable = enable;
        model.enable_next = enableNext;
        model.test_enable = testEnable;
        model.reset = reset;
        model.sd_set = set;
        model.sd_read_enable = read;
        model.sd_addr = address;
        std::printf("@eval %u\n", eval);
        model.eval();
        std::printf("@output gated=%x\n", +model.gated);
        std::printf("@output gated_count=%x\n", +model.gated_count);
        std::printf("@output gated_next=%x\n", +model.gated_next);
        std::printf("@output nested_count=%x\n", +model.nested_count);
        std::printf("@output root_count=%x\n", +model.root_count);
        std::printf("@output sd_data=%x\n", model.sd_data);
        std::printf("@output synchronized=%x\n", +model.synchronized);
        std::puts("@state\n@end");
    }
    return stream.eof() ? 0 : 2;
}
