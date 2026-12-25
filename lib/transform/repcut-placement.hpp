#pragma once

#include "transform/repcut.hpp"

#include <algorithm>
#include <cmath>
#include <numeric>

namespace wolvrix::lib::transform::detail {

struct HyperGraph
{
    struct HyperEdge
    {
        std::vector<uint32_t> nodes;
        uint32_t weight = 1;
    };

    std::vector<uint32_t> nodeWeights;
    std::vector<HyperEdge> edges;
};
// Prefer uncut incident edges within the load budget.
inline std::vector<uint32_t> balancedPartition(const HyperGraph &hg, const RepcutOptions &options) {
    const size_t count = std::min(options.partitionCount, hg.nodeWeights.size());
    std::vector<uint32_t> order(hg.nodeWeights.size());
    std::iota(order.begin(), order.end(), 0);
    std::stable_sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) {
        return hg.nodeWeights[a] > hg.nodeWeights[b];
    });
    const uint64_t total = std::accumulate(hg.nodeWeights.begin(), hg.nodeWeights.end(), uint64_t{0});
    const double limit = std::ceil((1.0 + options.imbalanceFactor) * total / count);
    std::vector<std::vector<size_t>> incident(order.size());
    for (size_t i = 0; i < hg.edges.size(); ++i) {
        for (uint32_t node : hg.edges[i].nodes) {
            incident[node].push_back(i);
        }
    }
    const size_t unseen = count, cut = count + 1;
    std::vector<size_t> owner(hg.edges.size(), unseen);
    std::vector<uint64_t> load(count), gain(count);
    std::vector<uint32_t> result(order.size());
    for (uint32_t node : order) {
        std::fill(gain.begin(), gain.end(), 0);
        for (size_t i : incident[node]) {
            if (owner[i] < count) gain[owner[i]] += hg.edges[i].weight;
        }
        size_t best = std::min_element(load.begin(), load.end()) - load.begin();
        if (load[best] != 0) {
            for (size_t p = 0; p < count; ++p) {
                if (load[p] + hg.nodeWeights[node] <= limit &&
                    (gain[p] > gain[best] || (gain[p] == gain[best] && load[p] < load[best]))) {
                    best = p;
                }
            }
        }
        result[node] = static_cast<uint32_t>(best);
        load[best] += hg.nodeWeights[node];
        for (size_t i : incident[node]) {
            if (owner[i] == unseen) owner[i] = best;
            else if (owner[i] != best) owner[i] = cut;
        }
    }
    return result;
}

} // namespace wolvrix::lib::transform::detail
