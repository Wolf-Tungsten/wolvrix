#ifndef WOLVRIX_TRANSFORM_CONSTANT_STATE_HPP
#define WOLVRIX_TRANSFORM_CONSTANT_STATE_HPP

#include "core/grh.hpp"
#include "slang/numeric/SVInt.h"

#include <vector>

namespace wolvrix::lib::transform::detail {

struct StateConstantRead {
    grh::OperationId operation;
    slang::SVInt bits;
};

// Read-only induction over initialized storage and every possible writer.
// Declarations, events and writes remain for the caller's explicit DCE.
std::vector<StateConstantRead> findConstantStateReads(const grh::Graph& graph, bool twoState);

} // namespace wolvrix::lib::transform::detail

#endif
