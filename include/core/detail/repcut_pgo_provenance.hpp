#pragma once

#include <string_view>

namespace wolvrix::lib::core::detail::repcut_pgo {

inline constexpr std::string_view kOperationIdentityAttr = "__repcut_pgo_operation_identity";
inline constexpr std::string_view kValueIdentityAttr = "__repcut_pgo_value_identity";

inline constexpr bool isIdentityAttribute(std::string_view key)
{
    return key == kOperationIdentityAttr || key == kValueIdentityAttr;
}

} // namespace wolvrix::lib::core::detail::repcut_pgo
