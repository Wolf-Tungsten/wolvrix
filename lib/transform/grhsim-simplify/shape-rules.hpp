#ifndef WOLVRIX_TRANSFORM_GRHSIM_SIMPLIFY_SHAPE_RULES_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_SIMPLIFY_SHAPE_RULES_HPP

#include "transform/grhsim-simplify/simplify.hpp"

namespace wolvrix::lib::transform::simplify {

struct ReadIndex {
    std::string expression;
    int64_t constant;
    bool inBounds;
    int32_t signedWidth;
};

void appendReadIndexes(const core::Graph& graph, core::OperationId op,
                       std::span<const std::string> indexes, std::vector<ReadIndex>& result);

// Call the consumer for each non-folded axis in its original order.
template <typename DynamicAxis>
uint64_t foldReadAddress(std::span<const int64_t> shape, std::span<const ReadIndex> indexes,
                         DynamicAxis dynamicAxis)
{
    uint64_t offset = 0;
    int64_t cells = 1;
    for (const auto size : shape) cells *= size;
    for (std::size_t axis = 0; axis < indexes.size(); ++axis) {
        const auto extent = shape[axis];
        const auto& index = indexes[axis];
        // Private storage holds unsigned bits. The sign bit is the lowest
        // stored value of a negative index.
        const auto limit = index.signedWidth > 0 && index.signedWidth <= 63
            ? std::min(extent, int64_t{1} << (index.signedWidth - 1)) : extent;
        cells /= extent;
        if (index.constant >= 0 && index.constant < limit) {
            offset += static_cast<uint64_t>(index.constant) * cells;
            continue;
        }
        dynamicAxis(index, limit, cells);
    }
    return offset;
}

inline bool shiftAlwaysInRange(int32_t shiftWidth, int32_t width)
{
    return shiftWidth < 32 && (std::uint64_t{1} << shiftWidth) <= static_cast<std::uint64_t>(width);
}

inline bool sliceHasNoOverlap(int64_t low, int32_t sourceWidth, int32_t resultWidth)
{
    return low >= sourceWidth || low <= -static_cast<int64_t>(resultWidth);
}

inline bool sameFlatArrayLayout(const core::LogicalType& source, const core::LogicalType& result)
{
    return !source.shape.empty() && !result.shape.empty() &&
           source.width == result.width && source.leafWidth() == result.leafWidth();
}

} // namespace wolvrix::lib::transform::simplify

#endif
