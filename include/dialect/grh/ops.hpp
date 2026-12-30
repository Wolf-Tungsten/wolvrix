#ifndef WOLVRIX_DIALECT_GRH_OPS_HPP
#define WOLVRIX_DIALECT_GRH_OPS_HPP

#include "core/wolvrix.hpp"

#include <string>
#include <string_view>

namespace wolvrix::lib::dialect::grh {

inline constexpr std::string_view kHierScope = "hierScope";

bool formatUsesHierScope(std::string_view format) noexcept;
bool operationMayUseHierScope(const core::Graph& graph, core::OperationId op);
std::string composeHierScope(std::string_view parentScope, std::string_view childScope);

namespace op {

inline constexpr auto constant = static_cast<core::OperationKind>(1);
inline constexpr auto add = static_cast<core::OperationKind>(2);
inline constexpr auto sub = static_cast<core::OperationKind>(3);
inline constexpr auto mul = static_cast<core::OperationKind>(4);
inline constexpr auto div = static_cast<core::OperationKind>(5);
inline constexpr auto mod = static_cast<core::OperationKind>(6);
inline constexpr auto eq = static_cast<core::OperationKind>(7);
inline constexpr auto ne = static_cast<core::OperationKind>(8);
inline constexpr auto caseEq = static_cast<core::OperationKind>(9);
inline constexpr auto caseNe = static_cast<core::OperationKind>(10);
inline constexpr auto wildcardEq = static_cast<core::OperationKind>(11);
inline constexpr auto wildcardNe = static_cast<core::OperationKind>(12);
inline constexpr auto lt = static_cast<core::OperationKind>(13);
inline constexpr auto le = static_cast<core::OperationKind>(14);
inline constexpr auto gt = static_cast<core::OperationKind>(15);
inline constexpr auto ge = static_cast<core::OperationKind>(16);
inline constexpr auto bitAnd = static_cast<core::OperationKind>(17);
inline constexpr auto bitOr = static_cast<core::OperationKind>(18);
inline constexpr auto bitXor = static_cast<core::OperationKind>(19);
inline constexpr auto bitXnor = static_cast<core::OperationKind>(20);
inline constexpr auto bitNot = static_cast<core::OperationKind>(21);
inline constexpr auto logicAnd = static_cast<core::OperationKind>(22);
inline constexpr auto logicOr = static_cast<core::OperationKind>(23);
inline constexpr auto logicNot = static_cast<core::OperationKind>(24);
inline constexpr auto reduceAnd = static_cast<core::OperationKind>(25);
inline constexpr auto reduceOr = static_cast<core::OperationKind>(26);
inline constexpr auto reduceXor = static_cast<core::OperationKind>(27);
inline constexpr auto reduceNor = static_cast<core::OperationKind>(28);
inline constexpr auto reduceNand = static_cast<core::OperationKind>(29);
inline constexpr auto reduceXnor = static_cast<core::OperationKind>(30);
inline constexpr auto shl = static_cast<core::OperationKind>(31);
inline constexpr auto lShr = static_cast<core::OperationKind>(32);
inline constexpr auto aShr = static_cast<core::OperationKind>(33);
inline constexpr auto mux = static_cast<core::OperationKind>(34);
inline constexpr auto assign = static_cast<core::OperationKind>(35);
inline constexpr auto concat = static_cast<core::OperationKind>(36);
inline constexpr auto arrayCreate = static_cast<core::OperationKind>(37);
inline constexpr auto replicate = static_cast<core::OperationKind>(38);
inline constexpr auto sliceStatic = static_cast<core::OperationKind>(39);
inline constexpr auto sliceDynamic = static_cast<core::OperationKind>(40);
inline constexpr auto sliceArray = static_cast<core::OperationKind>(41);
inline constexpr auto latch = static_cast<core::OperationKind>(42);
inline constexpr auto latchReadPort = static_cast<core::OperationKind>(43);
inline constexpr auto latchWritePort = static_cast<core::OperationKind>(44);
inline constexpr auto registerDecl = static_cast<core::OperationKind>(45);
inline constexpr auto registerReadPort = static_cast<core::OperationKind>(46);
inline constexpr auto registerReadArrayPort = static_cast<core::OperationKind>(47);
inline constexpr auto registerWritePort = static_cast<core::OperationKind>(48);
inline constexpr auto registerWriteMaskPort = static_cast<core::OperationKind>(49);
inline constexpr auto registerWriteArrayPort = static_cast<core::OperationKind>(50);
inline constexpr auto registerWriteArrayMaskPort = static_cast<core::OperationKind>(51);
inline constexpr auto registerFillPort = static_cast<core::OperationKind>(52);
inline constexpr auto instance = static_cast<core::OperationKind>(53);
inline constexpr auto blackbox = static_cast<core::OperationKind>(54);
inline constexpr auto systemFunction = static_cast<core::OperationKind>(55);
inline constexpr auto systemTask = static_cast<core::OperationKind>(56);
inline constexpr auto dpicImport = static_cast<core::OperationKind>(57);
inline constexpr auto dpicCall = static_cast<core::OperationKind>(58);
inline constexpr auto xmrRead = static_cast<core::OperationKind>(59);
inline constexpr auto xmrWrite = static_cast<core::OperationKind>(60);
inline constexpr auto combArrayUpdate = static_cast<core::OperationKind>(61);

} // namespace op

} // namespace wolvrix::lib::dialect::grh

#endif
