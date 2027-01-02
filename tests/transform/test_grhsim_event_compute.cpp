#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {
constexpr std::size_t wordBits = 64;
constexpr std::size_t mixedStart = 2 * wordBits;
constexpr std::size_t slotCount = 3 * wordBits + 3;
using Words = std::array<std::uint64_t, 4>;

struct ComputeFixture {
    bool wakeTail_ = false;
    bool wakeHead_ = false;
    bool wakeGate_ = false;
    std::array<std::uint64_t, slotCount> wakes_{};
    std::array<unsigned, 3> grh_decode_selected_{};
    std::vector<std::size_t> executed_;

    void executeByte(std::size_t slot, std::uint8_t pendingByte)
    {
        if (!(pendingByte & (std::uint8_t{1} << (slot % 8))))
            throw std::runtime_error("byte snapshot lacks the selected slot");
        executed_.push_back(slot);
    }

    void execute(std::size_t slot, std::uint64_t& word, bool& again)
    {
        if (word & (std::uint64_t{1} << (slot % wordBits)))
            throw std::runtime_error("activity bit was live when its slot executed");
        executed_.push_back(slot);
        word |= wakes_.at(slot);
        again = true;
    }
};

} // namespace

#include "grhsim_event_compute_generated.hpp"

namespace {
template<class T>
constexpr bool checkUnsignedDivision()
{
    constexpr auto max = std::numeric_limits<T>::max();
    constexpr T values[] = {0, 1, 2, 3, 7, max / 2, max - 1, max};
    for (const T lhs : values) {
        for (const T rhs : values) {
            if (grh_runtime::udivFast(lhs, rhs) != (rhs ? lhs / rhs : 0) ||
                grh_runtime::umodFast(lhs, rhs) != (rhs ? lhs % rhs : 0))
                return false;
        }
    }
    return true;
}
static_assert(checkUnsignedDivision<std::uint32_t>());
static_assert(checkUnsignedDivision<std::uint64_t>());

template<class T>
void checkLimb(const T& bits)
{
    for (std::size_t offset = 0; offset <= sizeof(T) + 1; ++offset) {
        const auto expected = offset >= sizeof(T) ? 0 : static_cast<std::uint64_t>(bits >> (offset * 8));
        if (grh_runtime::loadBitIntLimb(bits, offset) != expected)
            throw std::runtime_error("Incorrect full, partial or out-of-bounds limb read");
    }
}

void checkDecoderRows()
{
    for (unsigned mode = 0; mode < 5; ++mode) {
        for (unsigned eligible = 0; eligible < 256; ++eligible) {
            for (unsigned old = 0; old < 4; ++old) {
                for (unsigned next = 0; next < 4; ++next) {
                    DecoderRows model;
                    model.eligibleByte = eligible;
                    const auto pending = (eligible >> 1) & 0xa0U;
                    const auto saved = (eligible << 1) & 0xbaU;
                    model.pendingByte = pending;
                    model.active_[0] = saved;
                    model.external = 0x42;
                    model.grh_decode_selected_[0] = old;
                    if (old) model.values[old - 1] = 1;
                    const unsigned input = next ? next - 1 : 9;
                    if (mode == 0) model.common(input);
                    else if (mode == 1) model.fixed(input);
                    else if (mode == 2) model.single(input);
                    else if (mode == 3) model.irregular(input);
                    else model.empty(input);
                    for (unsigned i = 0; i < 3; ++i)
                        if (model.values[i] != (i + 1 == next))
                            throw std::runtime_error("Incorrect one-hot publication");
                    const auto external = [mode](unsigned selected) {
                        if (!selected || mode == 4 || (mode == 3 && selected == 1)) return 0U;
                        if (mode == 0) return 8U;
                        if (mode == 1) return selected == 2 ? 16U : 8U;
                        return 8U << (selected - 1);
                    };
                    const auto calls = mode == 0 ? 1U : unsigned(external(old) != 0) + unsigned(external(next) != 0);
                    const bool notifyLocal = mode < 2 || (mode == 3 && (old == 3 || next == 3));
                    const auto local = notifyLocal && next != old ? 0x41U : 0U;
                    const auto live = local & eligible & 0xf8U;
                    if (model.grh_decode_selected_[0] != next || model.calls != (old == next ? 0 : calls) ||
                        model.external != (0x42U | (old == next ? 0 : external(old) | external(next))) ||
                        model.pendingByte != (pending | live) || model.active_[0] != (saved | (local & ~live)))
                        throw std::runtime_error("Incorrect decoder notification or same-byte activation");
                }
            }
        }
    }
}

void checkSharedRows()
{
    SharedRows model;
    auto& pool = model.grh_storage_12;
    const auto evaluate = [&](std::size_t base, std::size_t dest) {
        std::uint8_t expected = pool[base + 657], pending = 2;
        for (std::size_t i = 0; i < 643; ++i) expected ^= pool[base + i];
        const auto wake = expected == pool[dest] ? 2U : 10U;
        const auto wide = 0x100U | expected;
        const auto active = wide == model.grh_storage_13[1] ? 1U : 17U;
        model.active_[1] = 1;
        model.evaluate({base, dest, base + 657}, pending);
        if (pool[dest] != expected || pending != wake || model.grh_storage_13[1] != wide ||
            model.active_[1] != active)
            throw std::runtime_error("Cached byte expression changed the result or its pending bit");
    };
    // Warm, hit with a different destination, hit without change. The last
    // three bytes are outside the hash, so mutating one forces a collision.
    pool[0] = pool[700] = 7;
    evaluate(0, 1500);
    evaluate(700, 1501);
    model.grh_storage_13[1] = 7;
    evaluate(700, 1501);
    evaluate(700, 1501);
    pool[1342] = 31;
    evaluate(700, 1501);
    pool[1357] = 211;
    evaluate(700, 1501);
    evaluate(0, 1500);
    pool[0] = 11;
    evaluate(0, 1500);
    for (unsigned i = 0; i < 643; ++i) {
        pool[700 + i] ^= 0x80U;
        evaluate(700, 1501);
        evaluate(0, 1500);
    }

    for (std::size_t mask : {0U, 1U, 63U, 255U}) {
        for (std::uint32_t pattern = 0; pattern < 65536; ++pattern) {
            const std::size_t bank = (pattern + mask) % 2, base = (pattern % 4) * 20;
            auto expected = model.grh_state_3;
            for (unsigned i = 0; i < 17; ++i) {
                const bool enabled = i == 16 ? (pattern % 3 == 0) : (pattern & (1U << i)) != 0;
                pool[20 + i] = enabled ? static_cast<std::uint8_t>(1U << (i % 8)) : 0;
                pool[base + i + 40] = static_cast<std::uint8_t>(33 * i + pattern * 17 + mask);
                if (pool[20 + i]) expected[bank][i] = pool[base + i + 40] & mask;
            }
            const bool changed = expected != model.grh_state_3;
            if (model.write({base, bank, mask}) != changed || model.grh_state_3 != expected ||
                model.write({base, bank, mask}))
                throw std::runtime_error("Packed write changed a disabled byte, mask, tail or change flag");
        }
    }
}

void checkBitPublications()
{
    for (unsigned old = 0; old < 256; ++old) {
        for (unsigned bits = 0; bits < 256; ++bits) {
            std::array<std::uint8_t, 10> dst{17};
            dst.back() = 19;
            auto expected = dst;
            for (unsigned i = 0; i < 8; ++i) {
                dst[i + 1] = (old >> i) & 1;
                expected[i + 1] = (bits >> i) & 1;
            }
            if (grh_runtime::publishBitBytes(dst.data() + 1, bits | ~UINT64_C(255)) != (old != bits) ||
                dst != expected)
                throw std::runtime_error("Incorrect bit publication or change flag");
        }
    }
}

void checkMaskedOrBytes()
{
    std::array<std::uint16_t, 19> enable{};
    std::array<std::uint8_t, 19> data{};
    for (std::uint32_t pattern = 0; pattern < 65536; ++pattern) {
        std::uint8_t expected = 0;
        std::uint8_t bitwise = 0;
        for (unsigned index = 0; index < 16; ++index) {
            enable[index + 1] = (pattern & (1U << index)) ? 256 + index : 0;
            data[index + 2] = static_cast<std::uint8_t>(1U << (index % 8));
            if (enable[index + 1]) expected |= data[index + 2];
            bitwise |= enable[index + 1] & data[index + 2];
        }
        if (grh_runtime::maskedOrBytes<16, true>(&enable[1], &data[2]) != bitwise)
            throw std::runtime_error("bitwise byte OR must not treat a nonzero mask as all ones");
        if (grh_runtime::maskedOrBytes<16>(&enable[1], &data[2]) != expected)
            throw std::runtime_error("masked byte OR dropped a selected term");
    }
    enable[17] = 1;
    data[18] = 0xce;
    if (grh_runtime::maskedOrBytes<17>(&enable[1], &data[2]) != 255 ||
        grh_runtime::maskedOrBytes<1>(&enable[17], &data[18]) != 0xce)
        throw std::runtime_error("masked byte OR changed its extent");
}

template <class Model>
void checkRound(Model& model, bool hasEvent, const Words& consumed, const Words& remaining)
{
    std::vector<std::size_t> expected;
    for (std::size_t slot = 0; slot < slotCount; ++slot) {
        if (consumed[slot / wordBits] & (std::uint64_t{1} << (slot % wordBits)))
            expected.push_back(slot);
    }
    model.executed_.clear();
    const bool again = model.p_compute(hasEvent);
    if (again != !expected.empty() || model.executed_ != expected)
        throw std::runtime_error("wrong Compute slot order or execution count");
    if (model.active_ != remaining)
        throw std::runtime_error("wrong activity bits after the Compute scan");
    for (std::size_t word = 0; word < remaining.size(); ++word)
        if (((model.nonempty_[0] >> word) & 1) != (remaining[word] != 0))
            throw std::runtime_error("nonempty index does not match pending words");
}

template <class Model>
void checkScan(std::string_view name)
{
    constexpr Words topMask{UINT64_MAX, 0, 0x1111111111111111ULL, 0x7ULL};
    constexpr Words gateA{0, UINT64_MAX, 0xaaaaaaaaaaaaaaaaULL, 0};
    constexpr Words gateB{0, 0, 0xccccccccccccccccULL, 0};
    try {
        for (const bool hasEvent : {false, true}) {
            for (const bool a : {false, true}) {
                for (const bool b : {false, true}) {
                    Model model;
                    for (std::size_t word = 0; word < topMask.size(); ++word)
                        model.activateWord(word, UINT64_MAX);
                    model.setFired(a, b);
                    Words eligible = topMask;
                    Words pending;
                    for (std::size_t word = 0; word < eligible.size(); ++word) {
                        if (hasEvent && a) eligible[word] |= gateA[word];
                        if (hasEvent && b) eligible[word] |= gateB[word];
                        pending[word] = ~eligible[word];
                    }
                    checkRound(model, hasEvent, eligible, pending);
                    checkRound(model, hasEvent, {}, pending);
                }
            }
        }

        for (const bool hasEvent : {false, true}) {
            Model model;
            model.activateWord(2, 0b001);
            // A Top node wakes two gated slots ahead of it in the same word.
            model.wakes_[mixedStart] = 0b110;
            model.setFired(true, false);
            checkRound(model, hasEvent, {0, 0, hasEvent ? 0b011ULL : 0b001ULL, 0},
                       {0, 0, hasEvent ? 0b100ULL : 0b110ULL, 0});
            if (!hasEvent)
                checkRound(model, true, {0, 0, 0b010, 0}, {0, 0, 0b100, 0});
            model.setFired(false, true);
            checkRound(model, true, {0, 0, 0b100, 0}, {});
        }
        Model model;
        model.activateWord(0, 1);
        model.activateWord(1, 0);
        model.wakeTail_ = true;
        model.wakeHead_ = true;
        checkRound(model, false, {1, 0, 0, 1}, {1, 0, 0, 0});
        model.wakeTail_ = false;
        checkRound(model, false, {1, 0, 0, 0}, {});

        Model sameRun;
        sameRun.activateWord(2, 1);
        sameRun.wakeTail_ = true;
        checkRound(sameRun, false, {0, 0, 1, 1}, {});
    } catch (const std::runtime_error& error) {
        throw std::runtime_error(std::string(name) + " scan failed at " + error.what());
    }
}

template <std::size_t Bytes>
void checkByteSnapshot()
{
    GsimByte model;
    for (std::size_t first = 0; first + Bytes <= model.active_.size(); ++first) {
        for (unsigned pattern = 0; pattern != 256; ++pattern) {
            model.active_.fill(0xa5);
            std::uint64_t expected = 0;
            for (std::size_t index = 0; index < Bytes; ++index) {
                const auto bits = static_cast<std::uint8_t>(pattern * (index * 2 + 1));
                model.active_[first + index] = bits;
                expected |= static_cast<std::uint64_t>(bits) << (index * 8);
            }
            auto remaining = model.active_;
            std::memset(remaining.data() + first, 0, Bytes);
            if (model.takeByteActivity<Bytes>(first) != expected || model.active_ != remaining ||
                model.takeByteActivity<Bytes>(first) != 0)
                throw std::runtime_error("shared mask damaged a neighbor or reversed slot order");
        }
    }
    if constexpr (Bytes < 8) checkByteSnapshot<Bytes + 1>();
}

void checkGsimByte()
{
    checkByteSnapshot<1>();
    for (const bool value : {false, true}) {
        for (unsigned mask = 1; mask < 4; ++mask) {
            GsimByte table;
            table.wakeGate_ = value;
            table.setFired(true, true);
            table.active_[9] = mask;
            if (!table.p_compute(true) || table.active_[1] != (mask << (value ? 4 : 6)))
                throw std::runtime_error("Shared backward table lost an earlier reader");
            table.executed_.clear();
            std::vector<std::size_t> expected;
            for (unsigned i = 0; i < 2; ++i)
                if (mask & (1U << i)) expected.push_back((value ? 12 : 14) + i);
            if (table.p_compute(false) || table.executed_ != expected)
                throw std::runtime_error("Shared backward table requested a wrong continuation");
        }
    }
    for (const std::size_t first : {52, 56}) {
        for (const bool value : {false, true}) {
            for (unsigned mask = 1; mask < 4; ++mask) {
                GsimByte table;
                table.wakeGate_ = value;
                table.setFired(true, true);
                table.activateWord(0, std::uint64_t{mask} << first);
                std::vector<std::size_t> expected;
                for (const auto base : {first, std::size_t{value ? 130U : 192U}})
                    for (unsigned i = 0; i < 2; ++i)
                        if (mask & (1U << i)) expected.push_back(base + i);
                if (table.p_compute(true) || table.executed_ != expected)
                    throw std::runtime_error("Shared publication used another row or frame");
                if (first == 52) {
                    for (unsigned i = 0; i < 2; ++i) {
                        const bool selected = mask & (1U << i);
                        if (table.grh_decode_selected_[1 + i] != (selected && value) ||
                            table.wakes_[14 + 2 * i] != (selected ? first + i : 0))
                            throw std::runtime_error("Wrong decoder or strided output cell");
                    }
                }
            }
        }
    }
    for (bool changed : {false, true}) {
        for (unsigned mask = 0; mask < 8; ++mask) {
            GsimByte shared, direct;
            shared.wakeGate_ = direct.wakeGate_ = changed;
            shared.active_[5] = direct.active_[6] = mask;
            const auto expected = changed ? ((mask & 1) | ((mask & 2) ? 8 : 0) | ((mask & 4) ? 5 : 0)) : 0;
            if (shared.p_compute(false) != direct.p_compute(false) || shared.active_[1] != expected ||
                shared.active_ != direct.active_ || shared.executed_.size() != direct.executed_.size())
                throw std::runtime_error("Shared byte notifications differ from unshared slots");
        }
    }
    GsimByte chain;
    chain.wakeGate_ = true;
    chain.activateWord(0, std::uint64_t{1} << 34);
    if (chain.p_compute(false) || chain.executed_ != std::vector<std::size_t>{34, 35} || chain.active_[4])
        throw std::runtime_error("Shared mask missed a same-byte successor or repeated a slot");
    chain.executed_.clear();
    chain.activateWord(0, std::uint64_t{1} << 35);
    if (chain.p_compute(false) || chain.executed_ != std::vector<std::size_t>{35})
        throw std::runtime_error("Shared mask selected the wrong parameter row");

    GroupedByte grouped;
    grouped.setFired(true, false);
    grouped.p_compute(true);
    grouped.activateWord(0, 1ULL << 16);
    grouped.p_compute(false);
    if (!grouped.executed_.empty()) throw std::runtime_error("Idle or gated group executed");
    grouped.p_compute(true);
    if (grouped.executed_ != std::vector<std::size_t>{16, 17, 128} || grouped.active_[16])
        throw std::runtime_error("First batch failed to activate the third inside the group");

    GatedByte gated;
    gated.activateWord(0, 2);
    gated.activateWord(1, 2);
    gated.activateWord(2, 12);
    gated.activateWord(3, 4);
    gated.setFired(true, true);
    gated.p_compute(false);
    if (!gated.executed_.empty())
        throw std::runtime_error("stale pulses entered a gated byte batch");
    gated.setFired(false, true);
    gated.p_compute(true);
    gated.setFired(true, false);
    gated.p_compute(true);
    gated.p_compute(true);
    if (gated.executed_ != std::vector<std::size_t>{131, 1, 65, 130, 194})
        throw std::runtime_error("uniform, mixed or partial byte lost or repeated a gated activation");

    GsimByte decoder;
    decoder.setFired(false, false);
    decoder.activateWord(0, 0x80);
    if (!decoder.p_compute(false) || decoder.executed_ != std::vector<std::size_t>{7, 8} ||
        decoder.active_[0] != 1 || decoder.active_[1] != 0)
        throw std::runtime_error("last-slot decoder lost a prior or later byte wake");

    for (const std::size_t slot : {16, 24}) {
        GsimByte table;
        table.setFired(false, false);
        table.activateWord(0, std::uint64_t{1} << slot);
        if (!table.p_compute(false) || table.executed_ != std::vector<std::size_t>{slot, slot + 1, 128})
            throw std::runtime_error("table dispatch lost a local, prior or remote activation");
        if (table.active_[0] != 1 || table.active_[slot / 8] || table.active_[16])
            throw std::runtime_error("table dispatch retained a consumed bit or woke the writer");
    }
    GsimByte model;
    model.setFired(false, false);
    model.wakeTail_ = true;
    model.activateWord(0, 1);
    if (model.p_compute(false) || model.executed_ != std::vector<std::size_t>{0, 1, 8})
        throw std::runtime_error("byte dispatch did not consume same-byte and later-byte forward activations");
    for (const auto slot : {std::size_t{0}, std::size_t{1}, std::size_t{8}})
        if (model.active_[slot / 8] & (std::uint8_t{1} << (slot % 8)))
            throw std::runtime_error("forward byte activation remained pending");

    model.executed_.clear();
    model.wakeTail_ = false;
    model.wakeHead_ = true;
    model.activateWord(0, std::uint64_t{1} << 8);
    if (!model.p_compute(false) || model.executed_ != std::vector<std::size_t>{8})
        throw std::runtime_error("backward byte activation did not request a following round");
    if (!(model.active_[0] & 1))
        throw std::runtime_error("backward byte activation was not retained");
    model.executed_.clear();
    model.wakeHead_ = false;
    if (model.p_compute(false) || model.executed_ != std::vector<std::size_t>{0})
        throw std::runtime_error("backward byte activation was not consumed on the following round");

    model.executed_.clear();
    model.wakeGate_ = true;
    model.activateWord(2, 1);
    if (model.p_compute(false) || model.executed_ != std::vector<std::size_t>{128})
        throw std::runtime_error("event-gated byte activation ran before its event");
    if (!(model.active_[129 / 8] & (std::uint8_t{1} << (129 % 8))))
        throw std::runtime_error("event-gated byte activation was not retained");
    model.executed_.clear();
    model.wakeGate_ = false;
    model.setFired(true, false);
    if (model.p_compute(true) || model.executed_ != std::vector<std::size_t>{129})
        throw std::runtime_error("event-gated byte activation was not consumed when its event fired");
}
} // namespace

void testGrhsimEventCompute()
{
    __uint128_t shifted = 3;
    grh_runtime::wideShiftLeft<128>(shifted, shifted, 127);
    if (shifted != (__uint128_t{1} << 127)) throw std::runtime_error("Incorrect in-place wide shift");
    grh_runtime::wideShiftLeft<128>(shifted, shifted, 128);
    if (shifted != 0) throw std::runtime_error("Out-of-range wide shift must return zero");
    checkLimb(std::uint32_t{0x89abcdef});
    checkLimb((static_cast<__uint128_t>(0xfedcba9876543210ULL) << 64) | 0x1234567887654321ULL);
    checkBitPublications();
    checkMaskedOrBytes();
    checkReductions();
    checkDecoderRows();
    checkSharedRows();
    checkScan<LegacySwitch>("LegacySwitch");
    checkScan<LocalSwitch>("LocalSwitch");
    checkScan<Straight>("Straight");
    checkGsimByte();
}
