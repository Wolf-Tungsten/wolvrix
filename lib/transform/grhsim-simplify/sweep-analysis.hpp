#ifndef WOLVRIX_GRHSIM_SIMPLIFY_SWEEP_ANALYSIS_HPP
#define WOLVRIX_GRHSIM_SIMPLIFY_SWEEP_ANALYSIS_HPP

#include "transform/grhsim-simplify/simplify.hpp"

namespace wolvrix::lib::transform::simplify {
struct Levels {
    std::vector<core::OperationId> operations;
    std::vector<std::size_t> ends;
};

// Owned IDs only. Never retain borrowed spans between pass invocations.
struct SweepAnalysis {
    uint64_t owner;
    core::GraphId graph;
    uint64_t revision;
    uint64_t mutation;
    bool keepDeclared;
    Levels levels;
    std::vector<uint8_t> protectedValues;

    SweepAnalysis(const core::Graph& g, bool keep)
        : owner(g.owner().instanceId()), graph(g.id()), revision(g.owner().revision()),
          mutation(g.mutationEpoch()), keepDeclared(keep) {}

    bool matches(const core::Graph& g, bool keep) const {
        return owner == g.owner().instanceId() && graph == g.id() && revision == g.owner().revision() &&
               mutation == g.mutationEpoch() && keepDeclared == keep;
    }
};

bool eliminateGraph(core::Graph&, std::size_t, bool, bool, SweepAnalysis&);
bool shareGraph(core::Graph&, std::size_t, bool, SweepAnalysis&);
bool cheapenGraph(core::Graph&, std::size_t, bool, SweepAnalysis&);
} // namespace wolvrix::lib::transform::simplify
#endif
