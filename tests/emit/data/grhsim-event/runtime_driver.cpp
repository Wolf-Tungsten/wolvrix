#include "grhsim_top.hpp"

#include <cstdint>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <string_view>

int main(int argc, char** argv)
{
    GrhSIM_top::RuntimeOptions options;
    if (argc > 2) {
        const bool finish = std::string_view(argv[1]) == "finish";
        options.sample.path = argv[2];
        options.sample.length = finish ? 5 : 2;
        options.sample.count = finish ? 1 : 2;
    }
    GrhSIM_top model(options);
    model.init();
    model.eval();
    using Wide = unsigned _BitInt(128);
    constexpr Wide first = (static_cast<Wide>(0x1234) << 64) | UINT64_C(0x56789abcdef01234);
    constexpr Wide third = (static_cast<Wide>(0xdead) << 64) | UINT64_C(0xbeef0123456789ab);
    if (model.hex_value != first || model.binary_value != 0) return 2;

    model.addr = 1;
    model.eval();
    if (model.hex_value != 0 || model.binary_value != 0xa5) return 3;

    model.addr = 2;
    model.eval();
    if (model.hex_value != third || model.binary_value != 0x5a) return 4;

    model.clk = true;
    const auto mode = argc > 1 ? std::string_view(argv[1]) : "";
    if (mode == "assert") {
        // A disabled check and repeated eval at the same level must be silent.
        const auto edge = [&](bool enable, unsigned address) {
            model.check_assert = enable;
            model.addr = address;
            model.clk = false;
            model.eval();
            model.clk = true;
            model.eval();
            model.eval();
        };
        edge(false, 0);
        edge(true, 2);
        edge(true, 0);
        edge(true, 0);
        edge(true, 1);
        return 0;
    }
    if (mode == "finish") model.stop_ok = true;
    if (mode == "fatal") model.stop_error = true;
    model.write_file = mode.empty();
    model.eval();
    if (!mode.empty()) return 5;
    std::ifstream written("written.log");
    const std::string data((std::istreambuf_iterator<char>(written)), std::istreambuf_iterator<char>());
    if (data != "stored=deadbeef0123456789ab\nend") return 6;
    std::cout << "readmem and file task passed\n";
}
