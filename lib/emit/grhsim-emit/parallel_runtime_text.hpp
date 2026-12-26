#ifndef WOLVRIX_EMIT_GRHSIM_EMIT_PARALLEL_RUNTIME_TEXT_HPP
#define WOLVRIX_EMIT_GRHSIM_EMIT_PARALLEL_RUNTIME_TEXT_HPP

#include <string_view>

namespace wolvrix::lib::transform::emit {

inline constexpr std::string_view parallelAssignment = R"GRHSIM(    const auto buildLanes = [&] {
)GRHSIM";

inline constexpr std::string_view parallelSelection = R"GRHSIM(        return available;
    };
    if (!samples_ || !groupSize) {
        buildLanes();
    } else {
        std::vector<Id> homes(n);
        for (Id task : order) homes[task] = nodes[task].thread;
        std::vector<Lane> selected;
        std::uint64_t best = 0;
        enum class Priority { Weighted, Slack, Earliest, Remaining };
        for (auto priority : {Priority::Weighted, Priority::Slack, Priority::Earliest, Priority::Remaining}) {
            if (priority != Priority::Weighted) {
                for (Id task : order) nodes[task].thread = homes[task];
                for (auto& lane : lanes_) {
                    lane.steps.clear();
                    lane.waits.clear();
                    lane.inputs.clear();
                }
                std::sort(order.begin(), order.end(), [&](Id left, Id right) {
                    const auto& first = nodes[left];
                    const auto& second = nodes[right];
                    if (priority == Priority::Earliest)
                        return first.top == second.top ? left < right : first.top < second.top;
                    const auto lhs = first.bottom + (priority == Priority::Slack ? second.top : 0);
                    const auto rhs = second.bottom + (priority == Priority::Slack ? first.top : 0);
                    return lhs == rhs ? left < right : lhs > rhs;
                });
            }
            const auto finish = buildLanes();
            std::uint64_t span = 0;
            for (unsigned frame = 0; frame < frames; ++frame) {
                std::uint64_t last = 0;
                for (const auto& lane : finish) last = std::max(last, lane[frame]);
                span += last;
            }
            if (priority == Priority::Weighted || span < best) {
                selected.swap(lanes_);
                lanes_.resize(threads);
                best = span;
            }
        }
        lanes_.swap(selected);
    }
)GRHSIM";

}

#endif
