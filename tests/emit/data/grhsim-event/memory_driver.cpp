#include "grhsim_top.hpp"

#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <fstream>

int main()
{
    GrhSIM_top model;
    model.init();
    std::ifstream stream("inputs.txt");
    unsigned eval;
    std::uint32_t clock, enable0, enable1, addr0, addr1, read0, read1;
    std::uint32_t data00, data01, data02, data10, data11, data12, mask0, mask1;
    while (stream >> eval >> clock >> enable0 >> enable1 >> addr0 >> addr1 >> read0 >> read1 >>
           data00 >> data01 >> data02 >> data10 >> data11 >> data12 >> mask0 >> mask1) {
        model.clk = clock;
        model.en0 = enable0;
        model.en1 = enable1;
        model.a0 = addr0;
        model.a1 = addr1;
        model.read0 = read0;
        model.read1 = read1;
        model.d00 = data00;
        model.d01 = data01;
        model.d02 = data02;
        model.d10 = data10;
        model.d11 = data11;
        model.d12 = data12;
        model.mask0 = mask0;
        model.mask1 = mask1;
        model.eval();
        std::printf("@eval %u\n", eval);
        std::printf("@output old00=%" PRIx32 "\n", static_cast<std::uint32_t>(model.old00));
        std::printf("@output old01=%" PRIx32 "\n", static_cast<std::uint32_t>(model.old01));
        std::printf("@output old02=%" PRIx32 "\n", static_cast<std::uint32_t>(model.old02));
        std::printf("@output old10=%" PRIx32 "\n", static_cast<std::uint32_t>(model.old10));
        std::printf("@output old11=%" PRIx32 "\n", static_cast<std::uint32_t>(model.old11));
        std::printf("@output old12=%" PRIx32 "\n", static_cast<std::uint32_t>(model.old12));
        std::printf("@output one=%x\n", static_cast<unsigned>(model.one));
        std::puts("@state\n@end");
    }
    return stream.eof() ? 0 : 2;
}
