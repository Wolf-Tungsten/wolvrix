#ifndef WOLVRIX_TRANSFORM_COMMON_EXPR_ARRAY_HPP
#define WOLVRIX_TRANSFORM_COMMON_EXPR_ARRAY_HPP

#include "core/wolvrix.hpp"
#include "dialect/grh/ops.hpp"

namespace wolvrix::lib::transform::detail {

// FIRRTL packs the lanes of an array into a scalar concat and then restores
// the array type. Repeated operands count as distinct consumers only when
// they occupy different whole lanes in that array.
inline bool hasRepeatedArrayLanes(const core::Graph& graph, core::ValueId value, std::span<const uint8_t> reachable)
{
    const auto width = graph.valueWidth(value);
    if (width <= 0) return false;
    for (const auto& use : graph.valueUsers(value)) {
        if (!reachable[use.operation.index] ||
            graph.opKind(use.operation) != ::wolvrix::lib::dialect::grh::op::concat) continue;
        const auto packed = graph.opResults(use.operation);
        if (packed.size() != 1) continue;
        bool formsArray = false;
        for (const auto& next : graph.valueUsers(packed.front())) {
            if (!reachable[next.operation.index] ||
                graph.opKind(next.operation) != ::wolvrix::lib::dialect::grh::op::assign || next.operandIndex != 0 ||
                graph.opOperands(next.operation).size() != 1) continue;
            const auto results = graph.opResults(next.operation);
            if (results.size() != 1 || graph.valueUsers(results.front()).empty()) continue;
            const auto type = graph.valueLogicalType(results.front());
            if (!type.shape.empty() && type.width == graph.valueWidth(packed.front()) && type.leafWidth() == width) {
                formsArray = true;
                break;
            }
        }
        if (!formsArray) continue;
        const auto operands = graph.opOperands(use.operation);
        bool found = false;
        int64_t offset = 0;
        for (auto it = operands.rbegin(); it != operands.rend(); ++it) {
            if (*it == value && offset % width == 0) {
                if (found) return true;
                found = true;
            }
            offset += graph.valueWidth(*it);
        }
    }
    return false;
}

} // namespace wolvrix::lib::transform::detail

#endif
