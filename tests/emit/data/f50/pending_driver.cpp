#include "grhsim_top.hpp"

#include <array>
#include <cstdint>
#include <iostream>

namespace {

struct Stimulus {
    bool clock;
    std::uint8_t data;
    unsigned expected;
    unsigned writes;
};

} // namespace

int main() {
    const std::array<Stimulus, 11> steps{{
        {false, 17, 0, 0},
        {false, 42, 0, 0},
        {true, 42, 42, 1},
        {true, 42, 42, 0},
        {false, 42, 42, 0},
        {true, 42, 42, 0},
        {false, 42, 42, 0},
        {true, 42, 42, 0},
        {true, 77, 42, 0},
        {false, 77, 42, 0},
        {true, 77, 77, 1},
    }};
    GrhSIM_top model;
    model.init();
    model.enable = true;
    for (const auto& step : steps) {
        const auto before = model.perf_counters().touchedWriteCount;
        model.clk = step.clock;
        model.data = step.data;
        model.eval();
        const auto value = unsigned(model.value);
        const auto writes = model.perf_counters().touchedWriteCount - before;
        std::cout << "clk=" << step.clock << " data=" << unsigned(step.data)
                  << " value=" << value << " writes=" << writes << '\n';
        if (value != step.expected || writes != step.writes) {
            std::cerr << "pending write clk=" << step.clock << " data=" << unsigned(step.data)
                      << " value=" << value << " expected_value=" << step.expected
                      << " writes=" << writes << " expected_writes=" << step.writes << '\n';
            return 1;
        }
    }
}
