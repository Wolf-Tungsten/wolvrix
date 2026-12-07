#include "difftest_packed.h"
#include "simulator.h"

#include "difftest-dpic.h"
#include "flash.h"
#include "ram.h"
#include "sdcard.h"

#include <array>
#include <cassert>
#include <type_traits>

using Model = GrhSIMModel;

static_assert(!GrhSIMDiffTestSim::cycle_model);
static_assert(std::is_same_v<decltype(Model::clock), bool>);
static_assert(std::is_same_v<decltype(Model::reset), bool>);
static_assert(std::is_same_v<decltype(Model::difftest__DOT__exit), std::uint64_t>);
static_assert(std::is_same_v<decltype(Model::difftest__DOT__step), std::uint64_t>);
static_assert(std::is_same_v<decltype(Model::difftest__DOT__uart__DOT__out__DOT__valid), bool>);
static_assert(std::is_same_v<decltype(Model::difftest__DOT__uart__DOT__out__DOT__ch), std::uint8_t>);
static_assert(std::is_same_v<decltype(Model::difftest__DOT__uart__DOT__in__DOT__valid), bool>);
static_assert(std::is_same_v<decltype(Model::difftest__DOT__uart__DOT__in__DOT__ch), std::uint8_t>);
static_assert(std::is_same_v<decltype(Model::difftest__DOT__perfCtrl__DOT__clean), bool>);
static_assert(std::is_same_v<decltype(Model::difftest__DOT__perfCtrl__DOT__dump), bool>);
static_assert(std::is_same_v<decltype(Model::difftest__DOT__logCtrl__DOT__begin), std::uint64_t>);
static_assert(std::is_same_v<decltype(Model::difftest__DOT__logCtrl__DOT__end), std::uint64_t>);
static_assert(std::is_same_v<decltype(Model::difftest__DOT__logCtrl__DOT__level), std::uint64_t>);

using Perf = decltype(std::declval<const Model&>().perf_counters());

static_assert(std::is_same_v<decltype(Perf::evalCount), std::uint64_t>);
static_assert(std::is_same_v<decltype(Perf::round1Count), std::uint64_t>);
static_assert(std::is_same_v<decltype(Perf::round2Count), std::uint64_t>);
static_assert(std::is_same_v<decltype(Perf::totalRoundCount), std::uint64_t>);
static_assert(std::is_same_v<decltype(Perf::computeBatchExecCount), std::uint64_t>);
static_assert(std::is_same_v<decltype(Perf::commitBatchExecCount), std::uint64_t>);
static_assert(std::is_same_v<decltype(Perf::touchedScalarStateCount), std::uint64_t>);
static_assert(std::is_same_v<decltype(Perf::touchedWriteCount), std::uint64_t>);
static_assert(std::is_same_v<decltype(Perf::commitEnableWordSkips), std::uint64_t>);

namespace {

constexpr std::array<std::uint32_t, 4> bitInput{0xf0e1d2c3, 0x76543210, 0xfedcba98, 1};
constexpr std::array<std::uint32_t, 3> logicInput{0x8f7e6d5c, 0x24681357, 0x98abcdef};
unsigned uartReads = 0;

class FixtureRam : public SimMemory {
public:
    FixtureRam() : SimMemory(sizeof(value)) {}

    std::uint64_t get_img_size() override { return sizeof(value); }
    void clone(std::function<void(void*, std::size_t)> copy, bool) override { copy(&value, sizeof(value)); }
    std::uint64_t& at(std::uint64_t index) override {
        assert(index == 0);
        return value;
    }

private:
    std::uint64_t value = 0xf0f1f2f3f4f5f6f7;
};

} // namespace

std::uint8_t uart_getc() {
    ++uartReads;
    return 'X';
}

extern "C" void r05_packed_bit(const svBitVecVal* data, svBitVecVal* result) {
    for (std::size_t i = 0; i < bitInput.size(); ++i) {
        assert(data[i] == bitInput[i]);
        result[i] = ~data[i];
    }
}

extern "C" void r05_packed_logic(const svLogicVecVal* data, svLogicVecVal* result) {
    for (std::size_t i = 0; i < logicInput.size(); ++i) {
        assert(data[i].aval == logicInput[i] && data[i].bval == 0);
        result[i] = {data[i].aval, i == 1 ? 0xf0u : 0};
    }
}

int main() {
    diffstate_buffer_init();
    const auto& state = *diffstate_buffer[0]->get(0, 0);
    FixtureRam ram;
    simMemory = &ram;
    const std::array<std::uint64_t, 2> initialFlash{0, 0x0123456789abcdef};
    auto flash = initialFlash;
    flash_dev.base = flash.data();
    flash_dev.size = sizeof(flash);
    init_sd();
    assert(fp);

    GrhSIMDiffTestSim driver;
    driver.set_reset(1);
    driver.set_log_end(0x8123456789abcdef);
    driver.set_clock(0);
    driver.step();
    assert(driver.get_difftest_step() == 0);
    driver.set_reset(0);
    driver.set_perf_clean(1);
    driver.set_log_begin(4);
    driver.set_clock(1);
    driver.step();
    assert(driver.get_difftest_step() == 0x8123456789abcdef);
    assert(driver.get_difftest_exit() == 0);
    driver.step_uart();
    assert(uartReads == 1);
    assert(difftest_ram_read(0) == 0xfef1beeff423f667);
    assert(ftell(fp) == 4);
    driver.set_perf_clean(0);
    driver.set_perf_dump(1);
    driver.set_clock(0);
    driver.step();
    assert(ftell(fp) == 8);
    driver.step_uart();
    driver.set_clock(1);
    driver.step();
    assert(state.trap.hasTrap && state.trap.code == 0x8000000000000035);
    assert(state.commit[0].valid && state.commit[0].instr == 0x80000035);
    assert(state.commit_data[0].data == 0x8000000000000035);
    const auto perf = driver.runtime_stats();
    assert(perf.modelStepCount == 4 && perf.evalCount == 4 && perf.round1Count == 4);
    assert(perf.totalRoundCount >= 4 && perf.computeBatchExecCount > 0);

    Model model;
    model.init();
    model.difftest__DOT__perfCtrl__DOT__dump = true;
    model.difftest__DOT__perfCtrl__DOT__clean = true;
    model.difftest__DOT__logCtrl__DOT__begin = 4;
    model.clock = true;
    model.eval();
    assert(model.sd_data == 0 && ftell(fp) == 4);
    assert(model.flash_data == initialFlash[1]);
    assert(model.ram_data == 0xfef1beeff423f667);
    assert(model.difftest__DOT__exit == 0 && model.jtag_pins == 0);
    assert(static_cast<std::uint64_t>(model.packed_bit) == 0x89abcdef0f1e2d3c);
    assert(static_cast<std::uint64_t>(model.packed_bit >> 64) == 0x01234567);
    assert(static_cast<std::uint64_t>(model.packed_logic) == 0x246813078f7e6d5c);
    assert(static_cast<std::uint32_t>(model.packed_logic >> 64) == 0x98abcdef);
    model.difftest__DOT__perfCtrl__DOT__clean = false;
    model.clock = false;
    model.eval();
    assert(model.sd_data == 0x89abcdef && ftell(fp) == 8);
    model.eval();
    assert(model.sd_data == 0x89abcdef && ftell(fp) == 8);
    model.clock = true;
    model.eval();
    assert(model.sd_data == 0x89abcdef && ftell(fp) == 8);
    model.clock = false;
    model.eval();
    assert(model.sd_data == 0xbaadf00d && ftell(fp) == 12);

    finish_sd();
    diffstate_buffer_free();
    simMemory = nullptr;
    flash_dev.base = nullptr;
    std::puts("\nF54 frozen difftest link fixture passed");
}
