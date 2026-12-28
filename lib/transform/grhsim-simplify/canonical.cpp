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
#include <bit>
#include <cstdint>
#include <map>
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

constexpr int32_t kMaxConstWidth = 4096;
constexpr std::size_t kMaxControlFacts = 64;
constexpr std::size_t kMaxControlDepth = 8;
constexpr std::size_t kMaxControlVisits = 512;

template <typename Id>
std::size_t idCap(std::span<const Id> ids)
{
    return ids.empty() ? 1 : static_cast<std::size_t>(ids.back().index) + 1;
}

bool semanticAttr(std::string_view key)
{
    return key != sourceAttr && key != regionAttr && !core::detail::isFirrtlProvenanceKey(key);
}

bool hasSemanticAttrs(const Graph& graph, OperationId operation)
{
    for (const auto attr : graph.opAttrRange(operation))
        if (semanticAttr(attr.key())) return true;
    return false;
}

bool hasNonSliceSemanticAttrs(const Graph& graph, OperationId operation)
{
    for (const auto attr : graph.opAttrRange(operation))
        if (semanticAttr(attr.key()) && attr.key() != "sliceStart" && attr.key() != "sliceEnd")
            return true;
    return false;
}

bool isTwoStateScalar(const Graph& graph, ValueId value)
{
    return value &&
           graph.valueType(value) == ValueType::Logic &&
           graph.valueDomain(value) == LogicDomain::TwoState &&
           graph.valueShape(value).empty() &&
           graph.valueWidth(value) > 0;
}

bool isUnsignedBit(const Graph& graph, ValueId value)
{
    return isTwoStateScalar(graph, value) && graph.valueWidth(value) == 1 && !graph.valueSigned(value);
}

std::optional<slang::SVInt> getLiteral(const Graph& graph, ValueId value)
{
    ValueId views[16];
    std::size_t depth = 0;
    while (value && isTwoStateScalar(graph, value) && graph.valueWidth(value) <= kMaxConstWidth) {
        if (auto bits = detail::scalarLogicLiteral(graph, value, kMaxConstWidth)) {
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
        if (!def || graph.opKind(def) != op::assign || depth == std::size(views) ||
            graph.opOperands(def).size() != 1)
            break;
        const ValueId src = graph.opOperands(def).front();
        if (!isTwoStateScalar(graph, src)) break;
        const bool sameW = (graph.valueWidth(src) == graph.valueWidth(value));
        const bool isZExt = (readAttribute<bool>(graph, def, "grhsim.zeroExtend") == true) &&
                            !graph.valueSigned(src) && !graph.valueSigned(value) &&
                            graph.valueWidth(src) < graph.valueWidth(value);
        if (!sameW && !isZExt) break;
        views[depth++] = value;
        value = src;
    }
    return {};
}

bool isZeroLit(const std::optional<slang::SVInt>& bits)
{
    return bits && !bits->hasUnknown() && !static_cast<bool>(bits->reductionOr());
}

bool isAllOnesLit(const std::optional<slang::SVInt>& bits)
{
    return bits && !bits->hasUnknown() && static_cast<bool>(bits->reductionAnd());
}

bool isOneBitLit(const std::optional<slang::SVInt>& bits)
{
    return bits && !bits->hasUnknown() && bits->getBitWidth() == 1 && static_cast<bool>(bits->reductionOr());
}

// Mark all operations belonging to any event-driven fire tree (`edgeDetect`
// and joining `bitOr` nodes) plus constant true gates of eventless calls so
// canonicalization never disturbs `verifyFire()` canonical detector order.
std::vector<uint8_t> collectFireProtectedOps(const Graph& graph)
{
    std::vector<uint8_t> protectedOp(idCap(graph.operations()), 0);
    std::vector<ValueId> pending;
    // Snapshot operations since distributivity / nested-mux / mask-chain rewrites
    // append temporary operations, which can reallocate graph.operations().
    const std::vector<OperationId> ops(graph.operations().begin(), graph.operations().end());
    for (const auto operation : ops) {
        const auto kind = graph.opKind(operation);
        const bool isCall = kind == sim::op::systemTask || kind == sim::op::dpicCall;
        const bool hasFire = (sim::isWriter(kind) && kind != sim::op::latchWritePort) || isCall;
        if (!hasFire) continue;
        const auto operands = graph.opOperands(operation);
        if (!operands.empty()) pending.push_back(operands.front());
    }
    std::unordered_set<ValueId, ValueIdHash> visited;
    while (!pending.empty()) {
        const auto value = pending.back();
        pending.pop_back();
        if (!visited.insert(value).second) continue;
        const auto def = graph.valueDef(value);
        if (!def || def.index >= protectedOp.size()) continue;
        const auto kind = graph.opKind(def);
        if (kind == sim::op::edgeDetect || kind == op::constant) {
            protectedOp[def.index] = 1;
            continue;
        }
        if (kind == op::bitOr) {
            protectedOp[def.index] = 1;
            for (const auto arg : graph.opOperands(def)) pending.push_back(arg);
        }
    }
    return protectedOp;
}

std::vector<uint8_t> collectProtectedValues(const Graph& graph, const std::vector<uint8_t>& fireOps,
                                            std::size_t threads, bool keepDeclared)
{
    const auto values = graph.values();
    std::vector<uint8_t> prot(idCap(values), 0);
    parallelFor(values.size(), threads, [&](std::size_t i) {
        const auto v = values[i];
        const auto def = graph.valueDef(v);
        prot[v.index] = graph.valueIsInput(v) || graph.valueIsOutput(v) || graph.valueIsInout(v) ||
            (keepDeclared && (graph.isDeclaredSymbol(graph.valueSymbol(v)) ||
                              (def && graph.isDeclaredSymbol(graph.operationSymbol(def))))) ||
            (def && def.index < fireOps.size() && fireOps[def.index]);
    });
    for (const auto v : externalPortValues(graph))
        if (v.index < prot.size()) prot[v.index] = 1;
    for (const auto opId : graph.operations()) {
        const auto kind = graph.opKind(opId);
        if (kind == fixedPoint || kind == sim::op::edgeDetect) {
            for (const auto v : graph.opOperands(opId))
                if (v.index < prot.size()) prot[v.index] = 1;
        }
    }
    return prot;
}

// Strip single-level equal-width assign copies to find underlying producer.
ValueId stripCopy(const Graph& graph, ValueId v)
{
    for (unsigned hops = 0; hops < 8; ++hops) {
        const auto def = graph.valueDef(v);
        if (!def || graph.opKind(def) != op::assign) break;
        const auto args = graph.opOperands(def);
        if (args.size() != 1 || !graph.sameValueType(args[0], v)) break;
        v = args[0];
    }
    return v;
}

// Returns base value `x` if `v` is `bitNot(x)` (or 1-bit `logicNot(x)`) with same scalar type.
ValueId invertedSource(const Graph& graph, ValueId v)
{
    const auto def = graph.valueDef(stripCopy(graph, v));
    if (!def) return {};
    const auto kind = graph.opKind(def);
    if (kind != op::bitNot && kind != op::logicNot) return {};
    const auto args = graph.opOperands(def);
    if (args.size() != 1) return {};
    const auto src = args[0];
    if (kind == op::logicNot && (!isUnsignedBit(graph, v) || !isUnsignedBit(graph, src))) return {};
    if (!graph.sameValueType(src, v)) return {};
    return stripCopy(graph, src);
}

bool areComplements(const Graph& graph, ValueId a, ValueId b)
{
    const auto sa = stripCopy(graph, a);
    const auto sb = stripCopy(graph, b);
    return invertedSource(graph, sa) == sb || invertedSource(graph, sb) == sa;
}

void turnIntoConstant(Graph& graph, OperationId operation, bool allOnes)
{
    const auto result = graph.opResults(operation).front();
    const auto width = graph.valueWidth(result);
    std::vector<std::string> attrs;
    for (const auto attr : graph.opAttrRange(operation))
        if (semanticAttr(attr.key()) || attr.key() == regionAttr) attrs.emplace_back(attr.key());
    for (const auto& attr : attrs) graph.eraseAttr(operation, attr);
    graph.replaceOperands(operation, {});
    graph.setOpKind(operation, op::constant);
    if (allOnes) {
        slang::SVInt bits(static_cast<slang::bitwidth_t>(width), 0, false);
        bits = ~bits;
        graph.setAttr(operation, "constValue", bits.toString(slang::LiteralBase::Hex, true, width));
    } else {
        graph.setAttr(operation, "constValue", std::to_string(width) + "'h0");
    }
}

void turnIntoAssign(Graph& graph, OperationId operation, ValueId source)
{
    graph.eraseAttr(operation, partition::decodeFamilyAttr);
    graph.eraseAttr(operation, "grhsim.zeroExtend");
    graph.replaceOperands(operation, std::span(&source, 1));
    graph.setOpKind(operation, op::assign);
}

void turnIntoBitNot(Graph& graph, OperationId operation, ValueId source)
{
    graph.eraseAttr(operation, partition::decodeFamilyAttr);
    graph.replaceOperands(operation, std::span(&source, 1));
    graph.setOpKind(operation, op::bitNot);
}

struct ControlFact {
    ValueId base;
    bool value;
};

std::optional<bool> lookupFact(const Graph& graph, std::span<const ControlFact> facts, ValueId cond)
{
    const auto stripped = stripCopy(graph, cond);
    const auto inv = invertedSource(graph, stripped);
    for (auto it = facts.rbegin(); it != facts.rend(); ++it) {
        if (it->base == stripped) return it->value;
        if (inv && it->base == inv) return !it->value;
        if (invertedSource(graph, it->base) == stripped) return !it->value;
    }
    return std::nullopt;
}

// Resolves a single branch edge `arm` under known `facts` WITHOUT mutating
// any shared sub-operation globally (zero speculative duplication).
ValueId simplifyUnderFacts(
    const Graph& graph,
    ValueId arm,
    std::span<const ControlFact> facts,
    std::size_t depth,
    std::size_t& visits,
    const std::vector<uint8_t>& fireOps)
{
    if (depth >= kMaxControlDepth || visits >= kMaxControlVisits) return arm;
    ++visits;
    const auto def = graph.valueDef(arm);
    if (!def || (def.index < fireOps.size() && fireOps[def.index])) return arm;
    const auto kind = graph.opKind(def);
    const auto args = graph.opOperands(def);
    if (kind == op::assign && args.size() == 1 && graph.sameValueType(args[0], arm))
        return simplifyUnderFacts(graph, args[0], facts, depth + 1, visits, fireOps);
    if (kind == op::mux && args.size() == 3 && isUnsignedBit(graph, args[0])) {
        if (const auto known = lookupFact(graph, facts, args[0])) {
            const auto chosen = *known ? args[1] : args[2];
            if (graph.sameValueType(chosen, arm))
                return simplifyUnderFacts(graph, chosen, facts, depth + 1, visits, fireOps);
        }
    }
    if ((kind == op::bitAnd || kind == op::bitOr) && args.size() == 2 &&
        isUnsignedBit(graph, arm) && graph.sameValueType(args[0], arm) && graph.sameValueType(args[1], arm)) {
        for (std::size_t idx = 0; idx < 2; ++idx) {
            if (const auto known = lookupFact(graph, facts, args[idx])) {
                const auto other = args[1 - idx];
                if (kind == op::bitAnd && *known)
                    return simplifyUnderFacts(graph, other, facts, depth + 1, visits, fireOps);
                if (kind == op::bitOr && !*known)
                    return simplifyUnderFacts(graph, other, facts, depth + 1, visits, fireOps);
            }
        }
    }
    return arm;
}

bool pruneControlFacts(Graph& graph, const std::vector<uint8_t>& fireOps,
                       const std::vector<uint8_t>& protectedValue, bool keepDeclared)
{
    bool changed = false;
    std::vector<ControlFact> facts;
    facts.reserve(kMaxControlFacts);

    // Snapshot operations since distributivity / nested-mux / mask-chain rewrites
    // append temporary operations, which can reallocate graph.operations().
    const std::vector<OperationId> ops(graph.operations().begin(), graph.operations().end());
    for (const auto operation : ops) {
        if (operation.index < fireOps.size() && fireOps[operation.index]) continue;
        if (keepDeclared && graph.isDeclaredSymbol(graph.operationSymbol(operation))) continue;
        if (graph.opKind(operation) != op::mux) continue;
        const auto args = graph.opOperands(operation);
        const auto results = graph.opResults(operation);
        if (args.size() != 3 || results.size() != 1) continue;
        const auto result = results.front();
        if (!isUnsignedBit(graph, args[0]) || !isTwoStateScalar(graph, result)) continue;
        if (!graph.sameValueType(args[1], result) || !graph.sameValueType(args[2], result)) continue;

        const auto condBase = stripCopy(graph, args[0]);
        std::array<ValueId, 3> updated{args[0], args[1], args[2]};
        bool localChanged = false;

        for (int armIdx = 0; armIdx < 2; ++armIdx) {
            facts.clear();
            facts.push_back({condBase, armIdx == 0});
            std::size_t visits = 0;
            const auto simplified = simplifyUnderFacts(graph, updated[armIdx + 1], facts, 0, visits, fireOps);
            if (simplified != updated[armIdx + 1] && graph.sameValueType(simplified, result)) {
                updated[armIdx + 1] = simplified;
                localChanged = true;
            }
        }

        // Also check 2-level nested mux chains where the arm is exclusively used
        // (so propagating the outer fact into an inner private mux is sound).
        auto propagateIntoPrivateMux = [&](ValueId arm, bool outerVal) {
            const auto inner = graph.valueDef(arm);
            if (!inner || graph.opKind(inner) != op::mux) return;
            if (inner.index < fireOps.size() && fireOps[inner.index]) return;
            if (keepDeclared && graph.isDeclaredSymbol(graph.operationSymbol(inner))) return;
            if (arm.index < protectedValue.size() && protectedValue[arm.index]) return;
            if (graph.valueUsers(arm).size() != 1) return;
            const auto innerArgs = graph.opOperands(inner);
            if (innerArgs.size() != 3 || !isUnsignedBit(graph, innerArgs[0])) return;
            if (!graph.sameValueType(innerArgs[1], arm) || !graph.sameValueType(innerArgs[2], arm)) return;
            const auto innerCond = stripCopy(graph, innerArgs[0]);
            std::array<ValueId, 3> innerUpdated{innerArgs[0], innerArgs[1], innerArgs[2]};
            bool innerChanged = false;
            for (int subArm = 0; subArm < 2; ++subArm) {
                facts.clear();
                facts.push_back({condBase, outerVal});
                facts.push_back({innerCond, subArm == 0});
                std::size_t visits = 0;
                const auto simp = simplifyUnderFacts(graph, innerUpdated[subArm + 1], facts, 0, visits, fireOps);
                if (simp != innerUpdated[subArm + 1] && graph.sameValueType(simp, arm)) {
                    innerUpdated[subArm + 1] = simp;
                    innerChanged = true;
                }
            }
            if (innerChanged) {
                graph.replaceOperands(inner, innerUpdated);
                changed = true;
            }
        };

        if (localChanged) {
            if (updated[1] == updated[2]) {
                turnIntoAssign(graph, operation, updated[1]);
            } else {
                graph.replaceOperands(operation, updated);
            }
            changed = true;
        } else {
            propagateIntoPrivateMux(args[1], true);
            propagateIntoPrivateMux(args[2], false);
        }
    }
    return changed;
}

bool normalizeOneRound(Graph& graph, const std::vector<uint8_t>& fireOps,
                       const std::vector<uint8_t>& protectedValue, bool keepDeclared)
{
    bool changed = false;
    bool touchedDecode = false;

    // Snapshot operations since distributivity / nested-mux / mask-chain rewrites
    // append temporary operations, which can reallocate graph.operations().
    const std::vector<OperationId> ops(graph.operations().begin(), graph.operations().end());
    for (const auto operation : ops) {
        if (operation.index < fireOps.size() && fireOps[operation.index]) continue;
        if (keepDeclared && graph.isDeclaredSymbol(graph.operationSymbol(operation))) continue;
        const auto kind = graph.opKind(operation);
        if (kind == fixedPoint || sim::isWordOperation(kind) || operationEffect(graph, operation) != OpEffect::Pure)
            continue;
        const auto results = graph.opResults(operation);
        if (results.size() != 1) continue;
        const auto result = results.front();
        if (!isTwoStateScalar(graph, result)) continue;
        const auto args = graph.opOperands(operation);

        const bool hasDecodeAttr = graph.opAttrRange(operation).find(partition::decodeFamilyAttr).has_value();

        // 0a. Constant propagation through equal-width assign / unsigned zeroExtend.
        if (kind == op::assign && args.size() == 1) {
            bool extraAttr = false;
            for (const auto attr : graph.opAttrRange(operation)) {
                if (semanticAttr(attr.key()) && attr.key() != "grhsim.zeroExtend") {
                    extraAttr = true;
                    break;
                }
            }
            if (!extraAttr) {
                if (const auto lit = getLiteral(graph, result); lit && !lit->hasUnknown()) {
                    graph.eraseAttr(operation, "grhsim.zeroExtend");
                    graph.eraseAttr(operation, partition::decodeFamilyAttr);
                    graph.replaceOperands(operation, {});
                    graph.setOpKind(operation, op::constant);
                    graph.setAttr(operation, "constValue",
                                  lit->toString(slang::LiteralBase::Hex, true, graph.valueWidth(result)));
                    changed = true;
                    continue;
                }
            }
            continue;
        }

        // 0b. Reduction simplifications on constant / 1-bit / zero-extended inputs.
        if ((kind == op::reduceOr || kind == op::reduceAnd) && args.size() == 1 &&
            isUnsignedBit(graph, result) && isTwoStateScalar(graph, args[0]) &&
            !hasSemanticAttrs(graph, operation)) {
            if (const auto lit = getLiteral(graph, args[0]); lit && !lit->hasUnknown()) {
                const bool bitVal = (kind == op::reduceOr)
                    ? static_cast<bool>(lit->reductionOr())
                    : static_cast<bool>(lit->reductionAnd());
                turnIntoConstant(graph, operation, bitVal);
                changed = true;
                continue;
            }
            const auto src = stripCopy(graph, args[0]);
            if (isUnsignedBit(graph, src)) {
                turnIntoAssign(graph, operation, src);
                changed = true;
                continue;
            }
            if (const auto sDef = graph.valueDef(src);
                sDef && graph.opKind(sDef) == op::assign && graph.opOperands(sDef).size() == 1 &&
                readAttribute<bool>(graph, sDef, "grhsim.zeroExtend") == true &&
                !graph.valueSigned(src)) {
                const auto inner = graph.opOperands(sDef).front();
                if (isTwoStateScalar(graph, inner) && !graph.valueSigned(inner) &&
                    graph.valueWidth(inner) < graph.valueWidth(src)) {
                    if (kind == op::reduceAnd) {
                        turnIntoConstant(graph, operation, false);
                    } else if (isUnsignedBit(graph, inner)) {
                        turnIntoAssign(graph, operation, inner);
                    } else {
                        graph.replaceOperands(operation, std::span(&inner, 1));
                    }
                    changed = true;
                    continue;
                }
            }
            continue;
        }

        // 1. 1-bit eq/ne normalization & logicNot -> bitNot.
        if ((kind == op::eq || kind == op::ne) && args.size() == 2 && isUnsignedBit(graph, result)) {
            if (isUnsignedBit(graph, args[0]) && isUnsignedBit(graph, args[1])) {
                auto tryConst = [&](ValueId var, ValueId cVal) -> bool {
                    const auto lit = getLiteral(graph, cVal);
                    if (!lit || lit->hasUnknown()) return false;
                    const bool isZero = isZeroLit(lit);
                    const bool isOne = isOneBitLit(lit);
                    if (!isZero && !isOne) return false;
                    const bool wantInvert = (kind == op::eq) ? isZero : isOne;
                    if (wantInvert) turnIntoBitNot(graph, operation, var);
                    else turnIntoAssign(graph, operation, var);
                    if (hasDecodeAttr) touchedDecode = true;
                    return true;
                };
                if (tryConst(args[0], args[1]) || tryConst(args[1], args[0])) {
                    changed = true;
                    continue;
                }
                if (stripCopy(graph, args[0]) == stripCopy(graph, args[1])) {
                    turnIntoConstant(graph, operation, kind == op::eq);
                    if (hasDecodeAttr) touchedDecode = true;
                    changed = true;
                    continue;
                }
                if (areComplements(graph, args[0], args[1])) {
                    turnIntoConstant(graph, operation, kind == op::ne);
                    if (hasDecodeAttr) touchedDecode = true;
                    changed = true;
                    continue;
                }
            }
            continue;
        }

        if (kind == op::logicNot && args.size() == 1 && isUnsignedBit(graph, result) && isUnsignedBit(graph, args[0]) &&
            !hasSemanticAttrs(graph, operation)) {
            turnIntoBitNot(graph, operation, args[0]);
            changed = true;
            continue;
        }

        // 2. Double negation: bitNot(bitNot(x)) -> assign(x).
        if (kind == op::bitNot && args.size() == 1 && graph.sameValueType(args[0], result) &&
            !hasSemanticAttrs(graph, operation)) {
            if (const auto inner = invertedSource(graph, args[0]); inner && graph.sameValueType(inner, result)) {
                turnIntoAssign(graph, operation, inner);
                changed = true;
                continue;
            }
            continue;
        }

        // 3. Bitwise identities, complements, and absorption on equal-type two-state scalars.
        if ((kind == op::bitAnd || kind == op::bitOr || kind == op::bitXor || kind == op::bitXnor) &&
            args.size() == 2 && graph.sameValueType(args[0], result) && graph.sameValueType(args[1], result) &&
            !hasSemanticAttrs(graph, operation)) {
            const auto a = stripCopy(graph, args[0]);
            const auto b = stripCopy(graph, args[1]);
            // Self identities.
            if (a == b) {
                if (kind == op::bitAnd || kind == op::bitOr) turnIntoAssign(graph, operation, a);
                else turnIntoConstant(graph, operation, kind == op::bitXnor);
                changed = true;
                continue;
            }
            // Complement identities: x & ~x -> 0, x | ~x -> ~0, x ^ ~x -> ~0, x ~^ ~x -> 0.
            if (areComplements(graph, a, b)) {
                turnIntoConstant(graph, operation, kind == op::bitOr || kind == op::bitXor);
                changed = true;
                continue;
            }
            // Constant absorption / identity.
            auto tryConst = [&](ValueId var, ValueId cVal) -> bool {
                const auto lit = getLiteral(graph, cVal);
                if (!lit || lit->hasUnknown()) return false;
                if (isZeroLit(lit)) {
                    if (kind == op::bitAnd) turnIntoConstant(graph, operation, false);
                    else if (kind == op::bitOr || kind == op::bitXor) turnIntoAssign(graph, operation, var);
                    else turnIntoBitNot(graph, operation, var);
                    return true;
                }
                if (isAllOnesLit(lit)) {
                    if (kind == op::bitAnd || kind == op::bitXnor) turnIntoAssign(graph, operation, var);
                    else if (kind == op::bitOr) turnIntoConstant(graph, operation, true);
                    else turnIntoBitNot(graph, operation, var);
                    return true;
                }
                return false;
            };
            if (tryConst(args[0], args[1]) || tryConst(args[1], args[0])) {
                changed = true;
                continue;
            }
            // Absorption & idempotent nested AND/OR:
            //   a & (a | b) -> a, a | (a & b) -> a
            //   a & (~a | b) -> a & b, a | (~a & b) -> a | b
            //   a & (a & b) -> a & b, a | (a | b) -> a | b
            if (kind == op::bitAnd || kind == op::bitOr) {
                const auto dual = (kind == op::bitAnd) ? op::bitOr : op::bitAnd;
                auto tryAbsorb = [&](ValueId outer, ValueId innerVal) -> bool {
                    const auto innerDef = graph.valueDef(stripCopy(graph, innerVal));
                    if (!innerDef || (innerDef.index < fireOps.size() && fireOps[innerDef.index])) return false;
                    const auto innerKind = graph.opKind(innerDef);
                    if (innerKind != dual && innerKind != kind) return false;
                    const auto iArgs = graph.opOperands(innerDef);
                    if (iArgs.size() != 2 || !graph.sameValueType(iArgs[0], result) ||
                        !graph.sameValueType(iArgs[1], result))
                        return false;
                    const auto x = stripCopy(graph, iArgs[0]);
                    const auto y = stripCopy(graph, iArgs[1]);
                    if (innerKind == dual) {
                        if (x == outer || y == outer) {
                            turnIntoAssign(graph, operation, outer);
                            return true;
                        }
                        if (areComplements(graph, x, outer)) {
                            const std::array repl{outer, iArgs[1]};
                            graph.replaceOperands(operation, repl);
                            return true;
                        }
                        if (areComplements(graph, y, outer)) {
                            const std::array repl{outer, iArgs[0]};
                            graph.replaceOperands(operation, repl);
                            return true;
                        }
                    } else {
                        // Same op: a & (a & b) -> a & b; a & (~a & b) -> 0.
                        if (areComplements(graph, x, outer) || areComplements(graph, y, outer)) {
                            turnIntoConstant(graph, operation, kind == op::bitOr);
                            return true;
                        }
                        if (x == outer) {
                            const std::array repl{outer, iArgs[1]};
                            graph.replaceOperands(operation, repl);
                            return true;
                        }
                        if (y == outer) {
                            const std::array repl{outer, iArgs[0]};
                            graph.replaceOperands(operation, repl);
                            return true;
                        }
                    }
                    return false;
                };
                if (tryAbsorb(a, args[1]) || tryAbsorb(b, args[0])) {
                    changed = true;
                    continue;
                }

                // Chained constant mask folding:
                //   (x & M1) & M2 -> x & (M1 & M2), (x | M1) | M2 -> x | (M1 | M2).
                auto tryFoldConstChain = [&](ValueId innerVal, ValueId outerConstVal) -> bool {
                    const auto outerLit = getLiteral(graph, outerConstVal);
                    if (!outerLit || outerLit->hasUnknown()) return false;
                    const auto innerDef = graph.valueDef(stripCopy(graph, innerVal));
                    if (!innerDef || graph.opKind(innerDef) != kind) return false;
                    if (innerDef.index < fireOps.size() && fireOps[innerDef.index]) return false;
                    const auto iArgs = graph.opOperands(innerDef);
                    if (iArgs.size() != 2 || !graph.sameValueType(iArgs[0], result) ||
                        !graph.sameValueType(iArgs[1], result))
                        return false;
                    for (int side = 0; side < 2; ++side) {
                        const auto innerLit = getLiteral(graph, iArgs[side]);
                        if (!innerLit || innerLit->hasUnknown()) continue;
                        if (innerLit->getBitWidth() != outerLit->getBitWidth()) continue;
                        const slang::SVInt combined = (kind == op::bitAnd)
                            ? (*innerLit & *outerLit)
                            : (*innerLit | *outerLit);
                        if (!static_cast<bool>(combined.reductionOr())) {
                            if (kind == op::bitAnd) {
                                turnIntoConstant(graph, operation, false);
                                return true;
                            }
                            turnIntoAssign(graph, operation, iArgs[1 - side]);
                            return true;
                        }
                        if (static_cast<bool>(combined.reductionAnd())) {
                            if (kind == op::bitOr) {
                                turnIntoConstant(graph, operation, true);
                                return true;
                            }
                            turnIntoAssign(graph, operation, iArgs[1 - side]);
                            return true;
                        }
                        const auto cOp = graph.createTemporaryOperation(op::constant);
                        const auto cVal = graph.createTemporaryValue(graph.valueLogicalType(result));
                        graph.addResult(cOp, cVal);
                        graph.setAttr(cOp, "constValue",
                            combined.toString(slang::LiteralBase::Hex, true, combined.getBitWidth()));
                        const std::array repl{iArgs[1 - side], cVal};
                        graph.replaceOperands(operation, repl);
                        return true;
                    }
                    return false;
                };
                if (tryFoldConstChain(args[0], args[1]) || tryFoldConstChain(args[1], args[0])) {
                    changed = true;
                    continue;
                }

                // Boolean distributivity & complementary absorption:
                //   (u & x) | (~u & x) -> x,  (u | x) & (~u | x) -> x   (0 new ops!)
                //   (u & x) | (v & x)  -> (u | v) & x when both inner ops are single-use (-1 op!).
                const auto aDef = graph.valueDef(a);
                const auto bDef = graph.valueDef(b);
                if (aDef && bDef && graph.opKind(aDef) == dual && graph.opKind(bDef) == dual &&
                    !(aDef.index < fireOps.size() && fireOps[aDef.index]) &&
                    !(bDef.index < fireOps.size() && fireOps[bDef.index])) {
                    const auto aArgs = graph.opOperands(aDef);
                    const auto bArgs = graph.opOperands(bDef);
                    if (aArgs.size() == 2 && bArgs.size() == 2 &&
                        graph.sameValueType(aArgs[0], result) && graph.sameValueType(aArgs[1], result) &&
                        graph.sameValueType(bArgs[0], result) && graph.sameValueType(bArgs[1], result)) {
                        const std::array as{stripCopy(graph, aArgs[0]), stripCopy(graph, aArgs[1])};
                        const std::array bs{stripCopy(graph, bArgs[0]), stripCopy(graph, bArgs[1])};
                        bool factored = false;
                        for (int ia = 0; ia < 2 && !factored; ++ia) {
                            for (int ib = 0; ib < 2 && !factored; ++ib) {
                                if (as[ia] != bs[ib]) continue;
                                const ValueId common = aArgs[ia];
                                const ValueId u = aArgs[1 - ia];
                                const ValueId v = bArgs[1 - ib];
                                if (areComplements(graph, u, v)) {
                                    turnIntoAssign(graph, operation, common);
                                    factored = true;
                                } else if (graph.valueUsers(a).size() == 1 && graph.valueUsers(b).size() == 1) {
                                    const auto uvOp = graph.createTemporaryOperation(kind);
                                    const auto uvVal = graph.createTemporaryValue(graph.valueLogicalType(result));
                                    graph.addOperand(uvOp, u);
                                    graph.addOperand(uvOp, v);
                                    graph.addResult(uvOp, uvVal);
                                    core::detail::mergeFirrtlProvenance(graph, uvOp, operation);
                                    const std::array repl{uvVal, common};
                                    graph.replaceOperands(operation, repl);
                                    graph.setOpKind(operation, dual);
                                    factored = true;
                                }
                            }
                        }
                        if (factored) {
                            changed = true;
                            continue;
                        }
                    }
                }
            }
            continue;
        }

        // 3b. sliceStatic through constant bitwise mask:
        //     slice(x & M, hi, lo) -> 0 if M[hi:lo]==0, slice(x, hi, lo) if M[hi:lo]==~0!
        //     slice(x | M, hi, lo) -> ~0 if M[hi:lo]==~0, slice(x, hi, lo) if M[hi:lo]==0!
        //     slice(x ^ M, hi, lo) -> slice(x, hi, lo) if M[hi:lo]==0!
        if (kind == op::sliceStatic && args.size() == 1) {
            const auto st = readAttribute<int64_t>(graph, operation, "sliceStart");
            const auto en = readAttribute<int64_t>(graph, operation, "sliceEnd");
            if (st && en && *st >= 0 && *en >= *st) {
                const auto src = stripCopy(graph, args[0]);
                const auto srcDef = graph.valueDef(src);
                if (srcDef && !(srcDef.index < fireOps.size() && fireOps[srcDef.index])) {
                    const auto sk = graph.opKind(srcDef);
                    const auto sArgs = graph.opOperands(srcDef);
                    if ((sk == op::bitAnd || sk == op::bitOr || sk == op::bitXor) && sArgs.size() == 2 &&
                        isTwoStateScalar(graph, src) && *en < graph.valueWidth(src) &&
                        graph.sameValueType(sArgs[0], src) && graph.sameValueType(sArgs[1], src)) {
                        for (int side = 0; side < 2; ++side) {
                            const auto lit = getLiteral(graph, sArgs[side]);
                            if (!lit || lit->hasUnknown()) continue;
                            if (*en >= static_cast<int64_t>(lit->getBitWidth())) continue;
                            const auto sub = lit->slice(static_cast<int32_t>(*en), static_cast<int32_t>(*st));
                            const bool subZero = !static_cast<bool>(sub.reductionOr());
                            const bool subAll1 = static_cast<bool>(sub.reductionAnd());
                            if (sk == op::bitAnd && subZero) {
                                graph.eraseAttr(operation, "sliceStart");
                                graph.eraseAttr(operation, "sliceEnd");
                                turnIntoConstant(graph, operation, false);
                                changed = true;
                                break;
                            }
                            if (sk == op::bitOr && subAll1) {
                                graph.eraseAttr(operation, "sliceStart");
                                graph.eraseAttr(operation, "sliceEnd");
                                turnIntoConstant(graph, operation, true);
                                changed = true;
                                break;
                            }
                            if ((sk == op::bitAnd && subAll1) || ((sk == op::bitOr || sk == op::bitXor) && subZero)) {
                                const ValueId bypass = sArgs[1 - side];
                                graph.replaceOperands(operation, std::span(&bypass, 1));
                                changed = true;
                                break;
                            }
                        }
                    }
                }
            }
            continue;
        }

        // 4. Mux polarity & 1-bit Boolean mux canonicalization.
        if (kind == op::mux && args.size() == 3 && isUnsignedBit(graph, args[0]) &&
            graph.sameValueType(args[1], result) && graph.sameValueType(args[2], result) &&
            !hasSemanticAttrs(graph, operation)) {
            if (const auto cLit = getLiteral(graph, args[0]); cLit && !cLit->hasUnknown()) {
                turnIntoAssign(graph, operation, isZeroLit(cLit) ? args[2] : args[1]);
                changed = true;
                continue;
            }
            if (stripCopy(graph, args[1]) == stripCopy(graph, args[2])) {
                turnIntoAssign(graph, operation, args[1]);
                changed = true;
                continue;
            }
            // mux(~c, t, f) -> mux(c, f, t) (zero new ops; normalizes polarity for CSE & control facts).
            if (const auto rawCond = invertedSource(graph, args[0]); rawCond && isUnsignedBit(graph, rawCond)) {
                const std::array swapped{rawCond, args[2], args[1]};
                graph.replaceOperands(operation, swapped);
                changed = true;
                continue;
            }
            // Shared-arm nested mux collapse (single-use inner mux):
            //   mux(c, mux(c2, t, f), f) -> mux(c & c2, t, f)
            //   mux(c, t, mux(c2, t, f)) -> mux(c | c2, t, f)
            {
                auto tryCollapseNestedMux = [&](bool innerOnTrue) -> bool {
                    const ValueId innerVal = innerOnTrue ? args[1] : args[2];
                    const ValueId outerOther = stripCopy(graph, innerOnTrue ? args[2] : args[1]);
                    const ValueId innerStripped = stripCopy(graph, innerVal);
                    const auto innerDef = graph.valueDef(innerStripped);
                    if (!innerDef || graph.opKind(innerDef) != op::mux) return false;
                    if (innerDef.index < fireOps.size() && fireOps[innerDef.index]) return false;
                    if (graph.valueUsers(innerStripped).size() != 1) return false;
                    const auto iArgs = graph.opOperands(innerDef);
                    if (iArgs.size() != 3 || !isUnsignedBit(graph, iArgs[0]) ||
                        !graph.sameValueType(iArgs[1], result) || !graph.sameValueType(iArgs[2], result))
                        return false;
                    if (innerOnTrue && stripCopy(graph, iArgs[2]) == outerOther) {
                        const auto cOp = graph.createTemporaryOperation(op::bitAnd);
                        const auto cVal = graph.createTemporaryValue(
                            {ValueType::Logic, 1, false, LogicDomain::TwoState, {}});
                        graph.addOperand(cOp, args[0]);
                        graph.addOperand(cOp, iArgs[0]);
                        graph.addResult(cOp, cVal);
                        core::detail::mergeFirrtlProvenance(graph, cOp, operation);
                        const std::array repl{cVal, iArgs[1], args[2]};
                        graph.replaceOperands(operation, repl);
                        return true;
                    }
                    if (!innerOnTrue && stripCopy(graph, iArgs[1]) == outerOther) {
                        const auto cOp = graph.createTemporaryOperation(op::bitOr);
                        const auto cVal = graph.createTemporaryValue(
                            {ValueType::Logic, 1, false, LogicDomain::TwoState, {}});
                        graph.addOperand(cOp, args[0]);
                        graph.addOperand(cOp, iArgs[0]);
                        graph.addResult(cOp, cVal);
                        core::detail::mergeFirrtlProvenance(graph, cOp, operation);
                        const std::array repl{cVal, args[1], iArgs[2]};
                        graph.replaceOperands(operation, repl);
                        return true;
                    }
                    return false;
                };
                if (tryCollapseNestedMux(true) || tryCollapseNestedMux(false)) {
                    changed = true;
                    continue;
                }
            }
            if (isUnsignedBit(graph, result)) {
                const auto c = stripCopy(graph, args[0]);
                const auto t = stripCopy(graph, args[1]);
                const auto f = stripCopy(graph, args[2]);
                const auto tLit = getLiteral(graph, t);
                const auto fLit = getLiteral(graph, f);
                if (isOneBitLit(tLit) && isZeroLit(fLit)) {
                    turnIntoAssign(graph, operation, args[0]);
                    changed = true;
                    continue;
                }
                if (isZeroLit(tLit) && isOneBitLit(fLit)) {
                    turnIntoBitNot(graph, operation, args[0]);
                    changed = true;
                    continue;
                }
                if (t == c || isOneBitLit(tLit)) {
                    const std::array inputs{args[0], args[2]};
                    graph.replaceOperands(operation, inputs);
                    graph.setOpKind(operation, op::bitOr);
                    changed = true;
                    continue;
                }
                if (f == c || isZeroLit(fLit)) {
                    const std::array inputs{args[0], args[1]};
                    graph.replaceOperands(operation, inputs);
                    graph.setOpKind(operation, op::bitAnd);
                    changed = true;
                    continue;
                }
                if (areComplements(graph, c, t) && isZeroLit(fLit)) {
                    turnIntoConstant(graph, operation, false);
                    changed = true;
                    continue;
                }
                if (areComplements(graph, c, f) && isOneBitLit(tLit)) {
                    turnIntoConstant(graph, operation, true);
                    changed = true;
                    continue;
                }
            }
        }
    }

    (void)touchedDecode;
    return changed;
}

// Tree-balance deep single-use priority-mux chains (N >= 8, e.g. #1 CP Task 685's
// 24-deep serial cmov priority encoders!):
//   mux(c_0, v_0, mux(c_1, v_1, ... mux(c_{N-1}, v_{N-1}, fallback)))
//   == mux(Any(0..N-1), ValWhenAny(0..N-1), fallback)
// Uses EXACTLY N muxes (0 extra muxes!) and cuts serial depth N -> ceil(log2(N)) + 1!
bool balancePriorityMuxChains(Graph& graph, const std::vector<uint8_t>& fireOps, bool keepDeclared)
{
    constexpr std::size_t kMinChainLen = 8;
    bool changed = false;

    auto isEligibleMux = [&](OperationId opId, ValueId expectedTypeRef) -> bool {
        if (!opId || graph.opKind(opId) != op::mux) return false;
        if (opId.index < fireOps.size() && fireOps[opId.index]) return false;
        if (keepDeclared && graph.isDeclaredSymbol(graph.operationSymbol(opId))) return false;
        if (hasSemanticAttrs(graph, opId)) return false;
        const auto res = graph.opResults(opId);
        const auto args = graph.opOperands(opId);
        if (res.size() != 1 || args.size() != 3) return false;
        if (!isUnsignedBit(graph, args[0]) || !isTwoStateScalar(graph, res[0]) ||
            graph.valueWidth(res[0]) > 64)
            return false;
        if (!graph.sameValueType(args[1], res[0]) || !graph.sameValueType(args[2], res[0]))
            return false;
        if (expectedTypeRef && !graph.sameValueType(res[0], expectedTypeRef))
            return false;
        return true;
    };

    // Snapshot operation list since we append new balanced tree ops during the sweep.
    const std::vector<OperationId> ops(graph.operations().begin(), graph.operations().end());
    for (const auto rootOp : ops) {
        if (!isEligibleMux(rootOp, {})) continue;
        const ValueId rootRes = graph.opResults(rootOp).front();

        // Only trigger at the true root of a maximal single-use priority chain.
        bool isChainInterior = false;
        if (graph.valueUsers(rootRes).size() == 1) {
            const auto& u = graph.valueUsers(rootRes).front();
            if (isEligibleMux(u.operation, rootRes)) {
                const auto uArgs = graph.opOperands(u.operation);
                if (uArgs.size() == 3 && uArgs[2] == rootRes)
                    isChainInterior = true;
            }
        }
        if (isChainInterior) continue;

        struct Entry {
            ValueId cond;
            ValueId val;
        };
        std::vector<Entry> chain;
        std::unordered_set<uint32_t> chainResSet;
        OperationId cur = rootOp;
        ValueId fallback{};
        while (chain.size() < 256) {
            const auto cArgs = graph.opOperands(cur);
            chain.push_back({cArgs[0], cArgs[1]});
            chainResSet.insert(graph.opResults(cur).front().index);
            const ValueId nextVal = cArgs[2];
            const auto nextDef = graph.valueDef(nextVal);
            if (nextDef && graph.valueUsers(nextVal).size() == 1 && isEligibleMux(nextDef, rootRes) &&
                !chainResSet.contains(nextVal.index)) {
                cur = nextDef;
            } else {
                fallback = nextVal;
                break;
            }
        }

        if (chain.size() < kMinChainLen || !fallback) continue;

        // Preserve <= 31-deep unsigned constant-valued priority encoders in serial
        // form so Stage-2 `LocalPriorityCtz` collapses them into a single `tzcnt`
        // (`std::countr_zero`) instead of a balanced cmov tree. Non-constant
        // data-mux chains and > 31-deep chains are still tree-balanced here.
        if (!graph.valueSigned(rootRes) && chain.size() <= 31) {
            auto isTwoStateConst = [&](ValueId v) -> bool {
                const auto lit = getLiteral(graph, stripCopy(graph, v));
                return lit && !lit->hasUnknown() && lit->getBitWidth() <= 64;
            };
            if (isTwoStateConst(fallback)) {
                bool allConstVals = true;
                for (const auto& e : chain) {
                    if (!isTwoStateConst(e.val)) {
                        allConstVals = false;
                        break;
                    }
                }
                if (allConstVals) continue;
            }
        }

        // Safety: verify no condition/value references an intermediate mux result (impossible in a DAG
        // with single-use interiors, checked defensively anyway).
        bool safe = !chainResSet.contains(fallback.index);
        for (const auto& e : chain) {
            if (chainResSet.contains(e.cond.index) || chainResSet.contains(e.val.index)) {
                safe = false;
                break;
            }
        }
        if (!safe) continue;

        const LogicalType valType = graph.valueLogicalType(rootRes);
        const LogicalType bitType{ValueType::Logic, 1, false, LogicDomain::TwoState, {}};

        auto buildNode = [&](auto& self, std::size_t lo, std::size_t hi) -> std::pair<ValueId, ValueId> {
            if (lo == hi)
                return {chain[lo].cond, chain[lo].val};
            const std::size_t mid = lo + (hi - lo) / 2;
            const auto [anyL, valL] = self(self, lo, mid);
            const auto [anyR, valR] = self(self, mid + 1, hi);

            const auto orOp = graph.createTemporaryOperation(op::bitOr);
            const auto anyAll = graph.createTemporaryValue(bitType);
            graph.addOperand(orOp, anyL);
            graph.addOperand(orOp, anyR);
            graph.addResult(orOp, anyAll);
            core::detail::mergeFirrtlProvenance(graph, orOp, rootOp);

            const auto mOp = graph.createTemporaryOperation(op::mux);
            const auto valAll = graph.createTemporaryValue(valType);
            graph.addOperand(mOp, anyL);
            graph.addOperand(mOp, valL);
            graph.addOperand(mOp, valR);
            graph.addResult(mOp, valAll);
            core::detail::mergeFirrtlProvenance(graph, mOp, rootOp);

            return {anyAll, valAll};
        };

        const auto [anyAll, valAll] = buildNode(buildNode, 0, chain.size() - 1);
        const std::array rootRepl{anyAll, valAll, fallback};
        graph.replaceOperands(rootOp, rootRepl);
        changed = true;
    }

    return changed;
}

} // namespace

bool canonicalizeGraph(Graph& graph, std::size_t threads, bool keepDeclared, const CanonicalOptions& options)
{
    bool anyChanged = false;
    for (unsigned round = 0; round < 2; ++round) {
        const auto fireOps = collectFireProtectedOps(graph);
        const auto prot = collectProtectedValues(graph, fireOps, threads, keepDeclared);
        bool roundChanged = false;
        roundChanged |= normalizeOneRound(graph, fireOps, prot, keepDeclared);
        roundChanged |= pruneControlFacts(graph, fireOps, prot, keepDeclared);
        if (round == 0 && options.balanceMux) {
            if (balancePriorityMuxChains(graph, fireOps, keepDeclared)) {
                roundChanged = true;
                eliminateDeadCode(graph, threads, false, keepDeclared);
            }
        }
        if (roundChanged) {
            // Collapse newly created assign copies and merge canonicalized commutative ops.
            roundChanged |= cheapenGraph(graph, threads, keepDeclared);
            roundChanged |= shareGraph(graph, threads, keepDeclared);
        }
        anyChanged |= roundChanged;
        if (!roundChanged) break;
    }
    if (anyChanged) {
        refreshReadAccesses(graph);
        if (graph.metadata(partition::decodeFamilyCountMetadata).has_value())
            partition::annotateDecodeFamilies(graph);
    }
    return anyChanged;
}

namespace {

struct ParsedUnsignedInterval {
    OperationId andOp{};
    ValueId predicate{};
    ValueId input{};
    OperationId lowerOp{};
    OperationId upperOp{};
    ValueId lowerLitVal{};
    ValueId upperLitVal{};
    slang::SVInt lower{1, 0, false};
    slang::SVInt upper{1, 0, false};
    int32_t width = 0;
};

std::optional<ParsedUnsignedInterval> matchUnsignedInterval(const Graph& graph, OperationId andOp)
{
    const auto k = graph.opKind(andOp);
    if (k != op::bitAnd && k != op::logicAnd) return std::nullopt;
    const auto args = graph.opOperands(andOp);
    const auto res = graph.opResults(andOp);
    if (args.size() != 2 || res.size() != 1 || !isUnsignedBit(graph, res.front()))
        return std::nullopt;

    struct Bound {
        bool isLower = false;
        OperationId cmpOp{};
        ValueId input{};
        ValueId litVal{};
        slang::SVInt val{1, 0, false};
        int32_t width = 0;
    };

    auto parse = [&](ValueId pred) -> std::optional<Bound> {
        const auto def = graph.valueDef(pred);
        if (!def) return std::nullopt;
        const auto ck = graph.opKind(def);
        const auto ca = graph.opOperands(def);
        if (ca.size() != 2) return std::nullopt;
        if (!isTwoStateScalar(graph, ca[0]) || !isTwoStateScalar(graph, ca[1]) ||
            graph.valueSigned(ca[0]) || graph.valueSigned(ca[1]))
            return std::nullopt;
        const int32_t w = graph.valueWidth(ca[0]);
        if (w <= 0 || w > 64 || graph.valueWidth(ca[1]) != w)
            return std::nullopt;
        if (ck == op::ge) {
            if (auto lit = getLiteral(graph, ca[1]); lit && lit->getBitWidth() == static_cast<uint32_t>(w))
                return Bound{true, def, ca[0], ca[1], *lit, w};
        } else if (ck == op::le) {
            if (auto lit = getLiteral(graph, ca[0]); lit && lit->getBitWidth() == static_cast<uint32_t>(w))
                return Bound{true, def, ca[1], ca[0], *lit, w};
        } else if (ck == op::lt) {
            if (auto lit = getLiteral(graph, ca[1]); lit && lit->getBitWidth() == static_cast<uint32_t>(w))
                return Bound{false, def, ca[0], ca[1], *lit, w};
        } else if (ck == op::gt) {
            if (auto lit = getLiteral(graph, ca[0]); lit && lit->getBitWidth() == static_cast<uint32_t>(w))
                return Bound{false, def, ca[1], ca[0], *lit, w};
        }
        return std::nullopt;
    };

    auto b0 = parse(args[0]);
    auto b1 = parse(args[1]);
    if (!b0 || !b1 || b0->isLower == b1->isLower || b0->input != b1->input || b0->width != b1->width)
        return std::nullopt;
    const Bound& lo = b0->isLower ? *b0 : *b1;
    const Bound& hi = b0->isLower ? *b1 : *b0;
    const uint64_t loU = lo.val.as<uint64_t>().value();
    const uint64_t hiU = hi.val.as<uint64_t>().value();
    if (loU >= hiU) return std::nullopt;

    return ParsedUnsignedInterval{
        andOp, res.front(), lo.input, lo.cmpOp, hi.cmpOp,
        lo.litVal, hi.litVal, lo.val, hi.val, lo.width
    };
}

bool feeds64bRegisterWrite(const Graph& graph, ValueId start, uint32_t maxHops = 5)
{
    std::vector<std::pair<ValueId, uint32_t>> stack{{start, 0}};
    std::unordered_set<uint32_t> visited;
    visited.insert(start.index);
    while (!stack.empty()) {
        const auto [v, hops] = stack.back();
        stack.pop_back();
        for (const auto& u : graph.valueUsers(v)) {
            const auto uk = graph.opKind(u.operation);
            if (uk == sim::op::registerWritePort) {
                const auto decl = graph.opOperands(u.operation);
                // Check target register width (write data is last operand for unmasked registerWritePort).
                if (decl.size() >= 3 && graph.valueWidth(decl[2]) == 64)
                    return true;
                continue;
            }
            if (hops >= maxHops) continue;
            if (uk == op::bitAnd || uk == op::bitOr || uk == op::logicAnd || uk == op::logicOr ||
                uk == op::bitNot || uk == op::logicNot || uk == op::mux || uk == op::assign) {
                for (const auto r : graph.opResults(u.operation)) {
                    if (visited.insert(r.index).second)
                        stack.emplace_back(r, hops + 1);
                }
            }
        }
    }
    return false;
}

// Bounded necessary-literal set (up to 8 literals per polarity) for P8B.2a.
struct BoolLit {
    uint32_t valueIndex = 0;
    bool negated = false;
    bool operator==(const BoolLit&) const = default;
    bool operator<(const BoolLit& o) const {
        return valueIndex != o.valueIndex ? valueIndex < o.valueIndex : negated < o.negated;
    }
    BoolLit inv() const { return {valueIndex, !negated}; }
};

struct SmallLitSet {
    static constexpr std::size_t kCap = 8;
    std::array<BoolLit, kCap> data{};
    uint8_t size = 0;

    bool contains(BoolLit lit) const {
        for (uint8_t i = 0; i < size; ++i)
            if (data[i] == lit) return true;
        return false;
    }
    void insert(BoolLit lit) {
        if (contains(lit) || size >= kCap) return;
        data[size++] = lit;
    }
    static SmallLitSet setUnion(const SmallLitSet& a, const SmallLitSet& b) {
        SmallLitSet out = a;
        for (uint8_t i = 0; i < b.size && out.size < kCap; ++i)
            out.insert(b.data[i]);
        return out;
    }
    static SmallLitSet setIntersect(const SmallLitSet& a, const SmallLitSet& b) {
        SmallLitSet out;
        for (uint8_t i = 0; i < a.size; ++i)
            if (b.contains(a.data[i])) out.insert(a.data[i]);
        return out;
    }
    static bool contradicts(const SmallLitSet& a, const SmallLitSet& b) {
        for (uint8_t i = 0; i < a.size; ++i)
            if (b.contains(a.data[i].inv())) return true;
        return false;
    }
};

struct BoolFacts {
    SmallLitSet reqTrue;  // literals that MUST hold when value == 1
    SmallLitSet reqFalse; // literals that MUST hold when value == 0
};

} // namespace

std::vector<HistogramPredicateGroup> collectHistogramPredicateGroups(const Graph& graph)
{
    std::map<uint32_t, std::pair<ValueId, std::vector<HistogramIntervalBin>>> byInput;
    for (const auto opId : graph.operations()) {
        const auto parsed = matchUnsignedInterval(graph, opId);
        if (!parsed) continue;
        auto& slot = byInput[parsed->input.index];
        slot.first = parsed->input;
        slot.second.push_back({
            parsed->andOp,
            parsed->predicate,
            parsed->lower.as<uint64_t>().value(),
            parsed->upper.as<uint64_t>().value(),
            parsed->width
        });
    }

    std::vector<HistogramPredicateGroup> groups;
    for (auto& [inpIdx, entry] : byInput) {
        auto& bins = entry.second;
        if (bins.size() < 3) continue;
        std::sort(bins.begin(), bins.end(), [](const HistogramIntervalBin& a, const HistogramIntervalBin& b) {
            return a.lower != b.lower ? a.lower < b.lower : a.upper < b.upper;
        });
        std::size_t counterBins = 0;
        for (const auto& b : bins) {
            if (feeds64bRegisterWrite(graph, b.predicate))
                ++counterBins;
        }
        if (counterBins >= 3) {
            groups.push_back({entry.first, std::move(bins)});
        }
    }
    return groups;
}

bool simplifyUnsignedIntervals(Graph& graph, std::size_t threads, bool keepDeclared,
                               const P8IntervalOptions& options)
{
    if (!options.unitIntervals && !options.modularRanges)
        return false;
    const auto fireOps = collectFireProtectedOps(graph);
    std::unordered_set<uint32_t> preservedHistogramOps;
    if (options.preserveHistogram) {
        for (const auto& grp : collectHistogramPredicateGroups(graph)) {
            for (const auto& bin : grp.bins)
                preservedHistogramOps.insert(bin.andOp.index);
        }
    }

    bool changed = false;
    const auto opsSnap = std::vector<OperationId>(graph.operations().begin(), graph.operations().end());
    for (const auto opId : opsSnap) {
        if (opId.index < fireOps.size() && fireOps[opId.index]) continue;
        if (keepDeclared && graph.isDeclaredSymbol(graph.operationSymbol(opId))) continue;
        if (hasSemanticAttrs(graph, opId)) continue;
        if (preservedHistogramOps.contains(opId.index)) continue;

        const auto parsed = matchUnsignedInterval(graph, opId);
        if (!parsed) continue;
        const uint64_t loU = parsed->lower.as<uint64_t>().value();
        const uint64_t hiU = parsed->upper.as<uint64_t>().value();
        const bool isUnit = (loU + 1ULL == hiU);

        if (isUnit && options.unitIntervals) {
            UnsignedIntervalCertificate cert{
                opId, parsed->input, parsed->lower, parsed->upper, parsed->width, true
            };
            if (!verifyUnsignedIntervalCertificate(graph, cert).proven())
                continue;
            const std::array repl{parsed->input, parsed->lowerLitVal};
            graph.eraseAttr(opId, partition::decodeFamilyAttr);
            graph.eraseAttr(opId, "grhsim.zeroExtend");
            graph.replaceOperands(opId, repl);
            graph.setOpKind(opId, op::eq);
            changed = true;
        } else if (!isUnit && options.modularRanges) {
            // Only rewrite general [L, H) when BOTH bound comparisons are single-use private (strict net reduction).
            const auto loRes = graph.opResults(parsed->lowerOp);
            const auto hiRes = graph.opResults(parsed->upperOp);
            if (loRes.size() != 1 || hiRes.size() != 1 ||
                graph.valueUsers(loRes.front()).size() != 1 ||
                graph.valueUsers(hiRes.front()).size() != 1)
                continue;
            UnsignedIntervalCertificate cert{
                opId, parsed->input, parsed->lower, parsed->upper, parsed->width, false
            };
            if (!verifyUnsignedIntervalCertificate(graph, cert).proven())
                continue;
            const LogicalType valType{ValueType::Logic, parsed->width, false, LogicDomain::TwoState, {}};
            const auto subOp = graph.createTemporaryOperation(op::sub);
            const auto subVal = graph.createTemporaryValue(valType);
            graph.addOperand(subOp, parsed->input);
            graph.addOperand(subOp, parsed->lowerLitVal);
            graph.addResult(subOp, subVal);
            if (const auto reg = readAttribute<std::string>(graph, opId, regionAttr))
                graph.setAttr(subOp, regionAttr, *reg);
            core::detail::mergeFirrtlProvenance(graph, subOp, opId);

            const slang::SVInt spanSV(static_cast<slang::bitwidth_t>(parsed->width), hiU - loU, false);
            const auto spanOp = graph.createTemporaryOperation(op::constant);
            const auto spanVal = graph.createTemporaryValue(valType);
            graph.setAttr(spanOp, "constValue", spanSV.toString(slang::LiteralBase::Hex, true, parsed->width));
            graph.addResult(spanOp, spanVal);

            const std::array repl{subVal, spanVal};
            graph.eraseAttr(opId, partition::decodeFamilyAttr);
            graph.eraseAttr(opId, "grhsim.zeroExtend");
            graph.replaceOperands(opId, repl);
            graph.setOpKind(opId, op::lt);
            changed = true;
        }
    }

    if (changed) {
        cheapenGraph(graph, threads, keepDeclared);
        eliminateDeadCode(graph, threads, false, keepDeclared);
        refreshReadAccesses(graph);
        if (graph.metadata(partition::decodeFamilyCountMetadata).has_value())
            partition::annotateDecodeFamilies(graph);
    }
    return changed;
}

bool simplifyP8Boolean(Graph& graph, std::size_t threads, bool keepDeclared,
                       const P8BooleanOptions& options)
{
    if (!options.compositeImplication && !options.knownNonzero && !options.muxFactor &&
        !options.resub6 && !options.nestedMux && !options.bitMask)
        return false;

    bool anyChanged = false;
    const LogicalType bitType{ValueType::Logic, 1, false, LogicDomain::TwoState, {}};

    for (unsigned round = 0; round < 2 && (options.compositeImplication || options.knownNonzero ||
                                           options.muxFactor || options.nestedMux || options.bitMask); ++round) {
        const auto fireOps = collectFireProtectedOps(graph);
        const auto prot = collectProtectedValues(graph, fireOps, threads, keepDeclared);
        const auto ops = graph.operations();
        const auto vals = graph.values();

        // Topological sort for sound forward propagation of T(x)/F(x).
        std::vector<uint32_t> pending(idCap(ops), 0);
        for (const auto opId : ops) {
            uint32_t cnt = 0;
            for (const auto a : graph.opOperands(opId))
                if (graph.valueDef(a)) ++cnt;
            pending[opId.index] = cnt;
        }
        std::vector<OperationId> order;
        order.reserve(ops.size());
        for (const auto opId : ops)
            if (pending[opId.index] == 0) order.push_back(opId);
        for (std::size_t i = 0; i < order.size(); ++i) {
            for (const auto r : graph.opResults(order[i])) {
                for (const auto& u : graph.valueUsers(r)) {
                    if (--pending[u.operation.index] == 0)
                        order.push_back(u.operation);
                }
            }
        }
        if (order.size() != ops.size())
            break;

        std::vector<BoolFacts> facts(idCap(vals));
        for (const auto v : vals) {
            if (isUnsignedBit(graph, v)) {
                facts[v.index].reqTrue.insert({v.index, false});
                facts[v.index].reqFalse.insert({v.index, true});
            }
        }

        std::unordered_map<uint64_t, ValueId> orMemo;
        std::unordered_map<uint64_t, ValueId> andMemo;
        std::unordered_map<uint64_t, ValueId> bitSliceMemo;

        auto makeConstBit = [&](bool one, OperationId anchor) -> ValueId {
            const auto cOp = graph.createTemporaryOperation(op::constant);
            const auto cVal = graph.createTemporaryValue(bitType);
            graph.setAttr(cOp, "constValue", one ? std::string("1'h1") : std::string("1'h0"));
            graph.addResult(cOp, cVal);
            core::detail::mergeFirrtlProvenance(graph, cOp, anchor);
            return cVal;
        };

        auto getBin1 = [&](OperationKind binKind, std::unordered_map<uint64_t, ValueId>& memo,
                           ValueId a, ValueId b, OperationId anchor) -> ValueId {
            if (a == b) return a;
            const uint32_t lo = std::min(a.index, b.index);
            const uint32_t hi = std::max(a.index, b.index);
            const uint64_t key = (static_cast<uint64_t>(lo) << 32) | hi;
            if (const auto it = memo.find(key); it != memo.end())
                return it->second;
            const auto bOp = graph.createTemporaryOperation(binKind);
            const auto bVal = graph.createTemporaryValue(bitType);
            graph.addOperand(bOp, a);
            graph.addOperand(bOp, b);
            graph.addResult(bOp, bVal);
            if (const auto reg = readAttribute<std::string>(graph, anchor, regionAttr))
                graph.setAttr(bOp, regionAttr, *reg);
            core::detail::mergeFirrtlProvenance(graph, bOp, anchor);
            memo.emplace(key, bVal);
            return bVal;
        };

        auto getBitSlice = [&](ValueId x, uint32_t bitIdx, OperationId anchor) -> ValueId {
            if (bitIdx == 0 && graph.valueWidth(x) == 1 && !graph.valueSigned(x))
                return x;
            const uint64_t key = (static_cast<uint64_t>(x.index) << 32) | bitIdx;
            if (const auto it = bitSliceMemo.find(key); it != bitSliceMemo.end())
                return it->second;
            const auto sOp = graph.createTemporaryOperation(op::sliceStatic);
            const auto sVal = graph.createTemporaryValue(bitType);
            graph.addOperand(sOp, x);
            graph.addResult(sOp, sVal);
            graph.setAttr(sOp, "sliceStart", static_cast<int64_t>(bitIdx));
            graph.setAttr(sOp, "sliceEnd", static_cast<int64_t>(bitIdx));
            if (const auto reg = readAttribute<std::string>(graph, anchor, regionAttr))
                graph.setAttr(sOp, regionAttr, *reg);
            core::detail::mergeFirrtlProvenance(graph, sOp, anchor);
            bitSliceMemo.emplace(key, sVal);
            return sVal;
        };

        bool roundChanged = false;
        for (const auto opId : order) {
            const auto kind = graph.opKind(opId);
            const auto args = graph.opOperands(opId);
            const auto results = graph.opResults(opId);
            if (results.size() != 1) continue;
            const auto res = results.front();

            const bool canEdit = !(opId.index < fireOps.size() && fireOps[opId.index]) &&
                                 !(keepDeclared && graph.isDeclaredSymbol(graph.operationSymbol(opId))) &&
                                 !hasSemanticAttrs(graph, opId);

            // 0. Single-bit mask extract collapse:
            //    reduceOr/Nor(x & (1<<k)) and eq/ne(x & (1<<k), 0 | 1<<k) -> sliceStatic(x, k, k) (or !bit).
            if (options.bitMask && canEdit && isUnsignedBit(graph, res) &&
                ((kind == op::reduceOr || kind == op::reduceNor) && args.size() == 1 ||
                 (kind == op::eq || kind == op::ne) && args.size() == 2)) {
                auto trySingleBitMask = [&](ValueId maskedVal, std::optional<uint64_t> cmpConst,
                                            bool isEqOp) -> bool {
                    const ValueId mv = stripCopy(graph, maskedVal);
                    if (!isTwoStateScalar(graph, mv) || graph.valueSigned(mv)) return false;
                    const int32_t w = graph.valueWidth(mv);
                    if (w < 2 || w > 64) return false;
                    const auto mDef = graph.valueDef(mv);
                    if (!mDef || graph.opKind(mDef) != op::bitAnd ||
                        (mDef.index < fireOps.size() && fireOps[mDef.index]))
                        return false;
                    const auto mArgs = graph.opOperands(mDef);
                    if (mArgs.size() != 2 || !graph.sameValueType(mArgs[0], mv) ||
                        !graph.sameValueType(mArgs[1], mv))
                        return false;
                    for (int side = 0; side < 2; ++side) {
                        const auto maskLit = getLiteral(graph, mArgs[side]);
                        if (!maskLit || maskLit->hasUnknown() || maskLit->getBitWidth() != static_cast<uint32_t>(w))
                            continue;
                        const auto maskOpt = maskLit->as<uint64_t>();
                        if (!maskOpt || !std::has_single_bit(*maskOpt)) continue;
                        const uint32_t bitIdx = static_cast<uint32_t>(std::countr_zero(*maskOpt));
                        if (bitIdx >= static_cast<uint32_t>(w)) continue;
                        const ValueId x = mArgs[1 - side];
                        if (cmpConst.has_value()) {
                            const uint64_t cv = *cmpConst;
                            if (cv != 0ULL && cv != *maskOpt) {
                                const ValueId c = makeConstBit(!isEqOp, opId);
                                graph.eraseAttr(opId, partition::decodeFamilyAttr);
                                graph.replaceOperands(opId, std::span(&c, 1));
                                graph.setOpKind(opId, op::assign);
                                roundChanged = true;
                                return true;
                            }
                            const bool wantInvert = isEqOp ? (cv == 0ULL) : (cv == *maskOpt);
                            const ValueId bitV = getBitSlice(x, bitIdx, opId);
                            graph.eraseAttr(opId, partition::decodeFamilyAttr);
                            graph.replaceOperands(opId, std::span(&bitV, 1));
                            graph.setOpKind(opId, wantInvert ? op::logicNot : op::assign);
                            roundChanged = true;
                            return true;
                        }
                        const bool wantInvert = (kind == op::reduceNor);
                        const ValueId bitV = getBitSlice(x, bitIdx, opId);
                        graph.eraseAttr(opId, partition::decodeFamilyAttr);
                        graph.replaceOperands(opId, std::span(&bitV, 1));
                        graph.setOpKind(opId, wantInvert ? op::logicNot : op::assign);
                        roundChanged = true;
                        return true;
                    }
                    return false;
                };
                bool bitMaskDone = false;
                if (kind == op::reduceOr || kind == op::reduceNor) {
                    bitMaskDone = trySingleBitMask(args[0], std::nullopt, false);
                } else {
                    for (int side = 0; side < 2 && !bitMaskDone; ++side) {
                        const auto cLit = getLiteral(graph, args[side]);
                        if (!cLit || cLit->hasUnknown() || cLit->getBitWidth() > 64) continue;
                        if (graph.valueWidth(args[0]) != graph.valueWidth(args[1]) ||
                            graph.valueSigned(args[0]) || graph.valueSigned(args[1]))
                            continue;
                        if (const auto cv = cLit->as<uint64_t>())
                            bitMaskDone = trySingleBitMask(args[1 - side], *cv, kind == op::eq);
                    }
                }
                if (bitMaskDone) continue;
            }

            // 1. Known-nonzero reduction/comparison collapse.
            if (options.knownNonzero && canEdit && isUnsignedBit(graph, res)) {
                if ((kind == op::reduceOr || kind == op::reduceNor) && args.size() == 1) {
                    if (proveMustBeNonzero(graph, args[0]).proven()) {
                        const ValueId c = makeConstBit(kind == op::reduceOr, opId);
                        graph.replaceOperands(opId, std::span(&c, 1));
                        graph.setOpKind(opId, op::assign);
                        roundChanged = true;
                        continue;
                    }
                } else if ((kind == op::eq || kind == op::ne) && args.size() == 2) {
                    auto checkZeroCmp = [&](ValueId x, ValueId litV) -> bool {
                        if (!isZeroLit(getLiteral(graph, litV))) return false;
                        if (!proveMustBeNonzero(graph, x).proven()) return false;
                        const ValueId c = makeConstBit(kind == op::ne, opId);
                        graph.replaceOperands(opId, std::span(&c, 1));
                        graph.setOpKind(opId, op::assign);
                        roundChanged = true;
                        return true;
                    };
                    if (checkZeroCmp(args[0], args[1]) || checkZeroCmp(args[1], args[0]))
                        continue;
                }
            }

            // 1b. FIRRTL-when-aware mux polarity + same-arm nested mux collapse (with CSE).
            if (options.nestedMux && canEdit && kind == op::mux && args.size() == 3 &&
                isTwoStateScalar(graph, res) && isUnsignedBit(graph, args[0]) &&
                graph.sameValueType(args[1], res) && graph.sameValueType(args[2], res)) {
                if (const auto cLit = getLiteral(graph, args[0]); cLit && !cLit->hasUnknown()) {
                    graph.eraseAttr(opId, "firrtl.when");
                    turnIntoAssign(graph, opId, isZeroLit(cLit) ? args[2] : args[1]);
                    roundChanged = true;
                    continue;
                }
                if (stripCopy(graph, args[1]) == stripCopy(graph, args[2])) {
                    graph.eraseAttr(opId, "firrtl.when");
                    turnIntoAssign(graph, opId, args[1]);
                    roundChanged = true;
                    continue;
                }
                if (const auto rawCond = invertedSource(graph, args[0]); rawCond && isUnsignedBit(graph, rawCond)) {
                    const std::array swapped{rawCond, args[2], args[1]};
                    graph.replaceOperands(opId, swapped);
                    roundChanged = true;
                    continue;
                }
                auto tryNested = [&](bool innerOnTrue) -> bool {
                    const ValueId innerVal = innerOnTrue ? args[1] : args[2];
                    const ValueId outerOther = stripCopy(graph, innerOnTrue ? args[2] : args[1]);
                    const ValueId innerStripped = stripCopy(graph, innerVal);
                    const auto innerDef = graph.valueDef(innerStripped);
                    if (!innerDef || graph.opKind(innerDef) != op::mux) return false;
                    if (innerDef.index < fireOps.size() && fireOps[innerDef.index]) return false;
                    if (innerStripped.index < prot.size() && prot[innerStripped.index]) return false;
                    if (graph.valueUsers(innerStripped).size() != 1) return false;
                    const auto iArgs = graph.opOperands(innerDef);
                    if (iArgs.size() != 3 || !isUnsignedBit(graph, iArgs[0]) ||
                        !graph.sameValueType(iArgs[1], res) || !graph.sameValueType(iArgs[2], res))
                        return false;
                    if (innerOnTrue && stripCopy(graph, iArgs[2]) == outerOther) {
                        const ValueId cVal = getBin1(op::bitAnd, andMemo, args[0], iArgs[0], opId);
                        const std::array repl{cVal, iArgs[1], args[2]};
                        graph.replaceOperands(opId, repl);
                        return true;
                    }
                    if (!innerOnTrue && stripCopy(graph, iArgs[1]) == outerOther) {
                        const ValueId cVal = getBin1(op::bitOr, orMemo, args[0], iArgs[0], opId);
                        const std::array repl{cVal, args[1], iArgs[2]};
                        graph.replaceOperands(opId, repl);
                        return true;
                    }
                    return false;
                };
                if (tryNested(true) || tryNested(false)) {
                    roundChanged = true;
                    continue;
                }
            }

            // 2. Safe private 3->2 mux factoring: mux(c, mux(d, x, y), mux(d, x, z)) -> mux(d, x, mux(c, y, z))
            if (options.muxFactor && canEdit && kind == op::mux && args.size() == 3 &&
                isTwoStateScalar(graph, res) && isUnsignedBit(graph, args[0])) {
                const auto d1 = graph.valueDef(args[1]);
                const auto d2 = graph.valueDef(args[2]);
                if (d1 && d2 && d1 != d2 &&
                    graph.opKind(d1) == op::mux && graph.opKind(d2) == op::mux &&
                    graph.valueUsers(args[1]).size() == 1 && graph.valueUsers(args[2]).size() == 1 &&
                    !(args[1].index < prot.size() && prot[args[1].index]) &&
                    !(args[2].index < prot.size() && prot[args[2].index]) &&
                    !(d1.index < fireOps.size() && fireOps[d1.index]) &&
                    !(d2.index < fireOps.size() && fireOps[d2.index])) {
                    const auto a1 = graph.opOperands(d1);
                    const auto a2 = graph.opOperands(d2);
                    if (a1.size() == 3 && a2.size() == 3 && a1[0] == a2[0] &&
                        graph.valueLogicalType(args[1]) == graph.valueLogicalType(res) &&
                        graph.valueLogicalType(args[2]) == graph.valueLogicalType(res)) {
                        const auto valType = graph.valueLogicalType(res);
                        const auto reg = readAttribute<std::string>(graph, opId, regionAttr);
                        if (a1[1] == a2[1]) {
                            // mux(c, mux(d, x, y), mux(d, x, z)) -> mux(d, x, mux(c, y, z))
                            const auto innerOp = graph.createTemporaryOperation(op::mux);
                            const auto innerVal = graph.createTemporaryValue(valType);
                            graph.addOperand(innerOp, args[0]);
                            graph.addOperand(innerOp, a1[2]);
                            graph.addOperand(innerOp, a2[2]);
                            graph.addResult(innerOp, innerVal);
                            if (reg) graph.setAttr(innerOp, regionAttr, *reg);
                            core::detail::mergeFirrtlProvenance(graph, innerOp, opId);
                            const std::array repl{a1[0], a1[1], innerVal};
                            graph.replaceOperands(opId, repl);
                            roundChanged = true;
                            continue;
                        }
                        if (a1[2] == a2[2]) {
                            // mux(c, mux(d, y, x), mux(d, z, x)) -> mux(d, mux(c, y, z), x)
                            const auto innerOp = graph.createTemporaryOperation(op::mux);
                            const auto innerVal = graph.createTemporaryValue(valType);
                            graph.addOperand(innerOp, args[0]);
                            graph.addOperand(innerOp, a1[1]);
                            graph.addOperand(innerOp, a2[1]);
                            graph.addResult(innerOp, innerVal);
                            if (reg) graph.setAttr(innerOp, regionAttr, *reg);
                            core::detail::mergeFirrtlProvenance(graph, innerOp, opId);
                            const std::array repl{a1[0], innerVal, a1[2]};
                            graph.replaceOperands(opId, repl);
                            roundChanged = true;
                            continue;
                        }
                    }
                }
            }

            if (!isUnsignedBit(graph, res)) continue;

            // 3. Multi-level Boolean implication & composite absorption (T(x)/F(x) propagation).
            if (options.compositeImplication && canEdit && args.size() == 2 &&
                isUnsignedBit(graph, args[0]) && isUnsignedBit(graph, args[1]) &&
                (kind == op::bitAnd || kind == op::logicAnd || kind == op::bitOr || kind == op::logicOr)) {
                const auto a = args[0], b = args[1];
                const auto& fa = facts[a.index];
                const auto& fb = facts[b.index];
                auto implies = [](const BoolFacts& fx, const BoolFacts& fy) -> bool {
                    return SmallLitSet::contradicts(fx.reqTrue, fy.reqFalse);
                };

                if (kind == op::bitAnd || kind == op::logicAnd) {
                    ValueId target{};
                    std::optional<bool> constRes;
                    if (SmallLitSet::contradicts(fa.reqTrue, fb.reqTrue)) {
                        constRes = false;
                    } else if (implies(fa, fb)) {
                        target = a;
                    } else if (implies(fb, fa)) {
                        target = b;
                    } else {
                        // Resolve (u | v) & w -> v & w when T(w) contradicts T(u) (e.g. w => ~u)!
                        auto tryDisjCancel = [&](ValueId orVal, ValueId otherVal) -> bool {
                            const auto od = graph.valueDef(orVal);
                            if (!od || (graph.opKind(od) != op::bitOr && graph.opKind(od) != op::logicOr))
                                return false;
                            const auto oa = graph.opOperands(od);
                            if (oa.size() != 2 || !isUnsignedBit(graph, oa[0]) || !isUnsignedBit(graph, oa[1]))
                                return false;
                            ValueId surviving{};
                            if (SmallLitSet::contradicts(facts[oa[0].index].reqTrue, facts[otherVal.index].reqTrue))
                                surviving = oa[1];
                            else if (SmallLitSet::contradicts(facts[oa[1].index].reqTrue, facts[otherVal.index].reqTrue))
                                surviving = oa[0];
                            if (!surviving) return false;
                            ReplacementExpr expr;
                            const auto l0 = expr.addLeaf(surviving, 1, false);
                            const auto l1 = expr.addLeaf(otherVal, 1, false);
                            expr.root = expr.addBinary(ExprNode::Kind::BitAnd, l0, l1, 1, false);
                            if (!verifyBooleanConeEquivalence(graph, res, expr, 10).proven())
                                return false;
                            const std::array repl{surviving, otherVal};
                            graph.replaceOperands(opId, repl);
                            roundChanged = true;
                            return true;
                        };
                        if (tryDisjCancel(a, b) || tryDisjCancel(b, a)) {
                            const auto na = graph.opOperands(opId);
                            auto& fr = facts[res.index];
                            fr.reqTrue = SmallLitSet::setUnion(facts[na[0].index].reqTrue, facts[na[1].index].reqTrue);
                            fr.reqTrue.insert({res.index, false});
                            fr.reqFalse = SmallLitSet::setIntersect(facts[na[0].index].reqFalse, facts[na[1].index].reqFalse);
                            fr.reqFalse.insert({res.index, true});
                            continue;
                        }
                    }

                    if (constRes.has_value()) {
                        ReplacementExpr expr;
                        expr.root = expr.addConstant(slang::SVInt(1, *constRes ? 1ULL : 0ULL, false));
                        if (verifyBooleanConeEquivalence(graph, res, expr, 10).proven()) {
                            const ValueId c = makeConstBit(*constRes, opId);
                            graph.replaceOperands(opId, std::span(&c, 1));
                            graph.setOpKind(opId, op::assign);
                            roundChanged = true;
                            continue;
                        }
                    } else if (target) {
                        ReplacementExpr expr;
                        expr.root = expr.addLeaf(target, 1, false);
                        if (verifyBooleanConeEquivalence(graph, res, expr, 10).proven()) {
                            graph.replaceOperands(opId, std::span(&target, 1));
                            graph.setOpKind(opId, op::assign);
                            facts[res.index] = facts[target.index];
                            facts[res.index].reqTrue.insert({res.index, false});
                            facts[res.index].reqFalse.insert({res.index, true});
                            roundChanged = true;
                            continue;
                        }
                    }
                } else {
                    // bitOr / logicOr
                    ValueId target{};
                    std::optional<bool> constRes;
                    if (SmallLitSet::contradicts(fa.reqFalse, fb.reqFalse)) {
                        constRes = true;
                    } else if (implies(fa, fb)) {
                        target = b;
                    } else if (implies(fb, fa)) {
                        target = a;
                    }
                    if (constRes.has_value()) {
                        ReplacementExpr expr;
                        expr.root = expr.addConstant(slang::SVInt(1, 1ULL, false));
                        if (verifyBooleanConeEquivalence(graph, res, expr, 10).proven()) {
                            const ValueId c = makeConstBit(true, opId);
                            graph.replaceOperands(opId, std::span(&c, 1));
                            graph.setOpKind(opId, op::assign);
                            roundChanged = true;
                            continue;
                        }
                    } else if (target) {
                        ReplacementExpr expr;
                        expr.root = expr.addLeaf(target, 1, false);
                        if (verifyBooleanConeEquivalence(graph, res, expr, 10).proven()) {
                            graph.replaceOperands(opId, std::span(&target, 1));
                            graph.setOpKind(opId, op::assign);
                            facts[res.index] = facts[target.index];
                            facts[res.index].reqTrue.insert({res.index, false});
                            facts[res.index].reqFalse.insert({res.index, true});
                            roundChanged = true;
                            continue;
                        }
                    }
                }
            }

            // Propagate T/F facts forward for surviving 1-bit ops.
            if ((kind == op::bitAnd || kind == op::logicAnd) && args.size() == 2 &&
                isUnsignedBit(graph, args[0]) && isUnsignedBit(graph, args[1])) {
                auto& fr = facts[res.index];
                fr.reqTrue = SmallLitSet::setUnion(facts[args[0].index].reqTrue, facts[args[1].index].reqTrue);
                fr.reqTrue.insert({res.index, false});
                fr.reqFalse = SmallLitSet::setIntersect(facts[args[0].index].reqFalse, facts[args[1].index].reqFalse);
                fr.reqFalse.insert({res.index, true});
            } else if ((kind == op::bitOr || kind == op::logicOr) && args.size() == 2 &&
                       isUnsignedBit(graph, args[0]) && isUnsignedBit(graph, args[1])) {
                auto& fr = facts[res.index];
                fr.reqTrue = SmallLitSet::setIntersect(facts[args[0].index].reqTrue, facts[args[1].index].reqTrue);
                fr.reqTrue.insert({res.index, false});
                fr.reqFalse = SmallLitSet::setUnion(facts[args[0].index].reqFalse, facts[args[1].index].reqFalse);
                fr.reqFalse.insert({res.index, true});
            } else if ((kind == op::bitNot || kind == op::logicNot) && args.size() == 1 &&
                       isUnsignedBit(graph, args[0])) {
                auto& fr = facts[res.index];
                fr.reqTrue = facts[args[0].index].reqFalse;
                fr.reqTrue.insert({res.index, false});
                fr.reqFalse = facts[args[0].index].reqTrue;
                fr.reqFalse.insert({res.index, true});
            } else if (kind == op::assign && args.size() == 1 && isUnsignedBit(graph, args[0])) {
                auto& fr = facts[res.index];
                fr = facts[args[0].index];
                fr.reqTrue.insert({res.index, false});
                fr.reqFalse.insert({res.index, true});
            }
        }

        if (roundChanged) {
            cheapenGraph(graph, threads, keepDeclared);
            eliminateDeadCode(graph, threads, false, keepDeclared);
            anyChanged = true;
        } else {
            break;
        }
    }

    // 4. P8B.2a Wave 9: Exact 6-input uint64_t Boolean truth-table resubstitution (fail-closed).
    if (options.resub6) {
        static constexpr std::array<uint64_t, 6> kVars = {
            0xAAAAAAAAAAAAAAAAULL,
            0xCCCCCCCCCCCCCCCCULL,
            0xF0F0F0F0F0F0F0F0ULL,
            0xFF00FF00FF00FF00ULL,
            0xFFFF0000FFFF0000ULL,
            0xFFFFFFFF00000000ULL,
        };
        struct TwoLitPattern {
            uint8_t i = 0;
            uint8_t j = 0;
            uint8_t kind = 0; // 0:a&b, 1:a|b, 2:a^b, 3:~(a^b), 4:a&~b, 5:~a&b, 6:~(a&b), 7:~(a|b), 8:~a|b, 9:a|~b
        };
        static const std::unordered_map<uint64_t, TwoLitPattern> kTwoLitTable = [] {
            std::unordered_map<uint64_t, TwoLitPattern> tbl;
            tbl.reserve(256);
            auto isOneLit = [](uint64_t tt) {
                if (tt == 0ULL || tt == ~0ULL) return true;
                for (uint64_t v : kVars)
                    if (tt == v || tt == ~v) return true;
                return false;
            };
            for (uint8_t i = 0; i < 6; ++i) {
                for (uint8_t j = static_cast<uint8_t>(i + 1); j < 6; ++j) {
                    const uint64_t a = kVars[i], b = kVars[j];
                    const std::array<uint64_t, 10> tts = {
                        a & b, a | b, a ^ b, ~(a ^ b),
                        a & ~b, ~a & b, ~(a & b), ~(a | b), ~a | b, a | ~b
                    };
                    for (uint8_t k = 0; k < 10; ++k) {
                        if (!isOneLit(tts[k]))
                            tbl.try_emplace(tts[k], TwoLitPattern{i, j, k});
                    }
                }
            }
            return tbl;
        }();

        auto isResubBoolKind = [](OperationKind k) {
            return k == op::assign || k == op::bitNot || k == op::logicNot ||
                   k == op::bitAnd || k == op::logicAnd || k == op::bitOr || k == op::logicOr ||
                   k == op::bitXor || k == op::bitXnor || k == op::mux;
        };

        const auto fireOps = collectFireProtectedOps(graph);
        const auto opsSnap = std::vector<OperationId>(graph.operations().begin(), graph.operations().end());
        std::unordered_map<uint32_t, ValueId> notCache;
        bool resubChanged = false;

        auto makeConst1 = [&](bool one, OperationId anchor) -> ValueId {
            const auto cOp = graph.createTemporaryOperation(op::constant);
            const auto cVal = graph.createTemporaryValue(bitType);
            graph.setAttr(cOp, "constValue", one ? std::string("1'h1") : std::string("1'h0"));
            graph.addResult(cOp, cVal);
            core::detail::mergeFirrtlProvenance(graph, cOp, anchor);
            return cVal;
        };
        auto getNot1 = [&](ValueId v, OperationId anchor) -> ValueId {
            if (const auto it = notCache.find(v.index); it != notCache.end())
                return it->second;
            const auto nOp = graph.createTemporaryOperation(op::logicNot);
            const auto nVal = graph.createTemporaryValue(bitType);
            graph.addOperand(nOp, v);
            graph.addResult(nOp, nVal);
            if (const auto reg = readAttribute<std::string>(graph, anchor, regionAttr))
                graph.setAttr(nOp, regionAttr, *reg);
            core::detail::mergeFirrtlProvenance(graph, nOp, anchor);
            notCache.emplace(v.index, nVal);
            return nVal;
        };

        for (const auto opId : opsSnap) {
            const auto kind = graph.opKind(opId);
            if (!isResubBoolKind(kind) || kind == op::assign) continue;
            if (opId.index < fireOps.size() && fireOps[opId.index]) continue;
            if (keepDeclared && graph.isDeclaredSymbol(graph.operationSymbol(opId))) continue;
            if (hasSemanticAttrs(graph, opId)) continue;
            const auto results = graph.opResults(opId);
            if (results.size() != 1) continue;
            const ValueId root = results.front();
            if (!isUnsignedBit(graph, root)) continue;

            std::array<ValueId, 6> leaves{};
            uint8_t numLeaves = 0;
            std::unordered_map<uint32_t, uint64_t> memo;
            std::vector<std::pair<ValueId, uint64_t>> internalVals;
            std::unordered_map<uint32_t, ValueId> existingNot;
            std::unordered_set<uint32_t> coneOps;
            bool aborted = false;

            auto evalCone = [&](auto&& self, ValueId v, unsigned depth) -> uint64_t {
                if (aborted) return 0ULL;
                if (const auto it = memo.find(v.index); it != memo.end())
                    return it->second;
                auto addLeaf = [&]() -> uint64_t {
                    for (uint8_t i = 0; i < numLeaves; ++i)
                        if (leaves[i] == v) return kVars[i];
                    if (numLeaves >= 6) {
                        aborted = true;
                        return 0ULL;
                    }
                    leaves[numLeaves] = v;
                    const uint64_t tt = kVars[numLeaves++];
                    memo.emplace(v.index, tt);
                    return tt;
                };
                if (const auto lit = getLiteral(graph, v); lit && !lit->hasUnknown()) {
                    const uint64_t tt = static_cast<bool>(lit->reductionOr()) ? ~0ULL : 0ULL;
                    memo.emplace(v.index, tt);
                    return tt;
                }
                const auto def = graph.valueDef(v);
                if (depth == 0 || !def || !isResubBoolKind(graph.opKind(def)) || coneOps.size() >= 24)
                    return addLeaf();
                const auto dk = graph.opKind(def);
                const auto da = graph.opOperands(def);
                for (const auto a : da)
                    if (!isUnsignedBit(graph, a)) return addLeaf();
                coneOps.insert(def.index);
                uint64_t tt = 0ULL;
                if (dk == op::assign) {
                    tt = self(self, da[0], depth - 1);
                } else if (dk == op::bitNot || dk == op::logicNot) {
                    tt = ~self(self, da[0], depth - 1);
                    if (!aborted) existingNot.try_emplace(da[0].index, v);
                } else if (dk == op::bitAnd || dk == op::logicAnd) {
                    tt = self(self, da[0], depth - 1) & self(self, da[1], depth - 1);
                } else if (dk == op::bitOr || dk == op::logicOr) {
                    tt = self(self, da[0], depth - 1) | self(self, da[1], depth - 1);
                } else if (dk == op::bitXor) {
                    tt = self(self, da[0], depth - 1) ^ self(self, da[1], depth - 1);
                } else if (dk == op::bitXnor) {
                    tt = ~(self(self, da[0], depth - 1) ^ self(self, da[1], depth - 1));
                } else if (dk == op::mux) {
                    const uint64_t c = self(self, da[0], depth - 1);
                    const uint64_t t = self(self, da[1], depth - 1);
                    const uint64_t f = self(self, da[2], depth - 1);
                    tt = (c & t) | (~c & f);
                } else {
                    aborted = true;
                    return 0ULL;
                }
                if (!aborted) {
                    memo.emplace(v.index, tt);
                    if (v != root) internalVals.emplace_back(v, tt);
                }
                return tt;
            };

            const uint64_t rootTT = evalCone(evalCone, root, 5);
            if (aborted || coneOps.size() < 2) continue;

            // (a) Constant 0 / 1 collapse
            if (rootTT == 0ULL || rootTT == ~0ULL) {
                const bool one = (rootTT == ~0ULL);
                ReplacementExpr expr;
                expr.root = expr.addConstant(slang::SVInt(1, one ? 1ULL : 0ULL, false));
                if (verifyBooleanConeEquivalence(graph, root, expr, 6).proven()) {
                    const ValueId c = makeConst1(one, opId);
                    graph.eraseAttr(opId, partition::decodeFamilyAttr);
                    graph.eraseAttr(opId, "firrtl.when");
                    graph.replaceOperands(opId, std::span(&c, 1));
                    graph.setOpKind(opId, op::assign);
                    resubChanged = true;
                }
                continue;
            }

            // (b) Single leaf v_i or ~v_i collapse
            bool handled = false;
            for (uint8_t i = 0; i < numLeaves; ++i) {
                if (rootTT == kVars[i]) {
                    ReplacementExpr expr;
                    expr.root = expr.addLeaf(leaves[i], 1, false);
                    if (verifyBooleanConeEquivalence(graph, root, expr, 6).proven()) {
                        const ValueId lv = leaves[i];
                        graph.eraseAttr(opId, partition::decodeFamilyAttr);
                        graph.eraseAttr(opId, "firrtl.when");
                        graph.replaceOperands(opId, std::span(&lv, 1));
                        graph.setOpKind(opId, op::assign);
                        resubChanged = true;
                    }
                    handled = true;
                    break;
                }
                if (rootTT == ~kVars[i]) {
                    ReplacementExpr expr;
                    const auto lf = expr.addLeaf(leaves[i], 1, false);
                    expr.root = expr.addUnary(ExprNode::Kind::LogicNot, lf, 1, false);
                    if (verifyBooleanConeEquivalence(graph, root, expr, 6).proven()) {
                        const ValueId lv = leaves[i];
                        graph.eraseAttr(opId, partition::decodeFamilyAttr);
                        graph.eraseAttr(opId, "firrtl.when");
                        graph.replaceOperands(opId, std::span(&lv, 1));
                        graph.setOpKind(opId, op::logicNot);
                        resubChanged = true;
                    }
                    handled = true;
                    break;
                }
            }
            if (handled) continue;

            // (c) Existing internal node equivalence (zero new ops!)
            for (const auto& [otherV, otherTT] : internalVals) {
                if (otherTT == rootTT) {
                    ReplacementExpr expr;
                    expr.root = expr.addLeaf(otherV, 1, false);
                    if (verifyBooleanConeEquivalence(graph, root, expr, 6).proven()) {
                        graph.eraseAttr(opId, partition::decodeFamilyAttr);
                        graph.eraseAttr(opId, "firrtl.when");
                        graph.replaceOperands(opId, std::span(&otherV, 1));
                        graph.setOpKind(opId, op::assign);
                        resubChanged = true;
                    }
                    handled = true;
                    break;
                }
            }
            if (handled) continue;

            // (d) 2-literal gate collapse from >=3-op cones (or >=2-op cones rooted at a 3-input mux)
            if (coneOps.size() >= 3 || (kind == op::mux && coneOps.size() >= 2)) {
                const auto it = kTwoLitTable.find(rootTT);
                if (it != kTwoLitTable.end()) {
                    const auto pat = it->second;
                    if (coneOps.size() == 2 && pat.kind > 3) continue;
                    const ValueId a = leaves[pat.i];
                    const ValueId b = leaves[pat.j];
                    // Pure 1-op gates (kind 0..3) always shrink >=3 ops -> 1 op.
                    // Inverted 2-op gates (kind 4..9) require existingNot or >=4-op cone.
                    const bool needsInv = pat.kind >= 4;
                    if (needsInv && coneOps.size() < 4) {
                        bool freeInv = false;
                        if ((pat.kind == 4 || pat.kind == 9) && existingNot.contains(b.index)) freeInv = true;
                        if ((pat.kind == 5 || pat.kind == 8) && existingNot.contains(a.index)) freeInv = true;
                        if (!freeInv) continue;
                    }
                    ReplacementExpr expr;
                    const auto la = expr.addLeaf(a, 1, false);
                    const auto lb = expr.addLeaf(b, 1, false);
                    switch (pat.kind) {
                    case 0: expr.root = expr.addBinary(ExprNode::Kind::BitAnd, la, lb, 1, false); break;
                    case 1: expr.root = expr.addBinary(ExprNode::Kind::BitOr, la, lb, 1, false); break;
                    case 2: expr.root = expr.addBinary(ExprNode::Kind::BitXor, la, lb, 1, false); break;
                    case 3: expr.root = expr.addBinary(ExprNode::Kind::BitXnor, la, lb, 1, false); break;
                    case 4: expr.root = expr.addBinary(ExprNode::Kind::BitAnd, la,
                                expr.addUnary(ExprNode::Kind::LogicNot, lb, 1, false), 1, false); break;
                    case 5: expr.root = expr.addBinary(ExprNode::Kind::BitAnd,
                                expr.addUnary(ExprNode::Kind::LogicNot, la, 1, false), lb, 1, false); break;
                    case 6: expr.root = expr.addUnary(ExprNode::Kind::LogicNot,
                                expr.addBinary(ExprNode::Kind::BitAnd, la, lb, 1, false), 1, false); break;
                    case 7: expr.root = expr.addUnary(ExprNode::Kind::LogicNot,
                                expr.addBinary(ExprNode::Kind::BitOr, la, lb, 1, false), 1, false); break;
                    case 8: expr.root = expr.addBinary(ExprNode::Kind::BitOr,
                                expr.addUnary(ExprNode::Kind::LogicNot, la, 1, false), lb, 1, false); break;
                    case 9: expr.root = expr.addBinary(ExprNode::Kind::BitOr, la,
                                expr.addUnary(ExprNode::Kind::LogicNot, lb, 1, false), 1, false); break;
                    }
                    if (!verifyBooleanConeEquivalence(graph, root, expr, 6).proven())
                        continue;

                    auto getInv = [&](ValueId v) -> ValueId {
                        if (const auto en = existingNot.find(v.index); en != existingNot.end())
                            return en->second;
                        return getNot1(v, opId);
                    };
                    graph.eraseAttr(opId, partition::decodeFamilyAttr);
                    graph.eraseAttr(opId, "firrtl.when");
                    if (pat.kind <= 3) {
                        const std::array repl{a, b};
                        graph.replaceOperands(opId, repl);
                        graph.setOpKind(opId, pat.kind == 0 ? op::bitAnd :
                                              pat.kind == 1 ? op::bitOr :
                                              pat.kind == 2 ? op::bitXor : op::bitXnor);
                    } else if (pat.kind == 4) {
                        const std::array repl{a, getInv(b)};
                        graph.replaceOperands(opId, repl);
                        graph.setOpKind(opId, op::bitAnd);
                    } else if (pat.kind == 5) {
                        const std::array repl{getInv(a), b};
                        graph.replaceOperands(opId, repl);
                        graph.setOpKind(opId, op::bitAnd);
                    } else if (pat.kind == 8) {
                        const std::array repl{getInv(a), b};
                        graph.replaceOperands(opId, repl);
                        graph.setOpKind(opId, op::bitOr);
                    } else if (pat.kind == 9) {
                        const std::array repl{a, getInv(b)};
                        graph.replaceOperands(opId, repl);
                        graph.setOpKind(opId, op::bitOr);
                    } else {
                        // ~(a & b) or ~(a | b): create inner op + make root logicNot
                        const auto innerOp = graph.createTemporaryOperation(pat.kind == 6 ? op::bitAnd : op::bitOr);
                        const auto innerVal = graph.createTemporaryValue(bitType);
                        graph.addOperand(innerOp, a);
                        graph.addOperand(innerOp, b);
                        graph.addResult(innerOp, innerVal);
                        if (const auto reg = readAttribute<std::string>(graph, opId, regionAttr))
                            graph.setAttr(innerOp, regionAttr, *reg);
                        core::detail::mergeFirrtlProvenance(graph, innerOp, opId);
                        graph.replaceOperands(opId, std::span(&innerVal, 1));
                        graph.setOpKind(opId, op::logicNot);
                    }
                    resubChanged = true;
                }
            }
        }

        if (resubChanged) {
            cheapenGraph(graph, threads, keepDeclared);
            eliminateDeadCode(graph, threads, false, keepDeclared);
            anyChanged = true;
        }
    }

    if (anyChanged) {
        refreshReadAccesses(graph);
        if (graph.metadata(partition::decodeFamilyCountMetadata).has_value())
            partition::annotateDecodeFamilies(graph);
    }
    return anyChanged;
}

namespace {

ValueId stripEqualWidthAssignCan(const Graph& graph, ValueId v, uint32_t maxDepth = 8)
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

bool isSelfStateRead(const Graph& graph, ValueId v, std::string_view regSym, ValueId& outRead)
{
    const auto base = stripEqualWidthAssignCan(graph, v);
    const auto def = graph.valueDef(base);
    if (!def || graph.opKind(def) != op::registerReadPort) return false;
    const auto sym = readAttribute<std::string>(graph, def, "regSymbol");
    if (!sym || *sym != regSym) return false;
    outRead = base;
    return true;
}

bool isConstOneBit(const Graph& graph, ValueId v)
{
    if (!isUnsignedBit(graph, v)) return false;
    const auto lit = getLiteral(graph, v);
    return lit && !lit->hasUnknown() && static_cast<bool>(lit->reductionOr());
}

bool extractZeroCmpActive(const Graph& graph, ValueId delta, ValueId& outActive,
                          bool& outInvert, uint32_t depth = 5)
{
    if (!delta || !isTwoStateScalar(graph, delta)) return false;
    if (const auto lit = getLiteral(graph, delta)) {
        if (!lit->hasUnknown() && !static_cast<bool>(lit->reductionOr()))
            return false; // constant zero (handled separately if needed)
        return false;     // constant nonzero -> always active, do not guard
    }
    if (isUnsignedBit(graph, delta)) {
        outActive = delta;
        outInvert = false;
        return true;
    }
    if (depth == 0) return false;
    const auto def = graph.valueDef(delta);
    if (!def) return false;
    const auto k = graph.opKind(def);
    const auto args = graph.opOperands(def);
    if (k == op::assign && args.size() == 1) {
        return extractZeroCmpActive(graph, args[0], outActive, outInvert, depth - 1);
    }
    if (k == op::concat && !args.empty() && args.size() <= 64) {
        ValueId onlyNonZero{};
        for (const auto a : args) {
            if (isZeroLit(getLiteral(graph, a))) continue;
            if (onlyNonZero) return false;
            onlyNonZero = a;
        }
        return onlyNonZero && extractZeroCmpActive(graph, onlyNonZero, outActive, outInvert, depth - 1);
    }
    if (k == op::replicate && args.size() == 1) {
        return extractZeroCmpActive(graph, args[0], outActive, outInvert, depth - 1);
    }
    if (k == op::mux && args.size() == 3 && isUnsignedBit(graph, args[0])) {
        if (isZeroLit(getLiteral(graph, args[2]))) {
            outActive = args[0];
            outInvert = false;
            return true;
        }
        if (isZeroLit(getLiteral(graph, args[1]))) {
            outActive = args[0];
            outInvert = true;
            return true;
        }
        return false;
    }
    if ((k == op::shl || k == op::lShr || k == op::aShr) && args.size() == 2) {
        return extractZeroCmpActive(graph, args[0], outActive, outInvert, depth - 1);
    }
    if ((k == op::bitAnd || k == op::logicAnd) && args.size() == 2) {
        if (extractZeroCmpActive(graph, args[0], outActive, outInvert, depth - 1)) return true;
        if (extractZeroCmpActive(graph, args[1], outActive, outInvert, depth - 1)) return true;
    }
    return false;
}

bool isPerfRegName(std::string_view name)
{
    auto hasSub = [&](std::string_view needle) {
        return name.find(needle) != std::string_view::npos;
    };
    return hasSub("perf") || hasSub("Perf") || hasSub("counter") || hasSub("Counter") ||
           hasSub("hist") || hasSub("Hist");
}

void collectFedRegisterSymbols(const Graph& graph, ValueId start,
                               std::unordered_set<std::string>& outRegs, uint32_t maxHops = 6)
{
    std::vector<std::pair<ValueId, uint32_t>> stack{{start, 0}};
    std::unordered_set<uint32_t> visited;
    visited.insert(start.index);
    while (!stack.empty()) {
        const auto [v, hops] = stack.back();
        stack.pop_back();
        for (const auto& u : graph.valueUsers(v)) {
            const auto uk = graph.opKind(u.operation);
            if (uk == sim::op::registerWritePort) {
                if (const auto sym = readAttribute<std::string>(graph, u.operation, "regSymbol"))
                    outRegs.insert(*sym);
                continue;
            }
            if (hops >= maxHops) continue;
            if (uk == op::bitAnd || uk == op::bitOr || uk == op::logicAnd || uk == op::logicOr ||
                uk == op::bitNot || uk == op::logicNot || uk == op::mux || uk == op::assign) {
                for (const auto r : graph.opResults(u.operation)) {
                    if (visited.insert(r.index).second)
                        stack.emplace_back(r, hops + 1);
                }
            }
        }
    }
}

} // namespace

bool simplifySparseHolds(Graph& graph, std::size_t threads, bool keepDeclared,
                         const P8HoldOptions& options)
{
    if (!options.h1 && !options.h23)
        return false;

    const auto fireOps = collectFireProtectedOps(graph);
    std::unordered_map<std::string, uint32_t> writerCountByReg;
    std::vector<OperationId> candidateWriters;
    for (const auto opId : graph.operations()) {
        const auto k = graph.opKind(opId);
        if (!sim::isWriter(k)) continue;
        const auto sym = readAttribute<std::string>(graph, opId, "regSymbol");
        if (!sym || sym->empty()) continue;
        ++writerCountByReg[*sym];
        if (k == sim::op::registerWritePort)
            candidateWriters.push_back(opId);
    }

    std::unordered_set<std::string> preservedHistogramRegs;
    if (options.preserveHistogram) {
        for (const auto& grp : collectHistogramPredicateGroups(graph)) {
            for (const auto& bin : grp.bins)
                collectFedRegisterSymbols(graph, bin.predicate, preservedHistogramRegs);
        }
    }

    const LogicalType bitType{ValueType::Logic, 1, false, LogicDomain::TwoState, {}};
    std::unordered_map<uint32_t, ValueId> notMemo;
    std::unordered_map<uint64_t, ValueId> orMemo;

    auto getNot = [&](ValueId v, OperationId anchor) -> ValueId {
        if (const auto it = notMemo.find(v.index); it != notMemo.end())
            return it->second;
        const auto nOp = graph.createTemporaryOperation(op::logicNot);
        const auto nVal = graph.createTemporaryValue(bitType);
        graph.addOperand(nOp, v);
        graph.addResult(nOp, nVal);
        if (const auto reg = readAttribute<std::string>(graph, anchor, regionAttr))
            graph.setAttr(nOp, regionAttr, *reg);
        core::detail::mergeFirrtlProvenance(graph, nOp, anchor);
        notMemo.emplace(v.index, nVal);
        return nVal;
    };

    auto getOr = [&](ValueId a, ValueId b, OperationId anchor) -> ValueId {
        if (a == b) return a;
        const uint32_t lo = std::min(a.index, b.index);
        const uint32_t hi = std::max(a.index, b.index);
        const uint64_t key = (static_cast<uint64_t>(lo) << 32) | hi;
        if (const auto it = orMemo.find(key); it != orMemo.end())
            return it->second;
        const auto oOp = graph.createTemporaryOperation(op::bitOr);
        const auto oVal = graph.createTemporaryValue(bitType);
        graph.addOperand(oOp, a);
        graph.addOperand(oOp, b);
        graph.addResult(oOp, oVal);
        if (const auto reg = readAttribute<std::string>(graph, anchor, regionAttr))
            graph.setAttr(oOp, regionAttr, *reg);
        core::detail::mergeFirrtlProvenance(graph, oOp, anchor);
        orMemo.emplace(key, oVal);
        return oVal;
    };

    bool changed = false;
    for (const auto writer : candidateWriters) {
        if (writer.index < fireOps.size() && fireOps[writer.index]) continue;
        if (keepDeclared && graph.isDeclaredSymbol(graph.operationSymbol(writer))) continue;
        const auto wArgs = graph.opOperands(writer);
        if (wArgs.size() != 3) continue;
        const ValueId oldEnable = wArgs[1];
        const ValueId data = wArgs[2];
        if (!isConstOneBit(graph, oldEnable) || !isTwoStateScalar(graph, data)) continue;

        const auto regSym = readAttribute<std::string>(graph, writer, "regSymbol");
        if (!regSym || writerCountByReg[*regSym] != 1) continue;
        if (options.preserveHistogram && preservedHistogramRegs.contains(*regSym)) continue;
        if (options.skipPerf && isPerfRegName(*regSym)) continue;

        // Walk priority mux chain to discover H1 or H2/H3 hold leaf.
        HoldCertificate cert;
        cert.writer = writer;
        cert.data = data;
        ValueId cur = data;
        ValueId h1PeeledData{};
        bool matched = false;

        for (uint32_t depth = 0; depth <= options.maxOverrides; ++depth) {
            const ValueId stripped = stripEqualWidthAssignCan(graph, cur);
            const auto def = graph.valueDef(stripped);
            if (!def) break;
            const auto k = graph.opKind(def);
            const auto args = graph.opOperands(def);

            if (options.h1 && depth > 0 && isSelfStateRead(graph, stripped, *regSym, cert.stateRead)) {
                cert.deltaOpKind = op::mux;
                matched = true;
                break;
            }

            if (options.h23 && (k == op::add || k == op::sub || k == op::bitOr || k == op::bitXor) &&
                args.size() == 2) {
                if (options.wideOnly && graph.valueWidth(data) <= 64) break;
                ValueId sr{};
                ValueId delta{};
                if (isSelfStateRead(graph, args[0], *regSym, sr)) {
                    delta = args[1];
                } else if (k != op::sub && isSelfStateRead(graph, args[1], *regSym, sr)) {
                    delta = args[0];
                }
                if (sr && delta && isTwoStateScalar(graph, delta) &&
                    !proveMustBeNonzero(graph, delta).proven()) {
                    ValueId act{};
                    bool actInv = false;
                    if (extractZeroCmpActive(graph, delta, act, actInv)) {
                        cert.stateRead = sr;
                        cert.delta = delta;
                        cert.deltaOpKind = k;
                        cert.deltaActive = act;
                        cert.deltaActiveInvert = actInv;
                        matched = true;
                    }
                }
                break;
            }

            if (k == op::mux && args.size() == 3 && depth < options.maxOverrides &&
                isUnsignedBit(graph, args[0]) &&
                graph.sameValueType(stripped, args[1]) && graph.sameValueType(stripped, args[2])) {
                ValueId sr{};
                if (options.h1 && isSelfStateRead(graph, args[2], *regSym, sr)) {
                    cert.overrides.push_back(args[0]);
                    cert.overrideInvert.push_back(false);
                    cert.stateRead = sr;
                    cert.deltaOpKind = op::mux;
                    if (cert.overrides.size() == 1) h1PeeledData = args[1];
                    matched = true;
                    break;
                }
                if (options.h1 && isSelfStateRead(graph, args[1], *regSym, sr)) {
                    cert.overrides.push_back(args[0]);
                    cert.overrideInvert.push_back(true);
                    cert.stateRead = sr;
                    cert.deltaOpKind = op::mux;
                    if (cert.overrides.size() == 1) h1PeeledData = args[2];
                    matched = true;
                    break;
                }
                cert.overrides.push_back(args[0]);
                cert.overrideInvert.push_back(false);
                cur = args[2];
                continue;
            }
            break;
        }

        if (!matched) continue;
        if (!verifyHoldCertificate(graph, cert, &writerCountByReg).proven())
            continue;

        // Build deduplicated disjunction of overrides + optional deltaActive (max 4 terms).
        std::vector<ValueId> terms;
        terms.reserve(cert.overrides.size() + 1);
        for (std::size_t i = 0; i < cert.overrides.size(); ++i) {
            const ValueId t = cert.overrideInvert[i] ? getNot(cert.overrides[i], writer) : cert.overrides[i];
            if (std::ranges::find(terms, t) == terms.end())
                terms.push_back(t);
        }
        if (cert.deltaOpKind != op::mux) {
            const ValueId dt = cert.deltaActiveInvert ? getNot(cert.deltaActive, writer) : cert.deltaActive;
            if (std::ranges::find(terms, dt) == terms.end())
                terms.push_back(dt);
        }
        if (terms.empty() || terms.size() > 4) continue;

        ValueId newEnable = terms.front();
        for (std::size_t i = 1; i < terms.size(); ++i)
            newEnable = getOr(newEnable, terms[i], writer);

        graph.replaceOperand(writer, 1, newEnable);
        if (cert.deltaOpKind == op::mux && h1PeeledData) {
            graph.replaceOperand(writer, 2, h1PeeledData);
        }
        changed = true;
    }

    if (changed) {
        cheapenGraph(graph, threads, keepDeclared);
        eliminateDeadCode(graph, threads, false, keepDeclared);
        refreshReadAccesses(graph);
        if (graph.metadata(partition::decodeFamilyCountMetadata).has_value())
            partition::annotateDecodeFamilies(graph);
    }
    return changed;
}

bool simplifySliceReassembly(Graph& graph, std::size_t threads, bool keepDeclared,
                             const P8SliceOptions& options)
{
    if (!options.fullReassembly && !options.partialRunFusion && !options.sliceCollapse)
        return false;

    const auto fireOps = collectFireProtectedOps(graph);
    const auto opsSnap = std::vector<OperationId>(graph.operations().begin(), graph.operations().end());
    bool changed = false;

    for (const auto opId : opsSnap) {
        const auto kind = graph.opKind(opId);
        if (opId.index < fireOps.size() && fireOps[opId.index]) continue;
        if (keepDeclared && graph.isDeclaredSymbol(graph.operationSymbol(opId))) continue;

        // 0. P10B-2: Exact bit-origin collapse on sliceStatic through concat/slice/lShr/shl/replicate/mux/assign/bitOr.
        if (options.sliceCollapse && kind == op::sliceStatic) {
            if (hasNonSliceSemanticAttrs(graph, opId)) continue;
            const auto args = graph.opOperands(opId);
            const auto results = graph.opResults(opId);
            if (args.size() != 1 || results.size() != 1) continue;
            const ValueId res = results.front();
            if (!isTwoStateScalar(graph, res) || graph.valueSigned(res)) continue;
            const int32_t resW = graph.valueWidth(res);
            if (resW <= 0 || resW > 4096) continue;
            const auto loAttr = readAttribute<int64_t>(graph, opId, "sliceStart");
            const auto hiAttr = readAttribute<int64_t>(graph, opId, "sliceEnd");
            if (!loAttr || !hiAttr || *loAttr < 0 || *hiAttr != *loAttr + resW - 1 ||
                *hiAttr >= graph.valueWidth(args[0]))
                continue;
            const auto srcDef = graph.valueDef(args[0]);
            if (!srcDef) continue;
            const auto sk = graph.opKind(srcDef);
            if (sk != op::concat && sk != op::sliceStatic && sk != op::lShr && sk != op::shl &&
                sk != op::replicate && sk != op::mux && sk != op::assign && sk != op::bitOr)
                continue;

            std::vector<BitOrigin> origins;
            const BitOriginLimits limits{.maxWidth = 4096, .maxDepth = 6, .maxFields = 64};
            if (!extractBitOrigins(graph, res, origins, nullptr, limits).proven() ||
                static_cast<int32_t>(origins.size()) != resW)
                continue;

            bool allConst = true;
            for (const auto& bit : origins) {
                if (bit.kind == BitOrigin::Kind::Source) {
                    allConst = false;
                    break;
                }
            }
            if (allConst) {
                slang::SVInt bits(static_cast<slang::bitwidth_t>(resW), 0, false);
                const slang::SVInt oneBit(1, 1, false);
                for (int32_t b = 0; b < resW; ++b) {
                    if (origins[static_cast<std::size_t>(b)].kind == BitOrigin::Kind::ConstantOne)
                        bits.set(b, b, oneBit);
                }
                graph.eraseAttr(opId, "sliceStart");
                graph.eraseAttr(opId, "sliceEnd");
                graph.eraseAttr(opId, partition::decodeFamilyAttr);
                graph.eraseAttr(opId, "grhsim.zeroExtend");
                graph.replaceOperands(opId, {});
                graph.setOpKind(opId, op::constant);
                graph.setAttr(opId, "constValue", bits.toString(slang::LiteralBase::Hex, true, resW));
                changed = true;
                continue;
            }

            if (origins[0].kind == BitOrigin::Kind::Source &&
                origins[0].source && origins[0].source != res && origins[0].source != args[0]) {
                const ValueId src = origins[0].source;
                const uint32_t lo = origins[0].sourceBit;
                bool contiguous = !graph.valueSigned(src) && isTwoStateScalar(graph, src) &&
                                  static_cast<int64_t>(lo) + resW <= graph.valueWidth(src);
                for (int32_t b = 1; contiguous && b < resW; ++b) {
                    if (origins[static_cast<std::size_t>(b)].kind != BitOrigin::Kind::Source ||
                        origins[static_cast<std::size_t>(b)].source != src ||
                        origins[static_cast<std::size_t>(b)].sourceBit != lo + static_cast<uint32_t>(b))
                        contiguous = false;
                }
                if (contiguous) {
                    const std::array repl{src};
                    graph.eraseAttr(opId, partition::decodeFamilyAttr);
                    graph.eraseAttr(opId, "grhsim.zeroExtend");
                    graph.replaceOperands(opId, repl);
                    if (lo == 0 && resW == graph.valueWidth(src)) {
                        graph.eraseAttr(opId, "sliceStart");
                        graph.eraseAttr(opId, "sliceEnd");
                        graph.setOpKind(opId, op::assign);
                    } else {
                        graph.setAttr(opId, "sliceStart", static_cast<int64_t>(lo));
                        graph.setAttr(opId, "sliceEnd", static_cast<int64_t>(lo) + resW - 1);
                    }
                    changed = true;
                }
            }
            continue;
        }

        if (kind != op::concat) continue;
        if (hasSemanticAttrs(graph, opId)) continue;

        const auto args = graph.opOperands(opId);
        const auto results = graph.opResults(opId);
        if (args.size() < 2 || args.size() > 64 || results.size() != 1) continue;
        const ValueId res = results.front();
        if (!isTwoStateScalar(graph, res) || graph.valueSigned(res)) continue;
        const int32_t resW = graph.valueWidth(res);
        if (resW <= 0 || resW > 4096) continue;

        // 1. Full contiguous existing-word reassembly (certified via extractBitOrigins).
        if (options.fullReassembly) {
            std::vector<BitOrigin> origins;
            const BitOriginLimits limits{.maxWidth = 4096, .maxDepth = 4, .maxFields = 64};
            if (extractBitOrigins(graph, res, origins, nullptr, limits).proven() &&
                static_cast<int32_t>(origins.size()) == resW &&
                origins[0].kind == BitOrigin::Kind::Source &&
                origins[0].source && origins[0].source != res) {
                const ValueId src = origins[0].source;
                const uint32_t lo = origins[0].sourceBit;
                bool contiguous = !graph.valueSigned(src) && isTwoStateScalar(graph, src) &&
                                  static_cast<int64_t>(lo) + resW <= graph.valueWidth(src);
                for (int32_t b = 1; contiguous && b < resW; ++b) {
                    if (origins[static_cast<std::size_t>(b)].kind != BitOrigin::Kind::Source ||
                        origins[static_cast<std::size_t>(b)].source != src ||
                        origins[static_cast<std::size_t>(b)].sourceBit != lo + static_cast<uint32_t>(b))
                        contiguous = false;
                }
                if (contiguous) {
                    const std::array repl{src};
                    graph.eraseAttr(opId, partition::decodeFamilyAttr);
                    graph.eraseAttr(opId, "grhsim.zeroExtend");
                    graph.replaceOperands(opId, repl);
                    if (lo == 0 && resW == graph.valueWidth(src)) {
                        graph.setOpKind(opId, op::assign);
                    } else {
                        graph.setOpKind(opId, op::sliceStatic);
                        graph.setAttr(opId, "sliceStart", static_cast<int64_t>(lo));
                        graph.setAttr(opId, "sliceEnd", static_cast<int64_t>(lo) + resW - 1);
                    }
                    changed = true;
                    continue;
                }
            }
        }

        // 2. Partial contiguous private slice run fusion inside mixed concat.
        if (options.partialRunFusion && args.size() >= 3) {
            struct SlicePart {
                ValueId src{};
                int64_t lo = 0;
                int64_t hi = 0;
                bool valid = false;
            };
            std::vector<SlicePart> parts(args.size());
            for (std::size_t i = 0; i < args.size(); ++i) {
                const ValueId a = args[i];
                const auto def = graph.valueDef(a);
                if (!def || graph.opKind(def) != op::sliceStatic) continue;
                if (graph.valueUsers(a).size() != 1) continue;
                if (keepDeclared && graph.isDeclaredSymbol(graph.operationSymbol(def))) continue;
                const auto sArgs = graph.opOperands(def);
                if (sArgs.size() != 1) continue;
                const ValueId src = sArgs.front();
                if (!isTwoStateScalar(graph, src) || graph.valueSigned(src)) continue;
                const auto lo = readAttribute<int64_t>(graph, def, "sliceStart");
                const auto hi = readAttribute<int64_t>(graph, def, "sliceEnd");
                if (!lo || !hi || *lo < 0 || *hi < *lo || *hi >= graph.valueWidth(src) ||
                    (*hi - *lo + 1) != graph.valueWidth(a))
                    continue;
                parts[i] = {src, *lo, *hi, true};
            }

            std::vector<ValueId> newArgs;
            newArgs.reserve(args.size());
            bool fusedAny = false;
            for (std::size_t i = 0; i < args.size();) {
                if (!parts[i].valid) {
                    newArgs.push_back(args[i++]);
                    continue;
                }
                std::size_t j = i;
                while (j + 1 < args.size() && parts[j + 1].valid &&
                       parts[j + 1].src == parts[i].src &&
                       parts[j].lo == parts[j + 1].hi + 1) {
                    ++j;
                }
                if (j == i) {
                    newArgs.push_back(args[i++]);
                    continue;
                }
                const ValueId src = parts[i].src;
                const int64_t runLo = parts[j].lo;
                const int64_t runHi = parts[i].hi;
                const int32_t runW = static_cast<int32_t>(runHi - runLo + 1);
                if (runLo == 0 && runW == graph.valueWidth(src)) {
                    newArgs.push_back(src);
                } else {
                    const LogicalType sType{ValueType::Logic, runW, false, LogicDomain::TwoState, {}};
                    const auto sOp = graph.createTemporaryOperation(op::sliceStatic);
                    const auto sVal = graph.createTemporaryValue(sType);
                    graph.addOperand(sOp, src);
                    graph.addResult(sOp, sVal);
                    graph.setAttr(sOp, "sliceStart", runLo);
                    graph.setAttr(sOp, "sliceEnd", runHi);
                    if (const auto reg = readAttribute<std::string>(graph, opId, regionAttr))
                        graph.setAttr(sOp, regionAttr, *reg);
                    core::detail::mergeFirrtlProvenance(graph, sOp, opId);
                    newArgs.push_back(sVal);
                }
                fusedAny = true;
                i = j + 1;
            }
            if (fusedAny) {
                graph.eraseAttr(opId, partition::decodeFamilyAttr);
                graph.eraseAttr(opId, "grhsim.zeroExtend");
                if (newArgs.size() == 1) {
                    graph.replaceOperands(opId, newArgs);
                    graph.setOpKind(opId, op::assign);
                } else {
                    graph.replaceOperands(opId, newArgs);
                }
                changed = true;
            }
        }
    }

    if (changed) {
        cheapenGraph(graph, threads, keepDeclared);
        eliminateDeadCode(graph, threads, false, keepDeclared);
        refreshReadAccesses(graph);
        if (graph.metadata(partition::decodeFamilyCountMetadata).has_value())
            partition::annotateDecodeFamilies(graph);
    }
    return changed;
}

} // namespace wolvrix::lib::transform::simplify
