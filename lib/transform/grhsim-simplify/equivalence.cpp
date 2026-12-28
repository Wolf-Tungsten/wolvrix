#include "transform/grhsim-simplify/equivalence.hpp"

#include "../constant_index.hpp"
#include "../logic_eval.hpp"
#include "../scalar-logic.hpp"
#include "core/attributes.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim-simplify/simplify.hpp"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <set>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

namespace wolvrix::lib::transform::simplify {
namespace {
using namespace core;
namespace op = dialect::grh::op;
namespace sim = dialect::grhsim;

constexpr int32_t kMaxVerifyWidth = 4096;

bool isTwoStateScalarLogic(const Graph& graph, ValueId value)
{
    return value &&
           graph.valueType(value) == ValueType::Logic &&
           graph.valueDomain(value) == LogicDomain::TwoState &&
           graph.valueShape(value).empty() &&
           graph.valueWidth(value) > 0 &&
           graph.valueWidth(value) <= kMaxVerifyWidth;
}

bool isZeroExtendAssignOp(const Graph& graph, OperationId operation)
{
    if (!operation || graph.opKind(operation) != op::assign) return false;
    if (readAttribute<bool>(graph, operation, "grhsim.zeroExtend") != true) return false;
    const auto args = graph.opOperands(operation);
    const auto results = graph.opResults(operation);
    if (args.size() != 1 || results.size() != 1) return false;
    const auto src = args[0];
    const auto dst = results[0];
    return isTwoStateScalarLogic(graph, src) && isTwoStateScalarLogic(graph, dst) &&
           !graph.valueSigned(src) && !graph.valueSigned(dst) &&
           graph.valueWidth(src) < graph.valueWidth(dst);
}

bool isEqualWidthAssignOp(const Graph& graph, OperationId operation)
{
    if (!operation || graph.opKind(operation) != op::assign) return false;
    const auto args = graph.opOperands(operation);
    const auto results = graph.opResults(operation);
    if (args.size() != 1 || results.size() != 1) return false;
    const auto src = args[0];
    const auto dst = results[0];
    return isTwoStateScalarLogic(graph, src) && isTwoStateScalarLogic(graph, dst) &&
           graph.valueWidth(src) == graph.valueWidth(dst);
}

slang::SVInt normalizeSVInt(slang::SVInt value, int32_t width, bool isSigned)
{
    value.setSigned(isSigned);
    value = value.resize(static_cast<slang::bitwidth_t>(width));
    value.flattenUnknowns();
    return value;
}

bool getBit(const slang::SVInt& value, int32_t bit)
{
    return static_cast<bool>(value.slice(bit, bit).reductionOr());
}

ProofResult extractBitOriginsRec(
    const Graph& graph,
    ValueId value,
    std::vector<BitOrigin>& out,
    const std::unordered_set<ValueId, ValueIdHash>* stopAt,
    const BitOriginLimits& limits,
    uint32_t depth,
    std::unordered_set<ValueId, ValueIdHash>& active)
{
    if (!isTwoStateScalarLogic(graph, value))
        return {ProofStatus::Unsupported, "bit-origin requires two-state scalar logic"};
    const int32_t width = graph.valueWidth(value);
    if (width > limits.maxWidth)
        return {ProofStatus::Unsupported, "width exceeds bit-origin limit"};

    auto emitLeaf = [&] {
        out.resize(static_cast<std::size_t>(width));
        for (int32_t bit = 0; bit < width; ++bit)
            out[static_cast<std::size_t>(bit)] = {BitOrigin::Kind::Source, value, static_cast<uint32_t>(bit)};
        return ProofResult{ProofStatus::Proven, {}};
    };

    if (depth >= limits.maxDepth || (stopAt && stopAt->contains(value)))
        return emitLeaf();
    const auto def = graph.valueDef(value);
    if (!def)
        return emitLeaf();
    if (!active.insert(value).second)
        return {ProofStatus::Rejected, "cycle encountered in bit-origin graph"};

    struct Guard {
        std::unordered_set<ValueId, ValueIdHash>& set;
        ValueId id;
        ~Guard() { set.erase(id); }
    } guard{active, value};

    const auto kind = graph.opKind(def);
    const auto args = graph.opOperands(def);
    if (kind == op::constant) {
        const auto lit = detail::scalarLogicLiteral(graph, value, limits.maxWidth);
        if (!lit || lit->hasUnknown())
            return {ProofStatus::Unsupported, "unresolved or four-state constant"};
        out.resize(static_cast<std::size_t>(width));
        for (int32_t bit = 0; bit < width; ++bit) {
            out[static_cast<std::size_t>(bit)] = {
                getBit(*lit, bit) ? BitOrigin::Kind::ConstantOne : BitOrigin::Kind::ConstantZero,
                {},
                0,
            };
        }
        return {ProofStatus::Proven, {}};
    }
    if (isEqualWidthAssignOp(graph, def)) {
        return extractBitOriginsRec(graph, args[0], out, stopAt, limits, depth + 1, active);
    }
    if (isZeroExtendAssignOp(graph, def)) {
        std::vector<BitOrigin> low;
        const auto sub = extractBitOriginsRec(graph, args[0], low, stopAt, limits, depth + 1, active);
        if (!sub.proven()) return sub;
        out.resize(static_cast<std::size_t>(width), {BitOrigin::Kind::ConstantZero, {}, 0});
        std::ranges::copy(low, out.begin());
        return {ProofStatus::Proven, {}};
    }
    if (kind == op::sliceStatic && args.size() == 1) {
        const auto start = readAttribute<int64_t>(graph, def, "sliceStart");
        const auto end = readAttribute<int64_t>(graph, def, "sliceEnd");
        if (!start || !end || *start < 0 || *end != *start + width - 1 ||
            *start + width > graph.valueWidth(args[0]))
            return {ProofStatus::Rejected, "invalid sliceStatic bounds"};
        std::vector<BitOrigin> base;
        const auto sub = extractBitOriginsRec(graph, args[0], base, stopAt, limits, depth + 1, active);
        if (!sub.proven()) return sub;
        out.assign(base.begin() + *start, base.begin() + *start + width);
        return {ProofStatus::Proven, {}};
    }
    if (kind == op::concat && !args.empty() && args.size() <= limits.maxFields) {
        out.clear();
        out.reserve(static_cast<std::size_t>(width));
        // GRH concat is MSB-first, so walk LSB-first (reverse order).
        for (auto it = args.rbegin(); it != args.rend(); ++it) {
            std::vector<BitOrigin> field;
            const auto sub = extractBitOriginsRec(graph, *it, field, stopAt, limits, depth + 1, active);
            if (!sub.proven()) return sub;
            out.insert(out.end(), field.begin(), field.end());
        }
        if (static_cast<int32_t>(out.size()) != width)
            return {ProofStatus::Rejected, "concat field widths do not sum to result width"};
        return {ProofStatus::Proven, {}};
    }
    if (kind == op::shl && args.size() == 2 &&
        isTwoStateScalarLogic(graph, args[0]) && isTwoStateScalarLogic(graph, args[1]) &&
        !graph.valueSigned(args[1])) {
        if (const auto shiftLit = detail::scalarLogicLiteral(graph, args[1], limits.maxWidth);
            shiftLit && !shiftLit->hasUnknown()) {
            const int32_t lhsW = graph.valueWidth(args[0]);
            const int32_t opW = std::max(lhsW, width);
            const bool oversize = shiftLit->getActiveBits() > 64 ||
                                  shiftLit->as<uint64_t>().value() >= static_cast<uint64_t>(opW);
            if (oversize) {
                out.assign(static_cast<std::size_t>(width), {BitOrigin::Kind::ConstantZero, {}, 0});
                return {ProofStatus::Proven, {}};
            }
            const uint64_t k = shiftLit->as<uint64_t>().value();
            std::vector<BitOrigin> lhs;
            const auto sub = extractBitOriginsRec(graph, args[0], lhs, stopAt, limits, depth + 1, active);
            if (!sub.proven()) return sub;
            out.assign(static_cast<std::size_t>(width), {BitOrigin::Kind::ConstantZero, {}, 0});
            const int32_t startBit = static_cast<int32_t>(k);
            const int32_t endBit = static_cast<int32_t>(std::min<uint64_t>(width, k + static_cast<uint64_t>(lhsW)));
            for (int32_t bit = startBit; bit < endBit; ++bit)
                out[static_cast<std::size_t>(bit)] = lhs[static_cast<std::size_t>(bit - startBit)];
            return {ProofStatus::Proven, {}};
        }
    }
    if (kind == op::lShr && args.size() == 2 &&
        isTwoStateScalarLogic(graph, args[0]) && isTwoStateScalarLogic(graph, args[1]) &&
        !graph.valueSigned(args[0]) && !graph.valueSigned(args[1])) {
        if (const auto shiftLit = detail::scalarLogicLiteral(graph, args[1], limits.maxWidth);
            shiftLit && !shiftLit->hasUnknown()) {
            const int32_t lhsW = graph.valueWidth(args[0]);
            const bool oversize = shiftLit->getActiveBits() > 64 ||
                                  shiftLit->as<uint64_t>().value() >= static_cast<uint64_t>(lhsW);
            if (oversize) {
                out.assign(static_cast<std::size_t>(width), {BitOrigin::Kind::ConstantZero, {}, 0});
                return {ProofStatus::Proven, {}};
            }
            const uint64_t k = shiftLit->as<uint64_t>().value();
            std::vector<BitOrigin> lhs;
            const auto sub = extractBitOriginsRec(graph, args[0], lhs, stopAt, limits, depth + 1, active);
            if (!sub.proven()) return sub;
            out.assign(static_cast<std::size_t>(width), {BitOrigin::Kind::ConstantZero, {}, 0});
            const int32_t copyBits = static_cast<int32_t>(
                std::min<uint64_t>(static_cast<uint64_t>(width), static_cast<uint64_t>(lhsW) - k));
            for (int32_t bit = 0; bit < copyBits; ++bit)
                out[static_cast<std::size_t>(bit)] = lhs[static_cast<std::size_t>(k + static_cast<uint64_t>(bit))];
            return {ProofStatus::Proven, {}};
        }
    }
    if (kind == op::replicate && args.size() == 1 &&
        isTwoStateScalarLogic(graph, args[0]) && !graph.valueSigned(args[0])) {
        const auto rep = readAttribute<int64_t>(graph, def, "rep");
        const int32_t srcW = graph.valueWidth(args[0]);
        if (rep && *rep > 0 && srcW > 0 && *rep * static_cast<int64_t>(srcW) == width) {
            std::vector<BitOrigin> src;
            const auto sub = extractBitOriginsRec(graph, args[0], src, stopAt, limits, depth + 1, active);
            if (!sub.proven()) return sub;
            out.resize(static_cast<std::size_t>(width));
            for (int32_t bit = 0; bit < width; ++bit)
                out[static_cast<std::size_t>(bit)] = src[static_cast<std::size_t>(bit % srcW)];
            return {ProofStatus::Proven, {}};
        }
    }
    if (kind == op::mux && args.size() == 3 && depth < 3 &&
        isTwoStateScalarLogic(graph, args[0]) &&
        isTwoStateScalarLogic(graph, args[1]) && isTwoStateScalarLogic(graph, args[2]) &&
        !graph.valueSigned(args[1]) && !graph.valueSigned(args[2]) &&
        graph.valueWidth(args[1]) == width && graph.valueWidth(args[2]) == width) {
        std::vector<BitOrigin> armT;
        std::vector<BitOrigin> armF;
        const auto subT = extractBitOriginsRec(graph, args[1], armT, stopAt, limits, depth + 1, active);
        if (!subT.proven()) return subT;
        const auto subF = extractBitOriginsRec(graph, args[2], armF, stopAt, limits, depth + 1, active);
        if (!subF.proven()) return subF;
        out.resize(static_cast<std::size_t>(width));
        for (int32_t bit = 0; bit < width; ++bit) {
            if (armT[static_cast<std::size_t>(bit)] == armF[static_cast<std::size_t>(bit)])
                out[static_cast<std::size_t>(bit)] = armT[static_cast<std::size_t>(bit)];
            else
                out[static_cast<std::size_t>(bit)] = {BitOrigin::Kind::Source, value, static_cast<uint32_t>(bit)};
        }
        return {ProofStatus::Proven, {}};
    }
    if (kind == op::bitOr && args.size() == 2 &&
        isTwoStateScalarLogic(graph, args[0]) && isTwoStateScalarLogic(graph, args[1]) &&
        graph.valueWidth(args[0]) == width && graph.valueWidth(args[1]) == width) {
        std::vector<BitOrigin> lhs;
        std::vector<BitOrigin> rhs;
        const auto subL = extractBitOriginsRec(graph, args[0], lhs, stopAt, limits, depth + 1, active);
        if (!subL.proven()) return subL;
        const auto subR = extractBitOriginsRec(graph, args[1], rhs, stopAt, limits, depth + 1, active);
        if (!subR.proven()) return subR;
        out.resize(static_cast<std::size_t>(width));
        for (int32_t bit = 0; bit < width; ++bit) {
            const auto& l = lhs[static_cast<std::size_t>(bit)];
            const auto& r = rhs[static_cast<std::size_t>(bit)];
            if (l.kind == BitOrigin::Kind::ConstantOne || r.kind == BitOrigin::Kind::ConstantOne) {
                out[static_cast<std::size_t>(bit)] = {BitOrigin::Kind::ConstantOne, {}, 0};
            } else if (l.kind == BitOrigin::Kind::ConstantZero) {
                out[static_cast<std::size_t>(bit)] = r;
            } else if (r.kind == BitOrigin::Kind::ConstantZero) {
                out[static_cast<std::size_t>(bit)] = l;
            } else if (l == r) {
                out[static_cast<std::size_t>(bit)] = l;
            } else {
                out[static_cast<std::size_t>(bit)] = {BitOrigin::Kind::Source, value, static_cast<uint32_t>(bit)};
            }
        }
        return {ProofStatus::Proven, {}};
    }
    return emitLeaf();
}

std::optional<slang::SVInt> evaluateExprNode(
    const ReplacementExpr& expr,
    std::size_t nodeIndex,
    const std::unordered_map<ValueId, slang::SVInt, ValueIdHash>& leafValues,
    std::vector<std::optional<slang::SVInt>>& memo)
{
    if (nodeIndex >= expr.nodes.size()) return std::nullopt;
    if (memo[nodeIndex].has_value()) return memo[nodeIndex];

    const auto& node = expr.nodes[nodeIndex];
    std::vector<slang::SVInt> args;
    args.reserve(node.operands.size());
    for (const auto child : node.operands) {
        auto evaluated = evaluateExprNode(expr, child, leafValues, memo);
        if (!evaluated) return std::nullopt;
        args.push_back(std::move(*evaluated));
    }

    std::optional<slang::SVInt> result;
    switch (node.kind) {
    case ExprNode::Kind::Leaf: {
        const auto found = leafValues.find(node.leaf);
        if (found == leafValues.end()) return std::nullopt;
        result = normalizeSVInt(found->second, node.width, node.isSigned);
        break;
    }
    case ExprNode::Kind::Constant:
        if (node.constant.hasUnknown()) return std::nullopt;
        result = normalizeSVInt(node.constant, node.width, node.isSigned);
        break;
    case ExprNode::Kind::Assign:
        if (args.size() != 1) return std::nullopt;
        result = normalizeSVInt(args[0], node.width, node.isSigned);
        break;
    case ExprNode::Kind::ZeroExtend: {
        if (args.size() != 1 || node.isSigned || args[0].isSigned()) return std::nullopt;
        auto val = args[0];
        val.setSigned(false);
        result = val.resize(static_cast<slang::bitwidth_t>(node.width));
        break;
    }
    case ExprNode::Kind::SliceStatic: {
        if (args.size() != 1 || node.sliceStart < 0 ||
            node.sliceStart + node.width > static_cast<int64_t>(args[0].getBitWidth()))
            return std::nullopt;
        auto sliced = args[0].slice(static_cast<int32_t>(node.sliceStart + node.width - 1),
                                    static_cast<int32_t>(node.sliceStart));
        result = normalizeSVInt(std::move(sliced), node.width, node.isSigned);
        break;
    }
    case ExprNode::Kind::Concat: {
        if (args.empty()) return std::nullopt;
        auto joined = slang::SVInt::concat(args);
        result = normalizeSVInt(std::move(joined), node.width, node.isSigned);
        break;
    }
    case ExprNode::Kind::BitNot:
        if (args.size() != 1) return std::nullopt;
        result = normalizeSVInt(~args[0], node.width, node.isSigned);
        break;
    case ExprNode::Kind::LogicNot:
        if (args.size() != 1) return std::nullopt;
        result = slang::SVInt(static_cast<slang::bitwidth_t>(node.width),
                              static_cast<bool>(args[0].reductionOr()) ? 0u : 1u, node.isSigned);
        break;
    case ExprNode::Kind::BitAnd:
    case ExprNode::Kind::BitOr:
    case ExprNode::Kind::BitXor:
    case ExprNode::Kind::BitXnor: {
        if (args.size() != 2) return std::nullopt;
        const bool sign = args[0].isSigned() && args[1].isSigned();
        const auto w = static_cast<slang::bitwidth_t>(
            std::max<uint32_t>({static_cast<uint32_t>(node.width), args[0].getBitWidth(), args[1].getBitWidth()}));
        auto a = normalizeSVInt(args[0], static_cast<int32_t>(w), sign);
        auto b = normalizeSVInt(args[1], static_cast<int32_t>(w), sign);
        slang::SVInt combined = (node.kind == ExprNode::Kind::BitAnd) ? (a & b)
                              : (node.kind == ExprNode::Kind::BitOr) ? (a | b)
                              : (node.kind == ExprNode::Kind::BitXor) ? (a ^ b)
                              : ~(a ^ b);
        result = normalizeSVInt(std::move(combined), node.width, node.isSigned);
        break;
    }
    case ExprNode::Kind::Eq:
    case ExprNode::Kind::Ne: {
        if (args.size() != 2) return std::nullopt;
        const bool sign = args[0].isSigned() && args[1].isSigned();
        const auto w = std::max(args[0].getBitWidth(), args[1].getBitWidth());
        auto a = normalizeSVInt(args[0], static_cast<int32_t>(w), sign);
        auto b = normalizeSVInt(args[1], static_cast<int32_t>(w), sign);
        const bool eq = static_cast<bool>(a == b);
        const uint64_t bit = (node.kind == ExprNode::Kind::Eq ? eq : !eq) ? 1u : 0u;
        result = slang::SVInt(static_cast<slang::bitwidth_t>(node.width), bit, node.isSigned);
        break;
    }
    case ExprNode::Kind::Mux: {
        if (args.size() != 3) return std::nullopt;
        const bool cond = static_cast<bool>(args[0].reductionOr());
        result = normalizeSVInt(cond ? args[1] : args[2], node.width, node.isSigned);
        break;
    }
    }
    memo[nodeIndex] = result;
    return result;
}

bool isPureEvaluableOp(const Graph& graph, OperationId operation)
{
    const auto kind = graph.opKind(operation);
    if (kind == fixedPoint || operationEffect(graph, operation) != OpEffect::Pure) return false;
    if (graph.opResults(operation).size() != 1) return false;
    const auto result = graph.opResults(operation).front();
    if (!isTwoStateScalarLogic(graph, result)) return false;
    for (const auto arg : graph.opOperands(operation))
        if (!isTwoStateScalarLogic(graph, arg)) return false;
    switch (kind) {
    case op::constant:
    case op::assign:
    case op::concat:
    case op::replicate:
    case op::sliceStatic:
    case op::bitNot:
    case op::logicNot:
    case op::bitAnd:
    case op::bitOr:
    case op::bitXor:
    case op::bitXnor:
    case op::logicAnd:
    case op::logicOr:
    case op::reduceAnd:
    case op::reduceNand:
    case op::reduceOr:
    case op::reduceNor:
    case op::reduceXor:
    case op::reduceXnor:
    case op::eq:
    case op::ne:
    case op::lt:
    case op::le:
    case op::gt:
    case op::ge:
    case op::add:
    case op::sub:
    case op::mul:
    case op::shl:
    case op::lShr:
    case op::aShr:
    case op::mux:
    case sim::op::ctz:
    case sim::op::clz:
    case sim::op::popcount:
    case sim::op::oneHotMux:
    case sim::op::bitpack:
        return true;
    default:
        return false;
    }
}

std::optional<slang::SVInt> evaluateGraphOp(
    const Graph& graph,
    OperationId operation,
    std::span<const slang::SVInt> operands)
{
    const auto kind = graph.opKind(operation);
    const auto result = graph.opResults(operation).front();
    const auto width = graph.valueWidth(result);
    const auto isSigned = graph.valueSigned(result);

    if (kind == op::constant) {
        auto lit = detail::scalarLogicLiteral(graph, result, kMaxVerifyWidth);
        if (!lit || lit->hasUnknown()) return std::nullopt;
        return normalizeSVInt(std::move(*lit), width, isSigned);
    }
    if (kind == op::assign) {
        if (operands.size() != 1) return std::nullopt;
        auto val = operands[0];
        if (readAttribute<bool>(graph, operation, "grhsim.zeroExtend") == true) {
            val.setSigned(false);
            val = val.resize(static_cast<slang::bitwidth_t>(width));
            val.setSigned(isSigned);
            val.flattenUnknowns();
            return val;
        }
        return normalizeSVInt(std::move(val), width, isSigned);
    }
    if (kind == op::sliceStatic) {
        if (operands.size() != 1) return std::nullopt;
        const auto low = readAttribute<int64_t>(graph, operation, "sliceStart");
        if (!low || *low < 0 || *low + width > static_cast<int64_t>(operands[0].getBitWidth()))
            return std::nullopt;
        auto sliced = operands[0].slice(static_cast<int32_t>(*low + width - 1), static_cast<int32_t>(*low));
        return normalizeSVInt(std::move(sliced), width, isSigned);
    }
    if (kind == op::concat) {
        if (operands.empty()) return std::nullopt;
        return normalizeSVInt(slang::SVInt::concat(operands), width, isSigned);
    }
    if (kind == op::mux) {
        if (operands.size() != 3) return std::nullopt;
        const bool cond = static_cast<bool>(operands[0].reductionOr());
        return normalizeSVInt(cond ? operands[1] : operands[2], width, isSigned);
    }
    if (kind == op::shl) {
        if (operands.size() != 2) return std::nullopt;
        const auto evalW = static_cast<slang::bitwidth_t>(
            std::max<uint32_t>(operands[0].getBitWidth(), static_cast<uint32_t>(width)));
        auto amount = operands[1];
        amount.setSigned(false);
        const auto shift = amount.as<uint64_t>();
        if (!shift || *shift >= evalW)
            return normalizeSVInt(slang::SVInt(static_cast<slang::bitwidth_t>(width), 0ULL, isSigned), width, isSigned);
        auto bits = operands[0];
        bits.setSigned(false);
        bits = bits.resize(evalW);
        return normalizeSVInt(bits.shl(*shift), width, isSigned);
    }
    if (kind == sim::op::bitpack) {
        if (operands.empty()) return std::nullopt;
        // grhsim.bitpack is LSB-first (operands[0] at bit 0); SVInt::concat is MSB-first.
        std::vector<slang::SVInt> msbFirst(operands.rbegin(), operands.rend());
        return normalizeSVInt(slang::SVInt::concat(msbFirst), width, isSigned);
    }
    if (kind == sim::op::popcount) {
        if (operands.size() != 1) return std::nullopt;
        const auto inWidth = static_cast<int32_t>(operands[0].getBitWidth());
        uint64_t count = 0;
        for (int32_t b = 0; b < inWidth; ++b)
            if (getBit(operands[0], b)) ++count;
        return normalizeSVInt(slang::SVInt(static_cast<slang::bitwidth_t>(width), count, false), width, isSigned);
    }
    if (kind == sim::op::ctz) {
        if (operands.size() != 2) return std::nullopt;
        const auto inWidth = static_cast<int32_t>(operands[0].getBitWidth());
        for (int32_t b = 0; b < inWidth; ++b) {
            if (getBit(operands[0], b))
                return normalizeSVInt(
                    slang::SVInt(static_cast<slang::bitwidth_t>(width), static_cast<uint64_t>(b), false),
                    width, isSigned);
        }
        return normalizeSVInt(operands[1], width, isSigned);
    }
    if (kind == sim::op::clz) {
        if (operands.size() != 2) return std::nullopt;
        const auto inWidth = static_cast<int32_t>(operands[0].getBitWidth());
        for (int32_t b = inWidth - 1; b >= 0; --b) {
            if (getBit(operands[0], b))
                return normalizeSVInt(
                    slang::SVInt(static_cast<slang::bitwidth_t>(width),
                                 static_cast<uint64_t>((inWidth - 1) - b), false),
                    width, isSigned);
        }
        return normalizeSVInt(operands[1], width, isSigned);
    }
    if (kind == sim::op::oneHotMux) {
        if (operands.size() < 2) return std::nullopt;
        const auto& sel = operands[0];
        const auto selW = static_cast<int32_t>(sel.getBitWidth());
        if (static_cast<std::size_t>(selW) + 1 != operands.size()) return std::nullopt;
        for (int32_t b = 0; b < selW; ++b) {
            if (getBit(sel, b))
                return normalizeSVInt(operands[static_cast<std::size_t>(b) + 1], width, isSigned);
        }
        return normalizeSVInt(slang::SVInt(static_cast<slang::bitwidth_t>(width), 0ULL, isSigned), width, isSigned);
    }
    auto evaluated = detail::evaluateLogicOperation(graph, operation, operands, kind);
    if (!evaluated) return std::nullopt;
    return normalizeSVInt(std::move(*evaluated), width, isSigned);
}

bool collectCone(
    const Graph& graph,
    ValueId root,
    const std::unordered_set<ValueId, ValueIdHash>& stopLeaves,
    std::vector<OperationId>& postOrder,
    std::vector<ValueId>& leaves,
    std::unordered_set<ValueId, ValueIdHash>& visitedValues,
    std::unordered_set<ValueId, ValueIdHash>& leafSet,
    std::size_t maxOps)
{
    if (!isTwoStateScalarLogic(graph, root)) return false;
    struct Frame {
        ValueId value;
        OperationId def;
        std::size_t nextOperand = 0;
    };
    std::vector<Frame> stack;
    std::unordered_set<ValueId, ValueIdHash> inStack;

    auto pushValue = [&](ValueId value) -> bool {
        if (!isTwoStateScalarLogic(graph, value)) return false;
        if (inStack.contains(value)) return false;
        if (visitedValues.contains(value)) return true;
        if (stopLeaves.contains(value)) {
            visitedValues.insert(value);
            if (leafSet.insert(value).second) leaves.push_back(value);
            return true;
        }
        const auto def = graph.valueDef(value);
        if (!def || !isPureEvaluableOp(graph, def)) {
            visitedValues.insert(value);
            if (leafSet.insert(value).second) leaves.push_back(value);
            return true;
        }
        if (postOrder.size() + stack.size() > maxOps) return false;
        inStack.insert(value);
        stack.push_back({value, def, 0});
        return true;
    };

    if (!pushValue(root)) return false;
    while (!stack.empty()) {
        auto& top = stack.back();
        const auto args = graph.opOperands(top.def);
        if (top.nextOperand < args.size()) {
            const auto child = args[top.nextOperand++];
            if (!pushValue(child)) return false;
            continue;
        }
        inStack.erase(top.value);
        visitedValues.insert(top.value);
        postOrder.push_back(top.def);
        stack.pop_back();
    }
    return true;
}

bool isPureBitwiseOp(const Graph& graph, OperationId operation, int32_t laneWidth)
{
    const auto kind = graph.opKind(operation);
    const auto result = graph.opResults(operation).front();
    if (graph.valueWidth(result) != laneWidth) return false;
    const auto args = graph.opOperands(operation);
    switch (kind) {
    case op::constant: {
        const auto lit = detail::scalarLogicLiteral(graph, result, kMaxVerifyWidth);
        if (!lit || lit->hasUnknown()) return false;
        // Uniform all-0 or all-1 constants are lane-invariant.
        return !static_cast<bool>(lit->reductionOr()) || static_cast<bool>(lit->reductionAnd());
    }
    case op::assign:
    case op::bitNot:
        return args.size() == 1 && graph.valueWidth(args[0]) == laneWidth;
    case op::bitAnd:
    case op::bitOr:
    case op::bitXor:
    case op::bitXnor:
        return args.size() == 2 && graph.valueWidth(args[0]) == laneWidth && graph.valueWidth(args[1]) == laneWidth;
    case op::mux:
        return args.size() == 3 && graph.valueWidth(args[0]) == 1 &&
               graph.valueWidth(args[1]) == laneWidth && graph.valueWidth(args[2]) == laneWidth;
    default:
        return false;
    }
}

bool isPureBitwiseExpr(const ReplacementExpr& expr, int32_t laneWidth)
{
    if (expr.root >= expr.nodes.size() || expr.nodes[expr.root].width != laneWidth) return false;
    for (const auto& node : expr.nodes) {
        for (const auto opIdx : node.operands) {
            if (opIdx >= expr.nodes.size()) return false;
        }
        switch (node.kind) {
        case ExprNode::Kind::Leaf:
            if (node.width != laneWidth && node.width != 1) return false;
            break;
        case ExprNode::Kind::Constant:
            if (node.width != laneWidth || node.constant.hasUnknown()) return false;
            if (static_cast<bool>(node.constant.reductionOr()) && !static_cast<bool>(node.constant.reductionAnd()))
                return false;
            break;
        case ExprNode::Kind::Assign:
        case ExprNode::Kind::BitNot:
            if (node.width != laneWidth || node.operands.size() != 1 ||
                expr.nodes[node.operands[0]].width != laneWidth)
                return false;
            break;
        case ExprNode::Kind::BitAnd:
        case ExprNode::Kind::BitOr:
        case ExprNode::Kind::BitXor:
        case ExprNode::Kind::BitXnor:
            if (node.width != laneWidth || node.operands.size() != 2 ||
                expr.nodes[node.operands[0]].width != laneWidth ||
                expr.nodes[node.operands[1]].width != laneWidth)
                return false;
            break;
        case ExprNode::Kind::Mux:
            if (node.width != laneWidth || node.operands.size() != 3 ||
                expr.nodes[node.operands[0]].width != 1 ||
                expr.nodes[node.operands[1]].width != laneWidth ||
                expr.nodes[node.operands[2]].width != laneWidth)
                return false;
            break;
        default:
            return false;
        }
    }
    return true;
}

uint64_t nextSplitMix64(uint64_t& state)
{
    state += 0x9E3779B97F4A7C15ULL;
    uint64_t z = state;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

slang::SVInt makePatternSVInt(int32_t width, bool isSigned, uint32_t patternIndex, uint64_t& rng)
{
    if (width <= 64) {
        uint64_t raw = 0;
        switch (patternIndex) {
        case 0: raw = 0ULL; break;
        case 1: raw = ~0ULL; break;
        case 2: raw = 0x5555555555555555ULL; break;
        case 3: raw = 0xAAAAAAAAAAAAAAAAULL; break;
        case 4: raw = 1ULL; break;
        case 5: raw = width > 0 ? (uint64_t{1} << (width - 1)) : 0ULL; break;
        default: raw = nextSplitMix64(rng); break;
        }
        return normalizeSVInt(slang::SVInt(static_cast<slang::bitwidth_t>(width), raw, isSigned), width, isSigned);
    }
    // Wide scalar (> 64 bits): concatenate 64-bit chunks.
    std::vector<slang::SVInt> chunks;
    int32_t remaining = width;
    while (remaining > 0) {
        const int32_t chunkWidth = std::min<int32_t>(64, remaining);
        uint64_t raw = 0;
        switch (patternIndex) {
        case 0: raw = 0ULL; break;
        case 1: raw = ~0ULL; break;
        case 2: raw = 0x5555555555555555ULL; break;
        case 3: raw = 0xAAAAAAAAAAAAAAAAULL; break;
        case 4: raw = (remaining == width) ? 1ULL : 0ULL; break;
        case 5: raw = (remaining <= 64) ? (uint64_t{1} << (chunkWidth - 1)) : 0ULL; break;
        default: raw = nextSplitMix64(rng); break;
        }
        chunks.push_back(slang::SVInt(static_cast<slang::bitwidth_t>(chunkWidth), raw, false));
        remaining -= chunkWidth;
    }
    std::ranges::reverse(chunks);
    return normalizeSVInt(slang::SVInt::concat(chunks), width, isSigned);
}

} // namespace

std::size_t ReplacementExpr::addLeaf(ValueId value, int32_t width, bool isSigned)
{
    const auto idx = nodes.size();
    nodes.push_back({ExprNode::Kind::Leaf, value, slang::SVInt(1, 0, false), width, isSigned, 0, {}});
    return idx;
}

std::size_t ReplacementExpr::addConstant(slang::SVInt value)
{
    const auto idx = nodes.size();
    const auto width = static_cast<int32_t>(value.getBitWidth());
    const auto isSigned = value.isSigned();
    nodes.push_back({ExprNode::Kind::Constant, {}, std::move(value), width, isSigned, 0, {}});
    return idx;
}

std::size_t ReplacementExpr::addUnary(ExprNode::Kind kind, std::size_t operand, int32_t width, bool isSigned)
{
    const auto idx = nodes.size();
    nodes.push_back({kind, {}, slang::SVInt(1, 0, false), width, isSigned, 0, {operand}});
    return idx;
}

std::size_t ReplacementExpr::addBinary(ExprNode::Kind kind, std::size_t lhs, std::size_t rhs, int32_t width, bool isSigned)
{
    const auto idx = nodes.size();
    nodes.push_back({kind, {}, slang::SVInt(1, 0, false), width, isSigned, 0, {lhs, rhs}});
    return idx;
}

std::size_t ReplacementExpr::addMux(std::size_t cond, std::size_t onTrue, std::size_t onFalse, int32_t width, bool isSigned)
{
    const auto idx = nodes.size();
    nodes.push_back({ExprNode::Kind::Mux, {}, slang::SVInt(1, 0, false), width, isSigned, 0, {cond, onTrue, onFalse}});
    return idx;
}

std::size_t ReplacementExpr::addSlice(std::size_t operand, int64_t start, int32_t width, bool isSigned)
{
    const auto idx = nodes.size();
    nodes.push_back({ExprNode::Kind::SliceStatic, {}, slang::SVInt(1, 0, false), width, isSigned, start, {operand}});
    return idx;
}

std::size_t ReplacementExpr::addConcat(std::vector<std::size_t> operands, int32_t width, bool isSigned)
{
    const auto idx = nodes.size();
    nodes.push_back({ExprNode::Kind::Concat, {}, slang::SVInt(1, 0, false), width, isSigned, 0, std::move(operands)});
    return idx;
}

std::size_t ReplacementExpr::addZeroExtend(std::size_t operand, int32_t width)
{
    const auto idx = nodes.size();
    nodes.push_back({ExprNode::Kind::ZeroExtend, {}, slang::SVInt(1, 0, false), width, false, 0, {operand}});
    return idx;
}

ProofResult extractBitOrigins(
    const Graph& graph,
    ValueId value,
    std::vector<BitOrigin>& out,
    const std::unordered_set<ValueId, ValueIdHash>* stopAt,
    BitOriginLimits limits)
{
    std::unordered_set<ValueId, ValueIdHash> active;
    return extractBitOriginsRec(graph, value, out, stopAt, limits, 0, active);
}

ProofResult extractExprBitOrigins(
    const Graph& graph,
    const ReplacementExpr& expr,
    std::vector<BitOrigin>& out,
    bool expandLeaves,
    const std::unordered_set<ValueId, ValueIdHash>* stopAt,
    BitOriginLimits limits)
{
    if (expr.root >= expr.nodes.size())
        return {ProofStatus::Rejected, "replacement expression root out of range"};
    std::vector<std::vector<BitOrigin>> computed(expr.nodes.size());
    std::vector<uint8_t> done(expr.nodes.size(), 0);

    auto evalNode = [&](auto&& self, std::size_t idx, uint32_t depth) -> ProofResult {
        if (idx >= expr.nodes.size())
            return {ProofStatus::Rejected, "replacement operand index out of range"};
        if (done[idx]) return {ProofStatus::Proven, {}};
        if (depth > limits.maxDepth)
            return {ProofStatus::Unsupported, "replacement expression exceeds bit-origin depth"};
        const auto& node = expr.nodes[idx];
        if (node.width <= 0 || node.width > limits.maxWidth)
            return {ProofStatus::Unsupported, "replacement node width out of bounds"};

        auto& bits = computed[idx];
        switch (node.kind) {
        case ExprNode::Kind::Leaf:
            if (expandLeaves) {
                const auto res = extractBitOrigins(graph, node.leaf, bits, stopAt, limits);
                if (!res.proven()) return res;
            } else {
                bits.resize(static_cast<std::size_t>(node.width));
                for (int32_t k = 0; k < node.width; ++k)
                    bits[static_cast<std::size_t>(k)] = {BitOrigin::Kind::Source, node.leaf, static_cast<uint32_t>(k)};
            }
            if (static_cast<int32_t>(bits.size()) != node.width)
                return {ProofStatus::Rejected, "replacement leaf width mismatch"};
            break;
        case ExprNode::Kind::Constant:
            if (node.constant.hasUnknown())
                return {ProofStatus::Unsupported, "four-state constant in bit-origin expr"};
            bits.resize(static_cast<std::size_t>(node.width));
            for (int32_t k = 0; k < node.width; ++k) {
                bits[static_cast<std::size_t>(k)] = {
                    getBit(node.constant, k) ? BitOrigin::Kind::ConstantOne : BitOrigin::Kind::ConstantZero,
                    {},
                    0,
                };
            }
            break;
        case ExprNode::Kind::Assign: {
            if (node.operands.size() != 1) return {ProofStatus::Rejected, "assign expects 1 operand"};
            const auto sub = self(self, node.operands[0], depth + 1);
            if (!sub.proven()) return sub;
            const auto& src = computed[node.operands[0]];
            if (static_cast<int32_t>(src.size()) != node.width)
                return {ProofStatus::Rejected, "equal-width assign width mismatch"};
            bits = src;
            break;
        }
        case ExprNode::Kind::ZeroExtend: {
            if (node.operands.size() != 1 || node.isSigned)
                return {ProofStatus::Rejected, "invalid zero-extend node"};
            if (expr.nodes[node.operands[0]].isSigned)
                return {ProofStatus::Rejected, "cannot zero-extend signed operand"};
            const auto sub = self(self, node.operands[0], depth + 1);
            if (!sub.proven()) return sub;
            const auto& src = computed[node.operands[0]];
            if (static_cast<int32_t>(src.size()) > node.width)
                return {ProofStatus::Rejected, "zero-extend target narrower than source"};
            bits.assign(static_cast<std::size_t>(node.width), {BitOrigin::Kind::ConstantZero, {}, 0});
            std::ranges::copy(src, bits.begin());
            break;
        }
        case ExprNode::Kind::SliceStatic: {
            if (node.operands.size() != 1) return {ProofStatus::Rejected, "sliceStatic expects 1 operand"};
            const auto sub = self(self, node.operands[0], depth + 1);
            if (!sub.proven()) return sub;
            const auto& src = computed[node.operands[0]];
            if (node.sliceStart < 0 || node.sliceStart + node.width > static_cast<int64_t>(src.size()))
                return {ProofStatus::Rejected, "sliceStatic out of bounds"};
            bits.assign(src.begin() + node.sliceStart, src.begin() + node.sliceStart + node.width);
            break;
        }
        case ExprNode::Kind::Concat: {
            if (node.operands.empty() || node.operands.size() > limits.maxFields)
                return {ProofStatus::Unsupported, "concat arity out of bounds"};
            bits.clear();
            bits.reserve(static_cast<std::size_t>(node.width));
            for (auto it = node.operands.rbegin(); it != node.operands.rend(); ++it) {
                const auto sub = self(self, *it, depth + 1);
                if (!sub.proven()) return sub;
                const auto& field = computed[*it];
                bits.insert(bits.end(), field.begin(), field.end());
            }
            if (static_cast<int32_t>(bits.size()) != node.width)
                return {ProofStatus::Rejected, "concat width mismatch"};
            break;
        }
        default:
            return {ProofStatus::Unsupported, "non-assembly operation in bit-origin check"};
        }
        done[idx] = 1;
        return {ProofStatus::Proven, {}};
    };

    const auto status = evalNode(evalNode, expr.root, 0);
    if (!status.proven()) return status;
    out = std::move(computed[expr.root]);
    return {ProofStatus::Proven, {}};
}

ProofResult verifyBitOriginPlan(
    const Graph& graph,
    ValueId originalRoot,
    const ReplacementExpr& replacement,
    BitOriginLimits limits)
{
    std::vector<BitOrigin> oldOrigins;
    const auto oldRes = extractBitOrigins(graph, originalRoot, oldOrigins, nullptr, limits);
    if (!oldRes.proven()) return oldRes;

    std::vector<BitOrigin> newOrigins;
    const auto newRes = extractExprBitOrigins(graph, replacement, newOrigins, true, nullptr, limits);
    if (!newRes.proven()) return newRes;

    if (oldOrigins.size() != newOrigins.size())
        return {ProofStatus::Rejected, "bit-origin width mismatch"};
    for (std::size_t k = 0; k < oldOrigins.size(); ++k) {
        if (oldOrigins[k] != newOrigins[k]) {
            return {ProofStatus::Rejected, "bit-origin mismatch at bit " + std::to_string(k)};
        }
    }
    return {ProofStatus::Proven, {}};
}

ProofResult verifyBitOriginEquivalence(
    const Graph& graph,
    ValueId lhs,
    ValueId rhs,
    BitOriginLimits limits)
{
    std::vector<BitOrigin> lhsOrigins;
    const auto lhsRes = extractBitOrigins(graph, lhs, lhsOrigins, nullptr, limits);
    if (!lhsRes.proven()) return lhsRes;

    std::vector<BitOrigin> rhsOrigins;
    const auto rhsRes = extractBitOrigins(graph, rhs, rhsOrigins, nullptr, limits);
    if (!rhsRes.proven()) return rhsRes;

    if (lhsOrigins.size() != rhsOrigins.size())
        return {ProofStatus::Rejected, "bit-origin width mismatch"};
    for (std::size_t k = 0; k < lhsOrigins.size(); ++k) {
        if (lhsOrigins[k] != rhsOrigins[k])
            return {ProofStatus::Rejected, "bit-origin mismatch at bit " + std::to_string(k)};
    }
    return {ProofStatus::Proven, {}};
}

ProofResult verifyBooleanConeEquivalence(
    const Graph& graph,
    ValueId originalRoot,
    const ReplacementExpr& replacement,
    uint32_t maxInputBits)
{
    if (replacement.root >= replacement.nodes.size())
        return {ProofStatus::Rejected, "replacement root out of range"};
    if (!isTwoStateScalarLogic(graph, originalRoot))
        return {ProofStatus::Unsupported, "original root must be two-state scalar logic"};
    const auto& rootNode = replacement.nodes[replacement.root];
    if (rootNode.width != graph.valueWidth(originalRoot))
        return {ProofStatus::Rejected, "root width mismatch"};

    std::unordered_set<ValueId, ValueIdHash> stopLeaves;
    std::vector<ValueId> leaves;
    std::unordered_set<ValueId, ValueIdHash> leafSet;
    for (const auto& node : replacement.nodes) {
        if (node.kind == ExprNode::Kind::Leaf) {
            if (!isTwoStateScalarLogic(graph, node.leaf))
                return {ProofStatus::Unsupported, "replacement leaf is not two-state scalar logic"};
            stopLeaves.insert(node.leaf);
            if (leafSet.insert(node.leaf).second) leaves.push_back(node.leaf);
        }
    }

    std::vector<OperationId> postOrder;
    std::unordered_set<ValueId, ValueIdHash> visitedValues;
    if (!collectCone(graph, originalRoot, stopLeaves, postOrder, leaves, visitedValues, leafSet, 256))
        return {ProofStatus::Unsupported, "original cone exceeds verification budget or uses unsupported op"};

    constexpr uint32_t kMaxRepresentableEnumBits = 62U;
    const uint32_t safeMaxInputBits = std::min(maxInputBits, kMaxRepresentableEnumBits);

    uint64_t totalBits = 0;
    for (const auto leaf : leaves) totalBits += static_cast<uint64_t>(graph.valueWidth(leaf));

    // Path 1: Exact exhaustive truth-table verification over all 2^(totalBits) assignments.
    if (totalBits <= safeMaxInputBits) {
        const uint64_t combinations = uint64_t{1} << totalBits;
        std::unordered_map<ValueId, slang::SVInt, ValueIdHash> env;
        env.reserve(leaves.size() + postOrder.size());
        std::vector<slang::SVInt> opArgs;
        std::vector<std::optional<slang::SVInt>> exprMemo(replacement.nodes.size());

        for (uint64_t mask = 0; mask < combinations; ++mask) {
            env.clear();
            uint32_t shift = 0;
            for (const auto leaf : leaves) {
                const auto w = graph.valueWidth(leaf);
                const uint64_t val = (mask >> shift) & detail::indexMask(w);
                shift += static_cast<uint32_t>(w);
                env.emplace(leaf, slang::SVInt(static_cast<slang::bitwidth_t>(w), val, graph.valueSigned(leaf)));
            }
            for (const auto opId : postOrder) {
                const auto args = graph.opOperands(opId);
                opArgs.clear();
                opArgs.reserve(args.size());
                for (const auto arg : args) {
                    const auto it = env.find(arg);
                    if (it == env.end())
                        return {ProofStatus::Unsupported, "missing cone value during evaluation"};
                    opArgs.push_back(it->second);
                }
                auto evaluated = evaluateGraphOp(graph, opId, opArgs);
                if (!evaluated)
                    return {ProofStatus::Unsupported, "failed to evaluate original op"};
                env.emplace(graph.opResults(opId).front(), std::move(*evaluated));
            }
            const auto origIt = env.find(originalRoot);
            if (origIt == env.end())
                return {ProofStatus::Unsupported, "original root not evaluated"};
            std::ranges::fill(exprMemo, std::nullopt);
            const auto replVal = evaluateExprNode(replacement, replacement.root, env, exprMemo);
            if (!replVal)
                return {ProofStatus::Unsupported, "failed to evaluate replacement expr"};
            auto origNorm = normalizeSVInt(origIt->second, rootNode.width, false);
            auto replNorm = normalizeSVInt(*replVal, rootNode.width, false);
            if (!static_cast<bool>(origNorm == replNorm)) {
                return {ProofStatus::Rejected,
                        "truth-table mismatch at assignment " + std::to_string(mask) +
                            ": original=" + origNorm.toString(slang::LiteralBase::Hex, true, rootNode.width) +
                            " replacement=" + replNorm.toString(slang::LiteralBase::Hex, true, rootNode.width)};
            }
        }
        return {ProofStatus::Proven, {}};
    }

    // Path 2: Width-parametric bit-lane proof for pure bitwise vector identities.
    const int32_t laneWidth = graph.valueWidth(originalRoot);
    if (leaves.size() <= safeMaxInputBits &&
        std::ranges::all_of(leaves, [&](ValueId v) {
            const auto w = graph.valueWidth(v);
            return w == laneWidth || w == 1;
        }) &&
        std::ranges::all_of(postOrder, [&](OperationId opId) { return isPureBitwiseOp(graph, opId, laneWidth); }) &&
        isPureBitwiseExpr(replacement, laneWidth)) {
        // Every bit lane is identical and independent: evaluate all-0 / all-1 lane assignments
        // and verify full-width bitvector equality across all 2^(leaves.size()) combinations.
        const uint64_t combinations = uint64_t{1} << leaves.size();
        std::unordered_map<ValueId, slang::SVInt, ValueIdHash> env;
        env.reserve(leaves.size() + postOrder.size());
        std::vector<slang::SVInt> opArgs;
        std::vector<std::optional<slang::SVInt>> exprMemo(replacement.nodes.size());

        for (uint64_t mask = 0; mask < combinations; ++mask) {
            env.clear();
            for (std::size_t i = 0; i < leaves.size(); ++i) {
                const auto leaf = leaves[i];
                const bool bit = ((mask >> i) & 1ULL) != 0;
                const auto w = graph.valueWidth(leaf);
                slang::SVInt val(static_cast<slang::bitwidth_t>(w), bit ? 1ULL : 0ULL, graph.valueSigned(leaf));
                if (bit && w > 1) val = ~slang::SVInt(static_cast<slang::bitwidth_t>(w), 0ULL, graph.valueSigned(leaf));
                env.emplace(leaf, std::move(val));
            }
            for (const auto opId : postOrder) {
                const auto args = graph.opOperands(opId);
                opArgs.clear();
                for (const auto arg : args) opArgs.push_back(env.at(arg));
                auto evaluated = evaluateGraphOp(graph, opId, opArgs);
                if (!evaluated) return {ProofStatus::Unsupported, "failed lane evaluation of original op"};
                env.emplace(graph.opResults(opId).front(), std::move(*evaluated));
            }
            std::ranges::fill(exprMemo, std::nullopt);
            const auto replVal = evaluateExprNode(replacement, replacement.root, env, exprMemo);
            if (!replVal) return {ProofStatus::Unsupported, "failed lane evaluation of replacement"};
            const auto origNorm = normalizeSVInt(env.at(originalRoot), laneWidth, false);
            const auto replNorm = normalizeSVInt(*replVal, laneWidth, false);
            if (!static_cast<bool>(origNorm == replNorm)) {
                return {ProofStatus::Rejected, "width-parametric lane mismatch at assignment " + std::to_string(mask)};
            }
        }
        return {ProofStatus::Proven, {}};
    }

    return {ProofStatus::Unsupported, "cone exceeds exhaustive bit budget and is not pure bitwise"};
}

ProofResult verifyControlFactEquivalence(
    const Graph& graph,
    ValueId originalRoot,
    ValueId condition,
    bool condValue,
    ValueId replacementValue,
    uint32_t maxInputBits)
{
    if (!isTwoStateScalarLogic(graph, originalRoot) ||
        !isTwoStateScalarLogic(graph, condition) || graph.valueWidth(condition) != 1 ||
        !isTwoStateScalarLogic(graph, replacementValue) ||
        graph.valueWidth(originalRoot) != graph.valueWidth(replacementValue))
        return {ProofStatus::Unsupported, "control-fact operands must be compatible two-state scalars"};

    // Stop at `condition` and `replacementValue` so we prove conditional equivalence
    // symbolically over arbitrary values of `replacementValue`!
    const std::unordered_set<ValueId, ValueIdHash> stopLeaves{condition, replacementValue};
    std::vector<OperationId> postOrder;
    std::vector<ValueId> leaves;
    std::unordered_set<ValueId, ValueIdHash> visitedValues;
    std::unordered_set<ValueId, ValueIdHash> leafSet;
    if (!collectCone(graph, originalRoot, stopLeaves, postOrder, leaves, visitedValues, leafSet, 128))
        return {ProofStatus::Unsupported, "control-fact cone too large or unsupported"};
    if (leafSet.insert(condition).second) leaves.push_back(condition);
    if (leafSet.insert(replacementValue).second) leaves.push_back(replacementValue);

    constexpr uint32_t kMaxRepresentableEnumBits = 62U;
    const uint32_t safeMaxInputBits = std::min(maxInputBits, kMaxRepresentableEnumBits);

    const int32_t laneWidth = graph.valueWidth(originalRoot);
    uint64_t totalBits = 0;
    for (const auto leaf : leaves) totalBits += static_cast<uint64_t>(graph.valueWidth(leaf));

    // If multi-bit but pure bitwise/mux over `laneWidth`, reduce to 1-bit lane check!
    const bool laneMode = totalBits > safeMaxInputBits;
    if (laneMode) {
        if (leaves.size() > safeMaxInputBits ||
            !std::ranges::all_of(leaves, [&](ValueId v) {
                return graph.valueWidth(v) == laneWidth || graph.valueWidth(v) == 1;
            }) ||
            !std::ranges::all_of(postOrder, [&](OperationId opId) { return isPureBitwiseOp(graph, opId, laneWidth); }))
            return {ProofStatus::Unsupported, "control-fact cone exceeds bit budget"};
    }

    const uint64_t enumBits = laneMode ? static_cast<uint64_t>(leaves.size()) : totalBits;
    if (enumBits > kMaxRepresentableEnumBits)
        return {ProofStatus::Unsupported, "control-fact cone exceeds representable bit budget"};
    const uint64_t combinations = uint64_t{1} << enumBits;
    std::unordered_map<ValueId, slang::SVInt, ValueIdHash> env;
    std::vector<slang::SVInt> opArgs;

    for (uint64_t mask = 0; mask < combinations; ++mask) {
        env.clear();
        uint32_t shift = 0;
        for (std::size_t i = 0; i < leaves.size(); ++i) {
            const auto leaf = leaves[i];
            const auto w = graph.valueWidth(leaf);
            if (laneMode) {
                const bool bit = ((mask >> i) & 1ULL) != 0;
                slang::SVInt val(static_cast<slang::bitwidth_t>(w), bit ? 1ULL : 0ULL, graph.valueSigned(leaf));
                if (bit && w > 1) val = ~slang::SVInt(static_cast<slang::bitwidth_t>(w), 0ULL, graph.valueSigned(leaf));
                env.emplace(leaf, std::move(val));
            } else {
                const uint64_t val = (mask >> shift) & detail::indexMask(w);
                shift += static_cast<uint32_t>(w);
                env.emplace(leaf, slang::SVInt(static_cast<slang::bitwidth_t>(w), val, graph.valueSigned(leaf)));
            }
        }
        // Only check assignments satisfying the known control fact!
        if (static_cast<bool>(env.at(condition).reductionOr()) != condValue) continue;

        for (const auto opId : postOrder) {
            const auto args = graph.opOperands(opId);
            opArgs.clear();
            for (const auto arg : args) opArgs.push_back(env.at(arg));
            auto evaluated = evaluateGraphOp(graph, opId, opArgs);
            if (!evaluated) return {ProofStatus::Unsupported, "control-fact eval failed"};
            env.emplace(graph.opResults(opId).front(), std::move(*evaluated));
        }
        auto origNorm = normalizeSVInt(env.at(originalRoot), laneWidth, false);
        auto replNorm = normalizeSVInt(env.at(replacementValue), laneWidth, false);
        if (!static_cast<bool>(origNorm == replNorm))
            return {ProofStatus::Rejected, "control-fact mismatch under condition=" + std::to_string(condValue)};
    }
    return {ProofStatus::Proven, {}};
}

ProofResult verifyRangeReductionCertificate(
    const Graph& graph,
    const RangeReductionCertificate& cert)
{
    if (!cert.root || !cert.stateDecl || cert.count == 0)
        return {ProofStatus::Rejected, "invalid empty range-reduction certificate"};
    if (!isTwoStateScalarLogic(graph, cert.root) || graph.valueWidth(cert.root) != 1 || graph.valueSigned(cert.root))
        return {ProofStatus::Rejected, "range-reduction root must be unsigned 1-bit two-state logic"};
    if (graph.opKind(cert.stateDecl) != op::registerDecl)
        return {ProofStatus::Rejected, "range-reduction stateDecl must be registerDecl"};
    const auto stateType = dialect::grh::stateLogicalType(graph, cert.stateDecl);
    if (stateType.kind != ValueType::Logic || stateType.domain != LogicDomain::TwoState ||
        stateType.shape.size() != 1 || stateType.leafWidth() != 1 || stateType.isSigned)
        return {ProofStatus::Rejected, "stateDecl is not a 1D unsigned 1-bit two-state register array"};
    const auto extent = stateType.shape[0];
    if (extent <= 0 || static_cast<uint64_t>(cert.first) + static_cast<uint64_t>(cert.count) > static_cast<uint64_t>(extent))
        return {ProofStatus::Rejected, "range interval exceeds declared state extent"};

    const auto stateName = graph.symbolText(graph.operationSymbol(cert.stateDecl));
    std::vector<uint8_t> covered(cert.count, 0);
    uint32_t uniqueCovered = 0;

    std::vector<ValueId> worklist{cert.root};
    std::unordered_set<ValueId, ValueIdHash> seen;
    while (!worklist.empty()) {
        const auto cur = worklist.back();
        worklist.pop_back();
        if (!seen.insert(cur).second) continue;
        if (!isTwoStateScalarLogic(graph, cur) || graph.valueWidth(cur) != 1 || graph.valueSigned(cur))
            return {ProofStatus::Rejected, "range-reduction node is not unsigned 1-bit two-state"};
        const auto def = graph.valueDef(cur);
        if (!def)
            return {ProofStatus::Rejected, "range-reduction leaf has no defining op"};
        const auto kind = graph.opKind(def);
        if (kind == op::bitOr) {
            const auto args = graph.opOperands(def);
            if (args.size() != 2)
                return {ProofStatus::Rejected, "non-binary bitOr in range reduction"};
            worklist.push_back(args[0]);
            worklist.push_back(args[1]);
            continue;
        }
        if (kind == op::constant) {
            const auto lit = detail::scalarLogicLiteral(graph, cur, 1);
            if (!lit || lit->hasUnknown() || static_cast<bool>(lit->reductionOr()))
                return {ProofStatus::Rejected, "non-zero constant leaf in range reduction"};
            continue;
        }
        if (kind == op::registerReadArrayPort) {
            const auto regSym = readAttribute<std::string>(graph, def, "regSymbol");
            if (!regSym || *regSym != stateName)
                return {ProofStatus::Rejected, "array read targets a different state declaration"};
            const auto args = graph.opOperands(def);
            if (args.size() != 1)
                return {ProofStatus::Rejected, "multi-dimensional array read in 1D range reduction"};
            const auto idx = detail::boundedConstantIndex(graph, args[0]);
            if (!idx)
                return {ProofStatus::Rejected, "non-constant or out-of-range array read index"};
            if (*idx < cert.first || *idx >= static_cast<uint64_t>(cert.first) + cert.count)
                return {ProofStatus::Rejected, "array read index outside certified range"};
            const auto rel = static_cast<uint32_t>(*idx - cert.first);
            if (!covered[rel]) {
                covered[rel] = 1;
                ++uniqueCovered;
            }
            continue;
        }
        return {ProofStatus::Rejected, "unexpected operation inside range-reduction DAG"};
    }
    if (uniqueCovered != cert.count)
        return {ProofStatus::Rejected, "range-reduction DAG has gap(s): covered " +
                                           std::to_string(uniqueCovered) + " of " + std::to_string(cert.count)};
    return {ProofStatus::Proven, {}};
}

ProofResult verifyExclusiveDecodeCertificate(
    const Graph& graph,
    const ExclusiveDecodeCertificate& cert)
{
    if (!cert.selector || cert.comparisons.size() < 2)
        return {ProofStatus::Rejected, "exclusive-decode certificate needs selector and >= 2 comparisons"};
    if (!isTwoStateScalarLogic(graph, cert.selector) || graph.valueWidth(cert.selector) > 64)
        return {ProofStatus::Rejected, "selector must be <= 64-bit two-state scalar"};

    const auto selWidth = graph.valueWidth(cert.selector);
    const auto lowMask = detail::indexMask(selWidth);
    std::unordered_set<uint64_t> seenKeys;
    seenKeys.reserve(cert.comparisons.size());

    for (const auto cmp : cert.comparisons) {
        if (!cmp || graph.opKind(cmp) != op::eq)
            return {ProofStatus::Rejected, "exclusive-decode member is not eq"};
        const auto args = graph.opOperands(cmp);
        const auto results = graph.opResults(cmp);
        if (args.size() != 2 || results.size() != 1 || graph.valueWidth(results[0]) != 1)
            return {ProofStatus::Rejected, "malformed eq comparison"};
        ValueId litVal{};
        if (args[0] == cert.selector) litVal = args[1];
        else if (args[1] == cert.selector) litVal = args[0];
        else return {ProofStatus::Rejected, "comparison does not test the certified selector"};
        if (!isTwoStateScalarLogic(graph, litVal) || graph.valueWidth(litVal) > 64)
            return {ProofStatus::Rejected, "decode key must be <= 64-bit two-state scalar"};
        auto bits = detail::scalarLogicLiteral(graph, litVal, 64);
        if (!bits || bits->hasUnknown())
            return {ProofStatus::Rejected, "decode key is not a two-state constant"};
        const bool sign = graph.valueSigned(cert.selector) && graph.valueSigned(litVal);
        const auto cmpWidth = std::max(selWidth, graph.valueWidth(litVal));
        bits->setSigned(sign);
        auto extended = bits->resize(static_cast<slang::bitwidth_t>(cmpWidth));
        extended.setSigned(false);
        const auto raw = extended.as<uint64_t>().value();
        const auto key = raw & lowMask;
        const bool negative = sign && (key & (uint64_t{1} << (selWidth - 1)));
        const auto restored = negative ? (key | (detail::indexMask(cmpWidth) & ~lowMask)) : key;
        if (restored != raw)
            return {ProofStatus::Rejected, "constant key is unreachable for selector width/signedness"};
        if (!seenKeys.insert(key).second)
            return {ProofStatus::Rejected, "duplicate normalized decode key " + std::to_string(key)};
    }
    return {ProofStatus::Proven, {}};
}

ProofResult verifyDifferentialEquivalence(
    const Graph& before,
    const Graph& after,
    uint32_t randomVectors,
    uint64_t seed,
    uint32_t exhaustiveMaxBits)
{
    const auto beforeInputs = before.inputPorts();
    const auto afterInputs = after.inputPorts();
    const auto beforeOutputs = before.outputPorts();
    const auto afterOutputs = after.outputPorts();
    if (beforeInputs.size() != afterInputs.size() || beforeOutputs.size() != afterOutputs.size())
        return {ProofStatus::Rejected, "port count mismatch between before and after graphs"};

    std::unordered_map<std::string, ValueId> afterInputMap;
    for (const auto& port : afterInputs) afterInputMap.emplace(port.name, port.value);
    std::unordered_map<std::string, ValueId> afterOutputMap;
    for (const auto& port : afterOutputs) afterOutputMap.emplace(port.name, port.value);

    std::vector<std::tuple<std::string, ValueId, ValueId>> matchedInputs;
    uint64_t totalInputBits = 0;
    for (const auto& port : beforeInputs) {
        const auto it = afterInputMap.find(port.name);
        if (it == afterInputMap.end())
            return {ProofStatus::Rejected, "missing input port in after graph: " + port.name};
        if (!isTwoStateScalarLogic(before, port.value) || !isTwoStateScalarLogic(after, it->second))
            return {ProofStatus::Unsupported, "differential verifier requires two-state scalar ports"};
        if (before.valueWidth(port.value) != after.valueWidth(it->second) ||
            before.valueSigned(port.value) != after.valueSigned(it->second))
            return {ProofStatus::Rejected, "input port type mismatch: " + port.name};
        totalInputBits += static_cast<uint64_t>(before.valueWidth(port.value));
        matchedInputs.emplace_back(port.name, port.value, it->second);
    }

    std::vector<std::tuple<std::string, ValueId, ValueId>> matchedOutputs;
    for (const auto& port : beforeOutputs) {
        const auto it = afterOutputMap.find(port.name);
        if (it == afterOutputMap.end())
            return {ProofStatus::Rejected, "missing output port in after graph: " + port.name};
        if (!isTwoStateScalarLogic(before, port.value) || !isTwoStateScalarLogic(after, it->second))
            return {ProofStatus::Unsupported, "differential verifier requires two-state scalar ports"};
        if (before.valueWidth(port.value) != after.valueWidth(it->second))
            return {ProofStatus::Rejected, "output port width mismatch: " + port.name};
        matchedOutputs.emplace_back(port.name, port.value, it->second);
    }

    // Build topological evaluation order for each graph.
    auto topoOrder = [](const Graph& g, std::vector<OperationId>& order) -> bool {
        const auto ops = g.operations();
        std::unordered_map<OperationId, std::size_t, OperationIdHash> opIdx;
        opIdx.reserve(ops.size());
        for (std::size_t i = 0; i < ops.size(); ++i) opIdx.emplace(ops[i], i);
        std::vector<uint32_t> indeg(ops.size(), 0);
        std::vector<std::vector<std::size_t>> adj(ops.size());
        for (std::size_t i = 0; i < ops.size(); ++i) {
            if (!isPureEvaluableOp(g, ops[i])) return false;
            for (const auto arg : g.opOperands(ops[i])) {
                if (const auto def = g.valueDef(arg)) {
                    const auto src = opIdx.at(def);
                    adj[src].push_back(i);
                    ++indeg[i];
                }
            }
        }
        std::vector<std::size_t> q;
        q.reserve(ops.size());
        for (std::size_t i = 0; i < ops.size(); ++i)
            if (indeg[i] == 0) q.push_back(i);
        for (std::size_t head = 0; head < q.size(); ++head) {
            const auto u = q[head];
            order.push_back(ops[u]);
            for (const auto v : adj[u])
                if (--indeg[v] == 0) q.push_back(v);
        }
        return order.size() == ops.size();
    };

    std::vector<OperationId> beforeOrder;
    std::vector<OperationId> afterOrder;
    if (!topoOrder(before, beforeOrder) || !topoOrder(after, afterOrder))
        return {ProofStatus::Unsupported, "graph contains cyclic or non-pure operations"};

    const bool exhaustive = totalInputBits <= exhaustiveMaxBits;
    const uint64_t totalVectors = exhaustive ? (uint64_t{1} << totalInputBits) : (6ULL + randomVectors);
    uint64_t rng = seed;

    std::unordered_map<ValueId, slang::SVInt, ValueIdHash> envBefore;
    std::unordered_map<ValueId, slang::SVInt, ValueIdHash> envAfter;
    std::vector<slang::SVInt> opArgs;

    auto evalAll = [&](const Graph& g, const std::vector<OperationId>& order,
                       std::unordered_map<ValueId, slang::SVInt, ValueIdHash>& env) -> bool {
        for (const auto opId : order) {
            const auto args = g.opOperands(opId);
            opArgs.clear();
            opArgs.reserve(args.size());
            for (const auto arg : args) {
                const auto it = env.find(arg);
                if (it == env.end()) return false;
                opArgs.push_back(it->second);
            }
            auto val = evaluateGraphOp(g, opId, opArgs);
            if (!val) return false;
            env.emplace(g.opResults(opId).front(), std::move(*val));
        }
        return true;
    };

    for (uint64_t vec = 0; vec < totalVectors; ++vec) {
        envBefore.clear();
        envAfter.clear();
        uint32_t shift = 0;
        for (const auto& [name, bVal, aVal] : matchedInputs) {
            (void)name;
            const auto w = before.valueWidth(bVal);
            const auto sign = before.valueSigned(bVal);
            slang::SVInt assigned(static_cast<slang::bitwidth_t>(w), 0ULL, sign);
            if (exhaustive) {
                const uint64_t raw = (vec >> shift) & detail::indexMask(w);
                shift += static_cast<uint32_t>(w);
                assigned = slang::SVInt(static_cast<slang::bitwidth_t>(w), raw, sign);
            } else {
                assigned = makePatternSVInt(w, sign, static_cast<uint32_t>(vec), rng);
            }
            envBefore.emplace(bVal, assigned);
            envAfter.emplace(aVal, std::move(assigned));
        }
        if (!evalAll(before, beforeOrder, envBefore) || !evalAll(after, afterOrder, envAfter))
            return {ProofStatus::Unsupported, "differential evaluation failed on vector " + std::to_string(vec)};

        for (const auto& [name, bOut, aOut] : matchedOutputs) {
            const auto w = before.valueWidth(bOut);
            auto bNorm = normalizeSVInt(envBefore.at(bOut), w, false);
            auto aNorm = normalizeSVInt(envAfter.at(aOut), w, false);
            if (!static_cast<bool>(bNorm == aNorm)) {
                return {ProofStatus::Rejected,
                        "differential mismatch on output '" + name + "' at vector " + std::to_string(vec) +
                            ": before=" + bNorm.toString(slang::LiteralBase::Hex, true, w) +
                            " after=" + aNorm.toString(slang::LiteralBase::Hex, true, w)};
            }
        }
    }
    return {ProofStatus::Proven, {}};
}

namespace {

bool isTwoStateUnsignedScalarEq(const Graph& graph, ValueId v)
{
    return v &&
           graph.valueType(v) == ValueType::Logic &&
           graph.valueDomain(v) == LogicDomain::TwoState &&
           graph.valueShape(v).empty() &&
           graph.valueWidth(v) > 0 &&
           !graph.valueSigned(v);
}

bool isUnsignedBitEq(const Graph& graph, ValueId v)
{
    return isTwoStateUnsignedScalarEq(graph, v) && graph.valueWidth(v) == 1;
}

std::optional<slang::SVInt> evalConstScalarEq(const Graph& graph, ValueId v)
{
    ValueId views[16];
    std::size_t depth = 0;
    while (v && graph.valueType(v) == ValueType::Logic &&
           graph.valueDomain(v) == LogicDomain::TwoState &&
           graph.valueShape(v).empty() && graph.valueWidth(v) > 0 &&
           graph.valueWidth(v) <= 4096) {
        if (auto lit = detail::scalarLogicLiteral(graph, v, 4096)) {
            if (lit->hasUnknown()) return std::nullopt;
            while (depth) {
                lit->setSigned(graph.valueSigned(v));
                v = views[--depth];
                *lit = lit->resize(graph.valueWidth(v));
                lit->setSigned(graph.valueSigned(v));
            }
            return lit;
        }
        const auto def = graph.valueDef(v);
        if (!def || graph.opKind(def) != op::assign || depth == std::size(views) ||
            graph.opOperands(def).size() != 1)
            break;
        const ValueId src = graph.opOperands(def).front();
        if (graph.valueType(src) != ValueType::Logic || graph.valueDomain(src) != LogicDomain::TwoState ||
            !graph.valueShape(src).empty())
            break;
        const bool sameW = graph.valueWidth(src) == graph.valueWidth(v);
        const bool zext = readAttribute<bool>(graph, def, "grhsim.zeroExtend") == true &&
                          !graph.valueSigned(src) && !graph.valueSigned(v) &&
                          graph.valueWidth(src) < graph.valueWidth(v);
        if (!sameW && !zext) break;
        views[depth++] = v;
        v = src;
    }
    return std::nullopt;
}

bool flattenOrConcat1bLeaves(const Graph& graph, ValueId root, std::vector<ValueId>& leaves, uint32_t depth = 0)
{
    if (depth > 32 || !root) return false;
    const auto def = graph.valueDef(root);
    if (!def) {
        if (!isUnsignedBitEq(graph, root)) return false;
        leaves.push_back(root);
        return true;
    }
    const auto k = graph.opKind(def);
    const auto args = graph.opOperands(def);
    if (k == op::reduceOr && args.size() == 1) {
        return flattenOrConcat1bLeaves(graph, args[0], leaves, depth + 1);
    }
    if (k == op::concat) {
        for (const auto a : args) {
            if (isUnsignedBitEq(graph, a)) {
                leaves.push_back(a);
            } else if (isTwoStateUnsignedScalarEq(graph, a)) {
                if (!flattenOrConcat1bLeaves(graph, a, leaves, depth + 1)) return false;
            } else {
                return false;
            }
        }
        return true;
    }
    if (k == op::bitOr && isUnsignedBitEq(graph, root)) {
        for (const auto a : args) {
            if (!flattenOrConcat1bLeaves(graph, a, leaves, depth + 1)) return false;
        }
        return true;
    }
    if (isUnsignedBitEq(graph, root)) {
        leaves.push_back(root);
        return true;
    }
    return false;
}

void flattenAndAtoms(const Graph& graph, ValueId v, std::vector<ValueId>& atoms, uint32_t depth = 0)
{
    if (depth > 8) {
        atoms.push_back(v);
        return;
    }
    const auto def = graph.valueDef(v);
    if (def && (graph.opKind(def) == op::bitAnd || graph.opKind(def) == op::logicAnd) &&
        isUnsignedBitEq(graph, v)) {
        for (const auto a : graph.opOperands(def)) {
            if (isUnsignedBitEq(graph, a))
                flattenAndAtoms(graph, a, atoms, depth + 1);
            else {
                atoms.push_back(v);
                return;
            }
        }
        return;
    }
    atoms.push_back(v);
}

std::vector<uint32_t> canonicalAtomKey(const std::vector<ValueId>& atoms)
{
    std::vector<uint32_t> key;
    key.reserve(atoms.size());
    for (const auto a : atoms) key.push_back(a.index);
    std::sort(key.begin(), key.end());
    key.erase(std::unique(key.begin(), key.end()), key.end());
    return key;
}

} // namespace

ProofResult verifyPredicateRectangleCertificate(
    const Graph& graph,
    const PredicateRectangleCertificate& cert)
{
    if (!cert.originalRoot || !isUnsignedBitEq(graph, cert.originalRoot))
        return {ProofStatus::Rejected, "originalRoot must be an unsigned 1-bit two-state scalar"};
    if (cert.classes.empty())
        return {ProofStatus::Rejected, "predicate rectangle certificate has no classes"};

    // 1. Independently extract the original product set from originalRoot.
    std::vector<ValueId> origLeaves;
    if (!flattenOrConcat1bLeaves(graph, cert.originalRoot, origLeaves) || origLeaves.empty())
        return {ProofStatus::Unsupported, "cannot flatten originalRoot into 1-bit OR/concat terms"};

    std::vector<std::vector<uint32_t>> origTerms;
    origTerms.reserve(origLeaves.size());
    for (const auto leaf : origLeaves) {
        std::vector<ValueId> atoms;
        flattenAndAtoms(graph, leaf, atoms);
        origTerms.push_back(canonicalAtomKey(atoms));
    }
    std::sort(origTerms.begin(), origTerms.end());
    origTerms.erase(std::unique(origTerms.begin(), origTerms.end()), origTerms.end());

    // 2. Independently expand every factored class C_S x S plus residuals.
    std::vector<std::vector<uint32_t>> plannedTerms;
    for (const auto& cls : cert.classes) {
        if (cls.predicates.empty() || cls.qualifiers.empty())
            return {ProofStatus::Rejected, "empty predicate class or qualifier set"};
        for (const auto p : cls.predicates) {
            if (!isUnsignedBitEq(graph, p))
                return {ProofStatus::Rejected, "non-1b predicate in class"};
            std::vector<ValueId> pAtoms;
            flattenAndAtoms(graph, p, pAtoms);
            for (const auto& q : cls.qualifiers) {
                if (q.empty())
                    return {ProofStatus::Rejected, "empty qualifier product in class"};
                std::vector<ValueId> combined = pAtoms;
                for (const auto qa : q) {
                    if (!isUnsignedBitEq(graph, qa))
                        return {ProofStatus::Rejected, "non-1b qualifier atom in class"};
                    flattenAndAtoms(graph, qa, combined);
                }
                plannedTerms.push_back(canonicalAtomKey(combined));
            }
        }
    }
    for (const auto r : cert.residuals) {
        if (!isUnsignedBitEq(graph, r))
            return {ProofStatus::Rejected, "non-1b residual term"};
        std::vector<ValueId> rAtoms;
        flattenAndAtoms(graph, r, rAtoms);
        plannedTerms.push_back(canonicalAtomKey(rAtoms));
    }
    std::sort(plannedTerms.begin(), plannedTerms.end());
    plannedTerms.erase(std::unique(plannedTerms.begin(), plannedTerms.end()), plannedTerms.end());

    if (origTerms != plannedTerms) {
        return {ProofStatus::Rejected,
                "predicate rectangle expansion mismatch (orig=" + std::to_string(origTerms.size()) +
                " planned=" + std::to_string(plannedTerms.size()) + ")"};
    }
    return {ProofStatus::Proven, {}};
}

ProofResult verifyUnsignedIntervalCertificate(
    const Graph& graph,
    const UnsignedIntervalCertificate& cert)
{
    if (!cert.andOp || (graph.opKind(cert.andOp) != op::bitAnd && graph.opKind(cert.andOp) != op::logicAnd))
        return {ProofStatus::Rejected, "interval root must be bitAnd/logicAnd"};
    const auto args = graph.opOperands(cert.andOp);
    const auto results = graph.opResults(cert.andOp);
    if (args.size() != 2 || results.size() != 1 || !isUnsignedBitEq(graph, results.front()))
        return {ProofStatus::Rejected, "interval root must be binary 1-bit unsigned"};
    if (!cert.input || !isTwoStateUnsignedScalarEq(graph, cert.input))
        return {ProofStatus::Rejected, "interval input must be unsigned two-state scalar"};
    const int32_t w = graph.valueWidth(cert.input);
    if (w <= 0 || w > 64 || w != cert.width)
        return {ProofStatus::Unsupported, "interval width unsupported or mismatch"};

    // Extract lower bound (x >= L) and upper bound (x < H) from the two operands in either order.
    auto parseBound = [&](ValueId pred, bool& isLower, slang::SVInt& bound) -> bool {
        const auto def = graph.valueDef(pred);
        if (!def) return false;
        const auto k = graph.opKind(def);
        const auto cArgs = graph.opOperands(def);
        if (cArgs.size() != 2) return false;
        if (!isTwoStateUnsignedScalarEq(graph, cArgs[0]) || !isTwoStateUnsignedScalarEq(graph, cArgs[1]))
            return false;
        if (graph.valueWidth(cArgs[0]) != w || graph.valueWidth(cArgs[1]) != w)
            return false;
        if (k == op::ge && cArgs[0] == cert.input) {
            if (auto lit = evalConstScalarEq(graph, cArgs[1]); lit && lit->getBitWidth() == static_cast<uint32_t>(w)) {
                isLower = true; bound = *lit; return true;
            }
        } else if (k == op::le && cArgs[1] == cert.input) {
            if (auto lit = evalConstScalarEq(graph, cArgs[0]); lit && lit->getBitWidth() == static_cast<uint32_t>(w)) {
                isLower = true; bound = *lit; return true;
            }
        } else if (k == op::lt && cArgs[0] == cert.input) {
            if (auto lit = evalConstScalarEq(graph, cArgs[1]); lit && lit->getBitWidth() == static_cast<uint32_t>(w)) {
                isLower = false; bound = *lit; return true;
            }
        } else if (k == op::gt && cArgs[1] == cert.input) {
            if (auto lit = evalConstScalarEq(graph, cArgs[0]); lit && lit->getBitWidth() == static_cast<uint32_t>(w)) {
                isLower = false; bound = *lit; return true;
            }
        }
        return false;
    };

    bool isLow0 = false, isLow1 = false;
    slang::SVInt b0(1, 0, false), b1(1, 0, false);
    if (!parseBound(args[0], isLow0, b0) || !parseBound(args[1], isLow1, b1) || isLow0 == isLow1)
        return {ProofStatus::Rejected, "operands do not form matching unsigned [L, H) bounds on input"};

    const slang::SVInt& lo = isLow0 ? b0 : b1;
    const slang::SVInt& hi = isLow0 ? b1 : b0;
    const uint64_t loU = lo.as<uint64_t>().value();
    const uint64_t hiU = hi.as<uint64_t>().value();
    const uint64_t certLoU = cert.lower.as<uint64_t>().value();
    const uint64_t certHiU = cert.upper.as<uint64_t>().value();
    if (loU != certLoU || hiU != certHiU)
        return {ProofStatus::Rejected, "certificate bounds mismatch graph literals"};
    if (loU >= hiU)
        return {ProofStatus::Rejected, "non-positive interval"};
    if (cert.unitWidth && (loU + 1ULL != hiU))
        return {ProofStatus::Rejected, "unit-width certificate requires upper == lower + 1"};
    return {ProofStatus::Proven, {}};
}

ProofResult proveMustBeNonzero(
    const Graph& graph,
    ValueId value,
    uint32_t maxDepth)
{
    if (!value || graph.valueType(value) != ValueType::Logic ||
        graph.valueDomain(value) != LogicDomain::TwoState || !graph.valueShape(value).empty())
        return {ProofStatus::Unsupported, "not a two-state scalar"};
    const int32_t w = graph.valueWidth(value);
    if (w <= 0 || w > 4096)
        return {ProofStatus::Unsupported, "unsupported width"};

    if (const auto lit = evalConstScalarEq(graph, value)) {
        if (!lit->hasUnknown() && static_cast<bool>(lit->reductionOr()))
            return {ProofStatus::Proven, {}};
        return {ProofStatus::Rejected, "constant is zero"};
    }
    if (maxDepth == 0)
        return {ProofStatus::Unsupported, "depth limit reached"};

    const auto def = graph.valueDef(value);
    if (!def)
        return {ProofStatus::Unsupported, "opaque input value"};

    const auto k = graph.opKind(def);
    const auto args = graph.opOperands(def);
    if (k == op::assign && args.size() == 1) {
        const auto src = args[0];
        if (graph.valueType(src) == ValueType::Logic && graph.valueDomain(src) == LogicDomain::TwoState &&
            graph.valueShape(src).empty() && graph.valueWidth(src) <= w) {
            return proveMustBeNonzero(graph, src, maxDepth - 1);
        }
    } else if (k == op::bitOr && args.size() == 2) {
        if (proveMustBeNonzero(graph, args[0], maxDepth - 1).proven() ||
            proveMustBeNonzero(graph, args[1], maxDepth - 1).proven())
            return {ProofStatus::Proven, {}};
    } else if (k == op::mux && args.size() == 3) {
        if (proveMustBeNonzero(graph, args[1], maxDepth - 1).proven() &&
            proveMustBeNonzero(graph, args[2], maxDepth - 1).proven())
            return {ProofStatus::Proven, {}};
    } else if (k == op::concat) {
        for (const auto a : args) {
            if (proveMustBeNonzero(graph, a, maxDepth - 1).proven())
                return {ProofStatus::Proven, {}};
        }
    } else if (k == op::shl && args.size() == 2) {
        // Sound conservative shift proof: lhs is a nonzero literal with lowest set bit `lsb`,
        // rhs is unsigned two-state scalar of width `sw <= 12`, and `lsb + (2^sw - 1) < w`.
        const auto rhs = args[1];
        if (isTwoStateUnsignedScalarEq(graph, rhs)) {
            const int32_t sw = graph.valueWidth(rhs);
            if (sw > 0 && sw <= 12) {
                const uint64_t maxShift = (uint64_t{1} << sw) - 1ULL;
                if (const auto lhsLit = evalConstScalarEq(graph, args[0]);
                    lhsLit && !lhsLit->hasUnknown() && static_cast<bool>(lhsLit->reductionOr())) {
                    uint32_t lsb = lhsLit->getBitWidth();
                    for (uint32_t bit = 0; bit < lhsLit->getBitWidth(); ++bit) {
                        if (static_cast<bool>((*lhsLit)[static_cast<int32_t>(bit)])) {
                            lsb = bit;
                            break;
                        }
                    }
                    if (static_cast<uint64_t>(lsb) + maxShift < static_cast<uint64_t>(w))
                        return {ProofStatus::Proven, {}};
                }
            }
        }
    }
    return {ProofStatus::Unsupported, "cannot prove nonzero"};
}

namespace {

ValueId stripEqualWidthAssignEq(const Graph& graph, ValueId v, uint32_t maxDepth = 8)
{
    for (uint32_t d = 0; d < maxDepth && v; ++d) {
        const auto def = graph.valueDef(v);
        if (!def || graph.opKind(def) != op::assign) break;
        const auto args = graph.opOperands(def);
        if (args.size() != 1 || graph.valueWidth(args[0]) != graph.valueWidth(v)) break;
        v = args[0];
    }
    return v;
}

bool proveZeroWhenGuardFalseEq(const Graph& graph, ValueId value, ValueId guard,
                               bool guardInvert, uint32_t depth)
{
    if (!value || !isTwoStateScalarLogic(graph, value)) return false;
    if (const auto lit = evalConstScalarEq(graph, value);
        lit && !lit->hasUnknown() && !static_cast<bool>(lit->reductionOr()))
        return true;
    if (!guardInvert && value == guard && graph.valueWidth(value) == 1 && !graph.valueSigned(value))
        return true;
    if (depth == 0) return false;
    const auto def = graph.valueDef(value);
    if (!def) return false;
    const auto k = graph.opKind(def);
    const auto args = graph.opOperands(def);
    if (k == op::assign && args.size() == 1) {
        return proveZeroWhenGuardFalseEq(graph, args[0], guard, guardInvert, depth - 1);
    }
    if (k == op::concat && !args.empty() && args.size() <= 64) {
        for (const auto a : args) {
            if (!proveZeroWhenGuardFalseEq(graph, a, guard, guardInvert, depth - 1))
                return false;
        }
        return true;
    }
    if (k == op::replicate && args.size() == 1) {
        return proveZeroWhenGuardFalseEq(graph, args[0], guard, guardInvert, depth - 1);
    }
    if (k == op::mux && args.size() == 3) {
        if (args[0] == guard) {
            // When guard is inactive (`0` if !guardInvert, `1` if guardInvert),
            // the inactive branch must evaluate to zero.
            const ValueId inactiveArm = guardInvert ? args[1] : args[2];
            return proveZeroWhenGuardFalseEq(graph, inactiveArm, guard, guardInvert, depth - 1);
        }
        return proveZeroWhenGuardFalseEq(graph, args[1], guard, guardInvert, depth - 1) &&
               proveZeroWhenGuardFalseEq(graph, args[2], guard, guardInvert, depth - 1);
    }
    if ((k == op::bitAnd || k == op::logicAnd) && args.size() == 2) {
        return proveZeroWhenGuardFalseEq(graph, args[0], guard, guardInvert, depth - 1) ||
               proveZeroWhenGuardFalseEq(graph, args[1], guard, guardInvert, depth - 1);
    }
    if ((k == op::bitOr || k == op::logicOr || k == op::bitXor || k == op::add || k == op::sub) &&
        args.size() == 2) {
        return proveZeroWhenGuardFalseEq(graph, args[0], guard, guardInvert, depth - 1) &&
               proveZeroWhenGuardFalseEq(graph, args[1], guard, guardInvert, depth - 1);
    }
    if ((k == op::shl || k == op::lShr || k == op::aShr) && args.size() == 2) {
        return proveZeroWhenGuardFalseEq(graph, args[0], guard, guardInvert, depth - 1);
    }
    if (k == op::sliceStatic && args.size() == 1) {
        return proveZeroWhenGuardFalseEq(graph, args[0], guard, guardInvert, depth - 1);
    }
    if ((k == op::bitNot || k == op::logicNot) && args.size() == 1 &&
        graph.valueWidth(value) == 1 && !graph.valueSigned(value)) {
        if (guardInvert && args[0] == guard) return true;
    }
    if (k == op::reduceOr && args.size() == 1) {
        return proveZeroWhenGuardFalseEq(graph, args[0], guard, guardInvert, depth - 1);
    }
    return false;
}

} // namespace

ProofResult verifyHoldCertificate(
    const Graph& graph,
    const HoldCertificate& cert,
    const std::unordered_map<std::string, uint32_t>* writerCountByReg)
{
    if (!cert.writer || graph.opKind(cert.writer) != sim::op::registerWritePort)
        return {ProofStatus::Rejected, "hold certificate requires registerWritePort"};
    const auto wArgs = graph.opOperands(cert.writer);
    if (wArgs.size() != 3)
        return {ProofStatus::Rejected, "registerWritePort must have 3 operands"};
    if (wArgs[2] != cert.data)
        return {ProofStatus::Rejected, "certificate data does not match writer data operand"};
    if (!isTwoStateScalarLogic(graph, cert.data))
        return {ProofStatus::Unsupported, "writer data is not two-state scalar logic"};

    const auto regSym = readAttribute<std::string>(graph, cert.writer, "regSymbol");
    if (!regSym || regSym->empty())
        return {ProofStatus::Rejected, "writer missing regSymbol"};

    // Verify single-writer safety on regSymbol (protects multi-writer keepOldValue hazard).
    std::size_t writerCount = 0;
    if (writerCountByReg) {
        const auto it = writerCountByReg->find(*regSym);
        writerCount = it == writerCountByReg->end() ? 0 : it->second;
    } else {
        for (const auto opId : graph.operations()) {
            if (!sim::isWriter(graph.opKind(opId))) continue;
            if (const auto s = readAttribute<std::string>(graph, opId, "regSymbol"); s && *s == *regSym) {
                ++writerCount;
                if (writerCount > 1)
                    return {ProofStatus::Rejected, "multiple writers target regSymbol"};
            }
        }
    }
    if (writerCount != 1)
        return {ProofStatus::Rejected, writerCount > 1 ? "multiple writers target regSymbol"
                                                       : "writer not found for regSymbol"};

    const auto readDef = graph.valueDef(cert.stateRead);
    if (!readDef || graph.opKind(readDef) != op::registerReadPort)
        return {ProofStatus::Rejected, "stateRead is not a registerReadPort"};
    const auto readReg = readAttribute<std::string>(graph, readDef, "regSymbol");
    if (!readReg || *readReg != *regSym)
        return {ProofStatus::Rejected, "stateRead regSymbol mismatch"};
    if (!graph.sameValueType(cert.stateRead, cert.data))
        return {ProofStatus::Rejected, "stateRead logical type differs from writer data"};

    if (cert.overrides.size() != cert.overrideInvert.size() || cert.overrides.size() > 4)
        return {ProofStatus::Rejected, "invalid overrides chain"};

    ValueId cur = cert.data;
    for (std::size_t i = 0; i < cert.overrides.size(); ++i) {
        cur = stripEqualWidthAssignEq(graph, cur);
        const auto mDef = graph.valueDef(cur);
        if (!mDef || graph.opKind(mDef) != op::mux)
            return {ProofStatus::Rejected, "override chain broken before mux"};
        const auto mArgs = graph.opOperands(mDef);
        if (mArgs.size() != 3 || mArgs[0] != cert.overrides[i])
            return {ProofStatus::Rejected, "override selector mismatch"};
        if (!isTwoStateUnsignedScalarEq(graph, mArgs[0]) || graph.valueWidth(mArgs[0]) != 1)
            return {ProofStatus::Rejected, "override selector is not 1-bit unsigned two-state"};
        if (!graph.sameValueType(cur, mArgs[1]) || !graph.sameValueType(cur, mArgs[2]))
            return {ProofStatus::Rejected, "mux arm type mismatch"};
        cur = cert.overrideInvert[i] ? mArgs[1] : mArgs[2];
    }

    cur = stripEqualWidthAssignEq(graph, cur);
    if (cert.deltaOpKind == op::mux) {
        if (cert.overrides.empty())
            return {ProofStatus::Rejected, "H1 hold requires at least one override mux"};
        if (cur != cert.stateRead)
            return {ProofStatus::Rejected, "H1 fallthrough leaf does not equal stateRead"};
        return {ProofStatus::Proven, {}};
    }

    if (cert.deltaOpKind != op::add && cert.deltaOpKind != op::sub &&
        cert.deltaOpKind != op::bitOr && cert.deltaOpKind != op::bitXor)
        return {ProofStatus::Unsupported, "unsupported H2/H3 delta op kind"};

    const auto dDef = graph.valueDef(cur);
    if (!dDef || graph.opKind(dDef) != cert.deltaOpKind)
        return {ProofStatus::Rejected, "H2/H3 leaf op kind mismatch"};
    const auto dArgs = graph.opOperands(dDef);
    if (dArgs.size() != 2)
        return {ProofStatus::Rejected, "H2/H3 leaf must be binary"};
    const ValueId lhs = stripEqualWidthAssignEq(graph, dArgs[0]);
    const ValueId rhs = stripEqualWidthAssignEq(graph, dArgs[1]);
    bool okOperands = false;
    if (lhs == cert.stateRead && dArgs[1] == cert.delta) {
        okOperands = true;
    } else if (cert.deltaOpKind != op::sub && rhs == cert.stateRead && dArgs[0] == cert.delta) {
        okOperands = true;
    }
    if (!okOperands)
        return {ProofStatus::Rejected, "H2/H3 leaf operands do not match (stateRead, delta)"};
    if (!isTwoStateScalarLogic(graph, cert.delta) ||
        graph.valueWidth(cert.delta) > graph.valueWidth(cert.data))
        return {ProofStatus::Rejected, "H2/H3 delta width exceeds state width"};
    if (graph.valueSigned(cert.stateRead) != graph.valueSigned(cert.data))
        return {ProofStatus::Rejected, "signedness mismatch on stateRead"};

    if (proveMustBeNonzero(graph, cert.delta).proven())
        return {ProofStatus::Rejected, "delta is proven always nonzero"};
    if (!cert.deltaActive || !isTwoStateUnsignedScalarEq(graph, cert.deltaActive) ||
        graph.valueWidth(cert.deltaActive) != 1)
        return {ProofStatus::Rejected, "deltaActive is not a 1-bit unsigned two-state scalar"};
    if (!proveZeroWhenGuardFalseEq(graph, cert.delta, cert.deltaActive, cert.deltaActiveInvert, 6))
        return {ProofStatus::Rejected, "failed to prove delta == 0 when deltaActive is inactive"};

    return {ProofStatus::Proven, {}};
}

} // namespace wolvrix::lib::transform::simplify
