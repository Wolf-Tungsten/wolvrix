#include "transform/grhsim-guide/model.hpp"

#include <bit>
#include <cassert>

namespace wolvrix::lib::transform::guide {
namespace {

template <typename WordAt>
std::size_t countWords(std::size_t samples, WordAt wordAt) noexcept
{
    const auto fullWords = samples / 64;
    std::size_t result = 0;
    for (std::size_t i = 0; i < fullWords; ++i)
        result += std::popcount(wordAt(i));
    if (const auto tailBits = samples % 64) {
        const auto mask = (std::uint64_t{1} << tailBits) - 1;
        result += std::popcount(wordAt(fullWords) & mask);
    }
    return result;
}

} // namespace

std::size_t count(BitView bits) noexcept
{
    if (bits.samples == 0)
        return 1;
    return countWords(bits.samples, [&](std::size_t i) { return bits.words[i]; });
}

std::size_t countOr(BitView lhs, BitView rhs) noexcept
{
    assert(lhs.samples == rhs.samples);
    if (lhs.samples == 0)
        return 1;
    return countWords(lhs.samples, [&](std::size_t i) { return lhs.words[i] | rhs.words[i]; });
}

std::size_t countAndNot(BitView lhs, BitView rhs) noexcept
{
    assert(lhs.samples == rhs.samples);
    return countWords(lhs.samples, [&](std::size_t i) { return lhs.words[i] & ~rhs.words[i]; });
}

std::size_t countAnd(BitView lhs, BitView rhs) noexcept
{
    assert(lhs.samples == rhs.samples);
    if (lhs.samples == 0)
        return 1;
    return countWords(lhs.samples, [&](std::size_t i) { return lhs.words[i] & rhs.words[i]; });
}

double frequency(std::size_t activeCycles, std::size_t samples) noexcept
{
    return static_cast<double>(activeCycles) / static_cast<double>(samples == 0 ? 1 : samples);
}

std::size_t Model::sampleCount() const noexcept
{
    return 0;
}

BitView Model::chg(core::ValueId) const noexcept
{
    return {};
}

BitView Model::need(core::OperationId) const noexcept
{
    return {};
}

BitView Model::tru(core::ValueId) const noexcept
{
    return {};
}

std::size_t Model::size(core::OperationKind, std::size_t) const noexcept
{
    // Replace this placeholder with the kind-and-width table derived from the emission rules.
    return 1;
}

std::string modelSessionKey(const core::Graph& graph)
{
    const auto id = graph.id();
    return "grhsim.guide.model/" + std::to_string(graph.owner().instanceId()) + "/" +
           std::to_string(id.index) + "/" + std::to_string(id.generation);
}

} // namespace wolvrix::lib::transform::guide
