#pragma once

#include "core/wolvrix.hpp"

namespace wolvrix::lib::core::detail {

[[nodiscard]] bool attributeValueIsJsonSerializable(const AttributeValue& value);

} // namespace wolvrix::lib::core::detail
