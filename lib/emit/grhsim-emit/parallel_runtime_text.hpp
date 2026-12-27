#ifndef WOLVRIX_EMIT_GRHSIM_EMIT_PARALLEL_RUNTIME_TEXT_HPP
#define WOLVRIX_EMIT_GRHSIM_EMIT_PARALLEL_RUNTIME_TEXT_HPP

#include <string_view>

namespace wolvrix::lib::transform::emit {

inline constexpr std::string_view parallelShortDrain = R"GRHSIM(        if constexpr (Bytes <= sizeof(std::uint64_t)) {
            std::uint64_t left = 0, right = 0, active = 0;
            std::memcpy(&left, src, Bytes);
            if (second) std::memcpy(&right, second, Bytes);
            if (left | right) {
                std::memcpy(&active, dst, Bytes);
                active |= left | right;
                std::memcpy(dst, &active, Bytes);
                if (left) std::memset(src, 0, Bytes);
                if (right) std::memset(second, 0, Bytes);
            }
            return;
        }
)GRHSIM";

inline constexpr std::string_view parallelSources = R"GRHSIM(    void bindSources(std::span<const std::uint8_t> input, std::span<const std::size_t> offsets) {
        if (input.data() == input_.data() && offsets.data() == offsets_.data()) return;
        input_ = input;
        offsets_ = offsets;
        linkSources();
    }

private:
    std::span<const std::uint8_t> input_;
    std::span<const std::size_t> offsets_;

    void linkSources() {
        if (offsets_.empty()) return;
        for (auto& lane : lanes_) {
            for (std::size_t pos = 1; pos < lane.steps.size(); ++pos) {
                const auto offset = offsets_[lane.steps[pos].id];
                lane.steps[pos - 1].source = offset < input_.size() ? &input_[offset] : nullptr;
            }
        }
    }
)GRHSIM";

inline constexpr std::string_view parallelPrefetch = R"GRHSIM(#if defined(__GNUC__) || defined(__clang__)
        if constexpr (!Sample) {
            if (step.source) __builtin_prefetch(step.source, 0, 3);
        }
#endif
)GRHSIM";

inline constexpr std::string_view parallelAssignment = R"GRHSIM(    const auto buildLanes = [&] {
)GRHSIM";

inline constexpr std::string_view parallelSelection = R"GRHSIM(        return available;
    };
    if (!samples_ || !groupSize || timings_.size() < n) {
        buildLanes();
    } else {
        std::vector<Id> homes(n);
        for (Id task : order) homes[task] = nodes[task].thread;
        std::vector<Lane> selected;
        std::vector<Id> selectedOrder;
        std::uint64_t best = 0;
        const auto queueOrder = [&] {
            std::vector<Id> next(n, n);
            for (const auto& lane : selected) {
                for (std::size_t pos = 1; pos < lane.steps.size(); ++pos)
                    next[lane.steps[pos - 1].id] = lane.steps[pos].id;
            }
            std::vector<Timings> downstream(n);
            std::vector<std::uint64_t> weight(n);
            for (auto pos = n; pos-- > 0;) {
                const auto task = selectedOrder[pos];
                const auto cost = nodes[task].cost;
                auto& tail = downstream[task];
                for (unsigned frame = 0; frame < frames; ++frame) {
                    if (next[task] < n) tail[frame] = std::max(tail[frame], downstream[next[task]][frame]);
                    const auto ticks = std::min(timings_[task][frame], 3 * cost);
                    tail[frame] += std::max<std::uint64_t>(1, (ticks + cost) / 2);
                    weight[task] += tail[frame];
                }
                for (Id pred : inputs(task)) {
                    const auto delay = remote(homes[pred], homes[task]) ? remoteTransfer : 0;
                    for (unsigned frame = 0; frame < frames; ++frame)
                        downstream[pred][frame] = std::max(downstream[pred][frame], tail[frame] + delay);
                }
            }
            order = selectedOrder;
            std::stable_sort(order.begin(), order.end(), [&](Id left, Id right) {
                return weight[left] > weight[right];
            });
        };
        enum class Priority { Weighted, Slack, Earliest, Remaining, Queue };
        for (auto priority : {Priority::Weighted, Priority::Slack, Priority::Earliest, Priority::Remaining,
                              Priority::Queue}) {
            if (priority != Priority::Weighted) {
                for (Id task : order) nodes[task].thread = homes[task];
                for (auto& lane : lanes_) {
                    lane.steps.clear();
                    lane.waits.clear();
                    lane.inputs.clear();
                }
            }
            if (priority == Priority::Queue) {
                queueOrder();
            } else if (priority != Priority::Weighted) {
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
                if (priority != Priority::Queue) selectedOrder = order;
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
