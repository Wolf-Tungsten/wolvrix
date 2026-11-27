#ifndef WOLVRIX_DIALECT_GRHSIM_OPS_HPP
#define WOLVRIX_DIALECT_GRHSIM_OPS_HPP

#include "core/attributes.hpp"
#include "core/op_definition.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/system_function.hpp"

namespace wolvrix::lib::dialect::grhsim {

namespace op {
inline constexpr auto edgeDetect = static_cast<core::OperationKind>(0x10000);
inline constexpr auto write = static_cast<core::OperationKind>(0x10001);
inline constexpr auto writeMask = static_cast<core::OperationKind>(0x10002);
inline constexpr auto writeArray = static_cast<core::OperationKind>(0x10003);
inline constexpr auto writeArrayMask = static_cast<core::OperationKind>(0x10004);
inline constexpr auto fill = static_cast<core::OperationKind>(0x10005);
inline constexpr auto latchWrite = static_cast<core::OperationKind>(0x10006);
inline constexpr auto systemTask = static_cast<core::OperationKind>(0x10007);
inline constexpr auto systemFunction = static_cast<core::OperationKind>(0x10008);
inline constexpr auto dpiCall = static_cast<core::OperationKind>(0x10009);
inline constexpr auto bitSelect = static_cast<core::OperationKind>(0x1000a);
inline constexpr auto prioritySelect = static_cast<core::OperationKind>(0x1000b);
inline constexpr auto historyWrite = static_cast<core::OperationKind>(0x1000c);
inline constexpr auto maskedOr = static_cast<core::OperationKind>(0x20000);
} // namespace op

inline constexpr std::string_view kLiteralFormat = "grhsim.literalFormat";

bool isWriter(core::OperationKind kind) noexcept;
std::optional<std::size_t> writerDataOperandIndex(core::OperationKind kind, std::size_t operandCount) noexcept;
bool isFire(const core::Graph& graph, core::ValueId value, bool allowAlways = false);
core::OperationId writerTarget(const core::Graph& graph, core::OperationId writer);
std::optional<core::ValueType> parseDpiValueType(std::string_view name) noexcept;
// Base GRH calls can require an explicit equal-width signedness view during
// conversion. Dialect calls always use the strict default signature.
std::string verifyDpiSignature(const core::Graph& graph, core::OperationId call,
                               std::size_t firstArgument, std::size_t trailingEvents = 0,
                               bool permitInputSignViews = false);
} // namespace wolvrix::lib::dialect::grhsim

#endif
