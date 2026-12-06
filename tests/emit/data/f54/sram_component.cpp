#include "grhsim_XsReal044SramSramtemplateLarge.hpp"

#include <cstdint>
#include <cstdio>
#include <random>

int main() {
    GrhSIM_XsReal044SramSramtemplateLarge model;
    model.init();
    std::mt19937_64 random(0x54);
    for (unsigned evaluation = 0; evaluation < 1024; ++evaluation) {
        model.clock = evaluation & 1;
        model.reset = evaluation < 4;
        model.io_ctrl = random();
        model.io_in0 = random();
        model.io_in1 = random();
        model.io_in2 = random();
        model.io_in3 = random();
        model.io_in4 = random();
        model.io_in5 = random();
        model.eval();
        std::printf("%03u %016llx %016llx %016llx %016llx %016llx %016llx\n", evaluation,
                    static_cast<unsigned long long>(model.io_out0),
                    static_cast<unsigned long long>(model.io_out1),
                    static_cast<unsigned long long>(model.io_out2),
                    static_cast<unsigned long long>(model.io_out3),
                    static_cast<unsigned long long>(model.io_flags),
                    static_cast<unsigned long long>(model.io_checksum));
    }
}
