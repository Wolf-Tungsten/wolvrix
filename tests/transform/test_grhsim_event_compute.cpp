#include <array>
#include <cstddef>
#include <cstdint>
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
    Words active_{};
    std::array<std::uint64_t, slotCount> wakes_{};
    std::vector<std::size_t> executed_;

    void execute(std::size_t slot, std::uint64_t& word, bool& changed)
    {
        if (word & (std::uint64_t{1} << (slot % wordBits)))
            throw std::runtime_error("activity bit was live when its slot executed");
        executed_.push_back(slot);
        word |= wakes_.at(slot);
        changed = true;
    }
};

#include "grhsim_event_compute_generated.hpp"

template <class Model>
void checkRound(Model& model, bool hasEvent, const Words& consumed, const Words& remaining)
{
    std::vector<std::size_t> expected;
    for (std::size_t slot = 0; slot < slotCount; ++slot) {
        if (consumed[slot / wordBits] & (std::uint64_t{1} << (slot % wordBits)))
            expected.push_back(slot);
    }
    model.executed_.clear();
    const bool changed = model.p_compute(hasEvent);
    if (changed != !expected.empty() || model.executed_ != expected)
        throw std::runtime_error("wrong Compute slot order or execution count");
    if (model.active_ != remaining)
        throw std::runtime_error("wrong activity bits after the Compute scan");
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
                    model.active_.fill(UINT64_MAX);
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
            model.active_[2] = 0b001;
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
    } catch (const std::runtime_error& error) {
        throw std::runtime_error(std::string(name) + " scan failed at " + error.what());
    }
}
} // namespace

void testGrhsimEventCompute()
{
    checkScan<LegacySwitch>("LegacySwitch");
    checkScan<LocalSwitch>("LocalSwitch");
    checkScan<Straight>("Straight");
}
