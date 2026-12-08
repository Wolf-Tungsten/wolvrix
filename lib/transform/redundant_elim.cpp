#include "transform/redundant_elim.hpp"

#include "core/grh.hpp"

#include <algorithm>
#include <array>
#include <functional>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <variant>
#include <vector>

namespace wolvrix::lib::transform
{

    namespace
    {
        std::size_t hashCombine(std::size_t seed, std::size_t value)
        {
            return seed ^ (value + 0x9e3779b97f4a7c15ULL + (seed << 6) + (seed >> 2));
        }

        std::size_t hashAttributeValue(const wolvrix::lib::grh::AttributeValue &value)
        {
            const std::size_t typeTag = value.index();
            const std::size_t payload = std::visit(
                [](const auto &val) -> std::size_t
                {
                    using T = std::decay_t<decltype(val)>;
                    if constexpr (std::is_same_v<T, bool>)
                    {
                        return std::hash<bool>{}(val);
                    }
                    else if constexpr (std::is_same_v<T, int64_t>)
                    {
                        return std::hash<int64_t>{}(val);
                    }
                    else if constexpr (std::is_same_v<T, double>)
                    {
                        return std::hash<double>{}(val);
                    }
                    else if constexpr (std::is_same_v<T, std::string>)
                    {
                        return std::hash<std::string>{}(val);
                    }
                    else if constexpr (std::is_same_v<T, std::vector<bool>>)
                    {
                        std::size_t seed = 0;
                        for (const bool bit : val)
                        {
                            seed = hashCombine(seed, std::hash<bool>{}(bit));
                        }
                        return seed;
                    }
                    else if constexpr (std::is_same_v<T, std::vector<int64_t>>)
                    {
                        std::size_t seed = 0;
                        for (const int64_t item : val)
                        {
                            seed = hashCombine(seed, std::hash<int64_t>{}(item));
                        }
                        return seed;
                    }
                    else if constexpr (std::is_same_v<T, std::vector<double>>)
                    {
                        std::size_t seed = 0;
                        for (const double item : val)
                        {
                            seed = hashCombine(seed, std::hash<double>{}(item));
                        }
                        return seed;
                    }
                    else if constexpr (std::is_same_v<T, std::vector<std::string>>)
                    {
                        std::size_t seed = 0;
                        for (const auto &item : val)
                        {
                            seed = hashCombine(seed, std::hash<std::string>{}(item));
                        }
                        return seed;
                    }
                    else
                    {
                        return 0U;
                    }
                },
                value);
            return hashCombine(typeTag, payload);
        }

        struct OpSignature
        {
            wolvrix::lib::grh::OperationKind kind = wolvrix::lib::grh::OperationKind::kConstant;
            std::vector<wolvrix::lib::grh::ValueId> operands;
            std::vector<wolvrix::lib::grh::AttrKV> attrs;
            int32_t width = 0;
            bool isSigned = false;

            bool operator==(const OpSignature &other) const
            {
                if (kind != other.kind || width != other.width || isSigned != other.isSigned)
                {
                    return false;
                }
                if (operands != other.operands)
                {
                    return false;
                }
                if (attrs.size() != other.attrs.size())
                {
                    return false;
                }
                for (std::size_t i = 0; i < attrs.size(); ++i)
                {
                    if (attrs[i].key != other.attrs[i].key || attrs[i].value != other.attrs[i].value)
                    {
                        return false;
                    }
                }
                return true;
            }
        };

        struct OpSignatureHash
        {
            std::size_t operator()(const OpSignature &sig) const
            {
                std::size_t seed = static_cast<std::size_t>(sig.kind);
                seed = hashCombine(seed, std::hash<int32_t>{}(sig.width));
                seed = hashCombine(seed, std::hash<bool>{}(sig.isSigned));
                seed = hashCombine(seed, std::hash<std::size_t>{}(sig.operands.size()));
                for (const auto &operand : sig.operands)
                {
                    seed = hashCombine(seed, wolvrix::lib::grh::ValueIdHash{}(operand));
                }
                seed = hashCombine(seed, std::hash<std::size_t>{}(sig.attrs.size()));
                for (const auto &attr : sig.attrs)
                {
                    seed = hashCombine(seed, std::hash<std::string>{}(attr.key));
                    seed = hashCombine(seed, hashAttributeValue(attr.value));
                }
                return seed;
            }
        };

        bool isOutputPortValue(const wolvrix::lib::grh::Graph &graph, wolvrix::lib::grh::ValueId valId)
        {
            return graph.valueIsOutput(valId) && !graph.valueIsInput(valId) && !graph.valueIsInout(valId);
        }

        bool hasOtherUsers(const wolvrix::lib::grh::Graph &graph, wolvrix::lib::grh::ValueId valId)
        {
            return !graph.valueUsers(valId).empty();
        }

        bool isTemporarySymbol(const wolvrix::lib::grh::Graph &graph, wolvrix::lib::grh::ValueId valId)
        {
            if (graph.valueIsInput(valId) || graph.valueIsOutput(valId) || graph.valueIsInout(valId))
            {
                return false;
            }
            const auto sym = graph.valueSymbol(valId);
            if (graph.isDeclaredSymbol(sym))
            {
                return false;
            }
            const std::string_view name = sym.valid() ? graph.symbolText(sym) : std::string_view{};
            return name.rfind("_val_", 0) == 0;
        }

        bool isSideEffectFreeOp(wolvrix::lib::grh::OperationKind kind)
        {
            switch (kind)
            {
            case wolvrix::lib::grh::OperationKind::kMemory:
            case wolvrix::lib::grh::OperationKind::kMemoryReadPort:
            case wolvrix::lib::grh::OperationKind::kMemoryWritePort:
            case wolvrix::lib::grh::OperationKind::kMemoryFillPort:
            case wolvrix::lib::grh::OperationKind::kRegister:
            case wolvrix::lib::grh::OperationKind::kRegisterReadPort:
            case wolvrix::lib::grh::OperationKind::kRegisterWritePort:
            case wolvrix::lib::grh::OperationKind::kLatch:
            case wolvrix::lib::grh::OperationKind::kLatchReadPort:
            case wolvrix::lib::grh::OperationKind::kLatchWritePort:
            case wolvrix::lib::grh::OperationKind::kInstance:
            case wolvrix::lib::grh::OperationKind::kBlackbox:
            case wolvrix::lib::grh::OperationKind::kSystemFunction:
            case wolvrix::lib::grh::OperationKind::kSystemTask:
            case wolvrix::lib::grh::OperationKind::kDpicImport:
            case wolvrix::lib::grh::OperationKind::kDpicCall:
                return false;
            default:
                return true;
            }
        }

        bool isCseCandidate(const wolvrix::lib::grh::Graph &graph,
                            wolvrix::lib::grh::OperationId opId)
        {
            if (!isSideEffectFreeOp(graph.opKind(opId)))
            {
                return false;
            }
            const auto results = graph.opResults(opId);
            if (results.size() != 1)
            {
                return false;
            }
            const wolvrix::lib::grh::ValueId resultId = results[0];
            if (!resultId.valid() || !isTemporarySymbol(graph, resultId))
            {
                return false;
            }
            for (const auto operandId : graph.opOperands(opId))
            {
                if (!operandId.valid())
                {
                    return false;
                }
            }
            return true;
        }

        OpSignature makeSignature(const wolvrix::lib::grh::Graph &graph,
                                  wolvrix::lib::grh::OperationId opId)
        {
            OpSignature sig;
            sig.kind = graph.opKind(opId);
            const auto operands = graph.opOperands(opId);
            sig.operands.assign(operands.begin(), operands.end());
            const auto rawAttrs = graph.opAttrs(opId);
            if (!rawAttrs.empty())
            {
                sig.attrs.assign(rawAttrs.begin(), rawAttrs.end());
                if (sig.attrs.size() > 1)
                {
                    std::stable_sort(sig.attrs.begin(), sig.attrs.end(),
                                     [](const wolvrix::lib::grh::AttrKV &lhs, const wolvrix::lib::grh::AttrKV &rhs)
                                     { return lhs.key < rhs.key; });
                }
            }
            const wolvrix::lib::grh::ValueId resultId = graph.opResults(opId)[0];
            sig.width = graph.valueWidth(resultId);
            sig.isSigned = graph.valueSigned(resultId);
            return sig;
        }

        bool isSingleUser(const wolvrix::lib::grh::Graph &graph,
                          wolvrix::lib::grh::ValueId valId,
                          wolvrix::lib::grh::OperationId user)
        {
            std::size_t count = 0;
            for (const auto &use : graph.valueUsers(valId))
            {
                if (use.operation == user)
                {
                    ++count;
                }
                else
                {
                    return false;
                }
            }
            return count > 0;
        }

        bool isLogicNotOf(const wolvrix::lib::grh::Graph &graph,
                          wolvrix::lib::grh::ValueId maybeNot,
                          wolvrix::lib::grh::ValueId operand)
        {
            if (!maybeNot.valid() || !operand.valid())
            {
                return false;
            }
            const wolvrix::lib::grh::OperationId defOpId = graph.valueDef(maybeNot);
            if (!defOpId.valid())
            {
                return false;
            }
            const auto defKind = graph.opKind(defOpId);
            if (defKind != wolvrix::lib::grh::OperationKind::kLogicNot &&
                defKind != wolvrix::lib::grh::OperationKind::kNot)
            {
                return false;
            }
            const auto ops = graph.opOperands(defOpId);
            return !ops.empty() && ops.front() == operand;
        }

        std::optional<int64_t> getIntAttr(const wolvrix::lib::grh::Graph &graph,
                                          wolvrix::lib::grh::OperationId opId,
                                          std::string_view key)
        {
            const auto *attr = graph.opAttr(opId, key);
            if (!attr)
            {
                return std::nullopt;
            }
            if (const auto *value = std::get_if<int64_t>(attr))
            {
                return *value;
            }
            return std::nullopt;
        }

        bool isGraphAcyclic(const wolvrix::lib::grh::Graph &graph)
        {
            const auto values = graph.values();
            if (values.empty())
            {
                return true;
            }
            std::size_t maxVal = 1;
            for (const auto v : values)
            {
                if (v.valid() && static_cast<std::size_t>(v.index) + 1 > maxVal)
                {
                    maxVal = static_cast<std::size_t>(v.index) + 1;
                }
            }
            std::vector<uint8_t> alive(maxVal, 0);
            std::size_t liveCount = 0;
            for (const auto v : values)
            {
                if (v.valid() && !alive[v.index])
                {
                    alive[v.index] = 1;
                    ++liveCount;
                }
            }
            std::vector<uint32_t> outDeg(maxVal, 0);
            std::vector<uint32_t> inDeg(maxVal, 0);
            std::size_t totalEdges = 0;
            const auto ops = graph.operations();
            for (const auto opId : ops)
            {
                const auto operands = graph.opOperands(opId);
                const auto results = graph.opResults(opId);
                if (operands.empty() || results.empty())
                {
                    continue;
                }
                const uint32_t rCount = static_cast<uint32_t>(results.size());
                const uint32_t oCount = static_cast<uint32_t>(operands.size());
                for (const auto operand : operands)
                {
                    if (operand.valid()) outDeg[operand.index] += rCount;
                }
                for (const auto res : results)
                {
                    if (res.valid()) inDeg[res.index] += oCount;
                }
                totalEdges += static_cast<std::size_t>(oCount) * static_cast<std::size_t>(rCount);
            }
            std::vector<std::size_t> head(maxVal + 1, 0);
            for (std::size_t i = 0; i < maxVal; ++i)
            {
                head[i + 1] = head[i] + outDeg[i];
            }
            std::vector<uint32_t> edges(totalEdges);
            std::vector<std::size_t> cur(head.begin(), head.begin() + maxVal);
            for (const auto opId : ops)
            {
                const auto operands = graph.opOperands(opId);
                const auto results = graph.opResults(opId);
                if (operands.empty() || results.empty())
                {
                    continue;
                }
                for (const auto operand : operands)
                {
                    if (!operand.valid()) continue;
                    std::size_t &pos = cur[operand.index];
                    for (const auto res : results)
                    {
                        edges[pos++] = res.valid() ? res.index : 0u;
                    }
                }
            }
            std::vector<uint32_t> queue;
            queue.reserve(liveCount);
            for (const auto v : values)
            {
                if (v.valid() && alive[v.index] && inDeg[v.index] == 0)
                {
                    queue.push_back(v.index);
                }
            }
            for (std::size_t q = 0; q < queue.size(); ++q)
            {
                const uint32_t u = queue[q];
                for (std::size_t e = head[u]; e < head[u + 1]; ++e)
                {
                    const uint32_t w = edges[e];
                    if (w != 0 && --inDeg[w] == 0 && alive[w])
                    {
                        queue.push_back(w);
                    }
                }
            }
            return queue.size() == liveCount;
        }

        bool dependsTransitivelyOn(const wolvrix::lib::grh::Graph &graph,
                                   wolvrix::lib::grh::ValueId valueId,
                                   wolvrix::lib::grh::ValueId targetId)
        {
            if (!valueId.valid() || !targetId.valid())
            {
                return false;
            }
            std::vector<wolvrix::lib::grh::ValueId> stack{valueId};
            std::unordered_set<wolvrix::lib::grh::ValueId, wolvrix::lib::grh::ValueIdHash> visited;
            while (!stack.empty())
            {
                const wolvrix::lib::grh::ValueId current = stack.back();
                stack.pop_back();
                if (!current.valid())
                {
                    continue;
                }
                if (current == targetId)
                {
                    return true;
                }
                if (!visited.insert(current).second)
                {
                    continue;
                }
                const wolvrix::lib::grh::OperationId defOpId = graph.valueDef(current);
                if (!defOpId.valid())
                {
                    continue;
                }
                for (const auto operandId : graph.opOperands(defOpId))
                {
                    if (operandId.valid())
                    {
                        stack.push_back(operandId);
                    }
                }
            }
            return false;
        }

        std::string makeInlineConstName(const wolvrix::lib::grh::Graph &graph,
                                        std::string_view kind,
                                        std::string_view baseName,
                                        uint32_t &counter)
        {
            (void)baseName;
            std::string base = wolvrix::lib::grh::Graph::makeInternalBase(kind);
            for (;;)
            {
                std::string candidate = base + "_" + std::to_string(counter++);
                if (!graph.findOperation(candidate).valid() &&
                    !graph.findValue(candidate).valid())
                {
                    return candidate;
                }
            }
        }

        wolvrix::lib::grh::ValueId createInlineConst(wolvrix::lib::grh::Graph &graph,
                                           std::string_view baseName,
                                           int32_t width,
                                           bool isSigned,
                                           std::string_view literal,
                                           uint32_t &counter)
        {
            std::string base;
            if (!baseName.empty())
            {
                base = std::string(baseName);
            }
            const std::string valueName = makeInlineConstName(graph, "val", base, counter);
            const std::string opName = makeInlineConstName(graph, "op", base, counter);
            const wolvrix::lib::grh::SymbolId valueSym = graph.internSymbol(valueName);
            const wolvrix::lib::grh::SymbolId opSym = graph.internSymbol(opName);
            const wolvrix::lib::grh::ValueId val =
                graph.createValue(valueSym, width, isSigned, wolvrix::lib::grh::ValueType::Logic);
            const wolvrix::lib::grh::OperationId op =
                graph.createOperation(wolvrix::lib::grh::OperationKind::kConstant, opSym);
            graph.addResult(op, val);
            graph.setAttr(op, "constValue", std::string(literal));
            const wolvrix::lib::grh::SrcLoc genLoc = makeTransformSrcLoc("redundant-elim", "inline_const");
            graph.setValueSrcLoc(val, genLoc);
            graph.setOpSrcLoc(op, genLoc);
            return val;
        }

        void replaceUsers(wolvrix::lib::grh::Graph &graph,
                          wolvrix::lib::grh::ValueId from,
                          wolvrix::lib::grh::ValueId to,
                          const std::function<void(std::string)> &onError)
        {
            try
            {
                graph.replaceAllUses(from, to);
            }
            catch (const std::exception &ex)
            {
                onError(std::string("Failed to replace operands: ") + ex.what());
                return;
            }

            if (!graph.valueIsOutput(from))
            {
                return;
            }
            std::vector<std::string> outputPortsToUpdate;
            for (const auto &port : graph.outputPorts())
            {
                if (port.value == from)
                {
                    outputPortsToUpdate.push_back(port.name);
                }
            }
            for (const auto &portName : outputPortsToUpdate)
            {
                try
                {
                    graph.bindOutputPort(portName, to);
                }
                catch (const std::exception &ex)
                {
                    onError(std::string("Failed to rebind output port: ") + ex.what());
                }
            }
        }

    } // namespace

    RedundantElimPass::RedundantElimPass()
        : Pass("redundant-elim", "redundant-elim",
               "Inline trivial assigns and eliminate redundant temps")
    {
    }

    PassResult RedundantElimPass::run()
    {
        PassResult result;
        bool anyChanged = false;
        const std::size_t graphCount = design().graphs().size();
        logDebug("begin graphs=" + std::to_string(graphCount));
        std::size_t changedGraphs = 0;
        std::size_t opsRemoved = 0;
        std::size_t valuesRemoved = 0;

        for (const auto &entry : design().graphs())
        {
            wolvrix::lib::grh::Graph &graph = *entry.second;
            bool graphChanged = false;
            uint32_t inlineConstCounter = 0;
            auto eraseOp = [&](auto opId, auto... args) -> bool {
                if (graph.eraseOp(opId, args...))
                {
                    ++opsRemoved;
                    return true;
                }
                return false;
            };

            const bool graphIsAcyclic = isGraphAcyclic(graph);
            std::vector<wolvrix::lib::grh::OperationId> ops(graph.operations().begin(),
                                                  graph.operations().end());
            for (const auto opId : ops)
            {
                const auto kind = graph.opKind(opId);
                if (kind != wolvrix::lib::grh::OperationKind::kAssign &&
                    kind != wolvrix::lib::grh::OperationKind::kConcat &&
                    kind != wolvrix::lib::grh::OperationKind::kSliceStatic &&
                    kind != wolvrix::lib::grh::OperationKind::kLogicOr &&
                    kind != wolvrix::lib::grh::OperationKind::kNot)
                {
                    continue;
                }
                const auto operands = graph.opOperands(opId);
                const auto results = graph.opResults(opId);

                if (kind == wolvrix::lib::grh::OperationKind::kAssign &&
                    operands.size() == 1 && results.size() == 1)
                {
                    const wolvrix::lib::grh::ValueId srcId = operands[0];
                    const wolvrix::lib::grh::ValueId dstId = results[0];
                    if (!srcId.valid() || !dstId.valid())
                    {
                        continue;
                    }

                    if (isOutputPortValue(graph, dstId) && !hasOtherUsers(graph, dstId))
                    {
                        const wolvrix::lib::grh::OperationId constOpId = graph.valueDef(srcId);
                        if (constOpId.valid() &&
                            graph.opKind(constOpId) == wolvrix::lib::grh::OperationKind::kConstant &&
                            graph.opResults(constOpId).size() == 1)
                        {
                            const auto *constLiteral = graph.opAttr(constOpId, "constValue");
                            const auto *literalText = constLiteral ? std::get_if<std::string>(constLiteral) : nullptr;
                            if (!literalText)
                            {
                                continue;
                            }
                            const std::string literalCopy = *literalText;
                            const bool singleSrcUser = isSingleUser(graph, srcId, opId) && !graph.valueIsOutput(srcId);
                            if (!eraseOp(opId))
                            {
                                continue;
                            }
                            if (singleSrcUser)
                            {
                                try
                                {
                                    graph.replaceResult(constOpId, 0, dstId);
                                    graphChanged = true;
                                    continue;
                                }
                                catch (const std::exception &)
                                {
                                    // Fall through to clone path.
                                }
                            }

                            const auto dstSym = graph.valueSymbol(dstId);
                            const std::string_view dstSymText = dstSym.valid() ? graph.symbolText(dstSym) : std::string_view{};
                            const std::string opName =
                                makeInlineConstName(graph, "op", dstSymText, inlineConstCounter);
                            wolvrix::lib::grh::SymbolId opSym = graph.internSymbol(opName);
                            wolvrix::lib::grh::OperationId newConst =
                                graph.createOperation(wolvrix::lib::grh::OperationKind::kConstant,
                                                      opSym);
                            graph.addResult(newConst, dstId);
                            graph.setAttr(newConst, "constValue", literalCopy);
                            graph.setOpSrcLoc(newConst,
                                              makeTransformSrcLoc("redundant-elim", "clone_const"));
                            graphChanged = true;
                            continue;
                        }
                    }
                }

                if (kind == wolvrix::lib::grh::OperationKind::kConcat &&
                    operands.size() == 1 && results.size() == 1)
                {
                    const wolvrix::lib::grh::ValueId operandId = operands[0];
                    const wolvrix::lib::grh::ValueId resultId = results[0];
                    if (!operandId.valid() || !resultId.valid() || !isTemporarySymbol(graph, resultId))
                    {
                        continue;
                    }
                    if (graph.valueWidth(operandId) != graph.valueWidth(resultId) ||
                        graph.valueSigned(operandId) != graph.valueSigned(resultId))
                    {
                        continue;
                    }
                    auto onError = [&](const std::string &msg)
                    { this->error(graph, graph.getOperation(opId), msg); };
                    replaceUsers(graph, resultId, operandId, onError);
                    if (eraseOp(opId))
                    {
                        graphChanged = true;
                    }
                    continue;
                }

                if (kind == wolvrix::lib::grh::OperationKind::kConcat &&
                    operands.size() >= 2 && results.size() == 1)
                {
                    const wolvrix::lib::grh::ValueId resultId = results[0];
                    if (!resultId.valid())
                    {
                        continue;
                    }

                    std::vector<wolvrix::lib::grh::ValueId> flattenedOperands;
                    flattenedOperands.reserve(operands.size());
                    bool changed = false;
                    bool failed = false;
                    int64_t flattenedWidth = 0;

                    for (const auto operandId : operands)
                    {
                        if (!operandId.valid())
                        {
                            failed = true;
                            break;
                        }
                        const int32_t operandWidth = graph.valueWidth(operandId);
                        const wolvrix::lib::grh::OperationId operandDefId = graph.valueDef(operandId);
                        if (!operandDefId.valid() ||
                            graph.opKind(operandDefId) != wolvrix::lib::grh::OperationKind::kConcat ||
                            !isTemporarySymbol(graph, operandId) ||
                            !isSingleUser(graph, operandId, opId))
                        {
                            flattenedOperands.push_back(operandId);
                            flattenedWidth += operandWidth;
                            continue;
                        }

                        const auto innerOperands = graph.opOperands(operandDefId);
                        if (innerOperands.empty())
                        {
                            flattenedOperands.push_back(operandId);
                            flattenedWidth += operandWidth;
                            continue;
                        }

                        int64_t innerWidth = 0;
                        bool canFlatten = true;
                        for (const auto innerOperandId : innerOperands)
                        {
                            if (!innerOperandId.valid() ||
                                (!graphIsAcyclic && dependsTransitivelyOn(graph, innerOperandId, resultId)))
                            {
                                canFlatten = false;
                                break;
                            }
                            const int64_t width = graph.valueWidth(innerOperandId);
                            if (width <= 0)
                            {
                                canFlatten = false;
                                break;
                            }
                            innerWidth += width;
                        }
                        if (!canFlatten || innerWidth != operandWidth)
                        {
                            flattenedOperands.push_back(operandId);
                            flattenedWidth += operandWidth;
                            continue;
                        }

                        flattenedOperands.insert(flattenedOperands.end(),
                                                 innerOperands.begin(),
                                                 innerOperands.end());
                        flattenedWidth += innerWidth;
                        changed = true;
                    }

                    if (failed)
                    {
                        continue;
                    }

                    if (flattenedWidth != graph.valueWidth(resultId) ||
                        graph.valueType(resultId) != wolvrix::lib::grh::ValueType::Logic)
                    {
                        continue;
                    }

                    struct SliceRange
                    {
                        wolvrix::lib::grh::ValueId source;
                        int64_t low;
                        int64_t high;
                    };
                    auto sliceRange = [&](wolvrix::lib::grh::ValueId id)
                        -> std::optional<SliceRange> {
                        const auto defId = graph.valueDef(id);
                        if (!defId.valid() ||
                            graph.valueType(id) != wolvrix::lib::grh::ValueType::Logic ||
                            graph.opKind(defId) != wolvrix::lib::grh::OperationKind::kSliceStatic)
                        {
                            return std::nullopt;
                        }
                        const auto defOperands = graph.opOperands(defId);
                        const auto defResults = graph.opResults(defId);
                        if (defOperands.size() != 1 || defResults.size() != 1 ||
                            defResults[0] != id || !defOperands[0].valid())
                        {
                            return std::nullopt;
                        }
                        const auto low = getIntAttr(graph, defId, "sliceStart");
                        const auto high = getIntAttr(graph, defId, "sliceEnd");
                        const auto srcId = defOperands[0];
                        if (!low || !high || *low < 0 || *high < *low ||
                            *high >= graph.valueWidth(srcId) || *high - *low + 1 != graph.valueWidth(id) ||
                            graph.valueType(srcId) != wolvrix::lib::grh::ValueType::Logic)
                        {
                            return std::nullopt;
                        }
                        return SliceRange{srcId, *low, *high};
                    };
                    std::vector<wolvrix::lib::grh::ValueId> mergedOperands;
                    mergedOperands.reserve(flattenedOperands.size());
                    for (std::size_t i = 0; i < flattenedOperands.size();)
                    {
                        auto range = sliceRange(flattenedOperands[i]);
                        std::size_t end = i + 1;
                        if (range)
                        {
                            while (end < flattenedOperands.size())
                            {
                                const auto next = sliceRange(flattenedOperands[end]);
                                if (!next || next->source != range->source ||
                                    next->high + 1 != range->low)
                                {
                                    break;
                                }
                                range->low = next->low;
                                ++end;
                            }
                        }
                        if (end == i + 1 ||
                            (!graphIsAcyclic && dependsTransitivelyOn(graph, range->source, resultId)))
                        {
                            mergedOperands.push_back(flattenedOperands[i++]);
                            continue;
                        }
                        auto merged = range->source;
                        if (range->low != 0 || range->high + 1 != graph.valueWidth(range->source))
                        {
                            merged = graph.createValue(static_cast<int32_t>(range->high - range->low + 1),
                                                       false);
                            const auto slice = graph.createOperation(wolvrix::lib::grh::OperationKind::kSliceStatic);
                            graph.addOperand(slice, range->source);
                            graph.addResult(slice, merged);
                            graph.setAttr(slice, "sliceStart", range->low);
                            graph.setAttr(slice, "sliceEnd", range->high);
                            const auto loc = makeTransformSrcLoc("redundant-elim", "concat_slices");
                            graph.setOpSrcLoc(slice, loc);
                            graph.setValueSrcLoc(merged, loc);
                        }
                        mergedOperands.push_back(merged);
                        changed = true;
                        i = end;
                    }
                    if (!changed)
                    {
                        continue;
                    }

                    try
                    {
                        graph.setOperands(opId, mergedOperands);
                        graphChanged = true;
                    }
                    catch (const std::exception &ex)
                    {
                        this->error(graph, graph.getOperation(opId),
                                    std::string("Failed to simplify concat operands: ") + ex.what());
                    }
                    continue;
                }

                if (kind == wolvrix::lib::grh::OperationKind::kSliceStatic &&
                    operands.size() == 1 && results.size() == 1)
                {
                    const wolvrix::lib::grh::ValueId baseId = operands[0];
                    const wolvrix::lib::grh::ValueId resultId = results[0];
                    if (!baseId.valid() || !resultId.valid())
                    {
                        continue;
                    }
                    const auto sliceStart = getIntAttr(graph, opId, "sliceStart");
                    const auto sliceEnd = getIntAttr(graph, opId, "sliceEnd");
                    if (!sliceStart || !sliceEnd || *sliceStart < 0 || *sliceEnd < *sliceStart)
                    {
                        continue;
                    }
                    const int32_t baseWidth = graph.valueWidth(baseId);
                    const bool baseSigned = graph.valueSigned(baseId);
                    const int32_t resWidth = graph.valueWidth(resultId);
                    const bool resSigned = graph.valueSigned(resultId);

                    const bool isIdentitySlice =
                        *sliceStart == 0 &&
                        *sliceEnd + 1 == baseWidth &&
                        baseWidth == resWidth &&
                        baseSigned == resSigned;
                    if (isIdentitySlice &&
                        (graphIsAcyclic || !dependsTransitivelyOn(graph, baseId, resultId)) &&
                        (isTemporarySymbol(graph, resultId) || isOutputPortValue(graph, resultId)))
                    {
                        auto onError = [&](const std::string &msg)
                        { this->error(graph, graph.getOperation(opId), msg); };
                        replaceUsers(graph, resultId, baseId, onError);
                        if (eraseOp(opId))
                        {
                            graphChanged = true;
                        }
                        continue;
                    }

                    const wolvrix::lib::grh::OperationId baseDefId = graph.valueDef(baseId);
                    if (!baseDefId.valid())
                    {
                        continue;
                    }
                    const auto baseDefKind = graph.opKind(baseDefId);
                    const auto baseDefOperands = graph.opOperands(baseDefId);
                    if (baseDefKind == wolvrix::lib::grh::OperationKind::kSliceStatic &&
                        baseDefOperands.size() == 1)
                    {
                        const auto innerStart = getIntAttr(graph, baseDefId, "sliceStart");
                        const auto innerEnd = getIntAttr(graph, baseDefId, "sliceEnd");
                        if (innerStart && innerEnd && *innerStart >= 0 && *innerEnd >= *innerStart)
                        {
                            const int64_t combinedStart = *innerStart + *sliceStart;
                            const int64_t combinedEnd = *innerStart + *sliceEnd;
                            if (combinedEnd <= *innerEnd)
                            {
                                const wolvrix::lib::grh::ValueId innerBaseId = baseDefOperands[0];
                                if (innerBaseId.valid() &&
                                    (graphIsAcyclic || !dependsTransitivelyOn(graph, innerBaseId, resultId)))
                                {
                                    try
                                    {
                                        graph.replaceOperand(opId, 0, innerBaseId);
                                        graph.setAttr(opId, "sliceStart", combinedStart);
                                        graph.setAttr(opId, "sliceEnd", combinedEnd);
                                        graphChanged = true;
                                        continue;
                                    }
                                    catch (const std::exception &ex)
                                    {
                                        this->error(graph, graph.getOperation(opId),
                                                    std::string("Failed to combine nested slice: ") + ex.what());
                                    }
                                }
                            }
                        }
                    }
                    if (baseDefKind != wolvrix::lib::grh::OperationKind::kConcat)
                    {
                        continue;
                    }
                    if (baseDefOperands.empty())
                    {
                        continue;
                    }

                    int64_t totalWidth = 0;
                    std::vector<int64_t> operandWidths;
                    operandWidths.reserve(baseDefOperands.size());
                    bool widthsOk = true;
                    for (const auto operandId : baseDefOperands)
                    {
                        if (!operandId.valid())
                        {
                            widthsOk = false;
                            break;
                        }
                        const int64_t width = graph.valueWidth(operandId);
                        if (width <= 0)
                        {
                            widthsOk = false;
                            break;
                        }
                        operandWidths.push_back(width);
                        totalWidth += width;
                    }
                    if (!widthsOk || totalWidth <= 0 || totalWidth != baseWidth || *sliceEnd >= totalWidth)
                    {
                        continue;
                    }

                    int64_t cursor = totalWidth;
                    for (std::size_t i = 0; i < baseDefOperands.size(); ++i)
                    {
                        const int64_t width = operandWidths[i];
                        const int64_t operandHigh = cursor - 1;
                        const int64_t operandLow = cursor - width;
                        cursor = operandLow;
                        if (*sliceStart < operandLow || *sliceEnd > operandHigh)
                        {
                            continue;
                        }

                        const wolvrix::lib::grh::ValueId selectedOperandId = baseDefOperands[i];
                        if (!selectedOperandId.valid() ||
                            (!graphIsAcyclic && dependsTransitivelyOn(graph, selectedOperandId, resultId)))
                        {
                            break;
                        }
                        const int32_t selWidth = graph.valueWidth(selectedOperandId);
                        const bool selSigned = graph.valueSigned(selectedOperandId);
                        const int64_t newLow = *sliceStart - operandLow;
                        const int64_t newHigh = *sliceEnd - operandLow;
                        const bool selectsWholeOperand =
                            newLow == 0 &&
                            newHigh + 1 == selWidth &&
                            selWidth == resWidth &&
                            selSigned == resSigned;

                        if (selectsWholeOperand &&
                            (isTemporarySymbol(graph, resultId) || isOutputPortValue(graph, resultId)))
                        {
                            auto onError = [&](const std::string &msg)
                            { this->error(graph, graph.getOperation(opId), msg); };
                            replaceUsers(graph, resultId, selectedOperandId, onError);
                            if (eraseOp(opId))
                            {
                                graphChanged = true;
                            }
                            break;
                        }

                        try
                        {
                            bool changed = false;
                            if (selectedOperandId != baseId)
                            {
                                graph.replaceOperand(opId, 0, selectedOperandId);
                                changed = true;
                            }
                            if (newLow != *sliceStart)
                            {
                                graph.setAttr(opId, "sliceStart", newLow);
                                changed = true;
                            }
                            if (newHigh != *sliceEnd)
                            {
                                graph.setAttr(opId, "sliceEnd", newHigh);
                                changed = true;
                            }
                            if (changed)
                            {
                                graphChanged = true;
                            }
                        }
                        catch (const std::exception &ex)
                        {
                            this->error(graph, graph.getOperation(opId),
                                        std::string("Failed to retarget slice through concat: ") + ex.what());
                        }
                        break;
                    }
                    continue;
                }

                if (kind == wolvrix::lib::grh::OperationKind::kLogicOr &&
                    operands.size() >= 2 && results.size() == 1)
                {
                    const wolvrix::lib::grh::ValueId resultId = results[0];
                    if (!resultId.valid() || graph.valueWidth(resultId) != 1)
                    {
                        continue;
                    }
                    bool alwaysTrue = false;
                    for (std::size_t i = 0; i < operands.size() && !alwaysTrue; ++i)
                    {
                        const wolvrix::lib::grh::ValueId lhs = operands[i];
                        if (!lhs.valid())
                        {
                            continue;
                        }
                        for (std::size_t j = i + 1; j < operands.size(); ++j)
                        {
                            const wolvrix::lib::grh::ValueId rhs = operands[j];
                            if (!rhs.valid())
                            {
                                continue;
                            }
                            if (isLogicNotOf(graph, lhs, rhs) ||
                                isLogicNotOf(graph, rhs, lhs))
                            {
                                alwaysTrue = true;
                                break;
                            }
                        }
                    }
                    if (alwaysTrue)
                    {
                        auto onError = [&](const std::string &msg)
                        { this->error(graph, graph.getOperation(opId), msg); };
                        const auto resSym = graph.valueSymbol(resultId);
                        const std::string_view resSymText = resSym.valid() ? graph.symbolText(resSym) : std::string_view{};
                        wolvrix::lib::grh::ValueId constOne =
                            createInlineConst(graph, resSymText,
                                              1, graph.valueSigned(resultId), "1'b1",
                                              inlineConstCounter);
                        replaceUsers(graph, resultId, constOne, onError);
                        eraseOp(opId);
                        graphChanged = true;
                        continue;
                    }
                }

                if (kind == wolvrix::lib::grh::OperationKind::kAssign &&
                    operands.size() == 1 && results.size() == 1)
                {
                    const wolvrix::lib::grh::ValueId srcId = operands[0];
                    const wolvrix::lib::grh::ValueId dstId = results[0];
                    if (!srcId.valid() || !dstId.valid())
                    {
                        continue;
                    }
                    if (isOutputPortValue(graph, dstId) && !hasOtherUsers(graph, dstId))
                    {
                        if (graph.valueIsInput(srcId) || graph.valueIsOutput(srcId) || graph.valueIsInout(srcId))
                        {
                            continue;
                        }
                        if (graph.valueDef(dstId) != opId)
                        {
                            continue;
                        }
                        if (!isSingleUser(graph, srcId, opId))
                        {
                            continue;
                        }
                        if (graph.valueWidth(srcId) != graph.valueWidth(dstId) ||
                            graph.valueSigned(srcId) != graph.valueSigned(dstId))
                        {
                            continue;
                        }
                        const wolvrix::lib::grh::OperationId defOpId = graph.valueDef(srcId);
                        if (!defOpId.valid() || defOpId == opId)
                        {
                            continue;
                        }
                        const auto defResults = graph.opResults(defOpId);
                        std::size_t defIndex = defResults.size();
                        for (std::size_t i = 0; i < defResults.size(); ++i)
                        {
                            if (defResults[i] == srcId)
                            {
                                defIndex = i;
                                break;
                            }
                        }
                        if (defIndex >= defResults.size())
                        {
                            continue;
                        }
                        if (!eraseOp(opId))
                        {
                            continue;
                        }
                        try
                        {
                            graph.replaceResult(defOpId, defIndex, dstId);
                            graphChanged = true;
                        }
                        catch (const std::exception &ex)
                        {
                            this->error(graph, graph.getOperation(defOpId),
                                        std::string("Failed to inline output assign: ") +
                                            ex.what());
                        }
                        continue;
                    }
                    if (graph.valueIsInput(dstId) || graph.valueIsOutput(dstId) || graph.valueIsInout(dstId))
                    {
                        continue;
                    }
                    if (!isTemporarySymbol(graph, srcId) || !isSingleUser(graph, srcId, opId))
                    {
                        continue;
                    }
                    if (graph.valueWidth(srcId) != graph.valueWidth(dstId) ||
                        graph.valueSigned(srcId) != graph.valueSigned(dstId))
                    {
                        continue;
                    }
                    const wolvrix::lib::grh::OperationId defOpId = graph.valueDef(srcId);
                    if (!defOpId.valid() || defOpId == opId)
                    {
                        continue;
                    }
                    const auto defResults = graph.opResults(defOpId);
                    std::size_t defIndex = defResults.size();
                    for (std::size_t i = 0; i < defResults.size(); ++i)
                    {
                        if (defResults[i] == srcId)
                        {
                            defIndex = i;
                            break;
                        }
                    }
                    if (defIndex >= defResults.size())
                    {
                        continue;
                    }
                    if (!eraseOp(opId, std::array<wolvrix::lib::grh::ValueId, 1>{dstId}))
                    {
                        continue;
                    }
                    try
                    {
                        graph.replaceResult(defOpId, defIndex, dstId);
                        graphChanged = true;
                    }
                    catch (const std::exception &ex)
                    {
                        this->error(graph, graph.getOperation(defOpId),
                                    std::string("Failed to inline assign: ") + ex.what());
                    }
                    continue;
                }

                if (kind == wolvrix::lib::grh::OperationKind::kNot &&
                    operands.size() == 1 && results.size() == 1)
                {
                    const wolvrix::lib::grh::ValueId operandId = operands[0];
                    const wolvrix::lib::grh::ValueId resultId = results[0];
                    if (!operandId.valid() || !resultId.valid())
                    {
                        continue;
                    }
                    if (!isTemporarySymbol(graph, operandId) || !isSingleUser(graph, operandId, opId))
                    {
                        continue;
                    }
                    const wolvrix::lib::grh::OperationId defOpId = graph.valueDef(operandId);
                    if (!defOpId.valid() || graph.opKind(defOpId) != wolvrix::lib::grh::OperationKind::kXor)
                    {
                        continue;
                    }
                    const auto defResults = graph.opResults(defOpId);
                    std::size_t defIndex = defResults.size();
                    for (std::size_t i = 0; i < defResults.size(); ++i)
                    {
                        if (defResults[i] == operandId)
                        {
                            defIndex = i;
                            break;
                        }
                    }
                    if (defIndex >= defResults.size())
                    {
                        continue;
                    }
                    if (!eraseOp(opId, std::array<wolvrix::lib::grh::ValueId, 1>{resultId}))
                    {
                        continue;
                    }
                    graph.setOpKind(defOpId, wolvrix::lib::grh::OperationKind::kXnor);
                    try
                    {
                        graph.replaceResult(defOpId, defIndex, resultId);
                        graphChanged = true;
                    }
                    catch (const std::exception &ex)
                    {
                        this->error(graph, graph.getOperation(defOpId),
                                    std::string("Failed to fold NOT/XOR: ") + ex.what());
                    }
                    continue;
                }
            }

            struct CseSlot
            {
                wolvrix::lib::grh::OperationId op;
                wolvrix::lib::grh::ValueId value;
                uint32_t operandOff = 0;
                uint32_t operandLen = 0;
                std::size_t hash = 0;
            };

            std::vector<wolvrix::lib::grh::OperationId> cseOps(graph.operations().begin(),
                                                      graph.operations().end());
            std::size_t tableSize = 16;
            const std::size_t targetSize = cseOps.size() * 2 + 16;
            while (tableSize < targetSize)
            {
                tableSize <<= 1;
            }
            std::vector<CseSlot> table(tableSize);
            std::size_t tableMask = tableSize - 1;
            std::size_t tableCount = 0;
            std::vector<wolvrix::lib::grh::ValueId> operandArena;
            operandArena.reserve(cseOps.size() * 2 + 16);
            std::vector<const wolvrix::lib::grh::AttrKV *> attrScratchA;
            std::vector<const wolvrix::lib::grh::AttrKV *> attrScratchB;

            auto hashOpFast = [&](wolvrix::lib::grh::OperationId opId,
                                  wolvrix::lib::grh::ValueId resultId,
                                  std::span<const wolvrix::lib::grh::ValueId> operands) -> std::size_t {
                std::size_t seed = static_cast<std::size_t>(graph.opKind(opId));
                seed = hashCombine(seed, std::hash<int32_t>{}(graph.valueWidth(resultId)));
                seed = hashCombine(seed, std::hash<bool>{}(graph.valueSigned(resultId)));
                seed = hashCombine(seed, std::hash<std::size_t>{}(operands.size()));
                for (const auto operand : operands)
                {
                    seed = hashCombine(seed, wolvrix::lib::grh::ValueIdHash{}(operand));
                }
                const auto rawAttrs = graph.opAttrs(opId);
                seed = hashCombine(seed, std::hash<std::size_t>{}(rawAttrs.size()));
                if (rawAttrs.size() == 1)
                {
                    seed = hashCombine(seed, std::hash<std::string_view>{}(rawAttrs[0].key));
                    seed = hashCombine(seed, hashAttributeValue(rawAttrs[0].value));
                }
                else if (rawAttrs.size() > 1)
                {
                    attrScratchA.clear();
                    attrScratchA.reserve(rawAttrs.size());
                    for (const auto &attr : rawAttrs)
                    {
                        attrScratchA.push_back(&attr);
                    }
                    std::stable_sort(attrScratchA.begin(), attrScratchA.end(),
                                     [](const wolvrix::lib::grh::AttrKV *lhs, const wolvrix::lib::grh::AttrKV *rhs)
                                     { return lhs->key < rhs->key; });
                    for (const auto *attr : attrScratchA)
                    {
                        seed = hashCombine(seed, std::hash<std::string_view>{}(attr->key));
                        seed = hashCombine(seed, hashAttributeValue(attr->value));
                    }
                }
                return seed;
            };

            auto slotMatchesOp = [&](const CseSlot &slot,
                                     wolvrix::lib::grh::OperationId opId,
                                     wolvrix::lib::grh::ValueId resultId,
                                     std::span<const wolvrix::lib::grh::ValueId> operands) -> bool {
                if (slot.operandLen != operands.size())
                {
                    return false;
                }
                if (graph.opKind(slot.op) != graph.opKind(opId) ||
                    graph.valueWidth(slot.value) != graph.valueWidth(resultId) ||
                    graph.valueSigned(slot.value) != graph.valueSigned(resultId))
                {
                    return false;
                }
                for (std::size_t i = 0; i < operands.size(); ++i)
                {
                    if (operandArena[slot.operandOff + i] != operands[i])
                    {
                        return false;
                    }
                }
                const auto attrsA = graph.opAttrs(slot.op);
                const auto attrsB = graph.opAttrs(opId);
                if (attrsA.size() != attrsB.size())
                {
                    return false;
                }
                if (attrsA.empty())
                {
                    return true;
                }
                if (attrsA.size() == 1)
                {
                    return attrsA[0].key == attrsB[0].key && attrsA[0].value == attrsB[0].value;
                }
                attrScratchA.clear();
                attrScratchB.clear();
                for (const auto &a : attrsA) attrScratchA.push_back(&a);
                for (const auto &b : attrsB) attrScratchB.push_back(&b);
                auto byKey = [](const wolvrix::lib::grh::AttrKV *lhs, const wolvrix::lib::grh::AttrKV *rhs)
                { return lhs->key < rhs->key; };
                std::stable_sort(attrScratchA.begin(), attrScratchA.end(), byKey);
                std::stable_sort(attrScratchB.begin(), attrScratchB.end(), byKey);
                for (std::size_t i = 0; i < attrScratchA.size(); ++i)
                {
                    if (attrScratchA[i]->key != attrScratchB[i]->key ||
                        attrScratchA[i]->value != attrScratchB[i]->value)
                    {
                        return false;
                    }
                }
                return true;
            };

            for (const auto opId : cseOps)
            {
                if (!isCseCandidate(graph, opId))
                {
                    continue;
                }
                const wolvrix::lib::grh::ValueId resultId = graph.opResults(opId)[0];
                if (graph.valueType(resultId) != wolvrix::lib::grh::ValueType::Logic)
                {
                    continue;
                }
                const auto operands = graph.opOperands(opId);
                const std::size_t h = hashOpFast(opId, resultId, operands);
                if ((tableCount + 1) * 2 > tableSize)
                {
                    const std::size_t newSize = tableSize << 1;
                    const std::size_t newMask = newSize - 1;
                    std::vector<CseSlot> newTable(newSize);
                    for (const auto &s : table)
                    {
                        if (!s.op.valid())
                        {
                            continue;
                        }
                        std::size_t p = s.hash & newMask;
                        while (newTable[p].op.valid())
                        {
                            p = (p + 1) & newMask;
                        }
                        newTable[p] = s;
                    }
                    table = std::move(newTable);
                    tableSize = newSize;
                    tableMask = newMask;
                }
                std::size_t pos = h & tableMask;
                bool found = false;
                wolvrix::lib::grh::ValueId canonicalValue = wolvrix::lib::grh::ValueId::invalid();
                while (table[pos].op.valid())
                {
                    if (table[pos].hash == h && slotMatchesOp(table[pos], opId, resultId, operands))
                    {
                        found = true;
                        canonicalValue = table[pos].value;
                        break;
                    }
                    pos = (pos + 1) & tableMask;
                }
                if (!found)
                {
                    const uint32_t off = static_cast<uint32_t>(operandArena.size());
                    operandArena.insert(operandArena.end(), operands.begin(), operands.end());
                    table[pos] = CseSlot{opId, resultId, off, static_cast<uint32_t>(operands.size()), h};
                    ++tableCount;
                    continue;
                }
                if (canonicalValue == resultId)
                {
                    continue;
                }
                auto onError = [&](const std::string &msg)
                { this->error(graph, graph.getOperation(opId), msg); };
                replaceUsers(graph, resultId, canonicalValue, onError);
                if (eraseOp(opId))
                {
                    graphChanged = true;
                }
            }

            for (const auto &port : graph.outputPorts())
            {
                if (port.name.empty() || !port.value.valid())
                {
                    continue;
                }
                wolvrix::lib::grh::Value value = graph.getValue(port.value);
                if (value.symbolText() == port.name)
                {
                    continue;
                }
                wolvrix::lib::grh::OperationId def = value.definingOp();
                if (!def.valid())
                {
                    continue;
                }
                if (graph.getOperation(def).kind() != wolvrix::lib::grh::OperationKind::kConstant)
                {
                    continue;
                }
                wolvrix::lib::grh::ValueId existing = graph.findValue(port.name);
                if (existing.valid() && existing != port.value)
                {
                    wolvrix::lib::grh::Value existingValue = graph.getValue(existing);
                    if (existingValue.isInput() || existingValue.isOutput() ||
                        existingValue.isInout() || existingValue.definingOp().valid() ||
                        !existingValue.users().empty())
                    {
                        continue;
                    }
                    graph.eraseValue(existing);
                    ++valuesRemoved;
                }
                if (graph.findOperation(port.name).valid())
                {
                    continue;
                }
                wolvrix::lib::grh::SymbolId portSym = graph.lookupSymbol(port.name);
                if (!portSym.valid())
                {
                    portSym = graph.internSymbol(port.name);
                }
                if (!portSym.valid())
                {
                    continue;
                }
                graph.setValueSymbol(port.value, portSym);
                graphChanged = true;
            }

            anyChanged = anyChanged || graphChanged;
            if (graphChanged)
            {
                ++changedGraphs;
            }
        }

        result.changed = anyChanged;
        result.failed = false;
        std::string message = "graphs=" + std::to_string(graphCount);
        message.append(", changedGraphs=");
        message.append(std::to_string(changedGraphs));
        message.append(result.changed ? ", changed=true" : ", changed=false");
        message.append(", opsRemoved=");
        message.append(std::to_string(opsRemoved));
        message.append(", valuesRemoved=");
        message.append(std::to_string(valuesRemoved));
        logDebug(std::move(message));
        return result;
    }

} // namespace wolvrix::lib::transform
