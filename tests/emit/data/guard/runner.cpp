#include "grhsim_top.hpp"

#include <cstring>
#include <memory>
#include <stdexcept>
#include <vector>

int main() {
    auto model = std::make_unique<GrhSIM_top>();
    model->init();
    const auto edge = [&](bool arm, bool suppress, bool stall, unsigned delta, unsigned expected) {
        if (arm) model->arm = true;
        model->suppress = suppress;
        model->stall = stall;
        model->delta = delta;
        model->arg0 = 31;
        model->clk = 0;
        model->eval();
        model->arm = arm;
        model->clk = 1;
        model->eval();
        if (model->value != expected) throw std::runtime_error("Incorrect enabled write");
    };
    edge(true, true, false, 3, 3);
    std::vector<unsigned char> state;
    model->save_snapshot([&](void* p, std::size_t size) {
        auto first = static_cast<unsigned char*>(p);
        state.insert(state.end(), first, first + size);
    });
    model = std::make_unique<GrhSIM_top>();
    model->init();
    std::size_t pos = 0;
    model->load_snapshot([&](void* p, std::size_t size) {
        if (size > state.size() - pos) throw std::runtime_error("Truncated snapshot");
        std::memcpy(p, state.data() + pos, size);
        pos += size;
    });
    if (pos != state.size()) return 1;
    edge(true, false, false, 7, 10);
    edge(true, false, true, 11, 10);
    edge(false, false, false, 17, 27);
    edge(false, false, true, 22, 27);
    edge(true, false, false, 23, 50);
}
