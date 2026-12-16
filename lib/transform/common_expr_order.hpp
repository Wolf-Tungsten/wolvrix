#ifndef WOLVRIX_TRANSFORM_COMMON_EXPR_ORDER_HPP
#define WOLVRIX_TRANSFORM_COMMON_EXPR_ORDER_HPP

#include <cstddef>
#include <string_view>

namespace wolvrix::lib::core { class Graph; }

namespace wolvrix::lib::transform::detail {

inline constexpr std::string_view kCommonExprSourceOrder = "firrtl.commonExprSourceOrder";
inline constexpr std::string_view kSplitConcatAnchor = "firrtl.splitConcatAnchor";

void recordCommonExprSourceOrder(core::Graph& graph, std::size_t originalNodeCapacity);

} // namespace wolvrix::lib::transform::detail

#endif
