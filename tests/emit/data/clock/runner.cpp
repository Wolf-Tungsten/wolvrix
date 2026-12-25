#include "grhsim_top.hpp"

#include <array>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

using Model = GrhSIM_top;

static void expect(bool ok) {
    if (!ok) throw std::runtime_error("Incorrect half-step");
}

int main(int argc, char** argv) {
    expect(argc == 2);
    const std::string_view test(argv[1]);
    Model model;
    model.init();
    auto edge = [&](bool level) {
        model.clk = level;
        model.eval();
    };
    model.data = 3;
    edge(false);
    edge(true);
    edge(false);
    if (test == "visible" || test == "derived") {
        expect(model.q == 3);
        model.data = 9;
        edge(true);
        edge(false);
        expect(model.q == (test == "visible" ? 9 : 3));
        return 0;
    }
    if (test == "positive" || test == "observer") {
        expect(model.q == 3);
        model.data = 5;
        edge(true);
        expect(model.q == 5);
        return 0;
    }

    // Change an upper word while the previous falling edge is pending.
    model.data |= static_cast<unsigned _BitInt(128)>(1) << 79;
    edge(true);
    expect(model.q == 3);
    edge(false);
    edge(true);
    expect(model.q == 252);
    edge(false);
    model.data = 42;
    edge(false);
    edge(true);
    expect(model.q == 252);
    edge(false);
    std::vector<unsigned char> state;
    model.save_snapshot([&](void* p, std::size_t size) {
        auto* first = static_cast<unsigned char*>(p);
        state.insert(state.end(), first, first + size);
    });
    model.data = 13;
    edge(true);
    expect(model.q == 42);
    edge(false);
    std::size_t pos = 0;
    model.load_snapshot([&](void* p, std::size_t size) {
        expect(size <= state.size() - pos);
        std::memcpy(p, state.data() + pos, size);
        pos += size;
    });
    expect(pos == state.size() && !model.clk && model.data == 42);
    model.data = 71;
    edge(true);
    expect(model.q == 42);
    edge(false);
    std::ifstream index("backdoor-index.tsv");
    std::string line;
    while (std::getline(index, line) && line.find("\ttop.held\t") == line.npos) {}
    expect(bool(index));
    const auto id = std::stoul(line);
    std::array<std::uint64_t, 1> word{};
    expect(model.backdoor_read_logic(id, word) == Model::BackdoorStatus::ok && word[0] == 71);
    model.data = 19;
    edge(true);
    expect(model.q == 71);
    edge(false);
    word[0] = 57;
    expect(model.backdoor_write_logic(id, word) == Model::BackdoorStatus::ok);
    edge(true);
    expect(model.q == 57);
    edge(false);
    model.configure_waveform(true, "half.fst");
    model.dump_waveform(0);
    for (unsigned i = 1; i < 20; ++i) {
        model.data = 19 + i;
        edge(true);
        expect(model.q == 18 + i);
        model.dump_waveform(2 * i - 1);
        edge(false);
        model.dump_waveform(2 * i);
    }
    model.configure_waveform(false);
    expect(std::ifstream("half.fst", std::ios::ate).tellg() > 0);

    // Active tracing forces the reference to run each falling edge immediately.
    Model reference;
    reference.init();
    reference.configure_waveform(true, "reference.fst");
    model.init();
    std::uint32_t bits = 1;
    std::uint8_t held = 0, published = 0;
    bool high = false;
    for (unsigned i = 0; i < 1024; ++i) {
        bits = bits * 1664525u + 1013904223u;
        const bool level = i && ((bits & 7) ? !high : high);
        if (!i || (bits & 0x300) == 0) {
            model.data = (static_cast<unsigned _BitInt(128)>(bits) << 48) | (bits >> 8);
            reference.data = model.data;
        }
        if (high && !level)
            held = static_cast<std::uint8_t>(model.data) ^ ((model.data >> 79) ? 255 : 0);
        if (!high && level) published = held;
        edge(level);
        reference.clk = level;
        reference.eval();
        reference.dump_waveform(i);
        expect(model.q == reference.q && model.q == published);
        high = level;
    }
    reference.configure_waveform(false);
}
