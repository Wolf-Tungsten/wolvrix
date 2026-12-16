#ifndef WOLVRIX_TRANSFORM_SCALAR_LOGIC_HPP
#define WOLVRIX_TRANSFORM_SCALAR_LOGIC_HPP

#include "core/wolvrix.hpp"
#include "dialect/grh/ops.hpp"
#include "slang/numeric/SVInt.h"

#include <cstdint>
#include <limits>
#include <optional>

namespace wolvrix::lib::transform::detail {

inline std::optional<slang::SVInt> logicLiteral(const core::Graph& graph, core::ValueId value,
                                                int32_t maxWidth)
{
    if (graph.valueType(value) != core::ValueType::Logic || graph.valueWidth(value) > maxWidth) return {};
    const auto producer = graph.valueDef(value);
    if (!producer || graph.opKind(producer) != dialect::grh::op::constant) return {};
    const auto attribute = graph.opAttrRange(producer).find("constValue");
    if (!attribute) return {};
    const auto text = attribute->value().asString();
    if (text.empty() || text.front() == '"' || text.front() == '$') return {};
    const auto width = graph.valueWidth(value);
    const auto sign = graph.valueSigned(value);
    slang::SVInt bits(width, 0, sign);
    if (text == "'1") bits = ~bits;
    else if (text == "'x" || text == "'X" || text == "x" || text == "X")
        bits = slang::SVInt::createFillX(width, sign);
    else if (text == "'z" || text == "'Z" || text == "z" || text == "Z" || text == "?")
        bits = slang::SVInt::createFillZ(width, sign);
    else if (text != "'0") bits = slang::SVInt::fromString(text);
    bits.setSigned(graph.valueSigned(value));
    bits = bits.resize(graph.valueWidth(value));
    if (graph.valueDomain(value) == core::LogicDomain::TwoState) bits.flattenUnknowns();
    return bits;
}

inline std::optional<slang::SVInt> scalarLogicLiteral(const core::Graph& graph, core::ValueId value,
                                                      int32_t maxWidth)
{
    if (!graph.valueShape(value).empty()) return {};
    return logicLiteral(graph, value, maxWidth);
}

inline uint64_t indexMask(int64_t width)
{
    if (width <= 0) return 0;
    return width >= 64 ? std::numeric_limits<uint64_t>::max() : (uint64_t{1} << width) - 1;
}

inline bool scalarIndex(const core::Graph& graph, core::ValueId value)
{
    return graph.valueType(value) == core::ValueType::Logic && graph.valueShape(value).empty() &&
           graph.valueDomain(value) == core::LogicDomain::TwoState && graph.valueWidth(value) > 0;
}

} // namespace wolvrix::lib::transform::detail

#endif
