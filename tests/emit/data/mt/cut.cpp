#include "grhsim_top.hpp"
#include "grhsim_top_runtime.hpp"
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

static void require(bool condition) {
    if (!condition) throw std::runtime_error("state boundary mismatch");
}

extern "C" void mix(std::uint32_t x, std::uint32_t* y) {
    *y = x * 0x34567891u + 7;
}

static GrhSIM_top* exiting;

#if GRHSIM_SIM_THREADS > 1
static void checkSharedWord() {
    std::array<std::uint64_t, 2> dirty{UINT64_C(15) << 60, 7}, changed{};
    std::array<std::uint16_t, 3> q{9, 8, 7}, d{5, 8, 3};
    grh_runtime::commitScalarRun(q.data(), d.data(), dirty.data(), 62, q.size(),
        [&](std::size_t word, std::uint64_t bits) { changed[word] |= bits; });
    require(q == d && dirty[0] == (UINT64_C(3) << 60) && dirty[1] == 6);
    require(changed[0] == (UINT64_C(1) << 62) && changed[1] == 1);
}
#endif

static void checkExit() {
    std::FILE* stream = std::fopen("finish.txt", "w");
    require(stream);
    exiting->dumpState(stream);
    std::fclose(stream);
    delete exiting;
}

int main(int argc, char**) {
#if GRHSIM_SIM_THREADS > 1
    checkSharedWord();
#endif
    auto model = std::make_unique<GrhSIM_top>();
    model->init();
    model->eval();
    using Status = GrhSIM_top::BackdoorStatus;
    const auto stateId = [](const std::string& name) {
        std::ifstream file("backdoor-index.tsv");
        std::string row;
        while (std::getline(file, row))
            if (row.find("\ttop." + name + "\t") != std::string::npos)
                return static_cast<std::uint32_t>(std::stoul(row));
        throw std::runtime_error("missing state " + name);
    };
    const auto id = stateId("counter");
    std::uint64_t word[]{13};
    require(model->backdoor_write_logic(id, word) == Status::ok);
    if (argc > 1) {
        exiting = model.release();
        require(std::atexit(checkExit) == 0);
        exiting->done = 1;
        exiting->clk = 1;
        exiting->eval();
        return 1;
    }
    model->configure_waveform(true, "trace.fst");
    for (unsigned i = 0; i < 192; ++i) {
        model->reset = i == 1;
        model->clk = 0;
        model->eval();
        if (i) {
            require(model->left == (i % 2 ? 17 : 29));
            require(model->right == (i % 2 ? 29 : 17));
        }
        model->reset = 0;
        std::printf("low %u %u %u\n", model->sum, model->falling, model->divided);
        if (i % 3 == 0) {
            model->data = (i + 1) * 0xb75683afu;
            model->gate = (i >> 2) & 1;
            model->eval();
        }
        if (i <= 21) model->dump_waveform(2 * i);
        model->clk = 1;
        model->eval();
        unsigned selected = 0;
        for (unsigned j = 0; j < 8; ++j)
            if (model->data & (1u << j)) selected |= ((model->data >> 12) & 4095u) ^ j;
        require(model->selected == selected);
        require(model->backdoor_read_logic(id, word) == Status::ok && word[0] == 14 + i);
        std::printf("high %u %u %u %u\n", model->sum, model->falling, model->divided, model->sampled);
        for (unsigned bit = 0; bit < 256; bit += 32) std::printf("%08x ", unsigned(model->taps >> bit));
        std::puts("");
        if (i <= 21) model->dump_waveform(2 * i + 1);
        if (i == 21) {
            model->configure_waveform(false);
            std::vector<unsigned char> image;
            model->save_snapshot([&](void* p, std::size_t size) {
                auto* first = static_cast<unsigned char*>(p);
                image.insert(image.end(), first, first + size);
            });
            model.reset();
            model = std::make_unique<GrhSIM_top>();
            model->init();
            std::size_t pos = 0;
            model->load_snapshot([&](void* p, std::size_t size) {
                require(pos + size <= image.size());
                std::memcpy(p, image.data() + pos, size);
                pos += size;
            });
            require(pos == image.size());
        }
    }
}
