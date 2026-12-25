#include "grhsim_top.hpp"
#include <cstdint>
#include <cstring>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

static void require(bool condition) {
    if (!condition) throw std::runtime_error("accumulator mismatch");
}

int main() {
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
    auto tallyId = stateId("tally"), orderedId = stateId("ordered");
    std::uint64_t tally = UINT64_MAX, ordered = 97;
    std::uint64_t word[]{tally};
    require(model->backdoor_write_logic(tallyId, word) == Status::ok);
    word[0] = ordered;
    require(model->backdoor_write_logic(orderedId, word) == Status::ok);
    model->configure_waveform(true, "trace.fst");
    for (unsigned i = 0; i < 48; ++i) {
        model->clk = 0;
        model->step = 2 * i + 3;
        model->reset = i % 13 == 4;
        model->clear = i % 5 == 0;
        model->enable = i % 3 != 1;
        model->show = i % 4 == 0;
        model->eval();
        if (i <= 21) model->dump_waveform(2 * i);
        model->clk = 1;
        model->eval();
        if (model->enable) {
            tally += model->step;
            ordered += model->step;
        } else if (model->clear)
            ordered = 0;
        if (model->reset) tally = ordered = 0;
        require(model->backdoor_read_logic(tallyId, word) == Status::ok && word[0] == tally);
        require(model->backdoor_read_logic(orderedId, word) == Status::ok && word[0] == ordered);
        if (i <= 21) model->dump_waveform(2 * i + 1);
        if (i == 21) {
            model->configure_waveform(false);
            std::vector<unsigned char> image;
            model->save_snapshot([&](void* p, std::size_t size) {
                auto* first = static_cast<unsigned char*>(p);
                image.insert(image.end(), first, first + size);
            });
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
