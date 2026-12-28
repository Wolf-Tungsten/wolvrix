#include "grhsim_top.hpp"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <vector>

int main(int argc, char** argv) {
    GrhSIM_top::RuntimeOptions options;
    const std::string_view mode = argc > 1 ? argv[1] : "";
    options.schedule.pin = mode != "unpinned";
    options.schedule.locality = mode != "flat";
    auto model = std::make_unique<GrhSIM_top>(options);
    model->init();
    model->configure_waveform(true, "trace.fst");
    auto* state = std::fopen("state.txt", "w");
    if (!state || !model->waveform_enabled()) return 1;
    std::uint32_t data = 41, prev = 0, first = 0, last = 0;
    for (unsigned i = 0; i < 128; ++i) {
        data = i % 8 ? data + 1 : data * 1103515245U + 12345U;
        model->data = data;
        for (unsigned high : {0U, 1U}) {
            model->clk = high;
            model->eval();
            if (i < 64) model->dump_waveform(2 * i + high);
        }
        const auto word = data + 0x7fffffffU;
        if (model->from_a != ((word >> 2) & 255) || model->from_b != ((word >> 6) & 255) ||
            model->from_c != ((word >> 12) & 255) || model->from_d != ((word >> 19) & 255)) return 6;
        if (model->from_sum_high != (((data + 0x7fffffffU) >> 21) & 255)) return 5;
        if (model->tag != ((prev >> 16) & 255) || model->upper != (prev & 255) ||
            model->from_sum != (((data + 0x7fffffffU) >> 5) & 255)) return 4;
        if (model->slice_lo != prev || model->slice_hi != (prev & 0xff000000U) ||
            model->limb_lo != prev || model->limb_hi != (prev & 0xf0000000U) ||
            model->sum_lo != prev + data || model->sum_hi != (prev & 0xf0000000U) ||
            model->bitmap != ((prev + data) & 0x100020ffU) ||
            model->first != first || model->last != last) return 2;
        std::printf("%u %u %u\n", model->bitmap, model->first, model->last);
        model->dumpState(state);
        if (data & 1) first = data;
        if (data & 2) last = ~data;
        prev = data;
        if (i != 63) continue;
        model->configure_waveform(false);
        std::vector<unsigned char> image;
        model->save_snapshot([&](void* p, std::size_t size) {
            auto* start = static_cast<unsigned char*>(p);
            image.insert(image.end(), start, start + size);
        });
        if (argc > 1) {
            model = std::make_unique<GrhSIM_top>(options);
            model->init();
            std::size_t pos = 0;
            model->load_snapshot([&](void* p, std::size_t size) {
                if (pos + size > image.size()) throw std::runtime_error("truncated snapshot");
                std::memcpy(p, image.data() + pos, size);
                pos += size;
            });
            if (pos != image.size()) return 3;
        }
    }
    return std::fclose(state);
}
