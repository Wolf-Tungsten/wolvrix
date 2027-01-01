#ifndef WOLVRIX_GRHSIM_SIMPLIFY_STATE_INDEX_HPP
#define WOLVRIX_GRHSIM_SIMPLIFY_STATE_INDEX_HPP

#include "transform/grhsim-simplify/simplify.hpp"
#include "slang/util/SmallVector.h"

namespace wolvrix::lib::transform::simplify {
struct State {
    core::OperationId declaration;
    slang::SmallVector<core::OperationId, 2> readers;
    slang::SmallVector<core::OperationId, 2> writers;
    bool hasFixedPoints = true;
};

// One pass invocation on one graph. Keep graph order even for consumers that
// interleave declarations, reads, writes and edge detectors.
struct StateIndex {
    struct Rows {
        std::vector<core::OperationId> operations;
        std::vector<core::OperationId> writers;
        std::vector<core::OperationId> events;
        int64_t declarations = 0;
        bool hasLatch = false;
        bool hasFixedPoints = false;
    };
    const Rows& scan(const core::Graph& graph, std::size_t threads);
    const std::vector<State>& collectStates(const core::Graph& graph, std::size_t threads);
    std::vector<State> take(const core::Graph& graph, std::size_t threads);

private:
    std::optional<uint64_t> epoch;
    Rows rows;
    std::optional<std::vector<State>> states;
};

bool splitStateArrays(core::Graph&, const StateOptions&, StateStats&, std::size_t, StateIndex&);
bool optimizeStateDeclarations(core::Graph&, std::size_t, const StateOptions&, bool, StateStats&, StateIndex&);
bool optimizeStateWrites(core::Graph&, std::size_t, const StateOptions&, bool, StateStats&,
                         std::span<const core::OperationId> writers);
bool foldClockGates(core::Graph&, const StateOptions&, StateStats&, std::span<const core::OperationId> operations);
bool packNarrowStates(core::Graph&, std::size_t, bool, StateIndex&, bool planes = false);
} // namespace wolvrix::lib::transform::simplify
#endif
