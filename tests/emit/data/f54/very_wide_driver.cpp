#include "grhsim_top.hpp"

#include <cstdint>
#include <fstream>
#include <iostream>

int main() {
    GrhSIM_top model;
    model.init();
    std::ifstream inputs("inputs.txt");
    unsigned step;
    std::uint64_t data, offset, index;
    while (inputs >> step >> data >> offset >> index) {
        model.data = data;
        model.offset = static_cast<std::uint8_t>(offset);
        model.index = static_cast<std::uint32_t>(index);
        model.eval();
        const auto upper = static_cast<std::uint32_t>(model.static_slice >> 64);
        const auto lower = static_cast<std::uint64_t>(model.static_slice);
        std::cout << "@eval " << step << "\n@output dynamic_slice=" << std::hex << model.dynamic_slice
                  << "\n@output static_slice=";
        if (upper) {
            std::cout << upper;
            std::cout.width(16);
            std::cout.fill('0');
        }
        std::cout << lower << std::dec << '\n';
    }
    return inputs.eof() ? 0 : 1;
}
