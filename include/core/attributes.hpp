#ifndef WOLVRIX_GRH_ATTRIBUTES_HPP
#define WOLVRIX_GRH_ATTRIBUTES_HPP

#include "core/wolvrix.hpp"

#include <stdexcept>
#include <type_traits>

namespace wolvrix::lib::core {

template <typename T>
std::optional<T> readAttribute(const Graph& graph, OperationId operation, std::string_view key)
{
    const auto attribute = graph.opAttrRange(operation).find(key);
    if (!attribute) return std::nullopt;
    if (const auto typed = attribute->value().get<T>()) {
        if constexpr (std::is_arithmetic_v<T>) return *typed;
        else return std::get<T>(attribute->value().toOwned());
    }
    throw std::invalid_argument("Wrong attribute type: " + std::string(key));
}

} // namespace wolvrix::lib::core

#endif
