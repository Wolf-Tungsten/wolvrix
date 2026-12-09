#include "transform/repcut_cost_model.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"

#include "slang/numeric/SVInt.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <optional>
#include <stdexcept>

namespace wolvrix::lib::transform
{
    namespace
    {
        using core::OperationKind;
        namespace grhOp = dialect::grh::op;

        template <typename T>
        auto getAttr(const core::Graph &graph, core::OperationId op, std::string_view key)
            -> std::optional<core::AttrValueView::Borrowed<T>>
        {
            const auto attr = graph.opAttrRange(op).find(key);
            return attr ? attr->value().get<T>() : std::nullopt;
        }

        bool legacyIsCombOp(const core::Graph &graph, core::OperationId opId)
        {
            const OperationKind kind = graph.opKind(opId);
            const bool kindEligible =
                kind == grhOp::systemFunction ||
                (kind >= grhOp::constant && kind <= grhOp::sliceArray) ||
                kind == grhOp::registerReadArrayPort || kind == grhOp::combArrayUpdate;
            if (!kindEligible)
            {
                return false;
            }
            if (const auto edges = getAttr<std::vector<std::string>>(graph, opId, "eventEdge"); edges && !edges->empty())
            {
                return false;
            }
            if (kind == grhOp::systemFunction)
            {
                return !getAttr<bool>(graph, opId, "hasSideEffects").value_or(false);
            }
            return true;
        }

        int32_t safeValueWidth(const wolvrix::lib::core::Graph &graph, wolvrix::lib::core::ValueId value)
        {
            if (!value.valid())
            {
                return 1;
            }
            const int32_t width = graph.valueWidth(value);
            return width > 0 ? width : 1;
        }

        int32_t getResultWidth(const wolvrix::lib::core::Graph &graph, core::OperationId opId)
        {
            const auto results = graph.opResults(opId);
            if (results.empty())
            {
                return 1;
            }
            int32_t maxWidth = 1;
            for (const auto value : results)
            {
                maxWidth = std::max(maxWidth, safeValueWidth(graph, value));
            }
            return maxWidth;
        }

        int32_t getMaxOperandWidth(const wolvrix::lib::core::Graph &graph, core::OperationId opId)
        {
            int32_t maxWidth = 1;
            for (const auto operand : graph.opOperands(opId))
            {
                maxWidth = std::max(maxWidth, safeValueWidth(graph, operand));
            }
            return maxWidth;
        }

        struct StateWriteWork
        {
            int32_t width;
            int32_t rowWidth;
            std::optional<std::size_t> maskIndex;
            bool array;

            uint64_t wordCount(uint32_t wordBits) const
            {
                return static_cast<uint64_t>(width / rowWidth) *
                       ((static_cast<uint32_t>(rowWidth) + wordBits - 1u) / wordBits);
            }
        };

        std::optional<StateWriteWork> stateWriteWork(const core::Graph &graph, core::OperationId opId)
        {
            const auto kind = graph.opKind(opId);
            if (!dialect::grh::isRegisterWritePortKind(kind) && kind != grhOp::latchWritePort)
                return std::nullopt;
            const bool masked = kind == grhOp::latchWritePort || kind == grhOp::registerWriteMaskPort ||
                                kind == grhOp::registerWriteArrayMaskPort;
            const bool indexed = kind == grhOp::registerWriteArrayPort || kind == grhOp::registerWriteArrayMaskPort;
            const auto operands = graph.opOperands(opId);
            const auto eventStart = dialect::grh::firstEventOperandIndex(graph, opId);
            if (!eventStart) return std::nullopt;
            const std::size_t dataIndex = *eventStart - (masked ? 2u : 1u);
            const auto width = safeValueWidth(graph, operands[dataIndex]);
            StateWriteWork work{width, width, masked ? std::optional(dataIndex + 1u) : std::nullopt, indexed};
            if (const auto symbol = getAttr<std::string>(graph, opId, "regSymbol"))
            {
                const auto declaration = graph.findOperation(*symbol);
                if (declaration.valid() && graph.opKind(declaration) == grhOp::registerDecl)
                {
                    const auto shape = getAttr<std::vector<int64_t>>(graph, declaration, "shape");
                    if (shape && !shape->empty())
                    {
                        const auto type = dialect::grh::stateLogicalType(graph, declaration);
                        work.array = true;
                        work.rowWidth = type.leafWidth();
                        if (kind == grhOp::registerFillPort) work.width = type.width;
                        if (work.width < work.rowWidth || work.width % work.rowWidth != 0)
                            return std::nullopt;
                    }
                }
            }
            return work;
        }

        uint32_t legacyWeight(const core::Graph &graph, core::OperationId opId)
        {
            const OperationKind kind = graph.opKind(opId);
            uint32_t weight = 1;
            switch (kind)
            {
            case grhOp::constant:
                weight = 1;
                break;
            case grhOp::add:
            case grhOp::sub:
                weight = 2;
                break;
            case grhOp::mul:
                weight = 4;
                break;
            case grhOp::div:
            case grhOp::mod:
                weight = 6;
                break;
            case grhOp::eq:
            case grhOp::ne:
            case grhOp::caseEq:
            case grhOp::caseNe:
            case grhOp::wildcardEq:
            case grhOp::wildcardNe:
            case grhOp::lt:
            case grhOp::le:
            case grhOp::gt:
            case grhOp::ge:
                weight = 2;
                break;
            case grhOp::shl:
            case grhOp::lShr:
            case grhOp::aShr:
                weight = 2;
                break;
            case grhOp::bitAnd:
            case grhOp::bitOr:
            case grhOp::bitXor:
            case grhOp::bitXnor:
            case grhOp::bitNot:
            case grhOp::logicAnd:
            case grhOp::logicOr:
            case grhOp::logicNot:
            case grhOp::reduceAnd:
            case grhOp::reduceOr:
            case grhOp::reduceXor:
            case grhOp::reduceNor:
            case grhOp::reduceNand:
            case grhOp::reduceXnor:
                weight = (static_cast<uint32_t>(getResultWidth(graph, opId)) + 63u) / 64u;
                weight = std::max(weight, 1u);
                break;
            case grhOp::mux:
            {
                const uint32_t nWords = (static_cast<uint32_t>(getResultWidth(graph, opId)) + 63u) / 64u;
                weight = std::max(1u, nWords * 6u);
                break;
            }
            case grhOp::concat:
            case grhOp::arrayCreate:
                weight = std::max<uint32_t>(1u, static_cast<uint32_t>(graph.opOperands(opId).size()));
                break;
            case grhOp::replicate:
                weight = 2;
                break;
            case grhOp::sliceStatic:
            case grhOp::sliceDynamic:
            case grhOp::sliceArray:
                weight = 1;
                break;
            case grhOp::registerReadArrayPort:
                weight = 4;
                break;
            case grhOp::registerWriteMaskPort:
            case grhOp::latchWritePort:
            case grhOp::registerWritePort:
            case grhOp::registerWriteArrayPort:
            case grhOp::registerWriteArrayMaskPort:
            case grhOp::registerFillPort:
            {
                if (const auto write = stateWriteWork(graph, opId))
                {
                    weight = static_cast<uint32_t>(write->wordCount(64) + (write->array ? 2u : 1u));
                }
                break;
            }
            default:
            {
                if (legacyIsCombOp(graph, opId))
                {
                    const uint32_t widthScaled = (static_cast<uint32_t>(getMaxOperandWidth(graph, opId)) + 63u) / 64u;
                    weight = std::max(1u, widthScaled);
                }
                else
                {
                    weight = 1;
                }
                break;
            }
            }

            auto getResultFanout = [&](core::OperationId curOpId) -> std::size_t {
                std::size_t totalFanout = 0;
                for (const auto resultValue : graph.opResults(curOpId))
                {
                    if (!resultValue.valid())
                    {
                        continue;
                    }
                    totalFanout += graph.valueUsers(resultValue).size();
                }
                return totalFanout;
            };

            auto isWideLogicSensitiveKind = [](wolvrix::lib::core::OperationKind k) noexcept {
                switch (k)
                {
                case grhOp::eq:
                case grhOp::ne:
                case grhOp::caseEq:
                case grhOp::caseNe:
                case grhOp::wildcardEq:
                case grhOp::wildcardNe:
                case grhOp::lt:
                case grhOp::le:
                case grhOp::gt:
                case grhOp::ge:
                case grhOp::bitAnd:
                case grhOp::bitOr:
                case grhOp::bitXor:
                case grhOp::bitXnor:
                case grhOp::bitNot:
                case grhOp::logicAnd:
                case grhOp::logicOr:
                case grhOp::logicNot:
                case grhOp::reduceAnd:
                case grhOp::reduceOr:
                case grhOp::reduceXor:
                case grhOp::reduceNor:
                case grhOp::reduceNand:
                case grhOp::reduceXnor:
                case grhOp::mux:
                    return true;
                default:
                    return false;
                }
            };

            const int32_t clampedResultWidth = std::max(1, getResultWidth(graph, opId));
            const auto resultWords = (static_cast<uint32_t>(clampedResultWidth) + 63u) / 64u;
            double fanoutScale = 1.0 + 0.12 * std::log2(1.0 + static_cast<double>(getResultFanout(opId)));
            double widthScale = 1.0;
            if (resultWords == 2)
            {
                widthScale = 1.15;
            }
            else if (resultWords >= 3 && resultWords <= 4)
            {
                widthScale = 1.30;
            }
            else if (resultWords > 4)
            {
                widthScale = 1.50;
            }
            const double specialScale = isWideLogicSensitiveKind(kind) ? widthScale : 1.0;
            const double scaledWeight =
                static_cast<double>(std::max(1u, weight)) * std::max(1.0, fanoutScale) * std::max(1.0, specialScale);

            const std::size_t roundedWeight =
                (scaledWeight <= 1.0) ? 1u : static_cast<std::size_t>(std::llround(scaledWeight));

            return static_cast<uint32_t>(std::min<std::size_t>(roundedWeight, std::numeric_limits<uint32_t>::max() - 1u));
        }

        uint64_t workWords(int32_t width)
        {
            // Verilator uses native integers through 64 bits, then 32-bit WData limbs.
            return width <= 64 ? 1u : (static_cast<uint64_t>(width) + 31u) / 32u;
        }

        std::optional<uint64_t> constantMaskOnes(
            const core::Graph &graph, core::OperationId opId, std::size_t index, int32_t width)
        {
            const auto operands = graph.opOperands(opId);
            if (index >= operands.size())
                return std::nullopt;
            const auto def = graph.valueDef(operands[index]);
            if (!def.valid() || graph.opKind(def) != grhOp::constant)
                return std::nullopt;
            const auto literal = getAttr<std::string>(graph, def, "constValue");
            if (!literal)
                return std::nullopt;
            if (*literal == "'0")
                return 0;
            // Other unbased literals are left conservative until emitter handling is aligned.
            try
            {
                auto bits = slang::SVInt::fromString(*literal).resize(width);
                if (!bits.hasUnknown())
                    return bits.countOnes();
            }
            catch (const std::exception &)
            {
                // Unrecognized constants retain the conservative dynamic-mask rule.
            }
            return std::nullopt;
        }

        std::optional<uint64_t> constantMaskRuns(
            const core::Graph &graph, core::OperationId opId, std::size_t index, int32_t width)
        {
            const auto operands = graph.opOperands(opId);
            if (index >= operands.size())
                return std::nullopt;
            const auto def = graph.valueDef(operands[index]);
            if (!def.valid() || graph.opKind(def) != grhOp::constant)
                return std::nullopt;
            const auto literal = getAttr<std::string>(graph, def, "constValue");
            if (!literal || width <= 0)
                return std::nullopt;
            if (*literal == "'0")
                return 0;
            try
            {
                auto bits = slang::SVInt::fromString(*literal).resize(width);
                if (bits.hasUnknown())
                    return std::nullopt;
                uint64_t runs = 0;
                bool inRun = false;
                for (int32_t bit = 0; bit < width; ++bit)
                {
                    const bool one = bits[static_cast<std::size_t>(bit)].toChar() == '1';
                    if (one && !inRun)
                    {
                        ++runs;
                    }
                    inRun = one;
                }
                return runs;
            }
            catch (const std::exception &)
            {
                return std::nullopt;
            }
        }

        std::optional<uint64_t> constantUnsignedValue(
            const core::Graph &graph, core::OperationId opId, std::size_t index)
        {
            const auto operands = graph.opOperands(opId);
            if (index >= operands.size())
                return std::nullopt;
            const auto def = graph.valueDef(operands[index]);
            if (!def.valid() || graph.opKind(def) != grhOp::constant)
                return std::nullopt;
            const auto literal = getAttr<std::string>(graph, def, "constValue");
            if (!literal)
                return std::nullopt;
            try
            {
                const auto bits = slang::SVInt::fromString(*literal);
                if (bits.hasUnknown())
                    return std::nullopt;
                uint64_t value = 0;
                const auto width = bits.getBitWidth();
                for (std::size_t bit = 0; bit < width; ++bit)
                {
                    if (bits[bit].toChar() != '1')
                        continue;
                    if (bit >= 64)
                        return std::numeric_limits<uint64_t>::max();
                    value |= uint64_t{1} << bit;
                }
                return value;
            }
            catch (const std::exception &)
            {
                return std::nullopt;
            }
        }

        std::optional<uint64_t> verilatorWeight(const core::Graph &graph, core::OperationId opId)
        {
            const OperationKind kind = graph.opKind(opId);
            const auto resultWidth = getResultWidth(graph, opId);
            const auto operandWidth = getMaxOperandWidth(graph, opId);
            const uint64_t outWords = workWords(resultWidth);
            const uint64_t inWords = workWords(operandWidth);
            switch (kind)
            {
            case grhOp::add:
            case grhOp::sub:
                return 2u * outWords;
            case grhOp::bitAnd:
            case grhOp::bitOr:
            case grhOp::bitXor:
            case grhOp::bitXnor:
            case grhOp::bitNot:
            case grhOp::assign:
            case grhOp::replicate:
                return outWords;
            case grhOp::reduceAnd:
            case grhOp::reduceOr:
            case grhOp::reduceNor:
            case grhOp::reduceNand:
            case grhOp::logicNot:
                return inWords;
            case grhOp::reduceXor:
            case grhOp::reduceXnor:
                return 2u * inWords;
            case grhOp::logicAnd:
            case grhOp::logicOr:
            {
                uint64_t words = 0;
                for (const auto operand : graph.opOperands(opId))
                    words += workWords(safeValueWidth(graph, operand));
                return words + 1u;
            }
            case grhOp::eq:
            case grhOp::ne:
            case grhOp::caseEq:
            case grhOp::caseNe:
            case grhOp::wildcardEq:
            case grhOp::wildcardNe:
            case grhOp::lt:
            case grhOp::le:
            case grhOp::gt:
            case grhOp::ge:
                return 2u * inWords;
            case grhOp::mux:
                return 1u + outWords;
            case grhOp::concat:
            case grhOp::arrayCreate:
                return outWords + graph.opOperands(opId).size();
            case grhOp::shl:
            case grhOp::lShr:
            case grhOp::aShr:
                return 2u * outWords;
            case grhOp::sliceStatic:
                return outWords;
            case grhOp::sliceDynamic:
                return 2u + 2u * outWords;
            case grhOp::sliceArray:
                // A narrow indexed select reads adjacent words, not the entire input.
                return 1u + 2u * outWords + graph.opOperands(opId).size();
            case grhOp::registerWritePort:
            case grhOp::registerWriteMaskPort:
            case grhOp::latchWritePort:
            case grhOp::registerWriteArrayPort:
            case grhOp::registerWriteArrayMaskPort:
            case grhOp::registerFillPort:
            {
                const auto write = stateWriteWork(graph, opId);
                if (!write) return std::nullopt;
                const auto width = static_cast<uint64_t>(write->width);
                const uint64_t words = workWords(write->rowWidth) * (write->width / write->rowWidth);
                if (!write->maskIndex) return 1u + words;
                const auto ones = constantMaskOnes(graph, opId, *write->maskIndex, write->width);
                if (ones && *ones == 0)
                    return 1u;
                if (ones && *ones == width)
                    return 1u + words;
                if (write->array)
                {
                    // The SV emitter emits per-bit writes for a partial/dynamic memory mask.
                    return 1u + (ones ? *ones : 2u * width);
                }
                // Partial register/latch writes may be coalesced by the backend.
                // Keep legacy until generated-code probes establish their lowering cost.
                return std::nullopt;
            }
            default:
                // Multiplication, division, memory reads and effects need separate calibration.
                return std::nullopt;
            }
        }

        uint64_t grhsimWords(int32_t width)
        {
            return (static_cast<uint64_t>(width) + 63u) / 64u;
        }

        uint64_t grhsimBoundaryStorageWeight(const core::Graph &graph, core::OperationId opId)
        {
            // Scheduling is not available before partitioning. Distinct
            // consumers are a structural proxy for a supernode boundary;
            // a staged-write operand definitely survives the compute phase.
            // Constants, aliases and direct state views do not create stores.
            const OperationKind kind = graph.opKind(opId);
            if (kind == grhOp::constant ||
                kind == grhOp::assign ||
                !legacyIsCombOp(graph, opId))
                return 0u;
            uint64_t weight = 0u;
            for (const auto result : graph.opResults(opId))
            {
                if (graph.valueType(result) != core::ValueType::Logic)
                    continue;
                core::OperationId firstUser;
                bool distinctConsumers = false;
                bool staged = false;
                for (const auto &user : graph.valueUsers(result))
                {
                    if (!user.operation.valid())
                        continue;
                    if (!firstUser.valid())
                        firstUser = user.operation;
                    else if (firstUser != user.operation)
                        distinctConsumers = true;
                    const auto uKind = graph.opKind(user.operation);
                    staged |= dialect::grh::isRegisterWritePortKind(uKind) || uKind == grhOp::latchWritePort;
                    if (distinctConsumers)
                        break;
                }
                const auto words = grhsimWords(safeValueWidth(graph, result));
                // Old-value comparison, persistent store and dirty marking.
                // A local value used twice by ONE operation is not a boundary.
                if (distinctConsumers)
                    weight += 2u * words + 1u;
                else if (staged)
                    weight += words;
            }
            return weight;
        }

        std::optional<uint64_t> grhsimWeight(const core::Graph &graph, core::OperationId opId)
        {
            // Static work per activation, not a prediction of toggle frequency.
            // Do not charge per-bit SV staging or Verilator's 32-bit WData here.
            const OperationKind kind = graph.opKind(opId);
            const uint64_t outWords = grhsimWords(getResultWidth(graph, opId));
            const uint64_t inWords = grhsimWords(getMaxOperandWidth(graph, opId));
            switch (kind)
            {
            case grhOp::constant:
            case grhOp::registerDecl:
            case grhOp::latch:
                // Solver weights must remain positive; storage declarations and
                // folded constants have no recurring word-copy work.
                return 1u;
            case grhOp::assign:
            case grhOp::registerReadPort:
            case grhOp::latchReadPort:
            case grhOp::bitAnd:
            case grhOp::bitOr:
            case grhOp::bitXor:
            case grhOp::bitXnor:
            case grhOp::bitNot:
            case grhOp::sliceStatic:
                return outWords;
            case grhOp::add:
            case grhOp::sub:
                // Native integer through 64 bits, carry propagation above it.
                return outWords == 1u ? 1u : 3u * outWords;
            case grhOp::mul:
                return outWords == 1u ? 3u : 3u * outWords * outWords;
            case grhOp::div:
            case grhOp::mod:
                return outWords == 1u ? 8u : 64u * outWords * outWords;
            case grhOp::reduceAnd:
            case grhOp::reduceOr:
            case grhOp::reduceNor:
            case grhOp::reduceNand:
            case grhOp::logicNot:
                return inWords;
            case grhOp::reduceXor:
            case grhOp::reduceXnor:
                return 2u * inWords;
            case grhOp::logicAnd:
            case grhOp::logicOr:
            {
                uint64_t words = 1u;
                for (const auto value : graph.opOperands(opId))
                {
                    // Boolean inputs need no extra truth-value conversion.
                    const int32_t w = safeValueWidth(graph, value);
                    if (w > 1)
                        words += grhsimWords(w);
                }
                return words;
            }
            case grhOp::eq:
            case grhOp::ne:
            case grhOp::caseEq:
            case grhOp::caseNe:
            case grhOp::wildcardEq:
            case grhOp::wildcardNe:
            case grhOp::lt:
            case grhOp::le:
            case grhOp::gt:
            case grhOp::ge:
                return inWords == 1u ? 1u : 2u * inWords;
            case grhOp::mux:
                return 1u + outWords;
            case grhOp::concat:
            case grhOp::arrayCreate:
            {
                uint64_t words = 0;
                for (const auto value : graph.opOperands(opId))
                    words += grhsimWords(safeValueWidth(graph, value));
                // Word-wise insertion, not one iteration per result bit.
                return outWords + words;
            }
            case grhOp::replicate:
                return 2u * outWords;
            case grhOp::shl:
            case grhOp::lShr:
            case grhOp::aShr:
                return constantUnsignedValue(graph, opId, 1) ? outWords : 2u * outWords;
            case grhOp::sliceDynamic:
                return 2u + 2u * outWords;
            case grhOp::sliceArray:
                return 2u * outWords + graph.opOperands(opId).size();
            case grhOp::registerReadArrayPort:
                return 1u + outWords + graph.opOperands(opId).size();
            case grhOp::registerWritePort:
            case grhOp::registerWriteMaskPort:
            case grhOp::latchWritePort:
            case grhOp::registerWriteArrayPort:
            case grhOp::registerWriteArrayMaskPort:
            case grhOp::registerFillPort:
            {
                const auto write = stateWriteWork(graph, opId);
                if (!write) return std::nullopt;
                const auto width = static_cast<uint64_t>(write->width);
                const auto ones = write->maskIndex ? constantMaskOnes(graph, opId, *write->maskIndex, write->width)
                                                   : std::optional{width};
                if (ones && *ones == 0u)
                    return 1u;
                // Staging, state comparison and commit copy, plus the shared
                // enable/dirty-activation bookkeeping. Partial masks add a
                // word-wise merge; they never imply a per-bit write loop.
                const uint64_t wordPasses = ones && *ones == width ? 3u : 5u;
                return 2u + wordPasses * write->wordCount(64);
            }
            default:
                // DPI/system effects and unfamiliar kinds retain an explicit
                // fallback; their external work cannot be inferred from GRH.
                return std::nullopt;
            }
        }

        std::optional<uint64_t> verilatorLoweredWeight(const core::Graph &graph, core::OperationId opId)
        {
            const OperationKind kind = graph.opKind(opId);
            const auto resultWidth = getResultWidth(graph, opId);
            const uint64_t outWords = workWords(resultWidth);
            switch (kind)
            {
            case grhOp::shl:
            case grhOp::lShr:
            case grhOp::aShr:
                // A constant shift is folded to a fixed shift/mask sequence by
                // the generated-code compiler.  Keep one word of expression
                // overhead instead of charging the dynamic-shift path twice.
                return constantUnsignedValue(graph, opId, 1) ? 1u + outWords : 2u * outWords;
            case grhOp::registerWritePort:
            case grhOp::registerWriteMaskPort:
            case grhOp::latchWritePort:
            case grhOp::registerWriteArrayPort:
            case grhOp::registerWriteArrayMaskPort:
            case grhOp::registerFillPort:
            {
                const auto write = stateWriteWork(graph, opId);
                if (!write) return std::nullopt;
                const uint64_t words = workWords(write->rowWidth) * (write->width / write->rowWidth);
                if (!write->maskIndex) return 1u + words;
                const auto runs = constantMaskRuns(graph, opId, *write->maskIndex, write->width);
                if (!runs)
                {
                    // Unknown/dynamic masks still use the conservative bit
                    // staging estimate used by verilator-v1.
                    return write->array ? std::optional<uint64_t>(1u + 2u * static_cast<uint64_t>(write->width))
                                        : std::nullopt;
                }
                if (*runs == 0)
                    return 1u;
                if (*runs == 1)
                {
                    // One contiguous run is emitted as one NBA/part-select;
                    // the run width is approximated by the enclosing data word
                    // count, which is available before C++ generation.
                    return 1u + words;
                }
                return 1u + *runs + words;
            }
            default:
                return verilatorWeight(graph, opId);
            }
        }
    }

    std::string_view repcutCostModelName(RepcutCostModel model)
    {
        switch (model)
        {
        case RepcutCostModel::kLegacy: return "legacy";
        case RepcutCostModel::kVerilatorV1: return "verilator-v1";
        case RepcutCostModel::kVerilatorLoweredV1: return "verilator-lowered-v1";
        case RepcutCostModel::kGrhsimV1: return "grhsim-v1";
        }
        return "unknown";
    }

    RepcutOperationCost estimateRepcutOperationCost(
        const core::Graph &graph, core::OperationId opId, RepcutCostModel model)
    {
        if (model == RepcutCostModel::kLegacy)
            return {legacyWeight(graph, opId), false};
        if (model == RepcutCostModel::kGrhsimV1)
        {
            if (const auto weight = grhsimWeight(graph, opId))
            {
                return {static_cast<uint32_t>(std::clamp<uint64_t>(
                            *weight + grhsimBoundaryStorageWeight(graph, opId), 1u,
                            std::numeric_limits<uint32_t>::max() - 1u)), false};
            }
            return {legacyWeight(graph, opId), true};
        }
        if (model != RepcutCostModel::kVerilatorV1)
        {
            if (model != RepcutCostModel::kVerilatorLoweredV1)
                throw std::invalid_argument("unknown repcut cost model");
            if (const auto weight = verilatorLoweredWeight(graph, opId))
            {
                return {static_cast<uint32_t>(std::clamp<uint64_t>(
                            *weight, 1u, std::numeric_limits<uint32_t>::max() - 1u)), false};
            }
            return {legacyWeight(graph, opId), true};
        }
        if (const auto weight = verilatorWeight(graph, opId))
        {
            // UINT32_MAX is reserved by the caller as the uncomputed-cache sentinel.
            return {static_cast<uint32_t>(std::clamp<uint64_t>(
                        *weight, 1u, std::numeric_limits<uint32_t>::max() - 1u)), false};
        }
        return {legacyWeight(graph, opId), true};
    }

    RepcutOperationCost estimateRepcutOperationCost(
        const core::Graph &graph, const core::Operation &op, RepcutCostModel model)
    {
        return estimateRepcutOperationCost(graph, op.id(), model);
    }
}
