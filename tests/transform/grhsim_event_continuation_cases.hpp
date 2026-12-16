#ifndef WOLVRIX_TEST_GRHSIM_EVENT_CONTINUATION_CASES_HPP
#define WOLVRIX_TEST_GRHSIM_EVENT_CONTINUATION_CASES_HPP

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace grhsim_continuation_test {

constexpr std::size_t wordBits = 64;
constexpr std::size_t wordCount = 9;
constexpr std::size_t publisherWord = 7;
constexpr std::size_t slotCount = wordCount * wordBits;
using Words = std::array<std::uint64_t, wordCount>;

constexpr std::size_t slot(std::size_t word, std::size_t bit)
{
    return word * wordBits + bit;
}

constexpr std::uint64_t topBack = 1ULL << 4;
constexpr std::uint64_t gateBack = 1ULL << 5;
constexpr std::uint64_t topForward = 1ULL << 30;
constexpr std::uint64_t gateForward = 1ULL << 31;
constexpr std::uint64_t back = topBack | gateBack;
constexpr std::uint64_t forward = topForward | gateForward;
constexpr std::size_t callSlot = slot(publisherWord, 21);

constexpr Words sharedTargets(std::uint64_t earlier, std::uint64_t later)
{
    Words words{};
    for (std::size_t word = 0; word < publisherWord; ++word)
        words[word] = earlier;
    words[publisherWord] = earlier | later;
    words.back() = later;
    return words;
}

struct Publication {
    std::string_view name;
    std::size_t publisher;
    Words targets;
    bool state;
    bool resample = false;
    bool latch = false;
};

constexpr std::array publications{
    Publication{"inline_value", slot(7, 10), {0, 0, 0, 0, 0, 0, back, 0, forward}, false},
    Publication{"local_value", slot(7, 11), {0, 0, 0, 0, 0, 0, 0, back | forward, 0}, false},
    Publication{"accum_value", slot(7, 12), {0, 0, 0, 0, 0, 0, 0, back | forward, 0}, false},
    Publication{"accum_state", slot(7, 12), {0, 0, 0, 0, 0, 0, 0, back | forward, 0}, true},
    Publication{"shared_value", slot(7, 13), sharedTargets(back, forward), false},
    Publication{"shared_state", slot(7, 14), sharedTargets(back, forward), true},
    Publication{"inline_state", slot(7, 15), {0, 0, 0, 0, 0, 0, back, 0, forward}, true},
    Publication{"event_value", slot(7, 16), {}, false, true},
    Publication{"event_state", slot(7, 17), {}, true, true},
    Publication{"event_shared_value", slot(7, 18), sharedTargets(back, forward), false, true},
    Publication{"event_shared_state", slot(7, 19), sharedTargets(back, forward), true, true},
    Publication{"gate_shared_value", slot(7, 20), sharedTargets(gateBack, gateForward), false},
    Publication{"gate_shared_state", slot(7, 22), sharedTargets(gateBack, gateForward), true},
};

constexpr std::array nbaPublications{
    Publication{"nba_gate", slotCount, {0, gateBack}, true},
    Publication{"nba_top", slotCount, {0, topBack}, true},
    Publication{"nba_event", slotCount, {}, true, true},
    Publication{"nba_shared_gate", slotCount, sharedTargets(gateBack, gateForward), true},
    Publication{"nba_shared_top", slotCount, sharedTargets(topBack, topForward), true},
    Publication{"nba_shared_event", slotCount, sharedTargets(topBack, topForward), true, true},
    Publication{"nba_latch", slotCount, {0, topBack}, true, false, true},
};

} // namespace grhsim_continuation_test

#endif
