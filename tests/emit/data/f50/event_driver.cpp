#include "grhsim_top.hpp"

#include <array>
#include <cstdint>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {

struct Stimulus {
    bool clk = false;
    bool rst = false;
    bool gate = false;
    bool call = false;
    bool write = false;
    std::uint8_t data = 0;
    unsigned addr = 0;
    unsigned arrayMode = 0;
    bool resetPulseBeforeEval = false;
};

struct Observation {
    unsigned pending = 0, mid = 0, tail = 0, counter = 0;
    unsigned gatedCount = 0, derived = 0, falling = 0, asyncValue = 0;
    unsigned swapA = 5, swapB = 9, shared = 0, held = 0;
    unsigned segmented = 0, interleaved = 5;
    bool latch = false, interleavedSeen = false;
    std::array<unsigned, 4> mem{};

    bool operator==(const Observation&) const = default;
};

using Calls = std::vector<std::pair<std::string_view, unsigned>>;
Calls calls;

unsigned dpiResult(unsigned value) {
    return 17 * value + 1;
}

std::ostream& operator<<(std::ostream& stream, const Observation& value) {
    stream << "pending=" << value.pending << " mid=" << value.mid << " tail=" << value.tail
           << " counter=" << value.counter << " gated_count=" << value.gatedCount
           << " derived=" << value.derived << " falling=" << value.falling << " async=" << value.asyncValue
           << " swap_a=" << value.swapA << " swap_b=" << value.swapB << " shared=" << value.shared
           << " latch=" << value.latch << " held=" << value.held
           << " segmented=" << value.segmented << " interleaved=" << value.interleaved
           << " interleaved_seen=" << value.interleavedSeen << " mem=";
    for (unsigned cell : value.mem) {
        stream << cell << ',';
    }
    return stream;
}

class Reference {
public:
    std::string eval(const Stimulus& in, Calls& expectedCalls) {
        const auto old = value;
        const bool rising = !previousClk && in.clk;
        const bool resetRising = !previousReset && in.rst;
        const bool newGatedClk = in.clk && old.latch;
        if (!in.clk) {
            value.latch = in.gate;
        }
        if (previousClk && !in.clk) {
            value.falling = in.data;
        }
        if (!previousGatedClk && newGatedClk) {
            value.gatedCount = (old.gatedCount + 1) & 255;
        }
        const unsigned priorShared = in.data ^ old.counter;
        if (rising) {
            if (in.write) {
                value.pending = in.data;
            }
            value.mid = old.pending;
            value.tail = old.mid;
            value.counter = (old.counter + 1) & 255;
            if (value.counter & 1) {
                value.derived = value.counter;
            }
            value.swapA = old.swapB;
            value.swapB = old.swapA;
            value.segmented = in.data;
            if (in.arrayMode & 1) {
                value.mem.fill(in.data);
            }
            if (in.arrayMode & 2) {
                value.mem[in.addr] = (value.mem[in.addr] & 0xf0) | (priorShared & 0xf);
            }
            if (in.call) {
                value.held = dpiResult(in.data);
                expectedCalls.emplace_back("value", in.data);
                expectedCalls.emplace_back("effect", in.data);
            }
        }
        if (resetRising) {
            value.segmented = 0;
            value.interleaved = 31;
        }
        if (rising && in.write) {
            value.interleaved = 5;
        }
        if (!(old.interleaved & 8) && (value.interleaved & 8)) {
            value.interleavedSeen = true;
        }
        if (rising || resetRising) {
            if (in.rst) {
                value.asyncValue = 0;
            } else if (in.write) {
                value.asyncValue = priorShared;
            }
        }
        value.shared = in.data ^ value.counter;
        previousClk = in.clk;
        previousGatedClk = newGatedClk;
        previousReset = in.rst;
        std::string text;
        if (rising && in.call) {
            text = "display=" + std::to_string(in.data) + '\n';
        }
        if (initial || old.asyncValue != value.asyncValue || (rising && in.call)) {
            text += "monitor=" + std::to_string(value.asyncValue) + '\n';
        }
        if (rising && in.call) {
            text += "strobe=" + std::to_string(value.asyncValue) + '\n';
        }
        initial = false;
        return text;
    }

    Observation value;

private:
    bool previousClk = false;
    bool previousGatedClk = false;
    bool previousReset = false;
    bool initial = true;
};

Observation observe(const GrhSIM_top& model) {
    Observation result;
    result.pending = model.pending;
    result.mid = model.pipe_mid;
    result.tail = model.pipe_tail;
    result.counter = model.counter;
    result.gatedCount = model.gated_count;
    result.derived = model.derived;
    result.falling = model.falling;
    result.asyncValue = model.async_value;
    result.swapA = model.swap_a;
    result.swapB = model.swap_b;
    result.shared = model.shared;
    result.held = model.held;
    result.latch = model.gate_latch;
    result.segmented = model.segmented;
    result.interleaved = model.interleaved;
    result.interleavedSeen = model.interleaved_seen;
    for (std::size_t i = 0; i < result.mem.size(); ++i) {
        result.mem[i] = model.mem[i];
    }
    return result;
}

std::string evaluate(GrhSIM_top& model) {
    std::ostringstream output;
    auto* previous = std::cout.rdbuf(output.rdbuf());
    try {
        model.eval();
    } catch (...) {
        std::cout.rdbuf(previous);
        throw;
    }
    std::cout.rdbuf(previous);
    return output.str();
}

void step(GrhSIM_top& model, Reference& reference, const Stimulus& in,
          unsigned epoch, unsigned index, unsigned instance) {
    if (in.resetPulseBeforeEval) {
        model.rst = true;
        model.rst = false;
    }
    model.clk = in.clk;
    model.rst = in.rst;
    model.gate_enable = in.gate;
    model.call_enable = in.call;
    model.write_enable = in.write;
    model.data = in.data;
    model.addr = in.addr;
    model.array_mode = in.arrayMode;
    calls.clear();
    const auto text = evaluate(model);
    Calls expectedCalls;
    const auto expectedText = reference.eval(in, expectedCalls);
    const auto actual = observe(model);
    std::cout << "epoch=" << epoch << " eval=" << index << " instance=" << instance
              << " clk=" << in.clk << " rst=" << in.rst << " gate=" << in.gate
              << " call=" << in.call << " write=" << in.write << " data=" << unsigned(in.data)
              << " addr=" << in.addr << " array_mode=" << in.arrayMode << ' ' << actual << '\n';
    for (const auto& [name, argument] : calls) {
        std::cout << "dpi/" << name << '=' << argument << '\n';
    }
    std::cout << text;
    if (actual != reference.value || calls != expectedCalls || text != expectedText) {
        std::cerr << "epoch=" << epoch << " eval=" << index << " instance=" << instance
                  << "\nactual   " << actual << "\nexpected " << reference.value
                  << "\nactual effects:\n" << text << "expected effects:\n" << expectedText;
        for (const auto& [name, argument] : calls) {
            std::cerr << "actual DPI " << name << '=' << argument << '\n';
        }
        for (const auto& [name, argument] : expectedCalls) {
            std::cerr << "expected DPI " << name << '=' << argument << '\n';
        }
        throw std::runtime_error("event simulation differs from the reference");
    }
}

std::vector<Stimulus> stimuli(std::uint32_t seed) {
    std::vector<Stimulus> result{
        {},
        // Change data repeatedly while the write gate is closed.
        {.write = true, .data = 11},
        {.gate = true, .call = true, .write = true, .data = 22},
        {.clk = true, .gate = true, .call = true, .write = true, .data = 42, .arrayMode = 3},
        // Change the clock-gate enable while the clock is high.
        {.clk = true, .call = true, .write = true, .data = 42, .arrayMode = 3},
        // A complete reset pulse between samples leaves the nonzero async state intact.
        {.clk = true, .call = true, .write = true, .data = 42, .arrayMode = 3, .resetPulseBeforeEval = true},
        {.call = true, .write = true, .data = 42, .arrayMode = 3},
        {.clk = true, .call = true, .write = true, .data = 42, .arrayMode = 3},
        {.call = true, .write = true, .data = 42, .arrayMode = 3},
        {.clk = true, .call = true, .write = true, .data = 42, .arrayMode = 3},
        {.clk = true, .rst = true, .call = true, .write = true, .data = 42},
        {.clk = true, .write = true, .data = 42},
        {.write = true, .data = 42},
        {.clk = true, .rst = true, .write = true, .data = 42},
        {.clk = true, .write = true, .data = 42},
        {.write = true, .data = 42},
        {.clk = true, .write = true, .data = 42},
    };
    for (unsigned i = 0; i < 512; ++i) {
        seed ^= seed << 13;
        seed ^= seed >> 17;
        seed ^= seed << 5;
        result.push_back({
            .clk = bool(seed & 1),
            .rst = (seed & 0xe) == 0,
            .gate = bool(seed & 0x10),
            .call = bool(seed & 0x20),
            .write = bool(seed & 0x40),
            .data = static_cast<std::uint8_t>(seed >> 8),
            .addr = (seed >> 16) & 3,
            .arrayMode = (seed >> 18) & 3,
        });
    }
    return result;
}

} // namespace

extern "C" std::uint32_t f50_value(std::uint32_t value) {
    calls.emplace_back("value", value);
    return dpiResult(value);
}

extern "C" void f50_effect(std::uint32_t value) {
    calls.emplace_back("effect", value);
}

int main() try {
    std::array<GrhSIM_top, 2> models;
    for (unsigned epoch = 0; epoch < 2; ++epoch) {
        std::array<Reference, 2> references;
        for (auto& model : models) {
            model.init();
        }
        const auto first = stimuli(0x5305a4d3 + epoch);
        const auto second = stimuli(0xc14d7aba + epoch);
        for (unsigned i = 0; i < first.size(); ++i) {
            step(models[0], references[0], first[i], epoch, i, 0);
            step(models[1], references[1], second[i], epoch, i, 1);
        }
    }
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
