#include "transform/memory_read_retime.hpp"
#include "core/detail/rewrite_provenance.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "input_validation.hpp"
#include "ingest/node_attributes.hpp"

#include "core/wolvrix.hpp"

#include "slang/numeric/SVInt.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace wolvrix::lib::transform
{

    namespace
    {
        using wolvrix::lib::core::OperationId;
        using wolvrix::lib::core::OperationKind;
        using wolvrix::lib::core::SrcLoc;
        using wolvrix::lib::core::SymbolId;
        using wolvrix::lib::core::ValueId;
        using wolvrix::lib::core::ValueType;

        std::optional<wolvrix::lib::core::AttrValueView> findAttr(
            const wolvrix::lib::core::Graph &graph, OperationId op, std::string_view key)
        {
            for (const auto &attr : graph.opAttrRange(op))
                if (attr.key() == key) return attr.value();
            return std::nullopt;
        }

        template <typename T>
        std::optional<wolvrix::lib::core::AttrValueView::Borrowed<T>> getAttr(const wolvrix::lib::core::Graph &graph, OperationId op, std::string_view key)
        {
            const auto attr = findAttr(graph, op, key);
            return attr ? attr->get<T>() : std::nullopt;
        }

        std::optional<slang::SVInt> parseConstLiteral(std::string_view literal)
        {
            std::string compact;
            compact.reserve(literal.size());
            for (char ch : literal)
            {
                if (ch == '_' || std::isspace(static_cast<unsigned char>(ch)))
                {
                    continue;
                }
                compact.push_back(ch);
            }
            if (compact.empty())
            {
                return std::nullopt;
            }

            bool negative = false;
            if (compact.front() == '-' || compact.front() == '+')
            {
                negative = compact.front() == '-';
                compact.erase(compact.begin());
            }
            if (compact.empty())
            {
                return std::nullopt;
            }

            try
            {
                slang::SVInt parsed = slang::SVInt::fromString(compact);
                if (negative)
                {
                    parsed = -parsed;
                }
                return parsed;
            }
            catch (const std::exception &)
            {
                return std::nullopt;
            }
        }

        std::optional<slang::SVInt> getConstValue(const wolvrix::lib::core::Graph &graph,
                                                  ValueId valueId)
        {
            if (!valueId.valid())
            {
                return std::nullopt;
            }
            const OperationId def = graph.valueDef(valueId);
            if (!def.valid())
            {
                return std::nullopt;
            }
            if (graph.opKind(def) != ::wolvrix::lib::dialect::grh::op::constant)
            {
                return std::nullopt;
            }
            const auto literal = getAttr<std::string>(graph, def, "constValue");
            if (!literal)
            {
                return std::nullopt;
            }
            return parseConstLiteral(*literal);
        }

        std::string formatLiteral(const slang::SVInt &value)
        {
            return value.toString(slang::SVInt::MAX_BITS);
        }

        std::string makeIntLiteral(int32_t width, int64_t value)
        {
            const int32_t normalizedWidth = width > 0 ? width : 1;
            return std::to_string(normalizedWidth) + "'d" + std::to_string(value);
        }

        ValueId createConstantValue(wolvrix::lib::core::Graph &graph,
                                    int32_t width,
                                    bool isSigned,
                                    ValueType type,
                                    std::string literal,
                                    std::string_view note)
        {
            const SymbolId valueSym = graph.makeInternalValSym();
            const SymbolId opSym = graph.makeInternalOpSym();
            const ValueId value = graph.createValue(valueSym, width > 0 ? width : 1, isSigned, type);
            const OperationId op = graph.createOperation(::wolvrix::lib::dialect::grh::op::constant, opSym);
            graph.addResult(op, value);
            graph.setAttr(op, "constValue", std::move(literal));
            const SrcLoc srcLoc = core::detail::makeTransformSrcLoc("memory-read-retime", note);
            graph.setOpSrcLoc(op, srcLoc);
            graph.setValueSrcLoc(value, srcLoc);
            return value;
        }

        ValueId createBinaryOp(wolvrix::lib::core::Graph &graph,
                               OperationKind kind,
                               ValueId lhs,
                               ValueId rhs,
                               int32_t outWidth,
                               bool outSigned,
                               ValueType outType,
                               std::string_view note)
        {
            const SymbolId valueSym = graph.makeInternalValSym();
            const SymbolId opSym = graph.makeInternalOpSym();
            const ValueId out = graph.createValue(valueSym,
                                                  outWidth > 0 ? outWidth : 1,
                                                  outSigned,
                                                  outType);
            const OperationId op = graph.createOperation(kind, opSym);
            graph.addOperand(op, lhs);
            graph.addOperand(op, rhs);
            graph.addResult(op, out);
            const SrcLoc srcLoc = core::detail::makeTransformSrcLoc("memory-read-retime", note);
            graph.setOpSrcLoc(op, srcLoc);
            graph.setValueSrcLoc(out, srcLoc);
            return out;
        }

        ValueId createMux(wolvrix::lib::core::Graph &graph,
                          ValueId sel,
                          ValueId whenTrue,
                          ValueId whenFalse,
                          int32_t outWidth,
                          bool outSigned,
                          ValueType outType,
                          std::string_view note)
        {
            const SymbolId valueSym = graph.makeInternalValSym();
            const SymbolId opSym = graph.makeInternalOpSym();
            const ValueId out = graph.createValue(valueSym,
                                                  outWidth > 0 ? outWidth : 1,
                                                  outSigned,
                                                  outType);
            const OperationId op = graph.createOperation(::wolvrix::lib::dialect::grh::op::mux, opSym);
            graph.addOperand(op, sel);
            graph.addOperand(op, whenTrue);
            graph.addOperand(op, whenFalse);
            graph.addResult(op, out);
            const SrcLoc srcLoc = core::detail::makeTransformSrcLoc("memory-read-retime", note);
            graph.setOpSrcLoc(op, srcLoc);
            graph.setValueSrcLoc(out, srcLoc);
            return out;
        }

        ValueId createRegisterReadPort(wolvrix::lib::core::Graph &graph,
                                       std::string_view regSymbol,
                                       int32_t width,
                                       bool isSigned,
                                       ValueType type,
                                       std::string_view note)
        {
            const SymbolId valueSym = graph.makeInternalValSym();
            const SymbolId opSym = graph.makeInternalOpSym();
            const ValueId out = graph.createValue(valueSym, width > 0 ? width : 1, isSigned, type);
            const OperationId op = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerReadPort, opSym);
            graph.setAttr(op, "regSymbol", std::string(regSymbol));
            graph.addResult(op, out);
            const SrcLoc srcLoc = core::detail::makeTransformSrcLoc("memory-read-retime", note);
            graph.setOpSrcLoc(op, srcLoc);
            graph.setValueSrcLoc(out, srcLoc);
            return out;
        }

        ValueId createMemoryReadPort(wolvrix::lib::core::Graph &graph,
                                     std::string_view memSymbol,
                                     ValueId addr,
                                     int32_t width,
                                     bool isSigned,
                                     ValueType type,
                                     std::string_view note)
        {
            const SymbolId valueSym = graph.makeInternalValSym();
            const SymbolId opSym = graph.makeInternalOpSym();
            const ValueId out = graph.createValue(valueSym, width > 0 ? width : 1, isSigned, type);
            const OperationId op = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerReadArrayPort, opSym);
            graph.addOperand(op, addr);
            graph.setAttr(op, "regSymbol", std::string(memSymbol));
            graph.addResult(op, out);
            const SrcLoc srcLoc = core::detail::makeTransformSrcLoc("memory-read-retime", note);
            graph.setOpSrcLoc(op, srcLoc);
            graph.setValueSrcLoc(out, srcLoc);
            return out;
        }

        OperationId createRegisterWritePort(wolvrix::lib::core::Graph &graph,
                                            ::wolvrix::lib::dialect::grh::WriterOrder& writerOrder,
                                            std::string_view regSymbol,
                                            ValueId updateCond,
                                            ValueId nextValue,
                                            std::span<const ValueId> events,
                                            const std::vector<std::string> &eventEdges,
                                            std::string_view note)
        {
            const SymbolId opSym = graph.makeInternalOpSym();
            const OperationId op = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerWritePort, opSym);
            graph.setAttr(op, "regSymbol", std::string(regSymbol));
            graph.setAttr(op, "eventEdge", eventEdges);
            writerOrder.assign(graph, op, regSymbol);
            graph.addOperand(op, updateCond);
            graph.addOperand(op, nextValue);
            for (const ValueId event : events)
            {
                graph.addOperand(op, event);
            }
            graph.setOpSrcLoc(op, core::detail::makeTransformSrcLoc("memory-read-retime", note));
            return op;
        }

        std::string makeUniqueSymbol(const wolvrix::lib::core::Graph &graph,
                                     std::string_view base)
        {
            std::string candidate(base);
            int64_t suffix = 0;
            while (graph.findOperation(candidate).valid() || graph.findValue(candidate).valid())
            {
                ++suffix;
                candidate = std::string(base) + "$" + std::to_string(suffix);
            }
            return candidate;
        }

        bool valueEq(std::span<const ValueId> lhs, std::span<const ValueId> rhs)
        {
            if (lhs.size() != rhs.size())
            {
                return false;
            }
            for (std::size_t i = 0; i < lhs.size(); ++i)
            {
                if (lhs[i] != rhs[i])
                {
                    return false;
                }
            }
            return true;
        }

        bool isFullMaskConst(const wolvrix::lib::core::Graph &graph,
                             ValueId valueId,
                             int32_t width)
        {
            if (width <= 0)
            {
                return false;
            }
            auto value = getConstValue(graph, valueId);
            if (!value)
            {
                return false;
            }
            slang::SVInt resized = value->resize(static_cast<slang::bitwidth_t>(width));
            for (int32_t bit = 0; bit < width; ++bit)
            {
                if (!resized[bit])
                {
                    return false;
                }
            }
            return true;
        }

        std::optional<int64_t> extractConstIndex(const wolvrix::lib::core::Graph &graph,
                                                 ValueId valueId,
                                                 int32_t width)
        {
            auto parsed = getConstValue(graph, valueId);
            if (!parsed)
            {
                return std::nullopt;
            }
            slang::SVInt resized = parsed->resize(static_cast<slang::bitwidth_t>(width > 0 ? width : 1));
            return resized.as<int64_t>();
        }

        std::optional<std::string> literalMemoryInitializer(const ::wolvrix::lib::dialect::grh::InitSpec &steps,
                                                           int64_t rowCount, int32_t width,
                                                           int64_t row)
        {
            if (width > slang::SVInt::MAX_BITS) return std::nullopt;
            for (auto it = steps.rbegin(); it != steps.rend(); ++it)
            {
                const auto &step = *it;
                const bool packed = step.kind == ::wolvrix::lib::dialect::grh::InitKind::Constant;
                const auto start = step.start.value_or(0);
                if (!packed && (row < start || row - start >= step.count.value_or(rowCount - start)))
                    continue;
                if (!packed && (step.kind != ::wolvrix::lib::dialect::grh::InitKind::Fill || step.random))
                    return std::nullopt;

                // Unbased literals extend across the entire assignment width.
                if (step.value == "'1")
                    return formatLiteral(~slang::SVInt(width, 0, false));
                if (step.value == "'0")
                    return formatLiteral(slang::SVInt(width, 0, false));
                if (step.value == "x" || step.value == "'x")
                    return formatLiteral(slang::SVInt::createFillX(width, false));
                if (step.value == "z" || step.value == "'z")
                    return formatLiteral(slang::SVInt::createFillZ(width, false));

                const auto literalWidth = packed ? rowCount * width : width;
                if (literalWidth > slang::SVInt::MAX_BITS)
                    return std::nullopt;
                const auto parsed = parseConstLiteral(step.value);
                if (!parsed)
                    return std::nullopt;

                const auto bits = parsed->resize(static_cast<slang::bitwidth_t>(literalWidth));
                if (!packed) return formatLiteral(bits);
                const auto lowBit = static_cast<int32_t>(row * width);
                return formatLiteral(bits.slice(lowBit + width - 1, lowBit));
            }
            return std::nullopt;
        }

        // Candidate matching finishes before rewrites; keys borrow the graph's
        // symbol and attribute arenas throughout that read-only phase.
        struct GraphIndex
        {
            std::unordered_map<std::string_view, OperationId> registerDecls;
            std::unordered_map<std::string_view, OperationId> memoryDecls;
            std::unordered_map<std::string_view, std::vector<OperationId>> registerReadPorts;
            std::unordered_map<std::string_view, std::vector<OperationId>> registerWritePorts;
            std::unordered_map<std::string_view, std::vector<OperationId>> memoryWritePorts;
        };

        GraphIndex buildGraphIndex(const wolvrix::lib::core::Graph &graph)
        {
            GraphIndex index;
            for (const OperationId opId : graph.operations())
            {
                switch (graph.opKind(opId))
                {
                case ::wolvrix::lib::dialect::grh::op::registerDecl:
                    // Array registers (shape attr) play the retired kMemory
                    // declaration role for this pass.
                    if (findAttr(graph, opId, "shape"))
                    {
                        index.memoryDecls.emplace(graph.symbolText(graph.operationSymbol(opId)), opId);
                    }
                    else
                    {
                        index.registerDecls.emplace(graph.symbolText(graph.operationSymbol(opId)), opId);
                    }
                    break;
                case ::wolvrix::lib::dialect::grh::op::registerReadPort:
                {
                    const auto regSymbol = getAttr<std::string>(graph, opId, "regSymbol");
                    if (regSymbol)
                    {
                        index.registerReadPorts[*regSymbol].push_back(opId);
                    }
                    break;
                }
                case ::wolvrix::lib::dialect::grh::op::registerWritePort:
                case ::wolvrix::lib::dialect::grh::op::registerWriteMaskPort:
                {
                    const auto regSymbol = getAttr<std::string>(graph, opId, "regSymbol");
                    if (regSymbol)
                    {
                        index.registerWritePorts[*regSymbol].push_back(opId);
                    }
                    break;
                }
                case ::wolvrix::lib::dialect::grh::op::registerWriteArrayPort:
                case ::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort:
                {
                    const auto regSymbol = getAttr<std::string>(graph, opId, "regSymbol");
                    if (regSymbol)
                    {
                        index.memoryWritePorts[*regSymbol].push_back(opId);
                    }
                    break;
                }
                default:
                    break;
                }
            }
            return index;
        }

        struct Candidate
        {
            enum class Mode
            {
                Rom,
                SimpleRam
            };

            Mode mode = Mode::Rom;
            OperationId memoryReadOp;
            OperationId memoryOp;
            OperationId addressReadOp;
            OperationId addressRegisterOp;
            OperationId addressWriteOp;
            OperationId memoryWriteOp;
            std::string memorySymbol;
            std::string addressRegisterSymbol;
            std::vector<std::string> eventEdges;
            std::vector<ValueId> events;
            ValueId readResult;
            ValueId addressValue;
            ValueId nextAddress;
            ValueId addressEnable;
            ValueId memoryWriteEnable;
            ValueId memoryWriteAddress;
            ValueId memoryWriteData;
            int32_t addrWidth = 0;
            int32_t dataWidth = 0;
            bool dataSigned = false;
            ValueType dataType = ValueType::Logic;
            std::optional<std::string> dataInitValue;
        };

        struct Stats
        {
            int64_t totalReadPorts = 0;
            int64_t candidates = 0;
            int64_t retimed = 0;
            int64_t retimedRom = 0;
            int64_t retimedSimpleRam = 0;
            int64_t skipNonRegisterAddr = 0;
            int64_t skipMultiwriteAddrReg = 0;
            int64_t skipPartialMask = 0;
            int64_t skipAddrFanout = 0;
            int64_t skipMultiwriteMemory = 0;
            int64_t skipWriteportPartialMask = 0;
            int64_t skipMismatchedEventDomain = 0;
            int64_t skipDeclaredSymbol = 0;
            int64_t skipMalformed = 0;
        };

        bool opStillAlive(const wolvrix::lib::core::Graph &graph, OperationId opId)
        {
            const auto ops = graph.operations();
            return std::find(ops.begin(), ops.end(), opId) != ops.end();
        }

        void rebindOutputPorts(wolvrix::lib::core::Graph &graph, ValueId from, ValueId to)
        {
            std::vector<std::string> names;
            for (const auto &port : graph.outputPorts())
            {
                if (port.value == from)
                {
                    names.push_back(port.name);
                }
            }
            for (const auto &name : names)
            {
                graph.bindOutputPort(name, to);
            }
        }

        OperationId createRegisterDecl(wolvrix::lib::core::Graph &graph,
                                       std::string_view symbol,
                                       const core::LogicalType &type,
                                       const std::optional<std::string> &initValue,
                                       std::string_view note)
        {
            const OperationId op = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl, graph.internSymbol(symbol));
            ::wolvrix::lib::dialect::grh::setStateLogicalType(graph, op, type);
            if (initValue)
                ::wolvrix::lib::dialect::grh::setStateInitSpec(graph, op, {{::wolvrix::lib::dialect::grh::InitKind::Constant, *initValue}});
            graph.setOpSrcLoc(op, core::detail::makeTransformSrcLoc("memory-read-retime", note));
            return op;
        }

        std::optional<int64_t> extractIndexFromLiteral(std::string_view literal, int32_t width)
        {
            auto parsed = parseConstLiteral(literal);
            if (!parsed)
            {
                return std::nullopt;
            }
            slang::SVInt resized = parsed->resize(static_cast<slang::bitwidth_t>(width > 0 ? width : 1));
            return resized.as<int64_t>();
        }

        std::optional<Candidate> matchCandidate(const wolvrix::lib::core::Graph &graph,
                                                const GraphIndex &index,
                                                OperationId readOpId,
                                                bool keepDeclaredSymbols,
                                                Stats &stats)
        {
            const auto readOperands = graph.opOperands(readOpId);
            const auto readResults = graph.opResults(readOpId);
            if (graph.opKind(readOpId) != ::wolvrix::lib::dialect::grh::op::registerReadArrayPort ||
                readOperands.size() != 1 || readResults.size() != 1)
            {
                ++stats.skipMalformed;
                return std::nullopt;
            }

            const ValueId addressValue = readOperands[0];
            const ValueId readResult = readResults[0];
            const OperationId addressReadId = graph.valueDef(addressValue);
            const bool outputSigned = graph.valueSigned(readResult);
            const ValueType outputType = graph.valueType(readResult);
            if (!addressReadId.valid())
            {
                ++stats.skipNonRegisterAddr;
                return std::nullopt;
            }
            if (graph.opKind(addressReadId) != ::wolvrix::lib::dialect::grh::op::registerReadPort)
            {
                ++stats.skipNonRegisterAddr;
                return std::nullopt;
            }

            const auto addressRegSymbol = getAttr<std::string>(graph, addressReadId, "regSymbol");
            if (!addressRegSymbol)
            {
                ++stats.skipMalformed;
                return std::nullopt;
            }
            auto regDeclIt = index.registerDecls.find(*addressRegSymbol);
            if (regDeclIt == index.registerDecls.end())
            {
                ++stats.skipMalformed;
                return std::nullopt;
            }
            const OperationId addressRegOp = regDeclIt->second;
            const auto widthAttr = getAttr<int64_t>(graph, addressRegOp, "width");
            const int32_t addrWidth = static_cast<int32_t>(widthAttr ? *widthAttr : graph.valueWidth(addressValue));
            if (addrWidth <= 0)
            {
                ++stats.skipMalformed;
                return std::nullopt;
            }

            const auto regReadIt = index.registerReadPorts.find(*addressRegSymbol);
            if (regReadIt == index.registerReadPorts.end() ||
                regReadIt->second.size() != 1 ||
                regReadIt->second.front() != addressReadId ||
                graph.valueUsers(addressValue).size() != 1 ||
                graph.valueUsers(addressValue).front().operation != readOpId)
            {
                ++stats.skipAddrFanout;
                return std::nullopt;
            }
            for (const auto &port : graph.outputPorts())
            {
                if (port.value == addressValue)
                {
                    ++stats.skipAddrFanout;
                    return std::nullopt;
                }
            }

            const auto regWriteIt = index.registerWritePorts.find(*addressRegSymbol);
            if (regWriteIt == index.registerWritePorts.end() || regWriteIt->second.size() != 1)
            {
                ++stats.skipMultiwriteAddrReg;
                return std::nullopt;
            }
            const OperationId addressWriteId = regWriteIt->second.front();
            const auto addressWriteOperands = graph.opOperands(addressWriteId);
            // Only whole writes (no mask operand) keep the retime equivalence.
            if (graph.opKind(addressWriteId) != ::wolvrix::lib::dialect::grh::op::registerWritePort ||
                addressWriteOperands.size() < 2)
            {
                ++stats.skipPartialMask;
                return std::nullopt;
            }

            const auto memorySymbol = getAttr<std::string>(graph, readOpId, "regSymbol");
            if (!memorySymbol)
            {
                ++stats.skipMalformed;
                return std::nullopt;
            }
            auto memoryDeclIt = index.memoryDecls.find(*memorySymbol);
            if (memoryDeclIt == index.memoryDecls.end())
            {
                ++stats.skipMalformed;
                return std::nullopt;
            }
            const OperationId memoryOp = memoryDeclIt->second;
            const auto memoryShape = getAttr<std::vector<int64_t>>(graph, memoryOp, "shape");
            const auto memoryWidth = getAttr<int64_t>(graph, memoryOp, "width");
            const int64_t memoryTotalWidth = memoryWidth ? *memoryWidth : 0;
            if (!memoryShape || memoryShape->size() != 1 || memoryShape->front() <= 0 || memoryTotalWidth <= 0 ||
                memoryTotalWidth % memoryShape->front() != 0)
            {
                ++stats.skipMalformed;
                return std::nullopt;
            }
            const int64_t rowCount = memoryShape->front();
            const int32_t dataWidth = static_cast<int32_t>(memoryTotalWidth / rowCount);
            const auto signedAttr = getAttr<bool>(graph, memoryOp, "isSigned");
            const bool dataSigned = signedAttr ? *signedAttr : outputSigned;
            if (dataWidth <= 0)
            {
                ++stats.skipMalformed;
                return std::nullopt;
            }

            Candidate candidate;
            candidate.memoryReadOp = readOpId;
            candidate.memoryOp = memoryDeclIt->second;
            candidate.addressReadOp = addressReadId;
            candidate.addressRegisterOp = regDeclIt->second;
            candidate.addressWriteOp = addressWriteId;
            candidate.memorySymbol = *memorySymbol;
            candidate.addressRegisterSymbol = *addressRegSymbol;
            candidate.readResult = readResult;
            candidate.addressValue = addressValue;
            candidate.nextAddress = addressWriteOperands[1];
            candidate.addressEnable = addressWriteOperands[0];
            candidate.addrWidth = addrWidth;
            candidate.dataWidth = dataWidth;
            candidate.dataSigned = dataSigned;
            candidate.dataType = outputType;

            // If both address init and memory init are statically known, preserve data reg init.
            // Otherwise leave data_reg uninitialized and do not guarantee time 0 equivalence.
            const auto addrInit = ::wolvrix::lib::dialect::grh::explicitStateInitSpec(graph, addressRegOp);
            if (!addrInit.empty() && addrInit.back().kind == ::wolvrix::lib::dialect::grh::InitKind::Constant)
            {
                const auto addrIndex = extractIndexFromLiteral(addrInit.back().value, addrWidth);
                if (addrIndex && *addrIndex >= 0 && *addrIndex < rowCount)
                {
                    const auto memInit = ::wolvrix::lib::dialect::grh::explicitStateInitSpec(graph, memoryOp);
                    candidate.dataInitValue = literalMemoryInitializer(memInit, rowCount, dataWidth, *addrIndex);
                }
            }

            const auto addrEdges = getAttr<std::vector<std::string>>(graph, addressWriteId, "eventEdge");
            if (!addrEdges || addrEdges->size() != addressWriteOperands.size() - 2)
            {
                ++stats.skipMalformed;
                return std::nullopt;
            }
            candidate.eventEdges.assign(addrEdges->begin(), addrEdges->end());
            candidate.events.assign(addressWriteOperands.begin() + 2, addressWriteOperands.end());

            const auto memWriteIt = index.memoryWritePorts.find(*memorySymbol);
            const std::size_t memWriteCount = memWriteIt == index.memoryWritePorts.end() ? 0 : memWriteIt->second.size();
            if (memWriteCount == 0)
            {
                if (keepDeclaredSymbols && graph.isDeclaredSymbol(graph.operationSymbol(addressRegOp)))
                {
                    ++stats.skipDeclaredSymbol;
                    return std::nullopt;
                }
                candidate.mode = Candidate::Mode::Rom;
                return candidate;
            }
            if (memWriteCount > 1)
            {
                ++stats.skipMultiwriteMemory;
                return std::nullopt;
            }

            const OperationId memoryWriteId = memWriteIt->second.front();
            const auto memoryWriteOperands = graph.opOperands(memoryWriteId);
            const std::optional<std::size_t> memEventStart =
                ::wolvrix::lib::dialect::grh::firstEventOperandIndex(graph, memoryWriteId);
            // One address index is required: layouts are
            //   WriteArray:     [cond, addr, data, events...]
            //   WriteArrayMask: [cond, addr, data, mask, events...]
            if (!memEventStart)
            {
                ++stats.skipMalformed;
                return std::nullopt;
            }
            const bool memWriteHasMask =
                graph.opKind(memoryWriteId) == ::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort;
            if (*memEventStart != (memWriteHasMask ? 4 : 3))
            {
                ++stats.skipMalformed;
                return std::nullopt;
            }
            const auto memEdges = getAttr<std::vector<std::string>>(graph, memoryWriteId, "eventEdge");
            if (!memEdges || memEdges->size() != memoryWriteOperands.size() - *memEventStart)
            {
                ++stats.skipMalformed;
                return std::nullopt;
            }
            if (!valueEq(candidate.events,
                         memoryWriteOperands.subspan(*memEventStart)) ||
                !std::equal(memEdges->begin(), memEdges->end(), candidate.eventEdges.begin(), candidate.eventEdges.end()))
            {
                ++stats.skipMismatchedEventDomain;
                return std::nullopt;
            }
            if (memWriteHasMask &&
                !isFullMaskConst(graph, memoryWriteOperands[*memEventStart - 1], dataWidth))
            {
                ++stats.skipWriteportPartialMask;
                return std::nullopt;
            }
            if (graph.valueWidth(memoryWriteOperands[1]) != addrWidth ||
                graph.valueWidth(memoryWriteOperands[*memEventStart - (memWriteHasMask ? 2 : 1)]) != dataWidth)
            {
                ++stats.skipMalformed;
                return std::nullopt;
            }

            candidate.mode = Candidate::Mode::SimpleRam;
            candidate.memoryWriteOp = memoryWriteId;
            candidate.memoryWriteEnable = memoryWriteOperands[0];
            candidate.memoryWriteAddress = memoryWriteOperands[1];
            candidate.memoryWriteData = memoryWriteOperands[*memEventStart - (memWriteHasMask ? 2 : 1)];
            return candidate;
        }

        bool rewriteRomCandidate(wolvrix::lib::core::Graph &graph, ::wolvrix::lib::dialect::grh::WriterOrder& writerOrder,
                                 const Candidate &candidate)
        {
            const std::string dataRegSymbol = makeUniqueSymbol(graph,
                                                               candidate.memorySymbol + "$retime_data");
            createRegisterDecl(graph,
                               dataRegSymbol,
                               {candidate.dataType, candidate.dataWidth, candidate.dataSigned},
                               candidate.dataInitValue,
                               "rom_data_reg");

            const ValueId memData = createMemoryReadPort(graph,
                                                         candidate.memorySymbol,
                                                         candidate.nextAddress,
                                                         candidate.dataWidth,
                                                         candidate.dataSigned,
                                                         candidate.dataType,
                                                         "rom_mem_read");
            createRegisterWritePort(graph,
                                    writerOrder,
                                    dataRegSymbol,
                                    candidate.addressEnable,
                                    memData,
                                    candidate.events,
                                    candidate.eventEdges,
                                    "rom_data_write");
            const ValueId dataOut = createRegisterReadPort(graph,
                                                           dataRegSymbol,
                                                           candidate.dataWidth,
                                                           candidate.dataSigned,
                                                           candidate.dataType,
                                                           "rom_data_read");

            const auto replacement = ingest::node::redirectRoots(graph, candidate.readResult, dataOut);
            const auto view = ::wolvrix::lib::dialect::grh::replaceAllUsesWithView(graph, candidate.readResult, replacement);
            rebindOutputPorts(graph, candidate.readResult, view);

            if (!graph.eraseOp(candidate.memoryReadOp))
            {
                return false;
            }
            if (!graph.eraseOp(candidate.addressReadOp))
            {
                return false;
            }
            if (!graph.eraseOp(candidate.addressWriteOp))
            {
                return false;
            }
            if (!graph.eraseOp(candidate.addressRegisterOp))
            {
                return false;
            }
            return true;
        }

        bool rewriteSimpleRamCandidate(wolvrix::lib::core::Graph &graph, ::wolvrix::lib::dialect::grh::WriterOrder& writerOrder,
                                       const Candidate &candidate)
        {
            const std::string dataRegSymbol = makeUniqueSymbol(graph,
                                                               candidate.memorySymbol + "$retime_data");
            createRegisterDecl(graph,
                               dataRegSymbol,
                               {candidate.dataType, candidate.dataWidth, candidate.dataSigned},
                               candidate.dataInitValue,
                               "ram_data_reg");

            const ValueId selectedAddr = createMux(graph,
                                                   candidate.addressEnable,
                                                   candidate.nextAddress,
                                                   candidate.addressValue,
                                                   candidate.addrWidth,
                                                   false,
                                                   ValueType::Logic,
                                                   "sel_addr_next");
            const ValueId memData = createMemoryReadPort(graph,
                                                         candidate.memorySymbol,
                                                         selectedAddr,
                                                         candidate.dataWidth,
                                                         candidate.dataSigned,
                                                         candidate.dataType,
                                                         "ram_mem_read");
            const ValueId writeAddrEq = createBinaryOp(graph,
                                                       ::wolvrix::lib::dialect::grh::op::eq,
                                                       candidate.memoryWriteAddress,
                                                       selectedAddr,
                                                       1,
                                                       false,
                                                       ValueType::Logic,
                                                       "write_hit_eq");
            const ValueId writeHit = createBinaryOp(graph,
                                                    ::wolvrix::lib::dialect::grh::op::logicAnd,
                                                    candidate.memoryWriteEnable,
                                                    writeAddrEq,
                                                    1,
                                                    false,
                                                    ValueType::Logic,
                                                    "write_hit");
            const ValueId dataEnable = createBinaryOp(graph,
                                                      ::wolvrix::lib::dialect::grh::op::logicOr,
                                                      candidate.addressEnable,
                                                      writeHit,
                                                      1,
                                                      false,
                                                      ValueType::Logic,
                                                      "data_enable");
            const ValueId nextData = createMux(graph,
                                               writeHit,
                                               candidate.memoryWriteData,
                                               memData,
                                               candidate.dataWidth,
                                               candidate.dataSigned,
                                               candidate.dataType,
                                               "data_refresh");
            createRegisterWritePort(graph,
                                    writerOrder,
                                    dataRegSymbol,
                                    dataEnable,
                                    nextData,
                                    candidate.events,
                                    candidate.eventEdges,
                                    "ram_data_write");
            const ValueId dataOut = createRegisterReadPort(graph,
                                                           dataRegSymbol,
                                                           candidate.dataWidth,
                                                           candidate.dataSigned,
                                                           candidate.dataType,
                                                           "ram_data_read");

            const auto replacement = ingest::node::redirectRoots(graph, candidate.readResult, dataOut);
            const auto view = ::wolvrix::lib::dialect::grh::replaceAllUsesWithView(graph, candidate.readResult, replacement);
            rebindOutputPorts(graph, candidate.readResult, view);
            if (!graph.eraseOp(candidate.memoryReadOp))
            {
                return false;
            }
            return true;
        }
    } // namespace

    MemoryReadRetimePass::MemoryReadRetimePass()
        : core::Pass("memory-read-retime",
               "memory-read-retime",
               "Retime dedicated memory address registers to data side when behavior is preserved", detail::validateRtlInputWithoutSemanticPartitions)
    {
    }

    core::PassResult MemoryReadRetimePass::run()
    {
        core::PassResult result;
        Stats stats;
        for (wolvrix::lib::core::Graph* selected : graphs())
        {
            auto &graph = *selected;
            const GraphIndex index = buildGraphIndex(graph);
            std::vector<Candidate> candidates;
            for (const OperationId opId : graph.operations())
            {
                if (graph.opKind(opId) != ::wolvrix::lib::dialect::grh::op::registerReadArrayPort)
                {
                    continue;
                }
                ++stats.totalReadPorts;
                try {
                    auto candidate = matchCandidate(graph, index, opId, keepDeclaredSymbols(), stats);
                    if (candidate) {
                        ++stats.candidates;
                        candidates.push_back(std::move(*candidate));
                    }
                } catch (const std::invalid_argument& failure) {
                    error(graph, graph.getOperation(opId), failure.what());
                    result.failed = true;
                }
            }

            if (result.failed) return result;
            ::wolvrix::lib::dialect::grh::WriterOrder writerOrder;
            for (const auto &candidate : candidates)
            {
                if (!opStillAlive(graph, candidate.memoryReadOp))
                {
                    continue;
                }
                const bool changed = candidate.mode == Candidate::Mode::Rom
                                         ? rewriteRomCandidate(graph, writerOrder, candidate)
                                         : rewriteSimpleRamCandidate(graph, writerOrder, candidate);
                if (!changed)
                {
                    error(graph, graph.getOperation(candidate.memoryReadOp), "failed to rewrite candidate");
                    result.failed = true;
                    continue;
                }
                result.changed = true;
                ++stats.retimed;
                if (candidate.mode == Candidate::Mode::Rom)
                {
                    ++stats.retimedRom;
                }
                else
                {
                    ++stats.retimedSimpleRam;
                }
            }
        }

        result.graphData = stats;
        if (!graphKernel()) finishGraphKernels(std::span<const core::PassResult>(&result, 1));
        return result;
    }

    void MemoryReadRetimePass::finishGraphKernels(std::span<const core::PassResult> results)
    {
        Stats stats;
        for (const auto& result : results) {
            const auto* item = std::any_cast<Stats>(&result.graphData);
            if (!item) continue;
            stats.totalReadPorts += item->totalReadPorts;
            stats.candidates += item->candidates;
            stats.retimed += item->retimed;
            stats.retimedRom += item->retimedRom;
            stats.retimedSimpleRam += item->retimedSimpleRam;
            stats.skipNonRegisterAddr += item->skipNonRegisterAddr;
            stats.skipMultiwriteAddrReg += item->skipMultiwriteAddrReg;
            stats.skipPartialMask += item->skipPartialMask;
            stats.skipAddrFanout += item->skipAddrFanout;
            stats.skipMultiwriteMemory += item->skipMultiwriteMemory;
            stats.skipWriteportPartialMask += item->skipWriteportPartialMask;
            stats.skipMismatchedEventDomain += item->skipMismatchedEventDomain;
            stats.skipDeclaredSymbol += item->skipDeclaredSymbol;
            stats.skipMalformed += item->skipMalformed;
        }
        logInfo("memory-read-retime: readport_total=" + std::to_string(stats.totalReadPorts) +
                " candidate=" + std::to_string(stats.candidates) +
                " retimed=" + std::to_string(stats.retimed) +
                " retimed_rom=" + std::to_string(stats.retimedRom) +
                " retimed_simple_ram=" + std::to_string(stats.retimedSimpleRam) +
                " skip_non_register_addr=" + std::to_string(stats.skipNonRegisterAddr) +
                " skip_multiwrite_addr_reg=" + std::to_string(stats.skipMultiwriteAddrReg) +
                " skip_partial_mask=" + std::to_string(stats.skipPartialMask) +
                " skip_addr_fanout=" + std::to_string(stats.skipAddrFanout) +
                " skip_multiwrite_memory=" + std::to_string(stats.skipMultiwriteMemory) +
                " skip_writeport_partial_mask=" + std::to_string(stats.skipWriteportPartialMask) +
                " skip_mismatched_event_domain=" + std::to_string(stats.skipMismatchedEventDomain) +
                " skip_declared_symbol=" + std::to_string(stats.skipDeclaredSymbol) +
                " skip_malformed=" + std::to_string(stats.skipMalformed));
    }

} // namespace wolvrix::lib::transform
