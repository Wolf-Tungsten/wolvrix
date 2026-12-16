#ifndef WOLVRIX_TRANSFORM_REPLAY_EVAL_HPP
#define WOLVRIX_TRANSFORM_REPLAY_EVAL_HPP

#include "core/wolvrix.hpp"
#include "slang/numeric/SVInt.h"

namespace wolvrix::lib::transform::detail {

// Apply the staged simulator's operand sizing and logic-domain rules to the
// same operation evaluator used by constant folding.
std::optional<slang::SVInt> evaluateReplayLogicOperation(const core::Graph& graph,
                                                       core::OperationId operation,
                                                       std::span<const slang::SVInt> operands,
                                                       core::OperationKind kind);

} // namespace wolvrix::lib::transform::detail

#endif
