#ifndef WOLVRIX_DIALECT_GRHSIM_OPS_HPP
#define WOLVRIX_DIALECT_GRHSIM_OPS_HPP

#include "core/attributes.hpp"
#include "core/op_definition.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grh/system_function.hpp"

namespace wolvrix::lib::dialect::grhsim {

namespace op {
inline constexpr auto edgeDetect = static_cast<core::OperationKind>(0x10000);
inline constexpr auto registerWritePort = static_cast<core::OperationKind>(0x10001);
inline constexpr auto registerWriteMaskPort = static_cast<core::OperationKind>(0x10002);
inline constexpr auto registerWriteArrayPort = static_cast<core::OperationKind>(0x10003);
inline constexpr auto registerWriteArrayMaskPort = static_cast<core::OperationKind>(0x10004);
inline constexpr auto registerFillPort = static_cast<core::OperationKind>(0x10005);
inline constexpr auto latchWritePort = static_cast<core::OperationKind>(0x10006);
inline constexpr auto systemTask = static_cast<core::OperationKind>(0x10007);
inline constexpr auto systemFunction = static_cast<core::OperationKind>(0x10008);
inline constexpr auto dpicCall = static_cast<core::OperationKind>(0x10009);
inline constexpr auto ctz = static_cast<core::OperationKind>(0x1000a);
inline constexpr auto clz = static_cast<core::OperationKind>(0x1000b);
inline constexpr auto popcount = static_cast<core::OperationKind>(0x1000c);
inline constexpr auto oneHotMux = static_cast<core::OperationKind>(0x1000d);
inline constexpr auto bitpack = static_cast<core::OperationKind>(0x1000e);
inline constexpr auto packedLogic = static_cast<core::OperationKind>(0x1000f);
} // namespace op

inline constexpr bool isWordOperation(core::OperationKind kind) noexcept
{
    return kind >= op::ctz && kind <= op::bitpack;
}

inline constexpr std::string_view packedFields = "grhsim.packedFields";

inline constexpr std::string_view kLiteralFormat = "grhsim.literalFormat";
inline constexpr std::string_view kHierScope = grh::kHierScope;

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
