#ifndef WOLVRIX_TRANSFORM_CONSTANT_STATE_HPP
#define WOLVRIX_TRANSFORM_CONSTANT_STATE_HPP

#include "core/wolvrix.hpp"
#include "slang/numeric/SVInt.h"

#include <vector>

namespace wolvrix::lib::transform::detail {

struct StateConstantRead {
    core::OperationId operation;
    slang::SVInt bits;
    bool fromFirrtlMemory;
};

// Read-only induction over initialized storage and every possible writer.
// Declarations, events and writes remain for the caller's explicit DCE.
// With includePartial, X bits denote unproven bits in a two-state read.
std::vector<StateConstantRead> findConstantStateReads(const core::Graph& graph, bool twoState,
                                                     bool includePartial = false);

} // namespace wolvrix::lib::transform::detail

#endif
