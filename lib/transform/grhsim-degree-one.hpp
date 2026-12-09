#ifndef WOLVRIX_TRANSFORM_GRHSIM_DEGREE_ONE_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_DEGREE_ONE_HPP

#include <algorithm>
#include <ranges>

namespace wolvrix::lib::transform::degree_one {

template <typename Order, typename Visit>
void visit(const Order& order, bool sink, const Visit& visitCandidate)
{
    if (sink) {
        for (const auto node : order | std::views::reverse)
            visitCandidate(node);
    } else {
        for (const auto node : order)
            visitCandidate(node);
    }
}

template <typename Dependencies, typename Node, typename Position>
bool respectsOrder(const Dependencies& dependencies, Node target, bool sink, const Position& position)
{
    const auto rank = position(target);
    return std::ranges::none_of(dependencies, [&](const auto& edge) {
        const auto other = position(edge);
        return sink ? other < rank : other > rank;
    });
}

} // namespace wolvrix::lib::transform::degree_one

#endif
