#include "grhsim_top.hpp"

#include <cstdio>
#include <cstdlib>
#include <string_view>

namespace {
GrhSIM_top* model;

void observeExit() {
    std::printf("last-public-value=%u\n", static_cast<unsigned>(model->y));
    model->dumpState(stdout);
}
}

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    GrhSIM_top simulation;
    model = &simulation;
    model->init();
    if (std::atexit(observeExit) != 0) return 2;
    model->clk = 0;
    model->data = 33;
    model->eval();
    model->clk = 1;
    model->eval();
    std::printf("published=%u\n", static_cast<unsigned>(model->y));
    model->clk = 0;
    model->data = 91;
    model->eval();
    model->en = 1;
    model->fail = std::string_view(argv[1]) == "assert";
    model->stop_now = 1;
    model->clk = 1;
    model->eval();
    return 2;
}
