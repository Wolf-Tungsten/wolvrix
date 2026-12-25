#ifndef WOLVRIX_TRANSFORM_GRHSIM_PARTITION_DECODE_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_PARTITION_DECODE_HPP

#include "core/wolvrix.hpp"

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

namespace wolvrix::lib::transform::partition {

inline constexpr std::size_t minDecodeRows = 8;
inline constexpr std::string_view decodeFamilyAttr = "grhsim.partition.decode.family";
inline constexpr std::string_view decodeFamilyCountMetadata = "grhsim.partition.decode.family-count";
inline constexpr std::string_view decodeComparisonCountMetadata = "grhsim.partition.decode.comparison-count";

struct DecodeRow {
    uint64_t constant;
    core::OperationId operation;
    core::ValueId result;
    bool operator==(const DecodeRow&) const = default;
};

struct DecodeFamily {
    core::ValueId input;
    std::vector<DecodeRow> rows; // Increasing raw index value.
    bool operator==(const DecodeFamily&) const = default;
};

bool annotateDecodeFamilies(core::Graph& graph, std::span<const uint32_t> lanes = {});
std::vector<DecodeFamily> readDecodeFamilies(const core::Graph& graph);

} // namespace wolvrix::lib::transform::partition

#endif
