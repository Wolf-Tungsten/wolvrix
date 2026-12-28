#include "transform/grhsim-simplify/simplify.hpp"

#include "../scalar-logic.hpp"
#include "core/attributes.hpp"
#include "core/detail/firrtl_provenance.hpp"
#include "core/op_definition.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim-partition/decode.hpp"
#include "transform/grhsim-simplify/equivalence.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <optional>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace wolvrix::lib::transform::simplify {
namespace {
using namespace core;
namespace op = dialect::grh::op;
namespace sim = dialect::grhsim;

constexpr int32_t kMaxAssemblyWidth = 4096;
constexpr std::size_t kMaxExploredFields = 64;
constexpr std::size_t kMaxFragments = 8;
constexpr uint32_t kMaxWalkerDepth = 32;

template <typename Id>
std::size_t idCap(std::span<const Id> ids)
{
    return ids.empty() ? 1 : static_cast<std::size_t>(ids.back().index) + 1;
}

bool isScalarTwoState(const Graph& graph, ValueId value)
{
    return value &&
           graph.valueType(value) == ValueType::Logic &&
           graph.valueDomain(value) == LogicDomain::TwoState &&
           graph.valueShape(value).empty() &&
           graph.valueWidth(value) > 0 &&
           graph.valueWidth(value) <= kMaxAssemblyWidth;
}

bool isEqualWidthAssign(const Graph& graph, OperationId operation)
{
    if (!operation || graph.opKind(operation) != op::assign) return false;
    const auto args = graph.opOperands(operation);
    const auto results = graph.opResults(operation);
    if (args.size() != 1 || results.size() != 1) return false;
    return isScalarTwoState(graph, args[0]) && isScalarTwoState(graph, results[0]) &&
           graph.valueWidth(args[0]) == graph.valueWidth(results[0]);
}

bool isUnsignedZeroExtend(const Graph& graph, OperationId operation)
{
    if (!operation || graph.opKind(operation) != op::assign) return false;
    if (readAttribute<bool>(graph, operation, "grhsim.zeroExtend") != true) return false;
    const auto args = graph.opOperands(operation);
    const auto results = graph.opResults(operation);
    if (args.size() != 1 || results.size() != 1) return false;
    return isScalarTwoState(graph, args[0]) && isScalarTwoState(graph, results[0]) &&
           !graph.valueSigned(args[0]) && !graph.valueSigned(results[0]) &&
           graph.valueWidth(args[0]) < graph.valueWidth(results[0]);
}

std::vector<uint8_t> collectProtectedValues(const Graph& graph, std::size_t threads, bool keepDeclared)
{
    const auto values = graph.values();
    std::vector<uint8_t> prot(idCap(values), 0);
    parallelFor(values.size(), threads, [&](std::size_t i) {
        const auto v = values[i];
        const auto def = graph.valueDef(v);
        prot[v.index] = graph.valueIsInput(v) || graph.valueIsOutput(v) || graph.valueIsInout(v) ||
            (keepDeclared && (graph.isDeclaredSymbol(graph.valueSymbol(v)) ||
                              (def && graph.isDeclaredSymbol(graph.operationSymbol(def)))));
    });
    for (const auto v : externalPortValues(graph))
        if (v.index < prot.size()) prot[v.index] = 1;
    const auto origOps = graph.operations();
    const std::vector<OperationId> ops(origOps.begin(), origOps.end());
    for (const auto opId : ops) {
        const auto kind = graph.opKind(opId);
        if (kind == fixedPoint || kind == sim::op::edgeDetect) {
            for (const auto v : graph.opOperands(opId))
                if (v.index < prot.size()) prot[v.index] = 1;
        }
    }
    return prot;
}

std::vector<OperationId> topologicalOrder(const Graph& graph)
{
    const auto ops = graph.operations();
    std::vector<uint32_t> pending(idCap(ops), 0);
    for (const auto opId : ops) {
        uint32_t count = 0;
        for (const auto arg : graph.opOperands(opId))
            if (graph.valueDef(arg)) ++count;
        pending[opId.index] = count;
    }
    std::vector<OperationId> order;
    order.reserve(ops.size());
    for (const auto opId : ops)
        if (pending[opId.index] == 0) order.push_back(opId);
    for (std::size_t i = 0; i < order.size(); ++i) {
        for (const auto res : graph.opResults(order[i])) {
            for (const auto& user : graph.valueUsers(res)) {
                if (--pending[user.operation.index] == 0)
                    order.push_back(user.operation);
            }
        }
    }
    if (order.size() != ops.size())
        throw std::runtime_error("Stage-one assembly rewrite requires an acyclic outer graph");
    return order;
}

struct SliceFragment {
    enum class Kind : uint8_t { Slice, Zero };
    Kind kind = Kind::Slice;
    ValueId source{};
    int64_t low = 0;
    int32_t width = 0;
};

struct WalkerState {
    std::size_t explored = 0;
    bool bypassedWide = false;
    bool bypassedAny = false;
    std::vector<SliceFragment> fragments; // LSB-first order
};

void appendFragment(std::vector<SliceFragment>& fragments, const SliceFragment& frag)
{
    if (frag.width <= 0) return;
    if (!fragments.empty()) {
        auto& prev = fragments.back();
        if (prev.kind == SliceFragment::Kind::Zero && frag.kind == SliceFragment::Kind::Zero) {
            prev.width += frag.width;
            return;
        }
        if (prev.kind == SliceFragment::Kind::Slice && frag.kind == SliceFragment::Kind::Slice &&
            prev.source == frag.source && prev.low + prev.width == frag.low) {
            prev.width += frag.width;
            return;
        }
    }
    fragments.push_back(frag);
}

bool semanticAttr(std::string_view key)
{
    return key != sourceAttr && key != regionAttr && !core::detail::isFirrtlProvenanceKey(key);
}

bool hasSemanticAttrs(const Graph& graph, OperationId opId)
{
    for (const auto attr : graph.opAttrRange(opId))
        if (semanticAttr(attr.key())) return true;
    return false;
}

bool hasExtraSliceAttrs(const Graph& graph, OperationId opId)
{
    for (const auto attr : graph.opAttrRange(opId)) {
        const auto k = attr.key();
        if (semanticAttr(k) && k != "sliceStart" && k != "sliceEnd") return true;
    }
    return false;
}

std::optional<slang::SVInt> getAssemblyLiteral(const Graph& graph, ValueId value)
{
    ValueId views[16];
    std::size_t depth = 0;
    while (value && isScalarTwoState(graph, value)) {
        if (auto bits = detail::scalarLogicLiteral(graph, value, kMaxAssemblyWidth)) {
            if (bits->hasUnknown()) return {};
            while (depth) {
                bits->setSigned(graph.valueSigned(value));
                value = views[--depth];
                *bits = bits->resize(graph.valueWidth(value));
                bits->setSigned(graph.valueSigned(value));
            }
            return bits;
        }
        const auto def = graph.valueDef(value);
        if (!def || depth == std::size(views) || graph.opOperands(def).size() != 1)
            break;
        const auto dk = graph.opKind(def);
        if (dk == op::sliceStatic) {
            const ValueId src = graph.opOperands(def).front();
            const auto lo = readAttribute<int64_t>(graph, def, "sliceStart");
            const auto hi = readAttribute<int64_t>(graph, def, "sliceEnd");
            if (!isScalarTwoState(graph, src) || !lo || !hi || *lo < 0 ||
                *hi != *lo + graph.valueWidth(value) - 1 || *hi >= graph.valueWidth(src))
                break;
            if (auto base = detail::scalarLogicLiteral(graph, src, kMaxAssemblyWidth);
                base && !base->hasUnknown()) {
                auto sub = base->slice(static_cast<int32_t>(*hi), static_cast<int32_t>(*lo));
                sub.setSigned(graph.valueSigned(value));
                while (depth) {
                    sub.setSigned(graph.valueSigned(value));
                    value = views[--depth];
                    sub = sub.resize(graph.valueWidth(value));
                    sub.setSigned(graph.valueSigned(value));
                }
                return sub;
            }
            break;
        }
        if (dk != op::assign) break;
        const ValueId src = graph.opOperands(def).front();
        if (!isScalarTwoState(graph, src)) break;
        const bool sameW = (graph.valueWidth(src) == graph.valueWidth(value));
        const bool isZExt = isUnsignedZeroExtend(graph, def);
        if (!sameW && !isZExt) break;
        views[depth++] = value;
        value = src;
    }
    return {};
}

// Fast zero-check over a bit range `[low, low + width)` without allocating fragments.
bool isSliceKnownZero(const Graph& graph, ValueId value, int64_t low, int32_t width,
                      uint32_t depth, std::size_t& budget)
{
    if (width <= 0 || low < 0 || !isScalarTwoState(graph, value) || low + width > graph.valueWidth(value))
        return false;
    if (depth >= kMaxWalkerDepth || budget == 0) return false;
    --budget;
    const auto def = graph.valueDef(value);
    if (!def) return false;
    const auto kind = graph.opKind(def);
    if (sim::isWordOperation(kind)) return false;
    const auto args = graph.opOperands(def);
    if (kind == op::constant) {
        const auto lit = detail::scalarLogicLiteral(graph, value, kMaxAssemblyWidth);
        if (!lit || lit->hasUnknown()) return false;
        const auto sub = lit->slice(static_cast<int32_t>(low + width - 1), static_cast<int32_t>(low));
        return !static_cast<bool>(sub.reductionOr());
    }
    if (isEqualWidthAssign(graph, def))
        return isSliceKnownZero(graph, args[0], low, width, depth + 1, budget);
    if (isUnsignedZeroExtend(graph, def)) {
        const int64_t srcW = graph.valueWidth(args[0]);
        if (low >= srcW) return true;
        const auto lowPart = static_cast<int32_t>(std::min<int64_t>(width, srcW - low));
        return isSliceKnownZero(graph, args[0], low, lowPart, depth + 1, budget);
    }
    if (kind == op::sliceStatic && args.size() == 1) {
        const auto innerLow = readAttribute<int64_t>(graph, def, "sliceStart");
        const auto innerEnd = readAttribute<int64_t>(graph, def, "sliceEnd");
        if (innerLow && innerEnd && *innerLow >= 0 && *innerEnd == *innerLow + graph.valueWidth(value) - 1 &&
            isScalarTwoState(graph, args[0]) && *innerLow + graph.valueWidth(value) <= graph.valueWidth(args[0]))
            return isSliceKnownZero(graph, args[0], *innerLow + low, width, depth + 1, budget);
        return false;
    }
    if (kind == op::concat && !args.empty() && args.size() <= kMaxExploredFields) {
        int64_t fieldOffset = 0;
        const int64_t reqEnd = low + width;
        for (auto it = args.rbegin(); it != args.rend(); ++it) {
            if (!isScalarTwoState(graph, *it)) return false;
            const int64_t fw = graph.valueWidth(*it);
            const int64_t fieldEnd = fieldOffset + fw;
            const int64_t ovLow = std::max(low, fieldOffset);
            const int64_t ovHigh = std::min(reqEnd, fieldEnd);
            if (ovLow < ovHigh) {
                if (!isSliceKnownZero(graph, *it, ovLow - fieldOffset,
                                      static_cast<int32_t>(ovHigh - ovLow), depth + 1, budget))
                    return false;
            }
            fieldOffset = fieldEnd;
            if (fieldOffset >= reqEnd) break;
        }
        return fieldOffset >= reqEnd;
    }
    if (kind == op::shl && args.size() == 2 &&
        isScalarTwoState(graph, args[0]) && isScalarTwoState(graph, args[1]) &&
        !graph.valueSigned(args[1])) {
        if (const auto shiftLit = detail::scalarLogicLiteral(graph, args[1], kMaxAssemblyWidth);
            shiftLit && !shiftLit->hasUnknown()) {
            const int64_t lhsW = graph.valueWidth(args[0]);
            const int64_t opW = std::max<int64_t>(lhsW, graph.valueWidth(value));
            if (shiftLit->getActiveBits() > 64) return true;
            const uint64_t k = shiftLit->as<uint64_t>().value();
            const int64_t reqEnd = low + width;
            if (k >= static_cast<uint64_t>(opW) || static_cast<uint64_t>(reqEnd) <= k ||
                static_cast<uint64_t>(low) >= k + static_cast<uint64_t>(lhsW))
                return true;
            const int64_t ovLow = std::max<int64_t>(low, static_cast<int64_t>(k));
            const int64_t ovHigh = std::min<int64_t>(reqEnd, static_cast<int64_t>(k) + lhsW);
            if (ovLow >= ovHigh) return true;
            return isSliceKnownZero(graph, args[0], ovLow - static_cast<int64_t>(k),
                                    static_cast<int32_t>(ovHigh - ovLow), depth + 1, budget);
        }
    }
    if (kind == op::bitOr && args.size() == 2 &&
        isScalarTwoState(graph, args[0]) && isScalarTwoState(graph, args[1]) &&
        graph.valueWidth(args[0]) == graph.valueWidth(value) &&
        graph.valueWidth(args[1]) == graph.valueWidth(value)) {
        return isSliceKnownZero(graph, args[0], low, width, depth + 1, budget) &&
               isSliceKnownZero(graph, args[1], low, width, depth + 1, budget);
    }
    return false;
}

bool walkSliceDemand(
    const Graph& graph,
    ValueId value,
    int64_t low,
    int32_t width,
    uint32_t depth,
    WalkerState& state)
{
    if (width <= 0 || low < 0 || !isScalarTwoState(graph, value) || low + width > graph.valueWidth(value))
        return false;
    if (state.explored >= kMaxExploredFields || state.fragments.size() > kMaxFragments)
        return false;
    ++state.explored;

    const auto def = graph.valueDef(value);
    if (!def || depth >= kMaxWalkerDepth) {
        appendFragment(state.fragments, {SliceFragment::Kind::Slice, value, low, width});
        return true;
    }

    const auto kind = graph.opKind(def);
    if (sim::isWordOperation(kind)) {
        appendFragment(state.fragments, {SliceFragment::Kind::Slice, value, low, width});
        return true;
    }
    const auto args = graph.opOperands(def);
    const bool isWideSrc = graph.valueWidth(value) > 64;

    if (kind == op::constant) {
        if (const auto lit = detail::scalarLogicLiteral(graph, value, kMaxAssemblyWidth);
            lit && !lit->hasUnknown()) {
            const auto sliced = lit->slice(static_cast<int32_t>(low + width - 1), static_cast<int32_t>(low));
            if (!static_cast<bool>(sliced.reductionOr())) {
                state.bypassedAny = true;
                state.bypassedWide |= isWideSrc;
                appendFragment(state.fragments, {SliceFragment::Kind::Zero, {}, 0, width});
                return true;
            }
        }
        appendFragment(state.fragments, {SliceFragment::Kind::Slice, value, low, width});
        return true;
    }

    if (isEqualWidthAssign(graph, def)) {
        state.bypassedAny = true;
        state.bypassedWide |= isWideSrc;
        return walkSliceDemand(graph, args[0], low, width, depth + 1, state);
    }

    if (isUnsignedZeroExtend(graph, def)) {
        const int64_t srcWidth = graph.valueWidth(args[0]);
        state.bypassedAny = true;
        state.bypassedWide |= isWideSrc;
        if (low >= srcWidth) {
            appendFragment(state.fragments, {SliceFragment::Kind::Zero, {}, 0, width});
            return true;
        }
        if (low + width <= srcWidth) {
            return walkSliceDemand(graph, args[0], low, width, depth + 1, state);
        }
        // Spans source top and zero-extension padding: low part first (LSB-first), then high zeros.
        const auto lowPart = static_cast<int32_t>(srcWidth - low);
        const auto zeroPart = width - lowPart;
        if (!walkSliceDemand(graph, args[0], low, lowPart, depth + 1, state)) return false;
        appendFragment(state.fragments, {SliceFragment::Kind::Zero, {}, 0, zeroPart});
        return true;
    }

    if (kind == op::sliceStatic && args.size() == 1) {
        const auto innerLow = readAttribute<int64_t>(graph, def, "sliceStart");
        const auto innerEnd = readAttribute<int64_t>(graph, def, "sliceEnd");
        if (innerLow && innerEnd && *innerLow >= 0 && *innerEnd == *innerLow + graph.valueWidth(value) - 1 &&
            isScalarTwoState(graph, args[0]) && *innerLow + graph.valueWidth(value) <= graph.valueWidth(args[0])) {
            state.bypassedAny = true;
            state.bypassedWide |= graph.valueWidth(args[0]) > 64;
            return walkSliceDemand(graph, args[0], *innerLow + low, width, depth + 1, state);
        }
    }

    if (kind == op::concat && !args.empty() && args.size() <= kMaxExploredFields) {
        bool allScalar = true;
        int64_t totalWidth = 0;
        for (const auto field : args) {
            if (!isScalarTwoState(graph, field)) {
                allScalar = false;
                break;
            }
            totalWidth += graph.valueWidth(field);
        }
        if (allScalar && totalWidth == graph.valueWidth(value)) {
            state.bypassedAny = true;
            state.bypassedWide |= isWideSrc;
            int64_t fieldOffset = 0;
            const int64_t reqEnd = low + width;
            // Walk LSB-first (reverse concat order).
            for (auto it = args.rbegin(); it != args.rend(); ++it) {
                const int64_t fw = graph.valueWidth(*it);
                const int64_t fieldEnd = fieldOffset + fw;
                const int64_t ovLow = std::max(low, fieldOffset);
                const int64_t ovHigh = std::min(reqEnd, fieldEnd);
                if (ovLow < ovHigh) {
                    if (!walkSliceDemand(graph, *it, ovLow - fieldOffset, static_cast<int32_t>(ovHigh - ovLow),
                                         depth + 1, state))
                        return false;
                }
                fieldOffset = fieldEnd;
                if (fieldOffset >= reqEnd) break;
            }
            return state.fragments.size() <= kMaxFragments;
        }
    }

    // Constant-amount left shift bypass: shl(x, K)[lo + width - 1 : lo]
    // maps directly to shifted zeros + slice(x, ...) (certified by verifyBitOriginPlan!).
    if (kind == op::shl && args.size() == 2 &&
        isScalarTwoState(graph, args[0]) && isScalarTwoState(graph, args[1]) &&
        !graph.valueSigned(args[1])) {
        if (const auto shiftLit = detail::scalarLogicLiteral(graph, args[1], kMaxAssemblyWidth);
            shiftLit && !shiftLit->hasUnknown()) {
            const int64_t lhsW = graph.valueWidth(args[0]);
            const int64_t opW = std::max<int64_t>(lhsW, graph.valueWidth(value));
            const int64_t reqEnd = low + width;
            state.bypassedAny = true;
            state.bypassedWide |= isWideSrc;
            if (shiftLit->getActiveBits() > 64 ||
                shiftLit->as<uint64_t>().value() >= static_cast<uint64_t>(opW)) {
                appendFragment(state.fragments, {SliceFragment::Kind::Zero, {}, 0, width});
                return true;
            }
            const uint64_t k = shiftLit->as<uint64_t>().value();
            if (static_cast<uint64_t>(reqEnd) <= k ||
                static_cast<uint64_t>(low) >= k + static_cast<uint64_t>(lhsW)) {
                appendFragment(state.fragments, {SliceFragment::Kind::Zero, {}, 0, width});
                return true;
            }
            const int64_t kSigned = static_cast<int64_t>(k);
            if (low < kSigned) {
                const int32_t zLow = static_cast<int32_t>(std::min<int64_t>(reqEnd, kSigned) - low);
                appendFragment(state.fragments, {SliceFragment::Kind::Zero, {}, 0, zLow});
            }
            const int64_t ovLow = std::max<int64_t>(low, kSigned);
            const int64_t ovHigh = std::min<int64_t>(reqEnd, kSigned + lhsW);
            if (ovLow < ovHigh) {
                if (!walkSliceDemand(graph, args[0], ovLow - kSigned,
                                     static_cast<int32_t>(ovHigh - ovLow), depth + 1, state))
                    return false;
            }
            if (reqEnd > kSigned + lhsW) {
                const int32_t zHigh = static_cast<int32_t>(reqEnd - std::max<int64_t>(low, kSigned + lhsW));
                appendFragment(state.fragments, {SliceFragment::Kind::Zero, {}, 0, zHigh});
            }
            return state.fragments.size() <= kMaxFragments;
        }
    }

    // Disjoint-zero bitOr bypass: if one arm is provably zero across [low, low+width),
    // slice directly through the other arm (independently verified by verifyBitOriginPlan!).
    if (kind == op::bitOr && args.size() == 2 &&
        isScalarTwoState(graph, args[0]) && isScalarTwoState(graph, args[1]) &&
        graph.valueWidth(args[0]) == graph.valueWidth(value) &&
        graph.valueWidth(args[1]) == graph.valueWidth(value)) {
        std::size_t budget0 = 32;
        if (isSliceKnownZero(graph, args[0], low, width, depth + 1, budget0)) {
            state.bypassedAny = true;
            state.bypassedWide |= isWideSrc;
            return walkSliceDemand(graph, args[1], low, width, depth + 1, state);
        }
        std::size_t budget1 = 32;
        if (isSliceKnownZero(graph, args[1], low, width, depth + 1, budget1)) {
            state.bypassedAny = true;
            state.bypassedWide |= isWideSrc;
            return walkSliceDemand(graph, args[0], low, width, depth + 1, state);
        }
    }

    appendFragment(state.fragments, {SliceFragment::Kind::Slice, value, low, width});
    return true;
}

ReplacementExpr buildPlanExpr(const Graph& graph, const std::vector<SliceFragment>& fragments,
                              int32_t resultWidth, bool resultSigned)
{
    ReplacementExpr expr;
    if (fragments.size() == 1 && fragments[0].kind == SliceFragment::Kind::Zero) {
        expr.root = expr.addConstant(slang::SVInt(static_cast<slang::bitwidth_t>(resultWidth), 0, resultSigned));
        return expr;
    }
    if (fragments.size() == 1 && fragments[0].kind == SliceFragment::Kind::Slice) {
        const auto& f = fragments[0];
        const auto leaf = expr.addLeaf(f.source, graph.valueWidth(f.source), graph.valueSigned(f.source));
        if (f.low == 0 && graph.valueWidth(f.source) == resultWidth) {
            expr.root = expr.addUnary(ExprNode::Kind::Assign, leaf, resultWidth, resultSigned);
        } else {
            expr.root = expr.addSlice(leaf, f.low, resultWidth, resultSigned);
        }
        return expr;
    }
    if (fragments.size() == 2 &&
        fragments[0].kind == SliceFragment::Kind::Slice &&
        fragments[1].kind == SliceFragment::Kind::Zero &&
        !resultSigned && !graph.valueSigned(fragments[0].source) &&
        fragments[0].low == 0 && fragments[0].width == graph.valueWidth(fragments[0].source)) {
        const auto leaf = expr.addLeaf(fragments[0].source, fragments[0].width, false);
        expr.root = expr.addZeroExtend(leaf, resultWidth);
        return expr;
    }

    // Multi-fragment concat (MSB-first for GRH concat).
    std::vector<std::size_t> msbOperands;
    msbOperands.reserve(fragments.size());
    for (auto it = fragments.rbegin(); it != fragments.rend(); ++it) {
        if (it->kind == SliceFragment::Kind::Zero) {
            msbOperands.push_back(expr.addConstant(slang::SVInt(static_cast<slang::bitwidth_t>(it->width), 0, false)));
        } else {
            const auto leaf = expr.addLeaf(it->source, graph.valueWidth(it->source), graph.valueSigned(it->source));
            if (it->low == 0 && it->width == graph.valueWidth(it->source)) {
                msbOperands.push_back(leaf);
            } else {
                msbOperands.push_back(expr.addSlice(leaf, it->low, it->width, false));
            }
        }
    }
    expr.root = expr.addConcat(std::move(msbOperands), resultWidth, resultSigned);
    return expr;
}

bool rewriteCrossFieldSlices(Graph& graph, const std::vector<uint8_t>& protectedValue, bool keepDeclared)
{
    bool changed = false;
    const auto ops = graph.operations();
    std::vector<OperationId> slices;
    slices.reserve(ops.size() / 8);
    for (const auto opId : ops) {
        if (graph.opKind(opId) != op::sliceStatic) continue;
        if (keepDeclared && graph.isDeclaredSymbol(graph.operationSymbol(opId))) continue;
        const auto args = graph.opOperands(opId);
        const auto results = graph.opResults(opId);
        if (args.size() != 1 || results.size() != 1) continue;
        const auto result = results.front();
        if (!isScalarTwoState(graph, result) || !isScalarTwoState(graph, args[0])) continue;
        slices.push_back(opId);
    }

    std::unordered_map<int32_t, ValueId> zeroConstants;
    auto getZeroConstant = [&](int32_t width) -> ValueId {
        auto& v = zeroConstants[width];
        if (!v) {
            const auto cOp = graph.createTemporaryOperation(op::constant);
            v = graph.createTemporaryValue({ValueType::Logic, width, false, LogicDomain::TwoState, {}});
            graph.addResult(cOp, v);
            graph.setAttr(cOp, "constValue", std::to_string(width) + "'h0");
        }
        return v;
    };

    for (const auto sliceOp : slices) {
        const auto origSrc = graph.opOperands(sliceOp).front();
        const auto result = graph.opResults(sliceOp).front();
        const auto origLow = readAttribute<int64_t>(graph, sliceOp, "sliceStart");
        const auto origEnd = readAttribute<int64_t>(graph, sliceOp, "sliceEnd");
        const auto width = graph.valueWidth(result);
        if (!origLow || !origEnd || *origLow < 0 || *origEnd != *origLow + width - 1) continue;

        WalkerState state;
        if (!walkSliceDemand(graph, origSrc, *origLow, width, 0, state) || !state.bypassedAny ||
            state.fragments.empty() || state.fragments.size() > kMaxFragments)
            continue;

        // Skip trivial no-ops.
        if (state.fragments.size() == 1 && state.fragments[0].kind == SliceFragment::Kind::Slice &&
            state.fragments[0].source == origSrc && state.fragments[0].low == *origLow)
            continue;

        // Profitability gate:
        // - 1 fragment (Zero or Slice) or [full-width Slice + High Zero]: 0 net new ops -> ALWAYS profitable!
        // - Multi-fragment (2..8): only when bypassing a wide (> 64b) temporary into <= 64b native scalar
        //   OR all fragments are full-width (0 new sliceStatic ops) and fewer than original concat fields.
        const bool isSingleZero = state.fragments.size() == 1 && state.fragments[0].kind == SliceFragment::Kind::Zero;
        const bool isSingleSlice = state.fragments.size() == 1 && state.fragments[0].kind == SliceFragment::Kind::Slice;
        const bool isDirectZExt = state.fragments.size() == 2 &&
            state.fragments[0].kind == SliceFragment::Kind::Slice &&
            state.fragments[1].kind == SliceFragment::Kind::Zero &&
            !graph.valueSigned(result) && !graph.valueSigned(state.fragments[0].source) &&
            state.fragments[0].low == 0 && state.fragments[0].width == graph.valueWidth(state.fragments[0].source);

        if (!isSingleZero && !isSingleSlice && !isDirectZExt) {
            std::size_t newSubSlices = 0;
            for (const auto& f : state.fragments) {
                if (f.kind == SliceFragment::Kind::Slice &&
                    !(f.low == 0 && f.width == graph.valueWidth(f.source)))
                    ++newSubSlices;
            }
            const bool breaksWideTemp = state.bypassedWide && width <= 64 && newSubSlices <= 2;
            const bool zeroNewOps = newSubSlices == 0 && state.fragments.size() <= 4;
            if (!breaksWideTemp && !zeroNewOps) continue;
        }

        // Independent BitOrigin certificate verification BEFORE mutating the graph!
        const auto planExpr = buildPlanExpr(graph, state.fragments, width, graph.valueSigned(result));
        if (!verifyBitOriginPlan(graph, result, planExpr).proven()) continue;

        if (isSingleZero) {
            graph.eraseAttr(sliceOp, "sliceStart");
            graph.eraseAttr(sliceOp, "sliceEnd");
            graph.replaceOperands(sliceOp, {});
            graph.setOpKind(sliceOp, op::constant);
            graph.setAttr(sliceOp, "constValue", std::to_string(width) + "'h0");
            changed = true;
            continue;
        }

        if (isSingleSlice) {
            const auto& f = state.fragments[0];
            if (f.low == 0 && f.width == graph.valueWidth(f.source)) {
                graph.eraseAttr(sliceOp, "sliceStart");
                graph.eraseAttr(sliceOp, "sliceEnd");
                graph.eraseAttr(sliceOp, "grhsim.zeroExtend");
                graph.replaceOperands(sliceOp, std::span(&f.source, 1));
                graph.setOpKind(sliceOp, op::assign);
            } else {
                graph.replaceOperands(sliceOp, std::span(&f.source, 1));
                graph.setAttr(sliceOp, "sliceStart", f.low);
                graph.setAttr(sliceOp, "sliceEnd", f.low + f.width - 1);
            }
            changed = true;
            continue;
        }

        if (isDirectZExt) {
            const auto src = state.fragments[0].source;
            graph.eraseAttr(sliceOp, "sliceStart");
            graph.eraseAttr(sliceOp, "sliceEnd");
            graph.replaceOperands(sliceOp, std::span(&src, 1));
            graph.setOpKind(sliceOp, op::assign);
            graph.setAttr(sliceOp, "grhsim.zeroExtend", true);
            changed = true;
            continue;
        }

        // Multi-fragment concat emission (MSB-first).
        std::vector<ValueId> concatArgs;
        concatArgs.reserve(state.fragments.size());
        for (auto it = state.fragments.rbegin(); it != state.fragments.rend(); ++it) {
            if (it->kind == SliceFragment::Kind::Zero) {
                concatArgs.push_back(getZeroConstant(it->width));
            } else if (it->low == 0 && it->width == graph.valueWidth(it->source)) {
                concatArgs.push_back(it->source);
            } else {
                const auto subOp = graph.createTemporaryOperation(op::sliceStatic);
                const auto subVal = graph.createTemporaryValue(
                    {ValueType::Logic, it->width, false, LogicDomain::TwoState, {}});
                graph.addOperand(subOp, it->source);
                graph.addResult(subOp, subVal);
                graph.setAttr(subOp, "sliceStart", it->low);
                graph.setAttr(subOp, "sliceEnd", it->low + it->width - 1);
                core::detail::mergeFirrtlProvenance(graph, subOp, sliceOp);
                concatArgs.push_back(subVal);
            }
        }
        graph.eraseAttr(sliceOp, "sliceStart");
        graph.eraseAttr(sliceOp, "sliceEnd");
        graph.replaceOperands(sliceOp, concatArgs);
        graph.setOpKind(sliceOp, op::concat);
        changed = true;
    }
    return changed;
}

enum class PrefixView : uint8_t {
    None,
    EqualWidth,
    UnsignedZeroExtend
};

PrefixView classifyAssignPrefix(const Graph& graph, OperationId operation)
{
    if (isEqualWidthAssign(graph, operation)) return PrefixView::EqualWidth;
    if (isUnsignedZeroExtend(graph, operation)) return PrefixView::UnsignedZeroExtend;
    return PrefixView::None;
}

bool extendedPrefixCompatible(const Graph& graph, OperationId operation, int32_t width)
{
    const auto kind = graph.opKind(operation);
    const auto args = graph.opOperands(operation);
    switch (kind) {
    case op::assign:
        return classifyAssignPrefix(graph, operation) != PrefixView::None;
    case op::concat:
        return std::ranges::all_of(args, [&](ValueId arg) { return isScalarTwoState(graph, arg); });
    case op::mux: {
        if (args.size() != 3 || hasSemanticAttrs(graph, operation)) return false;
        const auto res = graph.opResults(operation).front();
        if (graph.valueSigned(res)) return false;
        if (!isScalarTwoState(graph, args[0]) || graph.valueWidth(args[0]) != 1 || graph.valueSigned(args[0]))
            return false;
        return graph.sameValueType(args[1], res) && graph.sameValueType(args[2], res);
    }
    case op::add:
    case op::sub:
    case op::mul:
    case op::bitAnd:
    case op::bitOr:
    case op::bitXor:
    case op::bitXnor:
    case op::bitNot:
    case op::shl:
        if (args.size() != (kind == op::bitNot ? 1u : 2u)) return false;
        break;
    default:
        return false;
    }
    for (const auto arg : (kind == op::shl ? args.first(1) : args)) {
        if (!isScalarTwoState(graph, arg) || (graph.valueSigned(arg) && graph.valueWidth(arg) < width))
            return false;
    }
    return true;
}

// Extended prefix narrowing supporting `PrefixView::UnsignedZeroExtend` so
// `grhsim.zeroExtend` widening assigns (e.g. uint8 -> _BitInt(65) -> uint64)
// shrink cleanly without losing high-zero semantics or touching signed ops.
bool narrowExtendedPrefixes(Graph& graph, const std::vector<uint8_t>& protectedValue, bool keepDeclared)
{
    const auto order = topologicalOrder(graph);
    std::vector<int32_t> required(idCap(graph.values()), 0);
    std::vector<std::pair<OperationId, int32_t>> plans;

    auto demand = [&](ValueId arg, int32_t width) {
        if (arg.index < required.size())
            required[arg.index] = std::max(required[arg.index], width);
    };

    for (auto it = order.rbegin(); it != order.rend(); ++it) {
        const auto opId = *it;
        const auto kind = graph.opKind(opId);
        const auto args = graph.opOperands(opId);
        const auto results = graph.opResults(opId);
        if (sim::isWordOperation(kind)) {
            for (const auto arg : args) demand(arg, std::numeric_limits<int32_t>::max());
            continue;
        }

        if (kind == op::sliceStatic && args.size() == 1 && results.size() == 1) {
            const auto low = readAttribute<int64_t>(graph, opId, "sliceStart").value_or(-1);
            const auto size = graph.valueWidth(results.front());
            if (size > 0 && low >= 0 && low <= graph.valueWidth(args.front()) - size &&
                readAttribute<int64_t>(graph, opId, "sliceEnd") == low + size - 1) {
                demand(args.front(), static_cast<int32_t>(low + size));
                continue;
            }
        }
        if (results.size() == 1 && !(keepDeclared && graph.isDeclaredSymbol(graph.operationSymbol(opId)))) {
            const auto result = results.front();
            const auto width = required[result.index];
            if (width > 0 && width < graph.valueWidth(result) &&
                !(result.index < protectedValue.size() && protectedValue[result.index]) &&
                isScalarTwoState(graph, result) && extendedPrefixCompatible(graph, opId, width)) {
                plans.emplace_back(opId, width);
                if (kind == op::assign && classifyAssignPrefix(graph, opId) == PrefixView::UnsignedZeroExtend) {
                    demand(args[0], std::min(width, graph.valueWidth(args[0])));
                } else if (kind == op::mux) {
                    demand(args[0], graph.valueWidth(args[0]));
                    demand(args[1], width);
                    demand(args[2], width);
                } else {
                    auto remaining = width;
                    for (auto arg = args.rbegin(); arg != args.rend(); ++arg) {
                        demand(*arg, (kind == op::shl && arg == args.rbegin()) ? graph.valueWidth(*arg) : remaining);
                        if (kind == op::concat) remaining = std::max(0, remaining - graph.valueWidth(*arg));
                    }
                }
                continue;
            }
        }
        for (const auto arg : args) demand(arg, std::numeric_limits<int32_t>::max());
    }

    bool changed = false;
    // Commit producer-first (reverse of backward plan collection).
    for (auto it = plans.rbegin(); it != plans.rend(); ++it) {
        const auto [opId, width] = *it;
        const auto result = graph.opResults(opId).front();
        const auto args = graph.opOperands(opId);
        const auto kind = graph.opKind(opId);

        if (kind == op::assign) {
            const auto view = classifyAssignPrefix(graph, opId);
            const auto src = args[0];
            const auto srcWidth = graph.valueWidth(src);
            if (view == PrefixView::UnsignedZeroExtend) {
                const LogicalType dstType{ValueType::Logic, width, false, LogicDomain::TwoState, {}};
                if (width < srcWidth) {
                    graph.eraseAttr(opId, "grhsim.zeroExtend");
                    graph.setOpKind(opId, op::sliceStatic);
                    graph.setAttr(opId, "sliceStart", int64_t{0});
                    graph.setAttr(opId, "sliceEnd", int64_t{width - 1});
                    graph.setValueLogicalType(result, dstType);
                } else if (width == srcWidth) {
                    graph.eraseAttr(opId, "grhsim.zeroExtend");
                    graph.setValueLogicalType(result, dstType);
                } else {
                    // Still unsigned zero-extending, just to the smaller demanded width (e.g. 8 -> 64 instead of 8 -> 65).
                    graph.setValueLogicalType(result, dstType);
                }
            } else if (view == PrefixView::EqualWidth) {
                if (srcWidth == graph.valueWidth(result)) continue;
                graph.setValueLogicalType(result, {ValueType::Logic, srcWidth, false, LogicDomain::TwoState, {}});
            } else {
                continue;
            }
        } else if (kind == op::concat) {
            int32_t total = 0;
            for (const auto arg : args) total += graph.valueWidth(arg);
            if (total == graph.valueWidth(result)) continue;
            graph.setValueLogicalType(result, {ValueType::Logic, total, false, LogicDomain::TwoState, {}});
        } else if (kind == op::mux) {
            const LogicalType type{ValueType::Logic, width, false, LogicDomain::TwoState, {}};
            std::array<ValueId, 3> inputs{args[0], args[1], args[2]};
            for (std::size_t i = 1; i < 3; ++i) {
                const auto arg = inputs[i];
                if (graph.valueWidth(arg) == width && !graph.valueSigned(arg)) continue;
                if (const auto lit = getAssemblyLiteral(graph, arg); lit && !lit->hasUnknown()) {
                    const auto sub = lit->slice(width - 1, 0);
                    const auto cOp = graph.createTemporaryOperation(op::constant);
                    inputs[i] = graph.createTemporaryValue(type);
                    graph.addResult(cOp, inputs[i]);
                    graph.setAttr(cOp, "constValue", sub.toString(slang::LiteralBase::Hex, true, width));
                    core::detail::mergeFirrtlProvenance(graph, cOp, opId);
                    continue;
                }
                if (graph.valueWidth(arg) < width && !graph.valueSigned(arg)) {
                    const auto zOp = graph.createTemporaryOperation(op::assign);
                    inputs[i] = graph.createTemporaryValue(type);
                    graph.addOperand(zOp, arg);
                    graph.addResult(zOp, inputs[i]);
                    graph.setAttr(zOp, "grhsim.zeroExtend", true);
                    core::detail::mergeFirrtlProvenance(graph, zOp, opId);
                    continue;
                }
                const auto slice = graph.createTemporaryOperation(op::sliceStatic);
                inputs[i] = graph.createTemporaryValue(type);
                graph.addOperand(slice, arg);
                graph.addResult(slice, inputs[i]);
                graph.setAttr(slice, "sliceStart", int64_t{0});
                graph.setAttr(slice, "sliceEnd", int64_t{width - 1});
                core::detail::mergeFirrtlProvenance(graph, slice, opId);
            }
            graph.replaceOperands(opId, inputs);
            graph.setValueLogicalType(result, type);
        } else {
            const LogicalType type{ValueType::Logic, width, false, LogicDomain::TwoState, {}};
            const auto count = args.size();
            std::array<ValueId, 2> inputs{};
            std::ranges::copy(args, inputs.begin());
            for (std::size_t i = 0; i < count; ++i) {
                if (i == 1 && kind == op::shl) break;
                const auto arg = inputs[i];
                if (graph.valueWidth(arg) <= width && !graph.valueSigned(arg)) continue;
                const auto slice = graph.createTemporaryOperation(op::sliceStatic);
                inputs[i] = graph.createTemporaryValue(type);
                graph.addOperand(slice, arg);
                graph.addResult(slice, inputs[i]);
                graph.setAttr(slice, "sliceStart", int64_t{0});
                graph.setAttr(slice, "sliceEnd", int64_t{width - 1});
                core::detail::mergeFirrtlProvenance(graph, slice, opId);
            }
            graph.replaceOperands(opId, std::span(inputs).first(count));
            graph.setValueLogicalType(result, type);
        }

        changed = true;
        for (const auto& user : graph.valueUsers(result)) {
            const auto slice = user.operation;
            if (graph.opKind(slice) == op::sliceStatic &&
                readAttribute<int64_t>(graph, slice, "sliceStart") == 0 &&
                graph.sameValueType(result, graph.opResults(slice).front())) {
                graph.eraseAttr(slice, "sliceStart");
                graph.eraseAttr(slice, "sliceEnd");
                graph.setOpKind(slice, op::assign);
            }
        }
    }
    return changed;
}

// Collapse redundant wide unsigned zero-extensions feeding equality/inequality
// comparisons (e.g., eq(zext65(a64), zext65(b64)) -> eq(a64, b64) and
// eq(zext65(a64), 65'dK) -> eq(a64, 64'dK) or constant 0/1 when K >= 2^64).
bool narrowZeroExtendedComparisons(Graph& graph, const std::vector<uint8_t>& protectedValue, bool keepDeclared)
{
    bool changed = false;
    auto unwrapUnsignedZExt = [&](ValueId v) -> std::optional<ValueId> {
        const auto def = graph.valueDef(v);
        if (!def || !isUnsignedZeroExtend(graph, def)) return std::nullopt;
        return graph.opOperands(def).front();
    };

    const auto origOps = graph.operations();
    const std::vector<OperationId> ops(origOps.begin(), origOps.end());
    for (const auto opId : ops) {
        const auto kind = graph.opKind(opId);
        if (kind != op::eq && kind != op::ne) continue;
        if (keepDeclared && graph.isDeclaredSymbol(graph.operationSymbol(opId))) continue;
        const auto args = graph.opOperands(opId);
        const auto results = graph.opResults(opId);
        if (args.size() != 2 || results.size() != 1) continue;
        const auto result = results.front();
        if (!isScalarTwoState(graph, result) || graph.valueWidth(result) != 1) continue;
        if (!isScalarTwoState(graph, args[0]) || !isScalarTwoState(graph, args[1])) continue;
        if (graph.valueSigned(args[0]) || graph.valueSigned(args[1])) continue;

        const auto z0 = unwrapUnsignedZExt(args[0]);
        const auto z1 = unwrapUnsignedZExt(args[1]);
        if (z0 && z1 && graph.valueWidth(*z0) == graph.valueWidth(*z1)) {
            const std::array repl{*z0, *z1};
            graph.replaceOperands(opId, repl);
            changed = true;
            continue;
        }

        auto tryZExtConst = [&](ValueId zextArg, ValueId narrowSrc, ValueId constArg, bool swap) -> bool {
            (void)zextArg;
            const auto lit = detail::scalarLogicLiteral(graph, constArg, kMaxAssemblyWidth);
            if (!lit || lit->hasUnknown()) return false;
            const auto narrowWidth = graph.valueWidth(narrowSrc);
            const auto litWidth = static_cast<int32_t>(lit->getBitWidth());
            if (litWidth <= narrowWidth) return false;
            const auto highPart = lit->slice(litWidth - 1, narrowWidth);
            if (static_cast<bool>(highPart.reductionOr())) {
                // High bits of constant are non-zero, while zext(narrowSrc) has all-zero high bits.
                graph.eraseAttr(opId, partition::decodeFamilyAttr);
                graph.replaceOperands(opId, {});
                graph.setOpKind(opId, op::constant);
                graph.setAttr(opId, "constValue", std::string(kind == op::ne ? "1'h1" : "1'h0"));
                return true;
            }
            const auto lowLit = lit->slice(narrowWidth - 1, 0);
            const auto cOp = graph.createTemporaryOperation(op::constant);
            const auto cVal = graph.createTemporaryValue(
                {ValueType::Logic, narrowWidth, false, LogicDomain::TwoState, {}});
            graph.addResult(cOp, cVal);
            graph.setAttr(cOp, "constValue", lowLit.toString(slang::LiteralBase::Hex, true, narrowWidth));
            core::detail::mergeFirrtlProvenance(graph, cOp, opId);
            const std::array repl = swap ? std::array{cVal, narrowSrc} : std::array{narrowSrc, cVal};
            graph.replaceOperands(opId, repl);
            return true;
        };

        if (z0 && !z1 && tryZExtConst(args[0], *z0, args[1], false)) {
            changed = true;
            continue;
        }
        if (z1 && !z0 && tryZExtConst(args[1], *z1, args[0], true)) {
            changed = true;
            continue;
        }
    }
    return changed;
}

// Protect event fire trees (`edgeDetect` + joining `bitOr`s) and constant-true
// eventless call gates so post-slice identity folding preserves `verifyFire()`.
std::vector<uint8_t> collectFireProtectedOps(const Graph& graph)
{
    std::vector<uint8_t> protectedOp(idCap(graph.operations()), 0);
    std::vector<ValueId> pending;
    const auto origOps = graph.operations();
    const std::vector<OperationId> ops(origOps.begin(), origOps.end());
    for (const auto opId : ops) {
        const auto kind = graph.opKind(opId);
        if (kind == sim::op::edgeDetect) {
            protectedOp[opId.index] = 1;
            for (const auto r : graph.opResults(opId)) pending.push_back(r);
        } else if (kind == fixedPoint) {
            if (readAttribute<bool>(graph, opId, "eventDriven") == true) {
                for (const auto a : graph.opOperands(opId))
                    if (const auto d = graph.valueDef(a)) protectedOp[d.index] = 1;
            }
        } else if (readAttribute<bool>(graph, opId, "eventDriven") == true) {
            const auto args = graph.opOperands(opId);
            if (!args.empty()) {
                if (const auto d = graph.valueDef(args.front())) {
                    protectedOp[d.index] = 1;
                    pending.push_back(args.front());
                }
            }
        } else if (readAttribute<bool>(graph, opId, "eventDriven") == false) {
            const auto args = graph.opOperands(opId);
            if (!args.empty()) {
                if (const auto d = graph.valueDef(args.front())) protectedOp[d.index] = 1;
            }
        }
    }
    std::vector<uint8_t> visited(idCap(graph.values()), 0);
    while (!pending.empty()) {
        const auto v = pending.back();
        pending.pop_back();
        if (!v || v.index >= visited.size() || visited[v.index]) continue;
        visited[v.index] = 1;
        if (const auto def = graph.valueDef(v)) {
            const auto k = graph.opKind(def);
            if (k == sim::op::edgeDetect || k == op::bitOr || k == op::assign) {
                protectedOp[def.index] = 1;
                for (const auto a : graph.opOperands(def)) pending.push_back(a);
            }
        }
        for (const auto& u : graph.valueUsers(v)) {
            const auto uk = graph.opKind(u.operation);
            if (uk == op::bitOr || uk == op::assign) {
                protectedOp[u.operation.index] = 1;
                for (const auto r : graph.opResults(u.operation)) pending.push_back(r);
            }
        }
    }
    return protectedOp;
}

// Lightweight zero/constant identity sweep run right after `rewriteCrossFieldSlices`
// so newly exposed zeros (e.g., `OHToUInt` bitOr/reduceOr cascades) collapse in the
// same fixed-point loop without waiting for a separate canonical pass.
bool foldPostSliceIdentities(Graph& graph, const std::vector<uint8_t>& fireOps, bool keepDeclared)
{
    bool changed = false;
    auto turnConst = [&](OperationId opId, const slang::SVInt& lit, int32_t width) {
        graph.eraseAttr(opId, "grhsim.zeroExtend");
        graph.eraseAttr(opId, partition::decodeFamilyAttr);
        graph.replaceOperands(opId, {});
        graph.setOpKind(opId, op::constant);
        graph.setAttr(opId, "constValue", lit.toString(slang::LiteralBase::Hex, true, width));
    };
    auto turnConstBit = [&](OperationId opId, bool bit) {
        graph.eraseAttr(opId, "grhsim.zeroExtend");
        graph.eraseAttr(opId, partition::decodeFamilyAttr);
        graph.replaceOperands(opId, {});
        graph.setOpKind(opId, op::constant);
        graph.setAttr(opId, "constValue", bit ? std::string("1'h1") : std::string("1'h0"));
    };
    auto turnAssign = [&](OperationId opId, ValueId src) {
        graph.eraseAttr(opId, "grhsim.zeroExtend");
        graph.eraseAttr(opId, partition::decodeFamilyAttr);
        graph.replaceOperands(opId, std::span(&src, 1));
        graph.setOpKind(opId, op::assign);
    };
    auto stripEqualAssign = [&](ValueId v) {
        for (int hops = 0; hops < 16; ++hops) {
            const auto d = graph.valueDef(v);
            if (!d || !isEqualWidthAssign(graph, d)) break;
            v = graph.opOperands(d).front();
        }
        return v;
    };

    const auto origOps = graph.operations();
    const std::vector<OperationId> ops(origOps.begin(), origOps.end());
    for (const auto opId : ops) {
        if (opId.index < fireOps.size() && fireOps[opId.index]) continue;
        if (keepDeclared && graph.isDeclaredSymbol(graph.operationSymbol(opId))) continue;
        const auto kind = graph.opKind(opId);
        if (sim::isWordOperation(kind)) continue;
        const auto args = graph.opOperands(opId);
        const auto results = graph.opResults(opId);
        if (results.size() != 1) continue;
        const auto result = results.front();
        if (!isScalarTwoState(graph, result)) continue;

        if (kind == op::assign && args.size() == 1) {
            bool extraAttr = false;
            for (const auto attr : graph.opAttrRange(opId)) {
                if (semanticAttr(attr.key()) && attr.key() != "grhsim.zeroExtend") {
                    extraAttr = true;
                    break;
                }
            }
            if (!extraAttr) {
                if (const auto lit = getAssemblyLiteral(graph, result); lit && !lit->hasUnknown()) {
                    turnConst(opId, *lit, graph.valueWidth(result));
                    changed = true;
                }
            }
            continue;
        }

        if (hasSemanticAttrs(graph, opId)) continue;

        if ((kind == op::bitOr || kind == op::bitXor || kind == op::bitAnd) && args.size() == 2 &&
            graph.sameValueType(args[0], result) && graph.sameValueType(args[1], result)) {
            if ((kind == op::bitOr || kind == op::bitAnd) &&
                stripEqualAssign(args[0]) == stripEqualAssign(args[1])) {
                turnAssign(opId, args[0]);
                changed = true;
                continue;
            }
            for (int side = 0; side < 2; ++side) {
                const auto lit = getAssemblyLiteral(graph, args[side]);
                if (!lit || lit->hasUnknown()) continue;
                const bool isZero = !static_cast<bool>(lit->reductionOr());
                const bool isAll1 = static_cast<bool>(lit->reductionAnd());
                const ValueId other = args[1 - side];
                if (isZero) {
                    if (kind == op::bitAnd) {
                        turnConst(opId, *lit, graph.valueWidth(result));
                    } else {
                        turnAssign(opId, other);
                    }
                    changed = true;
                    break;
                }
                if (isAll1) {
                    if (kind == op::bitAnd) {
                        turnAssign(opId, other);
                        changed = true;
                        break;
                    }
                    if (kind == op::bitOr) {
                        turnConst(opId, *lit, graph.valueWidth(result));
                        changed = true;
                        break;
                    }
                }
            }
            continue;
        }

        if ((kind == op::reduceOr || kind == op::reduceAnd) && args.size() == 1 &&
            graph.valueWidth(result) == 1 && !graph.valueSigned(result) && isScalarTwoState(graph, args[0])) {
            if (const auto lit = getAssemblyLiteral(graph, args[0]); lit && !lit->hasUnknown()) {
                const bool val = (kind == op::reduceOr)
                    ? static_cast<bool>(lit->reductionOr())
                    : static_cast<bool>(lit->reductionAnd());
                turnConstBit(opId, val);
                changed = true;
                continue;
            }
            const ValueId src = stripEqualAssign(args[0]);
            if (graph.valueWidth(src) == 1 && !graph.valueSigned(src)) {
                turnAssign(opId, src);
                changed = true;
                continue;
            }
            if (const auto sDef = graph.valueDef(src); sDef && isUnsignedZeroExtend(graph, sDef)) {
                const ValueId inner = graph.opOperands(sDef).front();
                if (kind == op::reduceAnd) {
                    turnConstBit(opId, false);
                } else if (graph.valueWidth(inner) == 1 && !graph.valueSigned(inner)) {
                    turnAssign(opId, inner);
                } else {
                    graph.replaceOperands(opId, std::span(&inner, 1));
                }
                changed = true;
                continue;
            }
            continue;
        }

        if (kind == op::mux && args.size() == 3 &&
            isScalarTwoState(graph, args[0]) && graph.valueWidth(args[0]) == 1 && !graph.valueSigned(args[0]) &&
            graph.sameValueType(args[1], result) && graph.sameValueType(args[2], result)) {
            if (const auto cLit = getAssemblyLiteral(graph, args[0]); cLit && !cLit->hasUnknown()) {
                turnAssign(opId, !static_cast<bool>(cLit->reductionOr()) ? args[2] : args[1]);
                changed = true;
            }
            continue;
        }

        if (kind == op::shl && args.size() == 2 &&
            isScalarTwoState(graph, args[0]) && isScalarTwoState(graph, args[1]) &&
            !graph.valueSigned(args[1])) {
            if (const auto sLit = getAssemblyLiteral(graph, args[1]); sLit && !sLit->hasUnknown()) {
                const int64_t opW = std::max<int64_t>(graph.valueWidth(args[0]), graph.valueWidth(result));
                if (sLit->getActiveBits() > 64 || sLit->as<uint64_t>().value() >= static_cast<uint64_t>(opW)) {
                    const slang::SVInt zero(static_cast<slang::bitwidth_t>(graph.valueWidth(result)), 0ULL,
                                            graph.valueSigned(result));
                    turnConst(opId, zero, graph.valueWidth(result));
                    changed = true;
                    continue;
                }
            }
        }
    }
    return changed;
}

// Flatten small (<= 64b) nested concats and merge adjacent constant fields inside them
// (e.g., 4-deep Chisel OHToUInt output bit-packing -> 1 flat concat).
// Leaves > 64b assemblies untouched to preserve PackLoop & flat wide-concat structure.
bool flattenNestedConcats(Graph& graph, const std::vector<uint8_t>& fireOps, bool keepDeclared)
{
    bool changed = false;
    const auto origOps = graph.operations();
    const std::vector<OperationId> ops(origOps.begin(), origOps.end());
    for (const auto opId : ops) {
        if (opId.index < fireOps.size() && fireOps[opId.index]) continue;
        if (keepDeclared && graph.isDeclaredSymbol(graph.operationSymbol(opId))) continue;
        if (graph.opKind(opId) != op::concat || hasSemanticAttrs(graph, opId)) continue;
        const auto results = graph.opResults(opId);
        if (results.size() != 1) continue;
        const auto result = results.front();
        if (!isScalarTwoState(graph, result) || graph.valueWidth(result) > 64) continue;
        const auto args = graph.opOperands(opId);
        if (args.size() < 2) continue;

        bool canImprove = false;
        std::size_t flatCount = 0;
        bool prevWasConst = false;
        for (const auto a : args) {
            if (!isScalarTwoState(graph, a)) {
                flatCount = 999;
                break;
            }
            const auto lit = getAssemblyLiteral(graph, a);
            if (lit && !lit->hasUnknown()) {
                if (prevWasConst) canImprove = true;
                prevWasConst = true;
                ++flatCount;
                continue;
            }
            prevWasConst = false;
            const auto ad = graph.valueDef(a);
            if (ad && graph.opKind(ad) == op::concat &&
                !(ad.index < fireOps.size() && fireOps[ad.index]) &&
                !hasSemanticAttrs(graph, ad) &&
                (graph.valueUsers(a).size() == 1 || graph.opOperands(ad).size() <= 4)) {
                bool innerOk = true;
                for (const auto ia : graph.opOperands(ad)) {
                    if (!isScalarTwoState(graph, ia)) {
                        innerOk = false;
                        break;
                    }
                }
                if (innerOk && !graph.opOperands(ad).empty()) {
                    canImprove = true;
                    flatCount += graph.opOperands(ad).size();
                    continue;
                }
            }
            ++flatCount;
        }
        if (!canImprove || flatCount > 32) continue;

        // Expand one level & merge adjacent constants (MSB-first order).
        std::vector<ValueId> expanded;
        expanded.reserve(flatCount);
        for (const auto a : args) {
            const auto lit = getAssemblyLiteral(graph, a);
            if (lit && !lit->hasUnknown()) {
                expanded.push_back(a);
                continue;
            }
            const auto ad = graph.valueDef(a);
            if (ad && graph.opKind(ad) == op::concat &&
                !(ad.index < fireOps.size() && fireOps[ad.index]) &&
                !hasSemanticAttrs(graph, ad) &&
                (graph.valueUsers(a).size() == 1 || graph.opOperands(ad).size() <= 4)) {
                bool innerOk = true;
                for (const auto ia : graph.opOperands(ad)) {
                    if (!isScalarTwoState(graph, ia)) {
                        innerOk = false;
                        break;
                    }
                }
                if (innerOk && !graph.opOperands(ad).empty()) {
                    for (const auto ia : graph.opOperands(ad)) expanded.push_back(ia);
                    continue;
                }
            }
            expanded.push_back(a);
        }

        // Merge adjacent constant fields.
        std::vector<ValueId> merged;
        merged.reserve(expanded.size());
        std::size_t i = 0;
        while (i < expanded.size()) {
            const auto lit0 = getAssemblyLiteral(graph, expanded[i]);
            if (!lit0 || lit0->hasUnknown()) {
                merged.push_back(expanded[i++]);
                continue;
            }
            std::size_t j = i + 1;
            std::vector<slang::SVInt> run;
            run.push_back(*lit0);
            int32_t runW = graph.valueWidth(expanded[i]);
            while (j < expanded.size()) {
                const auto litJ = getAssemblyLiteral(graph, expanded[j]);
                if (!litJ || litJ->hasUnknown()) break;
                run.push_back(*litJ);
                runW += graph.valueWidth(expanded[j]);
                ++j;
            }
            if (run.size() == 1) {
                merged.push_back(expanded[i]);
            } else {
                const auto joined = slang::SVInt::concat(run);
                const auto cOp = graph.createTemporaryOperation(op::constant);
                const auto cVal = graph.createTemporaryValue(
                    {ValueType::Logic, runW, false, LogicDomain::TwoState, {}});
                graph.addResult(cOp, cVal);
                graph.setAttr(cOp, "constValue", joined.toString(slang::LiteralBase::Hex, true, runW));
                core::detail::mergeFirrtlProvenance(graph, cOp, opId);
                merged.push_back(cVal);
            }
            i = j;
        }

        if (merged.size() == 1) {
            if (const auto lit = getAssemblyLiteral(graph, merged[0]); lit && !lit->hasUnknown()) {
                graph.replaceOperands(opId, {});
                graph.setOpKind(opId, op::constant);
                graph.setAttr(opId, "constValue",
                              lit->toString(slang::LiteralBase::Hex, true, graph.valueWidth(result)));
            } else if (graph.sameValueType(merged[0], result)) {
                graph.replaceOperands(opId, std::span(merged.data(), 1));
                graph.setOpKind(opId, op::assign);
            } else {
                continue;
            }
        } else {
            graph.replaceOperands(opId, merged);
        }
        changed = true;
    }
    return changed;
}

// P3B.1b: Narrow wide (>64b) slice-only `_BitInt` muxes whose consumer slices all fit
// inside ONE native (`<= 64b`) covering interval `[minLo, maxHi]` (covers both single-user
// wide slices with `lo > 0` AND multi-user covering-interval muxes with ZERO extra muxes
// and ZERO extra selector fanout!).
bool narrowCoveringSliceMuxes(Graph& graph, const std::vector<uint8_t>& protectedValue,
                              const std::vector<uint8_t>& fireOps, bool keepDeclared)
{
    bool changed = false;
    const auto origOps = graph.operations();
    const std::vector<OperationId> ops(origOps.begin(), origOps.end());
    for (const auto opId : ops) {
        if (opId.index < fireOps.size() && fireOps[opId.index]) continue;
        if (keepDeclared && graph.isDeclaredSymbol(graph.operationSymbol(opId))) continue;
        if (graph.opKind(opId) != op::mux || hasSemanticAttrs(graph, opId)) continue;
        const auto args = graph.opOperands(opId);
        const auto results = graph.opResults(opId);
        if (args.size() != 3 || results.size() != 1) continue;
        const auto muxVal = results.front();
        if (muxVal.index < protectedValue.size() && protectedValue[muxVal.index]) continue;
        if (!isScalarTwoState(graph, muxVal) || graph.valueSigned(muxVal)) continue;
        const int32_t muxW = graph.valueWidth(muxVal);
        if (muxW <= 64) continue;
        const auto sel = args[0];
        const auto armT = args[1];
        const auto armF = args[2];
        if (!isScalarTwoState(graph, sel) || graph.valueWidth(sel) != 1 || graph.valueSigned(sel)) continue;
        if (!graph.sameValueType(armT, muxVal) || !graph.sameValueType(armF, muxVal)) continue;

        const auto users = graph.valueUsers(muxVal);
        if (users.empty()) continue;

        std::vector<std::tuple<OperationId, int64_t, int64_t>> sliceOps;
        sliceOps.reserve(users.size());
        int64_t minLo = muxW;
        int64_t maxHi = -1;
        bool allValid = true;
        for (const auto& u : users) {
            const auto sop = u.operation;
            if (sop.index < fireOps.size() && fireOps[sop.index]) { allValid = false; break; }
            if (keepDeclared && graph.isDeclaredSymbol(graph.operationSymbol(sop))) { allValid = false; break; }
            if (graph.opKind(sop) != op::sliceStatic || hasExtraSliceAttrs(graph, sop)) { allValid = false; break; }
            const auto sArgs = graph.opOperands(sop);
            const auto sRes = graph.opResults(sop);
            if (sArgs.size() != 1 || sArgs[0] != muxVal || sRes.size() != 1) { allValid = false; break; }
            const auto sr = sRes.front();
            if (!isScalarTwoState(graph, sr)) { allValid = false; break; }
            const int32_t sw = graph.valueWidth(sr);
            const auto lo = readAttribute<int64_t>(graph, sop, "sliceStart");
            const auto hi = readAttribute<int64_t>(graph, sop, "sliceEnd");
            if (!lo || !hi || *lo < 0 || *hi != *lo + sw - 1 || *hi >= muxW) { allValid = false; break; }
            minLo = std::min(minLo, *lo);
            maxHi = std::max(maxHi, *hi);
            sliceOps.emplace_back(sop, *lo, *hi);
        }
        if (!allValid || minLo > maxHi) continue;
        const int64_t coverW = maxHi - minLo + 1;
        if (coverW <= 0 || coverW > 64 || coverW >= muxW) continue;

        const LogicalType coverType{ValueType::Logic, static_cast<int32_t>(coverW), false, LogicDomain::TwoState, {}};
        auto projectArm = [&](ValueId arm) -> ValueId {
            if (const auto lit = getAssemblyLiteral(graph, arm); lit && !lit->hasUnknown()) {
                const auto sub = lit->slice(static_cast<int32_t>(maxHi), static_cast<int32_t>(minLo));
                const auto cOp = graph.createTemporaryOperation(op::constant);
                const auto cVal = graph.createTemporaryValue(coverType);
                graph.addResult(cOp, cVal);
                graph.setAttr(cOp, "constValue",
                              sub.toString(slang::LiteralBase::Hex, true, static_cast<int32_t>(coverW)));
                core::detail::mergeFirrtlProvenance(graph, cOp, opId);
                return cVal;
            }
            const auto sOp = graph.createTemporaryOperation(op::sliceStatic);
            const auto sVal = graph.createTemporaryValue(coverType);
            graph.addOperand(sOp, arm);
            graph.addResult(sOp, sVal);
            graph.setAttr(sOp, "sliceStart", minLo);
            graph.setAttr(sOp, "sliceEnd", maxHi);
            core::detail::mergeFirrtlProvenance(graph, sOp, opId);
            return sVal;
        };

        const ValueId pT = projectArm(armT);
        const ValueId pF = projectArm(armF);
        const std::array<ValueId, 3> muxArgs{sel, pT, pF};
        graph.replaceOperands(opId, muxArgs);
        graph.setValueLogicalType(muxVal, coverType);

        for (const auto& [sop, lo, hi] : sliceOps) {
            const int64_t newLo = lo - minLo;
            const int64_t newHi = hi - minLo;
            const auto sr = graph.opResults(sop).front();
            if (newLo == 0 && newHi == coverW - 1 && graph.sameValueType(muxVal, sr)) {
                graph.eraseAttr(sop, "sliceStart");
                graph.eraseAttr(sop, "sliceEnd");
                graph.setOpKind(sop, op::assign);
            } else {
                graph.setAttr(sop, "sliceStart", newLo);
                graph.setAttr(sop, "sliceEnd", newHi);
            }
        }
        changed = true;
    }
    return changed;
}

// P3B.1b: Fold low-fanout (1..4 slice-only) `sliceStatic(shl(1, idx), k, k)` -> `eq(idx, k)` (or `0`).
// Leaves high-fanout (`>= 5`) one-hot shifts intact to preserve compact shift-based decoders.
bool rewriteLowFanoutOneHotShiftSlices(Graph& graph, const std::vector<uint8_t>& protectedValue,
                                       const std::vector<uint8_t>& fireOps, bool keepDeclared)
{
    bool changed = false;
    const auto origOps = graph.operations();
    const std::vector<OperationId> ops(origOps.begin(), origOps.end());
    for (const auto opId : ops) {
        if (opId.index < fireOps.size() && fireOps[opId.index]) continue;
        if (keepDeclared && graph.isDeclaredSymbol(graph.operationSymbol(opId))) continue;
        if (graph.opKind(opId) != op::shl || hasSemanticAttrs(graph, opId)) continue;
        const auto args = graph.opOperands(opId);
        const auto results = graph.opResults(opId);
        if (args.size() != 2 || results.size() != 1) continue;
        const auto shlVal = results.front();
        if (shlVal.index < protectedValue.size() && protectedValue[shlVal.index]) continue;
        if (!isScalarTwoState(graph, shlVal) || !isScalarTwoState(graph, args[0]) || !isScalarTwoState(graph, args[1]))
            continue;
        const auto lhs = args[0];
        const auto idx = args[1];
        if (graph.valueSigned(idx) || (graph.valueSigned(lhs) && graph.valueWidth(lhs) == 1)) continue;
        const int32_t idxW = graph.valueWidth(idx);
        if (idxW <= 0 || idxW > 64) continue;
        const auto lhsLit = getAssemblyLiteral(graph, lhs);
        if (!lhsLit || lhsLit->hasUnknown()) continue;
        // Require lhs == 1 (bit 0 is 1, all higher bits are 0).
        const int32_t lhsW = graph.valueWidth(lhs);
        if (!static_cast<bool>(lhsLit->slice(0, 0).reductionOr())) continue;
        if (lhsW > 1 && static_cast<bool>(lhsLit->slice(lhsW - 1, 1).reductionOr())) continue;
        // Skip constant shifts (already handled by BitOrigin constant-shift bypass).
        if (const auto rhsLit = detail::scalarLogicLiteral(graph, idx, 64); rhsLit && !rhsLit->hasUnknown())
            continue;

        const auto users = graph.valueUsers(shlVal);
        if (users.empty() || users.size() > 4) continue;
        const int32_t shlW = graph.valueWidth(shlVal);

        std::vector<std::pair<OperationId, int64_t>> slices;
        slices.reserve(users.size());
        bool allValid = true;
        for (const auto& u : users) {
            const auto sop = u.operation;
            if (sop.index < fireOps.size() && fireOps[sop.index]) { allValid = false; break; }
            if (keepDeclared && graph.isDeclaredSymbol(graph.operationSymbol(sop))) { allValid = false; break; }
            if (graph.opKind(sop) != op::sliceStatic || hasExtraSliceAttrs(graph, sop)) { allValid = false; break; }
            const auto sArgs = graph.opOperands(sop);
            const auto sRes = graph.opResults(sop);
            if (sArgs.size() != 1 || sArgs[0] != shlVal || sRes.size() != 1) { allValid = false; break; }
            const auto sr = sRes.front();
            if (!isScalarTwoState(graph, sr) || graph.valueWidth(sr) != 1 || graph.valueSigned(sr)) {
                allValid = false;
                break;
            }
            const auto lo = readAttribute<int64_t>(graph, sop, "sliceStart");
            const auto hi = readAttribute<int64_t>(graph, sop, "sliceEnd");
            if (!lo || !hi || *lo < 0 || *hi != *lo || *lo >= shlW) { allValid = false; break; }
            slices.emplace_back(sop, *lo);
        }
        if (!allValid) continue;

        for (const auto& [sop, bitK] : slices) {
            graph.eraseAttr(sop, "sliceStart");
            graph.eraseAttr(sop, "sliceEnd");
            const bool unreachable = idxW < 64 && static_cast<uint64_t>(bitK) >= (uint64_t{1} << idxW);
            if (unreachable) {
                graph.replaceOperands(sop, {});
                graph.setOpKind(sop, op::constant);
                graph.setAttr(sop, "constValue", std::string("1'h0"));
            } else {
                const auto cOp = graph.createTemporaryOperation(op::constant);
                const auto cVal = graph.createTemporaryValue(
                    {ValueType::Logic, idxW, false, LogicDomain::TwoState, {}});
                graph.addResult(cOp, cVal);
                slang::SVInt bits(static_cast<slang::bitwidth_t>(idxW), static_cast<uint64_t>(bitK), false);
                graph.setAttr(cOp, "constValue", bits.toString(slang::LiteralBase::Hex, true, idxW));
                core::detail::mergeFirrtlProvenance(graph, cOp, sop);
                const std::array<ValueId, 2> eqArgs{idx, cVal};
                graph.replaceOperands(sop, eqArgs);
                graph.setOpKind(sop, op::eq);
            }
        }
        changed = true;
    }
    return changed;
}

} // namespace

bool rewriteExtendedAssemblies(Graph& graph, std::size_t threads, bool keepDeclared)
{
    bool anyChanged = false;
    const auto prot = collectProtectedValues(graph, threads, keepDeclared);
    auto fireOps = collectFireProtectedOps(graph);

    // Phase 1: prefix narrowing + wide slice-only mux splitting + slice/zero-identity
    // fixed-point cascade (up to 6 rounds for 5-stage 32-bit OHToUInt zero trees).
    bool dirty = false;
    for (unsigned round = 0; round < 6; ++round) {
        bool roundChanged = false;
        if (round == 0) {
            roundChanged |= rewriteLowFanoutOneHotShiftSlices(graph, prot, fireOps, keepDeclared);
            roundChanged |= narrowExtendedPrefixes(graph, prot, keepDeclared);
        }
        roundChanged |= narrowCoveringSliceMuxes(graph, prot, fireOps, keepDeclared);
        roundChanged |= rewriteCrossFieldSlices(graph, prot, keepDeclared);
        roundChanged |= foldPostSliceIdentities(graph, fireOps, keepDeclared);
        if (round == 0) {
            roundChanged |= narrowZeroExtendedComparisons(graph, prot, keepDeclared);
        }
        if (roundChanged) {
            anyChanged = true;
            dirty = true;
        } else {
            break;
        }
    }

    if (dirty) {
        const auto firePost = collectFireProtectedOps(graph);
        anyChanged |= flattenNestedConcats(graph, firePost, keepDeclared);
        anyChanged |= eliminateDeadCode(graph, threads, false, keepDeclared);
        anyChanged |= cheapenGraph(graph, threads, keepDeclared);
        // One follow-up pass to narrow any prefixes/comparisons exposed by the cascade.
        const auto prot2 = collectProtectedValues(graph, threads, keepDeclared);
        const auto fire2 = collectFireProtectedOps(graph);
        bool postChanged = false;
        postChanged |= narrowExtendedPrefixes(graph, prot2, keepDeclared);
        postChanged |= rewriteLowFanoutOneHotShiftSlices(graph, prot2, fire2, keepDeclared);
        postChanged |= narrowCoveringSliceMuxes(graph, prot2, fire2, keepDeclared);
        postChanged |= rewriteCrossFieldSlices(graph, prot2, keepDeclared);
        postChanged |= foldPostSliceIdentities(graph, fire2, keepDeclared);
        postChanged |= narrowZeroExtendedComparisons(graph, prot2, keepDeclared);
        postChanged |= flattenNestedConcats(graph, fire2, keepDeclared);
        if (postChanged) {
            anyChanged = true;
            eliminateDeadCode(graph, threads, false, keepDeclared);
            cheapenGraph(graph, threads, keepDeclared);
        }
    }
    if (anyChanged) {
        cheapenGraph(graph, threads, keepDeclared);
        shareGraph(graph, threads, keepDeclared);
        eliminateDeadCode(graph, threads, false, keepDeclared);
        refreshReadAccesses(graph);
        if (graph.metadata(partition::decodeFamilyCountMetadata).has_value())
            partition::annotateDecodeFamilies(graph);
    }
    return anyChanged;
}

} // namespace wolvrix::lib::transform::simplify
