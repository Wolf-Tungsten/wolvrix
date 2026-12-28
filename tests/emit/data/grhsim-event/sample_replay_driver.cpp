#include "grhsim_top.hpp"

#include <array>
#include <cstdint>
#include <iostream>

int main()
{
    GrhSIM_top::RuntimeOptions options;
    options.sample = {.path = "sample.bin", .length = 3, .count = 2, .interval = 4, .evalsPerCycle = 2};
    GrhSIM_top model(options);
    model.init();
    std::array<std::uint8_t, 4> memory{};
    std::uint8_t first = 0;
    std::uint8_t second = 0;
    for (unsigned cycle = 0; cycle < 7; ++cycle)
    {
        const bool enable = cycle != 1 && cycle != 5;
        const unsigned address = cycle % memory.size();
        const auto data = static_cast<std::uint8_t>(0xfc + cycle);
        model.enable = enable;
        model.addr = address;
        model.data = data;
        model.clk = false;
        model.eval();
        if (model.first != first || model.second != second || model.stored != memory[address])
        {
            std::cerr << "unexpected output before rising edge at cycle " << cycle << '\n';
            return 1;
        }
        model.clk = true;
        model.eval();
        if (enable)
        {
            memory[address] = second ^ data;
            second = first;
            first = static_cast<std::uint8_t>(data + 1);
        }
        if (model.first != first || model.second != second || model.stored != memory[address])
        {
            std::cerr << "unexpected output after rising edge at cycle " << cycle << '\n';
            return 1;
        }
    }
}
