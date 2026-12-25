#include "grhsim_top.hpp"

#include <stdexcept>

int main() {
    GrhSIM_top model;
    model.init();
    unsigned parent = 0, child = 0, edges = 0, falling = 0, select = 0, held = 0;
    bool high = false, asserted = false;
    auto step = [&](bool level, bool reset, unsigned enable) {
        model.clk = level;
        model.reset = reset;
        model.enable = enable;
        model.eval();
        if (reset && !asserted) held = 0x27;
        if (level && !high) {
            if (select == 3 && !reset && (enable & 1)) ++held;
            parent += select & 1;
            child += select == 3;
            select = enable;
        }
        falling += high && !level;
        edges += reset && !asserted;
        high = level;
        asserted = reset;
        if (model.parent != (parent & 255) || model.child != (child & 255) ||
            model.edges != (edges & 255) || model.falling != (falling & 255) ||
            model.held != (held & 255))
            throw std::runtime_error("Cascaded clocks or secondary pulse mismatch");
    };
    step(false, false, 0);
    for (unsigned i = 0; i < 256; ++i) {
        step(false, false, i & 3);
        step(false, true, i & 3);
        // The previous reset pulse must be cleared on both direct entries.
        step(true, true, i & 3);
        step(false, true, i & 3);
        step(true, false, i & 3);
        step(false, false, 3);
        step(true, false, 3);
        step(false, true, (i + 3) & 3);
    }
}
