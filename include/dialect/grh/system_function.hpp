#ifndef WOLVRIX_GRH_SYSTEM_FUNCTION_HPP
#define WOLVRIX_GRH_SYSTEM_FUNCTION_HPP

#include "core/attributes.hpp"

#include <algorithm>

namespace wolvrix::lib::dialect::grh {

inline bool isPureSystemFunction(std::string_view name) noexcept
{
    constexpr std::string_view names[]{"clog2", "bits", "countbits", "countones", "isunknown", "onehot", "onehot0",
        "signed", "unsigned", "sformatf", "psprintf", "itor", "rtoi", "bitstoreal", "realtobits", "shortrealtobits", "bitstoshortreal",
        "ln", "log10", "exp", "sqrt", "pow", "floor", "ceil", "sin", "cos", "tan", "asin", "acos", "atan",
        "atan2", "hypot", "sinh", "cosh", "tanh", "asinh", "acosh", "atanh"};
    return std::ranges::find(names, name) != std::end(names);
}

inline bool isSampledSystemFunction(std::string_view name) noexcept
{
    return name == "random" || name == "urandom" || name == "urandom_range" || name == "time" || name == "realtime";
}

inline std::string_view systemFunctionEffect(const core::Graph& graph, core::OperationId operation)
{
    const auto name = core::readAttribute<std::string>(graph, operation, "name").value_or("");
    const bool hasSideEffects = core::readAttribute<bool>(graph, operation, "hasSideEffects").value_or(false);
    if (isPureSystemFunction(name) && !hasSideEffects) return "pure";
    return isSampledSystemFunction(name) ? "sample" : "external";
}

} // namespace wolvrix::lib::dialect::grh

#endif
