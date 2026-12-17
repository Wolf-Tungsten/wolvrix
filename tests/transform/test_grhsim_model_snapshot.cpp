#include "grhsim_SnapshotTop.hpp"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <vector>

namespace {
using Model = GrhSIM_SnapshotTop;
using Bytes = std::vector<unsigned char>;
using Wide = decltype(Model::wide);
constexpr Wide seed = (static_cast<Wide>(0x01234567) << 64) | UINT64_C(0x89abcdef01234567);

void require(bool ok, const char* reason)
{
    if (!ok) throw std::runtime_error(reason);
}

Bytes save(const Model& model)
{
    Bytes data;
    model.save_snapshot([&](void* block, std::size_t size) {
        const auto* bytes = static_cast<const unsigned char*>(block);
        data.insert(data.end(), bytes, bytes + size);
    });
    return data;
}

void restore(Model& model, const Bytes& data)
{
    std::size_t pos = 0;
    model.load_snapshot([&](void* block, std::size_t size) {
        require(size <= data.size() - pos, "truncated test snapshot");
        std::memcpy(block, data.data() + pos, size);
        pos += size;
    });
    require(pos == data.size(), "snapshot has trailing data");
}

void reject(Model& model, const Bytes& data)
{
    const auto before = save(model);
    try {
        restore(model, data);
    } catch (const std::runtime_error&) {
        require(save(model) == before, "failed restore changed live state");
        return;
    }
    throw std::runtime_error("accepted invalid snapshot");
}

void run(const char* path)
{
    Model reference;
    reference.init();
    require(!reference.waveform_enabled(), "unexpected initial waveform");
    reference.dump_waveform(0);
    if (path) {
        reference.configure_waveform(true, path);
        require(reference.waveform_enabled(), "waveform did not open");
    }
    reference.reset = true;
    reference.clock = false;
    reference.eval();
    reference.clock = true;
    reference.eval();
    require(reference.count == 0 && reference.wide == seed, "reset failed");
    reference.dump_waveform(10);
    reference.clock = false;
    reference.reset = false;
    reference.din = 3;
    reference.eval();
    reference.dump_waveform(20);
    reference.clock = true;
    reference.eval();
    require(reference.count == 3 && reference.wide == seed + 3 && reference.last == 3, "first edge failed");
    reference.dump_waveform(30);

    // Save on the high phase with an input change still awaiting eval().
    reference.din = 7;
    const auto snapshot = save(reference);
    reference.configure_waveform(false);
    require(!reference.waveform_enabled(), "waveform did not close");
    reference.dump_waveform(40);
    Model restored;
    restored.init();
    auto invalid = snapshot;
    invalid.front() ^= 1;
    reject(restored, invalid);
    invalid = snapshot;
    invalid.back() ^= 1;
    reject(restored, invalid);
    invalid.pop_back();
    reject(restored, invalid);
    restore(restored, snapshot);
    require(!restored.waveform_enabled(), "snapshot restored a host waveform handle");
    require(restored.clock && !restored.reset && restored.din == 7 &&
            restored.count == 3 && restored.wide == seed + 3 && restored.last == 3,
            "port values not restored");
    restored.eval();
    reference.eval();
    require(restored.count == 3 && restored.wide == seed + 3 && restored.last == 3,
            "restore synthesized a rising edge");
    std::uint32_t sum = 3;
    for (unsigned i = 0; i != 256; ++i) {
        const auto value = static_cast<std::uint8_t>(7 + 13 * i);
        restored.din = reference.din = value;
        for (const auto high : {false, true}) {
            restored.clock = reference.clock = high;
            restored.eval();
            reference.eval();
            if (high) sum += value;
            require(restored.count == static_cast<std::uint8_t>(sum) && restored.wide == seed + sum &&
                    restored.count == reference.count && restored.wide == reference.wide &&
                    restored.last == reference.last && (!high || restored.last == value), "replay diverged");
        }
    }
    restore(restored, snapshot);
    restored.clock = false;
    restored.eval();
    require(restored.last == 3 && restored.wide == seed + 3, "rewind did not restore memory");
}
} // namespace

int main(int argc, char** argv)
{
    try {
        run(argc > 1 ? argv[1] : nullptr);
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "SnapshotTop: %s\n", error.what());
        return 1;
    }
}
