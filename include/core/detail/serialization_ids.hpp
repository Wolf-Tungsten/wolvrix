#pragma once

#include "core/wolvrix.hpp"

#include <cstdint>

namespace wolvrix::lib::core::detail {

// StoreJson and diagnostic maps must enumerate precisely the same live ranges.
// Physical indices/generations remain separate from these dense local IDs.
template<class Callback>
void forEachSerializedValue(const Graph& graph, Callback&& callback) {
    uint32_t serialized = 1;
    for (const auto value : graph.values()) callback(serialized++, value);
}

template<class Callback>
void forEachSerializedOperation(const Graph& graph, Callback&& callback) {
    uint32_t serialized = 1;
    for (const auto operation : graph.operations()) callback(serialized++, operation);
}

} // namespace wolvrix::lib::core::detail
