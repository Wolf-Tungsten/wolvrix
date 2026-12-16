#pragma once

#include "transform/grhsim-partition/local.hpp"

namespace wolvrix::lib::transform::partition {

double structuralWork(const core::Graph& graph, const Node& node, const LocalValues& phaseValues,
                      const LocalValues& decoderValues, bool hasWrites);

// One summary per B1 cluster. The DP extends a window over these summaries.
class EventPackingCost {
public:
    EventPackingCost(const guide::Model& model, std::size_t clusters);
    void summarize(const core::Graph& graph, std::size_t rank, const Node& node,
                   const LocalValues& phaseValues, const LocalValues& decoderValues, bool hasWrites);
    void reset();
    long double prepend(std::size_t begin, std::size_t end, const Schedule& schedule);

private:
    struct Guard {
        guide::BitView condition;
        std::uint64_t weight;
        std::vector<std::uint64_t> conjunction;

        guide::BitView truth() const {
            return conjunction.empty() ? condition : guide::BitView{conjunction, condition.samples};
        }
    };

    struct Work {
        std::uint64_t unconditional = 0;
        std::vector<Guard> guarded;
    };

    const guide::Model& model_;
    std::vector<Work> work_;
    std::vector<std::uint64_t> wake_;
    std::vector<std::uint64_t> window_;
    std::uint64_t unconditional_ = 0;
};

} // namespace wolvrix::lib::transform::partition
