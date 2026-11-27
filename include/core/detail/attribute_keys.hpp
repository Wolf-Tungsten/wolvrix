#pragma once

#include <span>
#include <string_view>

namespace wolvrix::lib::core::detail {

// Optional shared storage for common attribute keys. Register before graphs
// are processed. The pool owns the text and keeps key IDs stable.
void registerAttributeKeys(std::span<const std::string_view> keys);

} // namespace wolvrix::lib::core::detail
