#include "transform/clock_gate_fold.hpp"

#include "core/op_definition.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "input_validation.hpp"
#include "slang/numeric/SVInt.h"

#include <algorithm>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace wolvrix::lib::transform
{

    namespace
    {
        namespace grhOp = dialect::grh::op;
        using wolvrix::lib::core::Graph;
        using wolvrix::lib::core::Operation;
        using wolvrix::lib::core::OperationId;
        using wolvrix::lib::core::OperationIdHash;
        using wolvrix::lib::core::OperationKind;
        using wolvrix::lib::core::ValueId;
        using wolvrix::lib::core::ValueIdHash;
        using wolvrix::lib::core::ValueUser;

        template <typename T>
        std::optional<T> getAttr(const Operation &op, std::string_view key)
        {
            const auto attr = op.attr(key);
            if (!attr)
            {
                return std::nullopt;
            }
            if (const auto *val = std::get_if<T>(&*attr))
            {
                return *val;
            }
            return std::nullopt;
        }

        std::optional<slang::SVInt> parseConstantValue(const Graph &graph, ValueId v)
        {
            if (!v.valid() || v.graph != graph.id())
            {
                return std::nullopt;
            }
            const OperationId defId = graph.valueDef(v);
            if (!defId.valid() || graph.opKind(defId) != grhOp::constant)
            {
                return std::nullopt;
            }
            const auto lit = getAttr<std::string>(graph.getOperation(defId), "constValue");
            if (!lit)
            {
                return std::nullopt;
            }
            try
            {
                const slang::SVInt sv = slang::SVInt::fromString(*lit);
                if (sv.hasUnknown())
                {
                    return std::nullopt;
                }
                return sv;
            }
            catch (...)
            {
                return std::nullopt;
            }
        }

        bool isConstAllOnes(const Graph &graph, ValueId v, int32_t expectedWidth)
        {
            const auto sv = parseConstantValue(graph, v);
            if (!sv)
            {
                return false;
            }
            if (expectedWidth > 0 && static_cast<int32_t>(sv->getBitWidth()) != expectedWidth)
            {
                return false;
            }
            return sv->countOnes() == sv->getBitWidth();
        }

        std::optional<bool> parseConst1Bit(const Graph &graph, ValueId v, unsigned depth = 0)
        {
            if (!v.valid() || v.graph != graph.id() || depth > 16u || graph.valueWidth(v) != 1)
            {
                return std::nullopt;
            }
            if (const auto sv = parseConstantValue(graph, v))
            {
                return static_cast<bool>(*sv != 0);
            }
            const OperationId defId = graph.valueDef(v);
            if (!defId.valid())
            {
                return std::nullopt;
            }
            const OperationKind kind = graph.opKind(defId);
            const auto opnds = graph.opOperands(defId);
            if ((kind == grhOp::assign || kind == grhOp::replicate) && opnds.size() == 1u)
            {
                return parseConst1Bit(graph, opnds[0], depth + 1u);
            }
            if (opnds.size() == 1u)
            {
                if (const auto sv = parseConstantValue(graph, opnds[0]);
                    sv && sv->getBitWidth() == graph.valueWidth(opnds[0]))
                {
                    if (kind == grhOp::reduceOr) return sv->countOnes() != 0;
                    if (kind == grhOp::reduceAnd) return sv->countOnes() == sv->getBitWidth();
                    if (kind == grhOp::reduceXor) return (sv->countOnes() & 1u) != 0;
                    if (kind == grhOp::sliceStatic)
                    {
                        const auto op = graph.getOperation(defId);
                        const auto lo = getAttr<int64_t>(op, "sliceStart");
                        if (lo && *lo >= 0 && *lo < sv->getBitWidth() && lo == getAttr<int64_t>(op, "sliceEnd"))
                            return (*sv)[static_cast<int32_t>(*lo)].value != 0;
                    }
                }
            }
            if (opnds.size() == 2u && (kind == grhOp::eq || kind == grhOp::ne ||
                                      kind == grhOp::bitXor || kind == grhOp::bitXnor))
            {
                if (kind == grhOp::eq || kind == grhOp::ne)
                {
                    const auto a = parseConstantValue(graph, opnds[0]);
                    const auto b = parseConstantValue(graph, opnds[1]);
                    if (a && b && a->getBitWidth() == b->getBitWidth() &&
                        a->getBitWidth() == graph.valueWidth(opnds[0]) && b->getBitWidth() == graph.valueWidth(opnds[1]))
                        return static_cast<bool>(*a == *b) == (kind == grhOp::eq);
                }
                const auto a = parseConst1Bit(graph, opnds[0], depth + 1u);
                const auto b = parseConst1Bit(graph, opnds[1], depth + 1u);
                if (a && b) return (*a == *b) == (kind == grhOp::eq || kind == grhOp::bitXnor);
            }
            if ((kind == grhOp::bitNot || kind == grhOp::logicNot) && opnds.size() == 1u)
            {
                if (const auto inner = parseConst1Bit(graph, opnds[0], depth + 1u))
                {
                    return !*inner;
                }
                return std::nullopt;
            }
            if ((kind == grhOp::bitAnd || kind == grhOp::logicAnd) && opnds.size() == 2u)
            {
                const auto lhs = parseConst1Bit(graph, opnds[0], depth + 1u);
                const auto rhs = parseConst1Bit(graph, opnds[1], depth + 1u);
                if ((lhs && !*lhs) || (rhs && !*rhs))
                {
                    return false;
                }
                if (lhs && *lhs && rhs && *rhs)
                {
                    return true;
                }
                return std::nullopt;
            }
            if ((kind == grhOp::bitOr || kind == grhOp::logicOr) && opnds.size() == 2u)
            {
                const auto lhs = parseConst1Bit(graph, opnds[0], depth + 1u);
                const auto rhs = parseConst1Bit(graph, opnds[1], depth + 1u);
                if ((lhs && *lhs) || (rhs && *rhs))
                {
                    return true;
                }
                if (lhs && !*lhs && rhs && !*rhs)
                {
                    return false;
                }
                return std::nullopt;
            }
            if (kind == grhOp::mux && opnds.size() == 3u)
            {
                if (const auto sel = parseConst1Bit(graph, opnds[0], depth + 1u))
                {
                    return parseConst1Bit(graph, *sel ? opnds[1] : opnds[2], depth + 1u);
                }
            }
            return std::nullopt;
        }

        ValueId unwrap1BitPassthrough(const Graph &graph, ValueId v)
        {
            std::unordered_set<ValueId, ValueIdHash> visited;
            while (v.valid() && v.graph == graph.id() && graph.valueWidth(v) == 1 && visited.insert(v).second)
            {
                const OperationId defId = graph.valueDef(v);
                if (!defId.valid())
                {
                    break;
                }
                const OperationKind kind = graph.opKind(defId);
                const auto opnds = graph.opOperands(defId);
                if (kind == grhOp::assign && opnds.size() == 1u && graph.valueWidth(opnds[0]) == 1)
                {
                    v = opnds[0];
                    continue;
                }
                if ((kind == grhOp::bitAnd || kind == grhOp::logicAnd) && opnds.size() == 2u)
                {
                    if (parseConst1Bit(graph, opnds[0]) == true && graph.valueWidth(opnds[1]) == 1)
                    {
                        v = opnds[1];
                        continue;
                    }
                    if (parseConst1Bit(graph, opnds[1]) == true && graph.valueWidth(opnds[0]) == 1)
                    {
                        v = opnds[0];
                        continue;
                    }
                }
                if ((kind == grhOp::bitOr || kind == grhOp::logicOr ||
                     kind == grhOp::bitXor) &&
                    opnds.size() == 2u)
                {
                    if (parseConst1Bit(graph, opnds[0]) == false && graph.valueWidth(opnds[1]) == 1)
                    {
                        v = opnds[1];
                        continue;
                    }
                    if (parseConst1Bit(graph, opnds[1]) == false && graph.valueWidth(opnds[0]) == 1)
                    {
                        v = opnds[0];
                        continue;
                    }
                }
                if (kind == grhOp::mux && opnds.size() == 3u)
                {
                    if (const auto sel = parseConst1Bit(graph, opnds[0]))
                    {
                        const ValueId chosen = *sel ? opnds[1] : opnds[2];
                        if (graph.valueWidth(chosen) == 1)
                        {
                            v = chosen;
                            continue;
                        }
                    }
                    else if (opnds[1] == opnds[2] && graph.valueWidth(opnds[1]) == 1)
                    {
                        v = opnds[1];
                        continue;
                    }
                }
                break;
            }
            return v;
        }

        ValueId matchNegated1Bit(const Graph &graph, ValueId v)
        {
            v = unwrap1BitPassthrough(graph, v);
            if (!v.valid() || v.graph != graph.id() || graph.valueWidth(v) != 1)
            {
                return ValueId::invalid();
            }
            const OperationId defId = graph.valueDef(v);
            if (!defId.valid())
            {
                return ValueId::invalid();
            }
            const OperationKind kind = graph.opKind(defId);
            const auto opnds = graph.opOperands(defId);
            if ((kind == grhOp::bitNot || kind == grhOp::logicNot) &&
                opnds.size() == 1u && graph.valueWidth(opnds[0]) == 1)
            {
                return unwrap1BitPassthrough(graph, opnds[0]);
            }
            if (kind == grhOp::eq && opnds.size() == 2u)
            {
                if (parseConst1Bit(graph, opnds[0]) == false && graph.valueWidth(opnds[1]) == 1)
                {
                    return unwrap1BitPassthrough(graph, opnds[1]);
                }
                if (parseConst1Bit(graph, opnds[1]) == false && graph.valueWidth(opnds[0]) == 1)
                {
                    return unwrap1BitPassthrough(graph, opnds[0]);
                }
            }
            if ((kind == grhOp::ne || kind == grhOp::bitXor) && opnds.size() == 2u)
            {
                if (parseConst1Bit(graph, opnds[0]) == true && graph.valueWidth(opnds[1]) == 1)
                {
                    return unwrap1BitPassthrough(graph, opnds[1]);
                }
                if (parseConst1Bit(graph, opnds[1]) == true && graph.valueWidth(opnds[0]) == 1)
                {
                    return unwrap1BitPassthrough(graph, opnds[0]);
                }
            }
            if (kind == grhOp::mux && opnds.size() == 3u &&
                graph.valueWidth(opnds[0]) == 1 &&
                parseConst1Bit(graph, opnds[1]) == false &&
                parseConst1Bit(graph, opnds[2]) == true)
            {
                return unwrap1BitPassthrough(graph, opnds[0]);
            }
            return ValueId::invalid();
        }

        bool is1BitPassthroughUseOf(const Graph &graph, const Operation &op, uint32_t operandIdx)
        {
            if (op.results().size() != 1u || graph.valueWidth(op.results()[0]) != 1)
            {
                return false;
            }
            const OperationKind kind = op.kind();
            const auto opnds = op.operands();
            if (kind == grhOp::assign && opnds.size() == 1u && operandIdx == 0u)
            {
                return true;
            }
            if ((kind == grhOp::bitAnd || kind == grhOp::logicAnd) && opnds.size() == 2u)
            {
                const uint32_t other = (operandIdx == 0u) ? 1u : 0u;
                return operandIdx < 2u && parseConst1Bit(graph, opnds[other]) == true;
            }
            if ((kind == grhOp::bitOr || kind == grhOp::logicOr || kind == grhOp::bitXor) &&
                opnds.size() == 2u)
            {
                const uint32_t other = (operandIdx == 0u) ? 1u : 0u;
                return operandIdx < 2u && parseConst1Bit(graph, opnds[other]) == false;
            }
            if (kind == grhOp::mux && opnds.size() == 3u)
            {
                if (const auto sel = parseConst1Bit(graph, opnds[0]))
                {
                    return (*sel && operandIdx == 1u) || (!*sel && operandIdx == 2u);
                }
            }
            return false;
        }

        struct OpEventSpan
        {
            std::vector<std::string> edges;
            std::size_t eventStart = 0;
            bool valid = false;
        };

        bool same1BitValueOrConst(const Graph &graph, ValueId a, ValueId b)
        {
            a = unwrap1BitPassthrough(graph, a);
            b = unwrap1BitPassthrough(graph, b);
            if (!a.valid() || !b.valid() || graph.valueWidth(a) != 1 || graph.valueWidth(b) != 1)
                return false;
            if (a == b) return true;
            const auto ca = parseConst1Bit(graph, a);
            return ca && ca == parseConst1Bit(graph, b);
        }

        OpEventSpan extractOpEventSpan(const Operation &op)
        {
            OpEventSpan span;
            span.edges = getAttr<std::vector<std::string>>(op, "eventEdge").value_or(std::vector<std::string>{});
            if (span.edges.empty())
            {
                return span;
            }
            const auto opnds = op.operands();
            auto start = dialect::grh::firstEventOperandIndex(op);
            if (op.kind() == grhOp::systemTask || op.kind() == grhOp::dpicCall)
            {
                if (opnds.size() > span.edges.size())
                {
                    start = opnds.size() - span.edges.size();
                }
            }
            span.valid = start && *start > 0 && *start <= opnds.size() && opnds.size() - *start == span.edges.size();
            span.eventStart = start.value_or(0);
            return span;
        }

        // Short-circuiting partial evaluation under `varOne == 1'b1`.
        std::optional<slang::SVInt> evalConstUnderVarOne(
            const Graph &graph,
            ValueId v,
            ValueId varOne,
            std::unordered_map<ValueId, std::optional<slang::SVInt>, ValueIdHash> &memo,
            std::unordered_set<ValueId, ValueIdHash> &visiting,
            unsigned depth = 0)
        {
            if (!v.valid() || v.graph != graph.id() || depth > 48u)
            {
                return std::nullopt;
            }
            const int32_t width = graph.valueWidth(v);
            if (width <= 0)
            {
                return std::nullopt;
            }
            if (v == varOne || (width == 1 && unwrap1BitPassthrough(graph, v) == varOne))
            {
                return slang::SVInt(1, 1u, false);
            }
            if (const auto it = memo.find(v); it != memo.end())
            {
                return it->second;
            }
            if (const auto c = parseConstantValue(graph, v))
            {
                return memo.emplace(v, c->resize(static_cast<slang::bitwidth_t>(width))).first->second;
            }
            if (!visiting.insert(v).second)
            {
                return std::nullopt;
            }
            const OperationId defId = graph.valueDef(v);
            std::optional<slang::SVInt> out;
            if (defId.valid())
            {
                const Operation op = graph.getOperation(defId);
                const OperationKind kind = op.kind();
                const auto opnds = op.operands();
                const auto bw = static_cast<slang::bitwidth_t>(width);
                auto rec = [&](ValueId ch) {
                    return evalConstUnderVarOne(graph, ch, varOne, memo, visiting, depth + 1u);
                };
                if (kind == grhOp::assign && opnds.size() == 1u)
                {
                    if (const auto a = rec(opnds[0]))
                    {
                        out = a->resize(bw);
                    }
                }
                else if (kind == grhOp::bitNot && opnds.size() == 1u)
                {
                    if (const auto a = rec(opnds[0]))
                    {
                        out = (~(*a)).resize(bw);
                    }
                }
                else if (kind == grhOp::logicNot && opnds.size() == 1u && width == 1)
                {
                    if (const auto a = rec(opnds[0]))
                    {
                        out = slang::SVInt(1, (*a == 0) ? 1u : 0u, false);
                    }
                }
                else if ((kind == grhOp::bitAnd || kind == grhOp::logicAnd) && opnds.size() == 2u)
                {
                    const auto lhs = rec(opnds[0]);
                    if (lhs && *lhs == 0)
                    {
                        out = slang::SVInt(bw, 0u, false);
                    }
                    else
                    {
                        const auto rhs = rec(opnds[1]);
                        if (rhs && *rhs == 0)
                        {
                            out = slang::SVInt(bw, 0u, false);
                        }
                        else if (lhs && rhs)
                        {
                            if (kind == grhOp::logicAnd)
                            {
                                out = slang::SVInt(bw, (*lhs != 0 && *rhs != 0) ? 1u : 0u, false);
                            }
                            else
                            {
                                out = (lhs->resize(bw) & rhs->resize(bw)).resize(bw);
                            }
                        }
                    }
                }
                else if ((kind == grhOp::bitOr || kind == grhOp::logicOr) && opnds.size() == 2u)
                {
                    const auto lhs = rec(opnds[0]);
                    if (lhs && kind == grhOp::logicOr && *lhs != 0)
                    {
                        out = slang::SVInt(bw, 1u, false);
                    }
                    else if (lhs && kind == grhOp::bitOr && lhs->resize(bw).countOnes() == bw)
                    {
                        out = lhs->resize(bw);
                    }
                    else
                    {
                        const auto rhs = rec(opnds[1]);
                        if (rhs && kind == grhOp::logicOr && *rhs != 0)
                        {
                            out = slang::SVInt(bw, 1u, false);
                        }
                        else if (rhs && kind == grhOp::bitOr && rhs->resize(bw).countOnes() == bw)
                        {
                            out = rhs->resize(bw);
                        }
                        else if (lhs && rhs)
                        {
                            if (kind == grhOp::logicOr)
                            {
                                out = slang::SVInt(bw, (*lhs != 0 || *rhs != 0) ? 1u : 0u, false);
                            }
                            else
                            {
                                out = (lhs->resize(bw) | rhs->resize(bw)).resize(bw);
                            }
                        }
                    }
                }
                else if (kind == grhOp::bitXor && opnds.size() == 2u)
                {
                    const auto lhs = rec(opnds[0]);
                    const auto rhs = rec(opnds[1]);
                    if (lhs && rhs)
                    {
                        out = (lhs->resize(bw) ^ rhs->resize(bw)).resize(bw);
                    }
                }
                else if ((kind == grhOp::eq || kind == grhOp::ne) && opnds.size() == 2u && width == 1)
                {
                    const auto lhs = rec(opnds[0]);
                    const auto rhs = rec(opnds[1]);
                    if (lhs && rhs)
                    {
                        const auto mw = std::max(lhs->getBitWidth(), rhs->getBitWidth());
                        const bool eq = static_cast<bool>(lhs->resize(mw) == rhs->resize(mw));
                        out = slang::SVInt(1, (kind == grhOp::eq ? eq : !eq) ? 1u : 0u, false);
                    }
                }
                else if (kind == grhOp::mux && opnds.size() == 3u)
                {
                    const auto sel = rec(opnds[0]);
                    if (sel)
                    {
                        if (const auto branch = rec((*sel != 0) ? opnds[1] : opnds[2]))
                        {
                            out = branch->resize(bw);
                        }
                    }
                    else
                    {
                        const auto tVal = rec(opnds[1]);
                        const auto fVal = rec(opnds[2]);
                        if (tVal && fVal && tVal->resize(bw) == fVal->resize(bw))
                        {
                            out = tVal->resize(bw);
                        }
                    }
                }
                else if (kind == grhOp::reduceOr && opnds.size() == 1u && width == 1)
                {
                    if (const auto a = rec(opnds[0]))
                    {
                        out = slang::SVInt(1, (*a != 0) ? 1u : 0u, false);
                    }
                }
                else if (kind == grhOp::reduceAnd && opnds.size() == 1u && width == 1)
                {
                    if (const auto a = rec(opnds[0]))
                    {
                        out = slang::SVInt(1, (a->countOnes() == a->getBitWidth()) ? 1u : 0u, false);
                    }
                }
                else if (kind == grhOp::sliceStatic && opnds.size() == 1u)
                {
                    const auto lo = getAttr<int64_t>(op, "sliceStart");
                    const auto hi = getAttr<int64_t>(op, "sliceEnd");
                    if (lo && hi && *lo >= 0 && *hi >= *lo)
                    {
                        if (const auto a = rec(opnds[0]))
                        {
                            if (*hi < static_cast<int64_t>(a->getBitWidth()))
                            {
                                out = a->slice(static_cast<int32_t>(*hi), static_cast<int32_t>(*lo)).resize(bw);
                            }
                        }
                    }
                }
            }
            visiting.erase(v);
            memo.emplace(v, out);
            return out;
        }

        bool isPureDeadErasableCombOp(OperationKind kind)
        {
            switch (kind)
            {
            case grhOp::assign:
            case grhOp::bitNot:
            case grhOp::logicNot:
            case grhOp::bitAnd:
            case grhOp::logicAnd:
            case grhOp::bitOr:
            case grhOp::logicOr:
            case grhOp::bitXor:
            case grhOp::bitXnor:
            case grhOp::mux:
            case grhOp::eq:
            case grhOp::ne:
            case grhOp::reduceOr:
            case grhOp::reduceAnd:
            case grhOp::reduceXor:
            case grhOp::sliceStatic:
            case grhOp::concat:
            case grhOp::replicate:
                return true;
            default:
                return false;
            }
        }

        ValueId createGuard(Graph &graph, OperationKind kind, std::initializer_list<ValueId> operands)
        {
            const auto domain = std::ranges::any_of(operands, [&](ValueId value) {
                return graph.valueDomain(value) == core::LogicDomain::FourState;
            }) ? core::LogicDomain::FourState : core::LogicDomain::TwoState;
            const auto result = graph.createTemporaryValue(1, false, core::ValueType::Logic, {}, domain);
            const auto operation = graph.createTemporaryOperation(kind);
            for (auto operand : operands) graph.addOperand(operation, operand);
            graph.addResult(operation, result);
            return result;
        }
    } // namespace

    ClockGateFoldPass::ClockGateFoldPass()
        : core::Pass("clock-gate-fold", "clock-gate-fold",
                     "Fold low-transparent clock-gate latches into synchronous posedge enables",
                     detail::validateRtlInputWithoutSemanticPartitions)
    {
    }

    core::PassResult ClockGateFoldPass::run()
    {
        core::PassResult result;
        std::size_t totalFoldedLatches = 0;
        std::size_t totalRewrittenSinks = 0;
        std::size_t totalGraphsTouched = 0;

        for (auto *graphPtr : graphs())
        {
            Graph &graph = *graphPtr;

            struct LatchGroup
            {
                OperationId declOp;
                int32_t width = 0;
                std::vector<OperationId> writePorts;
                std::vector<OperationId> readPorts;
            };

            std::unordered_map<std::string, LatchGroup> latches;
            std::unordered_map<std::string, std::size_t> regWriteCount;
            std::unordered_set<std::string> negedgeRegSymbols;

            for (const OperationId opId : graph.operations())
            {
                if (!opId.valid())
                {
                    continue;
                }
                const Operation op = graph.getOperation(opId);
                switch (op.kind())
                {
                case grhOp::latch:
                {
                    auto &lg = latches[std::string(op.symbolText())];
                    lg.declOp = opId;
                    lg.width = dialect::grh::stateLogicalType(graph, opId).width;
                    break;
                }
                case grhOp::latchWritePort:
                    if (const auto sym = getAttr<std::string>(op, "latchSymbol"))
                    {
                        latches[*sym].writePorts.push_back(opId);
                    }
                    break;
                case grhOp::latchReadPort:
                    if (const auto sym = getAttr<std::string>(op, "latchSymbol"))
                    {
                        latches[*sym].readPorts.push_back(opId);
                    }
                    break;
                case grhOp::registerWritePort:
                case grhOp::registerWriteMaskPort:
                case grhOp::registerWriteArrayPort:
                case grhOp::registerWriteArrayMaskPort:
                case grhOp::registerFillPort:
                    if (const auto sym = getAttr<std::string>(op, "regSymbol"))
                    {
                        ++regWriteCount[*sym];
                        const auto edges = getAttr<std::vector<std::string>>(op, "eventEdge");
                        if (!edges || edges->empty() || std::ranges::any_of(*edges, [](const auto &edge) {
                                return edge != "posedge";
                            }))
                        {
                            negedgeRegSymbols.insert(*sym);
                        }
                    }
                    break;
                default:
                    break;
                }
            }

            if (latches.empty())
            {
                continue;
            }

            std::vector<std::string> sortedSyms;
            sortedSyms.reserve(latches.size());
            for (const auto &[sym, _] : latches)
            {
                sortedSyms.push_back(sym);
            }
            std::sort(sortedSyms.begin(), sortedSyms.end());

            std::size_t graphFolded = 0;
            std::vector<OperationId> deadSeedOps;

            for (const std::string &latchSym : sortedSyms)
            {
                const LatchGroup &lg = latches.at(latchSym);
                if (!lg.declOp.valid() || lg.width != 1 || lg.writePorts.size() != 1u || lg.readPorts.empty())
                {
                    continue;
                }

                const OperationId wOpId = lg.writePorts[0];
                const Operation wOp = graph.getOperation(wOpId);
                if (const auto wEdges = getAttr<std::vector<std::string>>(wOp, "eventEdge");
                    wEdges && !wEdges->empty())
                {
                    continue;
                }
                const auto wOpnds = wOp.operands();
                const std::vector<ValueId> wInputs(wOpnds.begin(), wOpnds.end());
                if (wInputs.size() != 3u || parseConst1Bit(graph, wInputs[2]) != true ||
                    !dialect::grh::explicitStateInitSpec(graph, lg.declOp).empty())
                {
                    continue;
                }

                const ValueId ckVal = matchNegated1Bit(graph, wInputs[0]);
                const ValueId dVal = unwrap1BitPassthrough(graph, wInputs[1]);
                const auto dConst = parseConst1Bit(graph, dVal);
                if (!ckVal.valid() || !dVal.valid() || graph.valueWidth(ckVal) != 1 || graph.valueWidth(dVal) != 1)
                {
                    continue;
                }

                // Verify D's intra-graph combinational cone is free of CK, latches, and negedge state.
                bool dConeSafe = true;
                {
                    std::vector<ValueId> stack = {dVal};
                    std::unordered_set<ValueId, ValueIdHash> seen;
                    while (!stack.empty())
                    {
                        const ValueId cur = stack.back();
                        stack.pop_back();
                        if (!cur.valid() || cur.graph != graph.id() || !seen.insert(cur).second)
                        {
                            continue;
                        }
                        if (cur == ckVal)
                        {
                            dConeSafe = false;
                            break;
                        }
                        const OperationId defId = graph.valueDef(cur);
                        if (!defId.valid())
                        {
                            continue;
                        }
                        const Operation defOp = graph.getOperation(defId);
                        const OperationKind k = defOp.kind();
                        if (k == grhOp::constant)
                        {
                            continue;
                        }
                        if (dialect::grh::isRegisterReadPortKind(k))
                        {
                            const auto rSym = getAttr<std::string>(defOp, "regSymbol");
                            if (!rSym || negedgeRegSymbols.contains(*rSym))
                            {
                                dConeSafe = false;
                                break;
                            }
                            if (k == grhOp::registerReadArrayPort)
                            {
                                for (const ValueId opnd : defOp.operands()) stack.push_back(opnd);
                            }
                            continue;
                        }
                        if (const auto edges = getAttr<std::vector<std::string>>(defOp, "eventEdge");
                            edges && !edges->empty())
                        {
                            dConeSafe = false;
                            break;
                        }
                        if (core::operationEffect(graph, defId) != core::OpEffect::Pure &&
                            !(k == grhOp::systemFunction && !getAttr<bool>(defOp, "hasSideEffects").value_or(false)))
                        {
                            dConeSafe = false;
                            break;
                        }
                        for (const ValueId opnd : defOp.operands())
                        {
                            stack.push_back(opnd);
                        }
                    }
                }
                if (!dConeSafe)
                {
                    continue;
                }

                // Match read ports -> (transparent mux | direct AND) -> Q = CK & lat_out -> passthroughs -> posedge sinks.
                std::unordered_set<OperationId, OperationIdHash> icgOps;
                icgOps.insert(lg.declOp);
                icgOps.insert(wOpId);

                std::vector<ValueId> latOutQueue;
                std::vector<ValueId> qQueue;
                bool readPatternOk = true;

                for (const OperationId rOpId : lg.readPorts)
                {
                    icgOps.insert(rOpId);
                    const Operation rOp = graph.getOperation(rOpId);
                    if (rOp.results().size() != 1u)
                    {
                        readPatternOk = false;
                        break;
                    }
                    const ValueId rVal = rOp.results()[0];
                    if (graph.valueIsOutput(rVal) || graph.valueIsInout(rVal))
                    {
                        readPatternOk = false;
                        break;
                    }
                    const auto rValObj = graph.getValue(rVal);
                    const std::vector<ValueUser> rUsers(rValObj.users().begin(), rValObj.users().end());
                    for (const ValueUser &user : rUsers)
                    {
                        const Operation uOp = graph.getOperation(user.operation);
                        const OperationKind uk = uOp.kind();
                        const auto uOpnds = uOp.operands();
                        // 1) Dead mask helper from LatchTransparentReadPass: bitAnd(rVal, 0)
                        if ((uk == grhOp::bitAnd || uk == grhOp::logicAnd) && uOpnds.size() == 2u)
                        {
                            const ValueId other = (user.operandIndex == 0u) ? uOpnds[1] : uOpnds[0];
                            if (parseConst1Bit(graph, other) == false)
                            {
                                icgOps.insert(user.operation);
                                continue;
                            }
                            if (unwrap1BitPassthrough(graph, other) == ckVal && uOp.results().size() == 1u)
                            {
                                icgOps.insert(user.operation);
                                qQueue.push_back(uOp.results()[0]);
                                continue;
                            }
                            readPatternOk = false;
                            break;
                        }
                        // 2) Transparent-read mux(!CK, D_masked, rVal)
                        if (uk == grhOp::mux && uOpnds.size() == 3u && user.operandIndex == 2u &&
                            uOp.results().size() == 1u &&
                            matchNegated1Bit(graph, uOpnds[0]) == ckVal &&
                            same1BitValueOrConst(graph, uOpnds[1], dVal))
                        {
                            icgOps.insert(user.operation);
                            latOutQueue.push_back(uOp.results()[0]);
                            continue;
                        }
                        readPatternOk = false;
                        break;
                    }
                    if (!readPatternOk)
                    {
                        break;
                    }
                }
                if (!readPatternOk)
                {
                    continue;
                }

                std::unordered_set<ValueId, ValueIdHash> seenLatOut;
                while (!latOutQueue.empty() && readPatternOk)
                {
                    const ValueId lv = latOutQueue.back();
                    latOutQueue.pop_back();
                    if (!seenLatOut.insert(lv).second)
                    {
                        continue;
                    }
                    if (graph.valueIsOutput(lv) || graph.valueIsInout(lv))
                    {
                        readPatternOk = false;
                        break;
                    }
                    const auto lvObj = graph.getValue(lv);
                    const std::vector<ValueUser> lvUsers(lvObj.users().begin(), lvObj.users().end());
                    for (const ValueUser &user : lvUsers)
                    {
                        const Operation uOp = graph.getOperation(user.operation);
                        if (is1BitPassthroughUseOf(graph, uOp, user.operandIndex))
                        {
                            icgOps.insert(user.operation);
                            latOutQueue.push_back(uOp.results()[0]);
                            continue;
                        }
                        const OperationKind uk = uOp.kind();
                        const auto uOpnds = uOp.operands();
                        if ((uk == grhOp::bitAnd || uk == grhOp::logicAnd) &&
                            uOpnds.size() == 2u && uOp.results().size() == 1u)
                        {
                            const ValueId other = (user.operandIndex == 0u) ? uOpnds[1] : uOpnds[0];
                            if (unwrap1BitPassthrough(graph, other) == ckVal)
                            {
                                icgOps.insert(user.operation);
                                qQueue.push_back(uOp.results()[0]);
                                continue;
                            }
                        }
                        readPatternOk = false;
                        break;
                    }
                }
                if (!readPatternOk || qQueue.empty())
                {
                    continue;
                }

                std::unordered_set<ValueId, ValueIdHash> qValuesSet;
                std::unordered_map<OperationId, std::vector<uint32_t>, OperationIdHash> leafOperandIndicesByOp;
                std::vector<OperationId> leafOpsOrder;

                while (!qQueue.empty() && readPatternOk)
                {
                    const ValueId qv = qQueue.back();
                    qQueue.pop_back();
                    if (!qValuesSet.insert(qv).second)
                    {
                        continue;
                    }
                    if (graph.valueIsOutput(qv) || graph.valueIsInout(qv))
                    {
                        readPatternOk = false;
                        break;
                    }
                    const auto qvObj = graph.getValue(qv);
                    const std::vector<ValueUser> qvUsers(qvObj.users().begin(), qvObj.users().end());
                    for (const ValueUser &user : qvUsers)
                    {
                        if (icgOps.contains(user.operation))
                        {
                            continue;
                        }
                        const Operation uOp = graph.getOperation(user.operation);
                        if (is1BitPassthroughUseOf(graph, uOp, user.operandIndex))
                        {
                            icgOps.insert(user.operation);
                            qQueue.push_back(uOp.results()[0]);
                            continue;
                        }
                        const OpEventSpan span = extractOpEventSpan(uOp);
                        if (!span.valid || user.operandIndex < span.eventStart)
                        {
                            readPatternOk = false;
                            break;
                        }
                        const std::size_t evIdx = user.operandIndex - span.eventStart;
                        if (evIdx >= span.edges.size() || span.edges[evIdx] != "posedge")
                        {
                            readPatternOk = false;
                            break;
                        }
                        auto &vec = leafOperandIndicesByOp[user.operation];
                        if (vec.empty())
                        {
                            leafOpsOrder.push_back(user.operation);
                        }
                        vec.push_back(user.operandIndex);
                    }
                }
                if (!readPatternOk || leafOpsOrder.empty())
                {
                    continue;
                }

                // Verify multi-event consumers when D is not constant 1'b1.

                if (dConst != true)
                {
                    for (const OperationId uOpId : leafOpsOrder)
                    {
                        const Operation uOp = graph.getOperation(uOpId);
                        const OpEventSpan span = extractOpEventSpan(uOp);
                        if (span.edges.size() <= 1u)
                        {
                            continue;
                        }
                        const auto uOpnds = uOp.operands();
                        for (std::size_t j = 0; j < span.edges.size(); ++j)
                        {
                            const ValueId evVal = uOpnds[span.eventStart + j];
                            if (qValuesSet.contains(evVal) || unwrap1BitPassthrough(graph, evVal) == ckVal)
                            {
                                if (span.edges[j] != "posedge")
                                {
                                    readPatternOk = false;
                                    break;
                                }
                                continue;
                            }
                            if (span.edges[j] != "posedge" || graph.valueWidth(evVal) != 1)
                            {
                                readPatternOk = false;
                                break;
                            }
                            const ValueId rstCanon = unwrap1BitPassthrough(graph, evVal);
                            std::unordered_map<ValueId, std::optional<slang::SVInt>, ValueIdHash> memo;
                            std::unordered_set<ValueId, ValueIdHash> visiting;
                            const auto condAtRst = evalConstUnderVarOne(graph, uOpnds[0], rstCanon, memo, visiting);
                            if (condAtRst && *condAtRst == 0)
                            {
                                continue;
                            }
                            if (uOp.kind() != grhOp::registerWritePort && uOp.kind() != grhOp::registerWriteMaskPort)
                            {
                                readPatternOk = false;
                                break;
                            }
                            const auto regSym = getAttr<std::string>(uOp, "regSymbol");
                            if (!regSym || regWriteCount[*regSym] != 1u ||
                                (uOp.kind() == grhOp::registerWriteMaskPort &&
                                 !isConstAllOnes(graph, uOpnds[2], graph.valueWidth(uOpnds[1]))))
                            {
                                readPatternOk = false;
                                break;
                            }
                            if (!condAtRst)
                            {
                                readPatternOk = false;
                                break;
                            }
                            const auto nextAtRst =
                                evalConstUnderVarOne(graph, uOpnds[1], rstCanon, memo, visiting);
                            if (!nextAtRst)
                            {
                                readPatternOk = false;
                                break;
                            }
                        }
                        if (!readPatternOk)
                        {
                            break;
                        }
                    }
                }
                if (!readPatternOk)
                {
                    continue;
                }

                // Make sure dVal itself is not defined by an icgOp.
                if (const OperationId dDef = graph.valueDef(dVal); dDef.valid() && icgOps.contains(dDef))
                {
                    continue;
                }

                // Rewrite all leaf consumers!
                for (const OperationId uOpId : leafOpsOrder)
                {
                    const auto &qIndices = leafOperandIndicesByOp.at(uOpId);
                    for (const uint32_t opndIdx : qIndices)
                    {
                        graph.replaceOperand(uOpId, opndIdx, ckVal);
                    }

                    // Deduplicate event operands if (ckVal, "posedge") now repeats.
                    Operation uOp = graph.getOperation(uOpId);
                    OpEventSpan span = extractOpEventSpan(uOp);
                    if (span.valid && span.edges.size() > 1u)
                    {
                        std::vector<std::size_t> eraseOffsets;
                        for (std::size_t j = 0; j < span.edges.size(); ++j)
                        {
                            const ValueId vj = uOp.operands()[span.eventStart + j];
                            bool dup = false;
                            for (std::size_t k = 0; k < j; ++k)
                            {
                                if (uOp.operands()[span.eventStart + k] == vj && span.edges[k] == span.edges[j])
                                {
                                    dup = true;
                                    break;
                                }
                            }
                            if (dup)
                            {
                                eraseOffsets.push_back(j);
                            }
                        }
                        if (!eraseOffsets.empty())
                        {
                            for (auto it = eraseOffsets.rbegin(); it != eraseOffsets.rend(); ++it)
                            {
                                graph.eraseOperand(uOpId, span.eventStart + *it);
                                span.edges.erase(span.edges.begin() + static_cast<std::ptrdiff_t>(*it));
                            }
                            graph.setAttr(uOpId, "eventEdge", span.edges);
                            uOp = graph.getOperation(uOpId);
                            span = extractOpEventSpan(uOp);
                        }
                    }

                    if (dConst != true)
                    {
                        std::vector<ValueId> otherEvents;
                        for (std::size_t j = 0; j < span.edges.size(); ++j)
                        {
                            const ValueId evVal = uOp.operands()[span.eventStart + j];
                            if (evVal != ckVal && unwrap1BitPassthrough(graph, evVal) != ckVal)
                            {
                                if (std::find(otherEvents.begin(), otherEvents.end(), evVal) == otherEvents.end())
                                {
                                    otherEvents.push_back(evVal);
                                }
                            }
                        }

                        ValueId allowVal = ValueId::invalid();
                        if (dConst == false)
                        {
                            if (otherEvents.empty())
                            {
                                allowVal = wInputs[1]; // constant 0
                            }
                            else
                            {
                                allowVal = otherEvents[0];
                                for (std::size_t k = 1; k < otherEvents.size(); ++k)
                                    allowVal = createGuard(graph, grhOp::bitOr, {allowVal, otherEvents[k]});
                            }
                        }
                        else
                        {
                            allowVal = dVal;
                            for (const ValueId rstVal : otherEvents)
                            {
                                allowVal = createGuard(graph, grhOp::bitOr, {allowVal, rstVal});
                            }
                        }

                        const ValueId oldCond = uOp.operands()[0];
                        const std::optional<bool> oldCondConst = parseConst1Bit(graph, oldCond);
                        if (oldCondConst == false)
                        {
                            // Remains disabled.
                        }
                        else if (oldCondConst == true && graph.valueWidth(oldCond) == 1)
                        {
                            graph.replaceOperand(uOpId, 0u, allowVal);
                        }
                        else if (graph.valueWidth(oldCond) == 1 &&
                                 same1BitValueOrConst(graph, oldCond, allowVal))
                        {
                            // Already guarded by allowVal.
                        }
                        else
                        {
                            ValueId cond1Bit = oldCond;
                            if (graph.valueWidth(cond1Bit) > 1)
                            {
                                cond1Bit = createGuard(graph, grhOp::reduceOr, {cond1Bit});
                            }
                            const ValueId newCond = createGuard(graph, grhOp::bitAnd, {cond1Bit, allowVal});
                            graph.replaceOperand(uOpId, 0u, newCond);
                        }
                    }
                    ++totalRewrittenSinks;
                }

                // Erase wOp immediately so its operands (!CK, etc.) and latch become dead, then queue ICG ops.
                graph.eraseOp(wOpId);
                for (const ValueId inV : wInputs)
                {
                    if (const OperationId inDef = graph.valueDef(inV); inDef.valid())
                    {
                        deadSeedOps.push_back(inDef);
                    }
                }
                for (const OperationId icgOp : icgOps)
                {
                    if (icgOp != wOpId && icgOp != lg.declOp)
                    {
                        deadSeedOps.push_back(icgOp);
                    }
                }
                // Queue latch declaration last after its read ports are erased.
                deadSeedOps.push_back(lg.declOp);

                ++graphFolded;
                ++totalFoldedLatches;
                result.changed = true;
            }

            if (graphFolded > 0)
            {
                ++totalGraphsTouched;
                // Worklist cleanup of dead ICG / !CK / Q ops and unused internal values.
                std::unordered_set<OperationId, OperationIdHash> erasedOps;
                std::vector<OperationId> worklist(deadSeedOps.rbegin(), deadSeedOps.rend());
                std::vector<OperationId> deferredLatchDecls;

                while (!worklist.empty())
                {
                    const OperationId candId = worklist.back();
                    worklist.pop_back();
                    if (!candId.valid() || erasedOps.contains(candId))
                    {
                        continue;
                    }
                    const Operation candOp = graph.getOperation(candId);
                    const OperationKind k = candOp.kind();
                    if (k == grhOp::latch)
                    {
                        deferredLatchDecls.push_back(candId);
                        continue;
                    }
                    if (k != grhOp::latchReadPort && !isPureDeadErasableCombOp(k))
                    {
                        continue;
                    }
                    bool allResultsDead = true;
                    std::vector<ValueId> results(candOp.results().begin(), candOp.results().end());
                    for (const ValueId rv : results)
                    {
                        if (!rv.valid() || graph.valueIsOutput(rv) || graph.valueIsInout(rv) ||
                            !graph.getValue(rv).users().empty())
                        {
                            allResultsDead = false;
                            break;
                        }
                    }
                    if (!allResultsDead)
                    {
                        continue;
                    }
                    std::vector<ValueId> inputs(candOp.operands().begin(), candOp.operands().end());
                    if (graph.eraseOp(candId))
                    {
                        erasedOps.insert(candId);
                        for (const ValueId rv : results)
                        {
                            const auto vSym = graph.valueSymbol(rv);
                            if (vSym.valid())
                            {
                                graph.removeDeclaredSymbol(vSym);
                            }
                            graph.eraseValue(rv);
                        }
                        for (const ValueId iv : inputs)
                        {
                            if (const OperationId iDef = graph.valueDef(iv); iDef.valid() && !erasedOps.contains(iDef))
                            {
                                worklist.push_back(iDef);
                            }
                        }
                    }
                }

                // Erase folded latch declarations once no remaining read/write port references them.
                std::unordered_set<std::string> liveLatchSyms;
                for (const OperationId opId : graph.operations())
                {
                    if (!opId.valid())
                    {
                        continue;
                    }
                    const OperationKind k = graph.opKind(opId);
                    if (k == grhOp::latchReadPort || k == grhOp::latchWritePort)
                    {
                        if (const auto sym = getAttr<std::string>(graph.getOperation(opId), "latchSymbol"))
                        {
                            liveLatchSyms.insert(*sym);
                        }
                    }
                }
                for (const OperationId declId : deferredLatchDecls)
                {
                    if (!declId.valid() || erasedOps.contains(declId))
                    {
                        continue;
                    }
                    const Operation declOp = graph.getOperation(declId);
                    const std::string symText(declOp.symbolText());
                    if (liveLatchSyms.contains(symText))
                    {
                        continue;
                    }
                    const auto opSym = declOp.symbol();
                    if (graph.eraseOp(declId))
                    {
                        erasedOps.insert(declId);
                        if (opSym.valid())
                        {
                            graph.removeDeclaredSymbol(opSym);
                        }
                    }
                }
            }
        }

        if (totalFoldedLatches > 0)
        {
            info("clock-gate-fold: folded_latches=" + std::to_string(totalFoldedLatches) +
                 " rewritten_sinks=" + std::to_string(totalRewrittenSinks) +
                 " graphs=" + std::to_string(totalGraphsTouched));
        }
        return result;
    }

} // namespace wolvrix::lib::transform
