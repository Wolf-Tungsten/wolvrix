#include "transform/const_fold.hpp"
#include "transform/replay_eval.hpp"
#include "core/detail/rewrite_provenance.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/comb_array_update.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "dialect/grhsim/packed_logic.hpp"
#include "input_validation.hpp"
#include "dirty_worklist.hpp"
#include "ingest/node_attributes.hpp"

#include "core/wolvrix.hpp"
#include "core/transform.hpp"

#include "topo_guard.hpp"
#include "logic_eval.hpp"
#include "scalar-logic.hpp"

#include "slang/numeric/SVInt.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace wolvrix::lib::transform
{

    // Definitions for forward-declared types from the header
    struct ConstantValue
    {
        slang::SVInt value;
        bool hasUnknown = false;
    };

    struct ConstantKey
    {
        std::string literal;
        int32_t width = 0;
        bool isSigned = false;
        wolvrix::lib::core::ValueType type = wolvrix::lib::core::ValueType::Logic;
        wolvrix::lib::core::LogicDomain domain = wolvrix::lib::core::LogicDomain::FourState;
        // Shape is part of the identity: stage-01 values carry it, and
        // downstream shape-aware consumers (grh.sliceArray) reject a flat
        // substitute even when the bits are identical.
        std::vector<int64_t> shape;

        bool operator==(const ConstantKey &other) const
        {
            return width == other.width &&
                   isSigned == other.isSigned &&
                   type == other.type && domain == other.domain &&
                   shape == other.shape &&
                   literal == other.literal;
        }
    };

    struct ConstantKeyHash
    {
        std::size_t operator()(const ConstantKey &key) const
        {
            std::size_t seed = std::hash<std::string>{}(key.literal);
            seed ^= std::hash<int32_t>{}(key.width) + 0x9e3779b9 + (seed << 6) + (seed >> 2);
            seed ^= std::hash<bool>{}(key.isSigned) + 0x9e3779b9 + (seed << 6) + (seed >> 2);
            seed ^= static_cast<std::size_t>(key.type) + 0x9e3779b9 + (seed << 6) + (seed >> 2);
            seed ^= static_cast<std::size_t>(key.domain) + 0x9e3779b9 + (seed << 6) + (seed >> 2);
            for (const int64_t dim : key.shape)
                seed ^= std::hash<int64_t>{}(dim) + 0x9e3779b9 + (seed << 6) + (seed >> 2);
            return seed;
        }
    };

    namespace
    {
        struct FoldOptions
        {
            ConstantFoldOptions::XFoldMode xFold = ConstantFoldOptions::XFoldMode::Known;
            ConstantFoldOptions::Semantics semantics = ConstantFoldOptions::Semantics::FourState;
        };

        using ConstantStore = std::unordered_map<wolvrix::lib::core::ValueId, ConstantValue, wolvrix::lib::core::ValueIdHash>;
        using ConstantPool = std::unordered_map<ConstantKey, wolvrix::lib::core::ValueId, ConstantKeyHash>;

        bool isFoldable(wolvrix::lib::core::OperationKind kind)
        {
            if (dialect::grhsim::isWordOperation(kind)) return true;
            switch (kind)
            {
            case ::wolvrix::lib::dialect::grh::op::systemFunction:
            case ::wolvrix::lib::dialect::grh::op::add:
            case ::wolvrix::lib::dialect::grh::op::sub:
            case ::wolvrix::lib::dialect::grh::op::mul:
            case ::wolvrix::lib::dialect::grh::op::div:
            case ::wolvrix::lib::dialect::grh::op::mod:
            case ::wolvrix::lib::dialect::grh::op::eq:
            case ::wolvrix::lib::dialect::grh::op::ne:
            case ::wolvrix::lib::dialect::grh::op::caseEq:
            case ::wolvrix::lib::dialect::grh::op::caseNe:
            case ::wolvrix::lib::dialect::grh::op::wildcardEq:
            case ::wolvrix::lib::dialect::grh::op::wildcardNe:
            case ::wolvrix::lib::dialect::grh::op::lt:
            case ::wolvrix::lib::dialect::grh::op::le:
            case ::wolvrix::lib::dialect::grh::op::gt:
            case ::wolvrix::lib::dialect::grh::op::ge:
            case ::wolvrix::lib::dialect::grh::op::bitAnd:
            case ::wolvrix::lib::dialect::grh::op::bitOr:
            case ::wolvrix::lib::dialect::grh::op::bitXor:
            case ::wolvrix::lib::dialect::grh::op::bitXnor:
            case ::wolvrix::lib::dialect::grh::op::bitNot:
            case ::wolvrix::lib::dialect::grh::op::logicAnd:
            case ::wolvrix::lib::dialect::grh::op::logicOr:
            case ::wolvrix::lib::dialect::grh::op::logicNot:
            case ::wolvrix::lib::dialect::grh::op::reduceAnd:
            case ::wolvrix::lib::dialect::grh::op::reduceOr:
            case ::wolvrix::lib::dialect::grh::op::reduceXor:
            case ::wolvrix::lib::dialect::grh::op::reduceNor:
            case ::wolvrix::lib::dialect::grh::op::reduceNand:
            case ::wolvrix::lib::dialect::grh::op::reduceXnor:
            case ::wolvrix::lib::dialect::grh::op::shl:
            case ::wolvrix::lib::dialect::grh::op::lShr:
            case ::wolvrix::lib::dialect::grh::op::aShr:
            case ::wolvrix::lib::dialect::grh::op::mux:
            case ::wolvrix::lib::dialect::grh::op::assign:
            case ::wolvrix::lib::dialect::grh::op::concat:
            case ::wolvrix::lib::dialect::grh::op::arrayCreate:
            case ::wolvrix::lib::dialect::grh::op::replicate:
            case ::wolvrix::lib::dialect::grh::op::sliceStatic:
            case ::wolvrix::lib::dialect::grh::op::sliceDynamic:
            case ::wolvrix::lib::dialect::grh::op::sliceArray:
                return true;
            default:
                return false;
            }
        }

        std::optional<std::string> getStringAttr(const wolvrix::lib::core::Graph &graph, const wolvrix::lib::core::Operation &op, std::string_view key)
        {
            (void)graph;
            auto attr = op.attr(key);
            if (!attr)
            {
                return std::nullopt;
            }
            if (const auto *value = std::get_if<std::string>(&*attr))
            {
                return *value;
            }
            return std::nullopt;
        }

        template<class T>
        std::optional<core::AttrValueView::Borrowed<T>> getAttr(const core::Graph &graph, core::OperationId op,
                                                              std::string_view key)
        {
            const auto attr = graph.opAttrRange(op).find(key);
            return attr ? attr->value().get<T>() : std::nullopt;
        }

        bool isValuePortBound(const wolvrix::lib::core::Graph &graph, wolvrix::lib::core::ValueId value)
        {
            // Port binding is indexed on the value itself.  Besides avoiding
            // an O(number-of-ports) scan for every constant result, querying
            // all three predicates preserves the in/out/oe semantics of an
            // inout port.
            return graph.valueIsInput(value) || graph.valueIsOutput(value) ||
                   graph.valueIsInout(value);
        }

        std::optional<ConstantValue> parseConstLiteral(const wolvrix::lib::core::Graph &graph, const wolvrix::lib::core::Operation &op, const wolvrix::lib::core::Value &value, const std::string &literal, const std::function<void(std::string)> &onError)
        {
            if (!literal.empty() && literal.front() == '"')
            {
                return std::nullopt;
            }
            if (!literal.empty() && literal.front() == '$')
            {
                return std::nullopt;
            }
            try
            {
                slang::SVInt parsed = slang::SVInt::fromString(literal);
                if (value.width() <= 0)
                {
                    onError("Value width must be positive for constant propagation: " +
                            graph.valueDisplayName(value.id()));
                    return std::nullopt;
                }
                parsed.setSigned(value.isSigned());
                parsed = parsed.resize(static_cast<slang::bitwidth_t>(value.width()));
                ConstantValue result{parsed, parsed.hasUnknown()};
                return result;
            }
            catch (const std::exception &ex)
            {
                std::ostringstream oss;
                oss << "Failed to parse constValue '" << literal << "': " << ex.what();
                onError(oss.str());
                return std::nullopt;
            }
        }

        std::optional<ConstantValue> parseConstValue(const wolvrix::lib::core::Graph &graph, const wolvrix::lib::core::Operation &op, const wolvrix::lib::core::Value &value, const std::function<void(std::string)> &onError)
        {
            auto literalOpt = getStringAttr(graph, op, "constValue");
            if (!literalOpt)
            {
                onError("grh.constant missing constValue attribute");
                return std::nullopt;
            }
            return parseConstLiteral(graph, op, value, *literalOpt, onError);
        }

        // Lean variant of parseConstValue: borrows the constValue attribute
        // text from the op's attribute span and reads width/signedness through
        // the Graph's id accessors — no Operation/Value materialization and no
        // literal string copy (stage-07: aggregate reset literals are huge).
        std::optional<ConstantValue> parseConstValueLean(const wolvrix::lib::core::Graph &graph,
                                                         wolvrix::lib::core::OperationId opId,
                                                         wolvrix::lib::core::ValueId valueId,
                                                         const std::function<void(std::string)> &onError)
        {
            std::string_view literal;
            bool found = false;
            for (const auto &kv : graph.opAttrRange(opId))
            {
                if (kv.key() == "constValue")
                {
                    if (const auto text = kv.value().get<std::string>())
                    {
                        literal = *text;
                        found = true;
                    }
                    break;
                }
            }
            if (!found)
            {
                onError("grh.constant missing constValue attribute");
                return std::nullopt;
            }
            if (!literal.empty() && (literal.front() == '"' || literal.front() == '$'))
            {
                return std::nullopt;
            }
            try
            {
                slang::SVInt parsed = slang::SVInt::fromString(literal);
                const int32_t width = graph.valueWidth(valueId);
                if (width <= 0)
                {
                    onError("Value width must be positive for constant propagation");
                    return std::nullopt;
                }
                parsed.setSigned(graph.valueSigned(valueId));
                parsed = parsed.resize(static_cast<slang::bitwidth_t>(width));
                return ConstantValue{parsed, parsed.hasUnknown()};
            }
            catch (const std::exception &ex)
            {
                onError("Failed to parse constValue '" + std::string(literal) + "': " + ex.what());
                return std::nullopt;
            }
        }

        slang::SVInt normalizeToValue(slang::SVInt adjusted, int32_t width, bool isSigned)
        {
            adjusted.setSigned(isSigned);
            if (adjusted.getBitWidth() != static_cast<slang::bitwidth_t>(width))
                adjusted = adjusted.resize(static_cast<slang::bitwidth_t>(width));
            return adjusted;
        }

        slang::SVInt normalizeToValue(const core::Value &value, const slang::SVInt &raw)
        {
            return normalizeToValue(raw, value.width(), value.isSigned());
        }

        std::optional<slang::SVInt> foldBinary(core::OperationKind kind, const slang::SVInt &lhs, const slang::SVInt &rhs)
        {
            switch (kind)
            {
            case ::wolvrix::lib::dialect::grh::op::add:
                return lhs + rhs;
            case ::wolvrix::lib::dialect::grh::op::sub:
                return lhs - rhs;
            case ::wolvrix::lib::dialect::grh::op::mul:
                return lhs * rhs;
            case ::wolvrix::lib::dialect::grh::op::div:
                return lhs / rhs;
            case ::wolvrix::lib::dialect::grh::op::mod:
                return lhs % rhs;
            case ::wolvrix::lib::dialect::grh::op::bitAnd:
                return lhs & rhs;
            case ::wolvrix::lib::dialect::grh::op::bitOr:
                return lhs | rhs;
            case ::wolvrix::lib::dialect::grh::op::bitXor:
                return lhs ^ rhs;
            case ::wolvrix::lib::dialect::grh::op::bitXnor:
                return ~(lhs ^ rhs);
            case ::wolvrix::lib::dialect::grh::op::eq:
                return slang::SVInt(lhs == rhs);
            case ::wolvrix::lib::dialect::grh::op::ne:
                return slang::SVInt(lhs != rhs);
            case ::wolvrix::lib::dialect::grh::op::caseEq:
                return slang::SVInt(exactlyEqual(lhs, rhs));
            case ::wolvrix::lib::dialect::grh::op::caseNe:
                return slang::SVInt(!exactlyEqual(lhs, rhs));
            case ::wolvrix::lib::dialect::grh::op::wildcardEq:
                return slang::SVInt(caseXWildcardEqual(lhs, rhs));
            case ::wolvrix::lib::dialect::grh::op::wildcardNe:
                return slang::SVInt(!caseXWildcardEqual(lhs, rhs));
            case ::wolvrix::lib::dialect::grh::op::lt:
                return slang::SVInt(lhs < rhs);
            case ::wolvrix::lib::dialect::grh::op::le:
                return slang::SVInt(lhs <= rhs);
            case ::wolvrix::lib::dialect::grh::op::gt:
                return slang::SVInt(lhs > rhs);
            case ::wolvrix::lib::dialect::grh::op::ge:
                return slang::SVInt(lhs >= rhs);
            case ::wolvrix::lib::dialect::grh::op::logicAnd:
                return slang::SVInt(lhs && rhs);
            case ::wolvrix::lib::dialect::grh::op::logicOr:
                return slang::SVInt(lhs || rhs);
            case ::wolvrix::lib::dialect::grh::op::shl:
                return lhs.shl(rhs);
            case ::wolvrix::lib::dialect::grh::op::lShr:
                return lhs.lshr(rhs);
            case ::wolvrix::lib::dialect::grh::op::aShr:
                return lhs.ashr(rhs);
            default:
                return std::nullopt;
            }
        }

        std::optional<slang::SVInt> foldUnary(core::OperationKind kind, const slang::SVInt &operand)
        {
            switch (kind)
            {
            case ::wolvrix::lib::dialect::grh::op::bitNot:
                return ~operand;
            case ::wolvrix::lib::dialect::grh::op::logicNot:
                return slang::SVInt(!operand);
            case ::wolvrix::lib::dialect::grh::op::reduceAnd:
                return slang::SVInt(operand.reductionAnd());
            case ::wolvrix::lib::dialect::grh::op::reduceOr:
                return slang::SVInt(operand.reductionOr());
            case ::wolvrix::lib::dialect::grh::op::reduceXor:
                return slang::SVInt(operand.reductionXor());
            case ::wolvrix::lib::dialect::grh::op::reduceNor:
                return slang::SVInt(!operand.reductionOr());
            case ::wolvrix::lib::dialect::grh::op::reduceNand:
                return slang::SVInt(!operand.reductionAnd());
            case ::wolvrix::lib::dialect::grh::op::reduceXnor:
                return slang::SVInt(!operand.reductionXor());
            default:
                return std::nullopt;
            }
        }

        std::optional<slang::SVInt> foldLogicOperands(const core::Graph &graph, core::OperationId op,
                                                      core::OperationKind kind, std::span<const slang::SVInt> operands,
                                                      const std::function<void(std::string)> &onError,
                                                      bool stagedTwoState = false)
        {
            const auto sliceBits = [&](const slang::SVInt &source, uint64_t low, slang::bitwidth_t width) {
                if (!stagedTwoState)
                    return source.lshr(static_cast<slang::bitwidth_t>(low)).trunc(width);
                // The staged simulator zero-pads out-of-range bits. Copy only
                // the requested in-bounds bits from a potentially wide source.
                if (low >= source.getBitWidth()) return slang::SVInt(width, 0, false);
                const auto available = std::min<uint64_t>(width, source.getBitWidth() - low);
                auto result = source.slice(static_cast<int32_t>(low + available - 1), static_cast<int32_t>(low));
                result.setSigned(false);
                if (available != width) result = result.zext(width);
                return result;
            };
            std::optional<slang::SVInt> folded;
            switch (kind)
            {
            case ::wolvrix::lib::dialect::grh::op::systemFunction: {
                const auto name = getAttr<std::string>(graph, op, "name");
                if (!name || name->empty())
                {
                    return std::nullopt;
                }
                if (auto sideEffect = getAttr<bool>(graph, op, "hasSideEffects"); sideEffect && *sideEffect)
                {
                    return std::nullopt;
                }
                if (*name == "clog2")
                {
                    if (operands.size() != 1)
                    {
                        onError("$clog2 expects exactly one operand");
                        return std::nullopt;
                    }
                    const uint32_t result = slang::clog2(operands[0]);
                    folded = slang::SVInt(static_cast<uint64_t>(result));
                }
                else
                {
                    return std::nullopt;
                }
                break;
            }
            case ::wolvrix::lib::dialect::grh::op::add:
            case ::wolvrix::lib::dialect::grh::op::sub:
            case ::wolvrix::lib::dialect::grh::op::mul:
            case ::wolvrix::lib::dialect::grh::op::div:
            case ::wolvrix::lib::dialect::grh::op::mod:
            case ::wolvrix::lib::dialect::grh::op::eq:
            case ::wolvrix::lib::dialect::grh::op::ne:
            case ::wolvrix::lib::dialect::grh::op::caseEq:
            case ::wolvrix::lib::dialect::grh::op::caseNe:
            case ::wolvrix::lib::dialect::grh::op::wildcardEq:
            case ::wolvrix::lib::dialect::grh::op::wildcardNe:
            case ::wolvrix::lib::dialect::grh::op::lt:
            case ::wolvrix::lib::dialect::grh::op::le:
            case ::wolvrix::lib::dialect::grh::op::gt:
            case ::wolvrix::lib::dialect::grh::op::ge:
            case ::wolvrix::lib::dialect::grh::op::bitAnd:
            case ::wolvrix::lib::dialect::grh::op::bitOr:
            case ::wolvrix::lib::dialect::grh::op::bitXor:
            case ::wolvrix::lib::dialect::grh::op::bitXnor:
            case ::wolvrix::lib::dialect::grh::op::logicAnd:
            case ::wolvrix::lib::dialect::grh::op::logicOr:
            case ::wolvrix::lib::dialect::grh::op::shl:
            case ::wolvrix::lib::dialect::grh::op::lShr:
            case ::wolvrix::lib::dialect::grh::op::aShr:
                folded = foldBinary(kind, operands[0], operands[1]);
                break;
            case ::wolvrix::lib::dialect::grh::op::bitNot:
            case ::wolvrix::lib::dialect::grh::op::logicNot:
            case ::wolvrix::lib::dialect::grh::op::reduceAnd:
            case ::wolvrix::lib::dialect::grh::op::reduceOr:
            case ::wolvrix::lib::dialect::grh::op::reduceXor:
            case ::wolvrix::lib::dialect::grh::op::reduceNor:
            case ::wolvrix::lib::dialect::grh::op::reduceNand:
            case ::wolvrix::lib::dialect::grh::op::reduceXnor:
                folded = foldUnary(kind, operands[0]);
                break;
            case ::wolvrix::lib::dialect::grh::op::assign:
                // grh.assign is a bit-identical retype: folding keeps the bits
                // and normalizeToValue applies the result's own type/shape.
                folded = operands[0];
                break;
            case ::wolvrix::lib::dialect::grh::op::concat:
                folded = slang::SVInt::concat(operands);
                break;
            case dialect::grhsim::op::ctz:
            case dialect::grhsim::op::clz:
            case dialect::grhsim::op::popcount: {
                const auto& input = operands.front();
                if (input.hasUnknown()) return {};
                if (kind != dialect::grhsim::op::popcount && !input.countOnes()) {
                    folded = operands[1];
                    break;
                }
                auto count = input.countOnes();
                if (kind == dialect::grhsim::op::ctz)
                    count = ((input - slang::SVInt(input.getBitWidth(), 1, false)) ^ input).countOnes() - 1;
                if (kind == dialect::grhsim::op::clz) count = input.countLeadingZeros();
                folded = slang::SVInt(32, count, false);
                break;
            }
            case dialect::grhsim::op::oneHotMux: {
                if (operands[0].hasUnknown()) return {};
                folded = slang::SVInt(operands[1].getBitWidth(), 0, false);
                for (size_t i = 1; i < operands.size(); ++i)
                    if (bool(operands[0][int32_t(i - 1)])) { folded = operands[i]; break; }
                break;
            }
            case dialect::grhsim::op::bitpack:
            case ::wolvrix::lib::dialect::grh::op::arrayCreate:
            {
                std::vector<slang::SVInt> reversed(operands.rbegin(), operands.rend());
                folded = slang::SVInt::concat(reversed);
                break;
            }
            case ::wolvrix::lib::dialect::grh::op::replicate:
            {
                auto repOpt = getAttr<int64_t>(graph, op, "rep");
                if (!repOpt)
                {
                    onError("grh.replicate missing required 'rep' attribute");
                    return std::nullopt;
                }
                if (*repOpt <= 0)
                {
                    onError("grh.replicate requires positive rep attribute");
                    return std::nullopt;
                }
                slang::SVInt times(static_cast<uint64_t>(*repOpt));
                folded = operands[0].replicate(times);
                break;
            }
            case ::wolvrix::lib::dialect::grh::op::mux:
                folded = slang::SVInt::conditional(operands[0], operands[1], operands[2]);
                break;
            case ::wolvrix::lib::dialect::grh::op::sliceStatic:
            {
                auto startOpt = getAttr<int64_t>(graph, op, "sliceStart");
                auto endOpt = getAttr<int64_t>(graph, op, "sliceEnd");
                if (!startOpt || !endOpt)
                {
                    onError("grh.sliceStatic missing sliceStart/sliceEnd attributes");
                    return std::nullopt;
                }
                int64_t start = *startOpt;
                int64_t end = *endOpt;
                if (end < start || (start < 0 && !stagedTwoState))
                {
                    onError("grh.sliceStatic has invalid slice range");
                    return std::nullopt;
                }
                uint64_t width = static_cast<uint64_t>(end - start + 1);
                if (start < 0) {
                    const auto padding = uint64_t{0} - static_cast<uint64_t>(start);
                    folded = slang::SVInt(static_cast<slang::bitwidth_t>(width), 0, false);
                    if (padding < width) {
                        auto bits = sliceBits(operands[0], 0, static_cast<slang::bitwidth_t>(width - padding));
                        folded = bits.zext(static_cast<slang::bitwidth_t>(width)).shl(static_cast<slang::bitwidth_t>(padding));
                    }
                } else {
                    folded = sliceBits(operands[0], static_cast<uint64_t>(start), static_cast<slang::bitwidth_t>(width));
                }
                break;
            }
            case ::wolvrix::lib::dialect::grh::op::sliceDynamic:
            {
                auto widthOpt = getAttr<int64_t>(graph, op, "sliceWidth");
                if (!widthOpt)
                {
                    onError("Slice operation missing sliceWidth attribute");
                    return std::nullopt;
                }
                if (*widthOpt <= 0)
                {
                    onError("sliceWidth must be positive");
                    return std::nullopt;
                }
                uint64_t width = static_cast<uint64_t>(*widthOpt);
                const slang::SVInt &input = operands[0];
                const slang::SVInt &offset = operands[1];
                if (stagedTwoState) {
                    std::optional<uint64_t> index;
                    if (!offset.isSigned()) {
                        index = offset.as<uint64_t>();
                    } else {
                        auto unsignedOffset = offset;
                        unsignedOffset.setSigned(false);
                        index = unsignedOffset.as<uint64_t>();
                    }
                    folded = sliceBits(input, index.value_or(UINT64_MAX), static_cast<slang::bitwidth_t>(width));
                } else {
                    folded = input.lshr(offset).trunc(static_cast<slang::bitwidth_t>(width));
                }
                break;
            }
            case ::wolvrix::lib::dialect::grh::op::sliceArray:
            {
                // stage-02: no sliceWidth attr; geometry comes from the base
                // value's shape. All operands are constants here.
                const auto baseId = graph.opOperands(op).front();
                const std::span<const int64_t> shape = graph.valueShape(baseId);
                if (shape.empty())
                {
                    const wolvrix::lib::core::OperationId baseDefId = graph.valueDef(baseId);
                    onError("grh.sliceArray base value must carry a shape; base index="
                            + std::to_string(baseId.index) + " gen=" + std::to_string(baseId.generation)
                            + " width=" + std::to_string(graph.valueWidth(baseId))
                            + " defKind=" + (baseDefId.valid()
                                                 ? std::string(wolvrix::lib::core::toString(graph.opKind(baseDefId)))
                                                 : std::string("none"))
                            + " baseSym=" + graph.valueDisplayName(baseId));
                    return std::nullopt;
                }
                const int64_t baseWidth = graph.valueWidth(baseId);
                int64_t elementCount = 1;
                for (const int64_t dim : shape)
                {
                    elementCount *= dim;
                }
                if (elementCount <= 0 || baseWidth % elementCount != 0)
                {
                    onError("grh.sliceArray base shape does not divide its width");
                    return std::nullopt;
                }
                const int64_t elementWidth = baseWidth / elementCount;
                const std::size_t indexCount = operands.size() - 1;
                if (indexCount < 1 || indexCount > shape.size())
                {
                    onError("grh.sliceArray index count out of range for base rank");
                    return std::nullopt;
                }
                int64_t linearIndex = 0;
                bool outOfBounds = false;
                for (std::size_t i = 0; i < indexCount; ++i)
                {
                    const auto &index = operands[i + 1];
                    auto idx = index.as<uint64_t>();
                    if (stagedTwoState && index.isSigned()) {
                        auto unsignedIndex = index;
                        unsignedIndex.setSigned(false);
                        idx = unsignedIndex.as<uint64_t>();
                    }
                    if (stagedTwoState && (!idx || *idx >= static_cast<uint64_t>(shape[i]))) {
                        outOfBounds = true;
                        break;
                    }
                    if (!idx)
                    {
                        return std::nullopt;
                    }
                    linearIndex = linearIndex * shape[i] + static_cast<int64_t>(*idx);
                }
                int64_t subVolume = elementWidth;
                for (std::size_t i = indexCount; i < shape.size(); ++i)
                {
                    subVolume *= shape[i];
                }
                const int64_t resultWidth = graph.valueWidth(graph.opResults(op).front());
                if (subVolume != resultWidth)
                {
                    std::string shapeText;
                    for (const int64_t dim : shape)
                    {
                        shapeText += (shapeText.empty() ? "[" : "x[") + std::to_string(dim);
                        shapeText += "]";
                    }
                    onError("grh.sliceArray result width does not match the sliced sub-volume; base index="
                            + std::to_string(baseId.index) + " width=" + std::to_string(baseWidth)
                            + " shape=" + shapeText + " indexCount=" + std::to_string(indexCount)
                            + " subVolume=" + std::to_string(subVolume)
                            + " resultWidth=" + std::to_string(resultWidth)
                            + " baseDefKind=" + ([&]() {
                                  const auto d = graph.valueDef(baseId);
                                  return d.valid()
                                             ? std::string(wolvrix::lib::core::toString(graph.opKind(d)))
                                             : std::string("none");
                              })());
                    return std::nullopt;
                }
                folded = sliceBits(operands[0], outOfBounds ? UINT64_MAX : static_cast<uint64_t>(linearIndex * subVolume),
                                   static_cast<slang::bitwidth_t>(resultWidth));
                break;
            }
            default:
                return std::nullopt;
            }

            return folded;
        }

        std::optional<std::vector<slang::SVInt>> foldOperation(const core::Graph &graph, const core::Operation &op,
                                                             const ConstantStore &store, const FoldOptions options,
                                                             const std::function<void(std::string)> &onError,
                                                             const std::function<void(std::string)> &onWarning)
        {
            if (op.results().empty())
                return std::nullopt;

            std::vector<slang::SVInt> operands;
            operands.reserve(op.operands().size());
            bool hasUnknown = false;
            for (const auto operand : op.operands())
            {
                if (!operand.valid())
                {
                    onError("Operand missing during constant propagation");
                    return std::nullopt;
                }
                const auto found = store.find(operand);
                if (found == store.end())
                    return std::nullopt;
                hasUnknown = hasUnknown || found->second.hasUnknown;
                operands.push_back(found->second.value);
            }
            if (options.xFold == ConstantFoldOptions::XFoldMode::Strict && hasUnknown)
                return std::nullopt;

            const auto folded = foldLogicOperands(graph, op.id(), op.kind(), operands, onError);

            if (!folded)
            {
                return std::nullopt;
            }

            if (options.xFold == ConstantFoldOptions::XFoldMode::Known && folded->hasUnknown())
            {
                return std::nullopt;
            }
            if (options.xFold == ConstantFoldOptions::XFoldMode::Propagate && folded->hasUnknown())
            {
                onWarning("Folding produced X/Z result while xFold=propagate");
            }

            std::vector<slang::SVInt> results;
            results.reserve(op.results().size());
            for (std::size_t i = 0; i < op.results().size(); ++i)
            {
                const auto resId = op.results()[i];
                if (!resId.valid())
                {
                    onError("Result missing during constant propagation");
                    return std::nullopt;
                }
                results.push_back(normalizeToValue(graph.getValue(resId), *folded));
            }
            return results;
        }

        std::string formatConstLiteral(const slang::SVInt &value)
        {
            const slang::bitwidth_t width = value.getBitWidth();
            return value.toString(slang::LiteralBase::Hex, true, width);
        }

        bool isDeclaredValue(const wolvrix::lib::core::Graph &graph, wolvrix::lib::core::ValueId valueId)
        {
            if (!valueId.valid())
            {
                return false;
            }
            return graph.isDeclaredSymbol(graph.valueSymbol(valueId));
        }

        struct DeclaredMaterialization
        {
            wolvrix::lib::core::ValueId result;
            wolvrix::lib::core::ValueId operand;
            std::optional<std::string> constLiteral;
            std::optional<wolvrix::lib::core::SrcLoc> srcLoc;
            std::vector<std::string> origins;
        };

        using DeclaredMaterializationMap =
            std::unordered_map<wolvrix::lib::core::OperationId,
                               std::vector<DeclaredMaterialization>,
                               wolvrix::lib::core::OperationIdHash>;

        std::vector<std::string> originsOfOp(const wolvrix::lib::core::Operation &op)
        {
            const auto attr = op.attr(core::detail::kOriginModulesKey);
            if (!attr)
            {
                return {};
            }
            if (const auto *values = std::get_if<std::vector<std::string>>(&*attr))
            {
                return *values;
            }
            return {};
        }

        void recordDeclaredAssign(DeclaredMaterializationMap &assigns,
                                  const wolvrix::lib::core::Operation &op,
                                  wolvrix::lib::core::ValueId result,
                                  wolvrix::lib::core::ValueId operand)
        {
            DeclaredMaterialization entry{result, operand, std::nullopt, op.srcLoc(),
                                          originsOfOp(op)};
            if (!entry.srcLoc)
            {
                entry.srcLoc = core::detail::makeTransformSrcLoc("const-fold", "declared_assign");
            }
            assigns[op.id()].push_back(std::move(entry));
        }

        void recordDeclaredConst(DeclaredMaterializationMap &assigns,
                                 const wolvrix::lib::core::Operation &op,
                                 wolvrix::lib::core::ValueId result,
                                 std::string_view literal)
        {
            DeclaredMaterialization entry{result, wolvrix::lib::core::ValueId::invalid(),
                                          std::string(literal), op.srcLoc(), originsOfOp(op)};
            if (!entry.srcLoc)
            {
                entry.srcLoc = core::detail::makeTransformSrcLoc("const-fold", "declared_const");
            }
            assigns[op.id()].push_back(std::move(entry));
        }

        void materializeDeclaredSymbols(wolvrix::lib::core::Graph &graph,
                                        const DeclaredMaterializationMap &assigns,
                                        wolvrix::lib::core::OperationId opId,
                                        const std::function<void(std::string)> &onError)
        {
            auto it = assigns.find(opId);
            if (it == assigns.end())
            {
                return;
            }
            for (const auto &entry : it->second)
            {
                try
                {
                    if (entry.constLiteral)
                    {
                        const wolvrix::lib::core::OperationId constOp =
                            graph.createOperation(::wolvrix::lib::dialect::grh::op::constant);
                        if (entry.srcLoc)
                        {
                            graph.setOpSrcLoc(constOp, *entry.srcLoc);
                        }
                        graph.addResult(constOp, entry.result);
                        graph.setAttr(constOp, "constValue", *entry.constLiteral);
                        // Captured at record time; the source op is already erased here.
                        if (!entry.origins.empty())
                        {
                            graph.setAttr(constOp, core::detail::kOriginModulesKey, entry.origins);
                        }
                    }
                    else
                    {
                        if (!entry.operand.valid())
                        {
                            onError("Declared assign missing operand");
                            continue;
                        }
                        const wolvrix::lib::core::OperationId assignOp =
                            graph.createOperation(::wolvrix::lib::dialect::grh::op::assign);
                        graph.addOperand(assignOp, entry.operand);
                        graph.addResult(assignOp, entry.result);
                        if (entry.srcLoc)
                        {
                            graph.setOpSrcLoc(assignOp, *entry.srcLoc);
                        }
                        if (!entry.origins.empty())
                        {
                            graph.setAttr(assignOp, core::detail::kOriginModulesKey, entry.origins);
                        }
                    }
                }
                catch (const std::exception &ex)
                {
                    onError(std::string("Failed to materialize declared symbol: ") + ex.what());
                }
            }
        }

        ConstantKey makeConstantKey(const wolvrix::lib::core::Graph &graph, wolvrix::lib::core::ValueId valueId, const slang::SVInt &sv)
        {
            ConstantKey key;
            key.width = graph.valueWidth(valueId);
            key.isSigned = graph.valueSigned(valueId);
            key.type = graph.valueType(valueId);
            key.domain = graph.valueDomain(valueId);
            const auto shape = graph.valueShape(valueId);
            key.shape.assign(shape.begin(), shape.end());
            key.literal = formatConstLiteral(sv);
            return key;
        }

        wolvrix::lib::core::ValueId createConstant(wolvrix::lib::core::Graph &graph, ConstantPool &pool,
                                        const wolvrix::lib::core::Operation &sourceOp, std::size_t resultIndex,
                                        wolvrix::lib::core::ValueId resultValueId,
                                        const slang::SVInt &value)
        {
            ConstantKey key = makeConstantKey(graph, resultValueId, value);
            if (auto it = pool.find(key); it != pool.end())
            {
                // Pooled constants carry the union of every reuse's origins.
                if (const auto origins = core::detail::getOriginModules(graph, sourceOp.id()))
                {
                    if (const wolvrix::lib::core::OperationId poolOp = graph.valueDef(it->second);
                        poolOp.valid())
                    {
                        core::detail::mergeOriginModules(graph, poolOp, *origins);
                    }
                }
                return it->second;
            }

            const wolvrix::lib::core::SymbolId valueSym = graph.makeInternalValSym();
            const wolvrix::lib::core::SymbolId opSym = graph.makeInternalOpSym();
            int32_t width = graph.valueWidth(resultValueId);
            if (width <= 0)
            {
                width = static_cast<int32_t>(value.getBitWidth());
            }
            const wolvrix::lib::core::ValueId newValue =
                graph.createValue(valueSym, width, graph.valueSigned(resultValueId),
                                  graph.valueType(resultValueId), graph.valueShape(resultValueId),
                                  graph.valueDomain(resultValueId));
            const wolvrix::lib::core::OperationId constOp = graph.createOperation(::wolvrix::lib::dialect::grh::op::constant, opSym);
            graph.addResult(constOp, newValue);
            core::detail::inheritOrigin(graph, constOp, {sourceOp.id()});
            // Reuse the canonical literal already computed for the pool key
            // (mega aggregate literals are expensive to format twice).
            graph.setAttr(constOp, "constValue", key.literal);
            std::string note = "from_";
            note.append(wolvrix::lib::core::toString(sourceOp.kind()));
            const wolvrix::lib::core::SrcLoc genLoc = core::detail::makeTransformSrcLoc("const-fold", note);
            graph.setValueSrcLoc(newValue, genLoc);
            graph.setOpSrcLoc(constOp, genLoc);
            pool.emplace(std::move(key), newValue);
            return newValue;
        }

        wolvrix::lib::core::ValueId createConstantClone(wolvrix::lib::core::Graph &graph,
                                                       wolvrix::lib::core::ValueId resultValueId,
                                                       const slang::SVInt &value,
                                                       std::string_view note)
        {
            const wolvrix::lib::core::SymbolId valueSym = graph.makeInternalValSym();
            const wolvrix::lib::core::SymbolId opSym = graph.makeInternalOpSym();
            int32_t width = graph.valueWidth(resultValueId);
            if (width <= 0)
            {
                width = static_cast<int32_t>(value.getBitWidth());
            }
            const wolvrix::lib::core::ValueId newValue =
                graph.createValue(valueSym, width, graph.valueSigned(resultValueId),
                                  graph.valueType(resultValueId), graph.valueShape(resultValueId),
                                  graph.valueDomain(resultValueId));
            const wolvrix::lib::core::OperationId constOp =
                graph.createOperation(::wolvrix::lib::dialect::grh::op::constant, opSym);
            graph.addResult(constOp, newValue);
            graph.setAttr(constOp, "constValue", formatConstLiteral(value));
            const wolvrix::lib::core::SrcLoc genLoc = core::detail::makeTransformSrcLoc("const-fold", note);
            graph.setValueSrcLoc(newValue, genLoc);
            graph.setOpSrcLoc(constOp, genLoc);
            return newValue;
        }

        using ConstantStoreLocal = std::unordered_map<wolvrix::lib::core::ValueId,
                                                      ConstantValue,
                                                      wolvrix::lib::core::ValueIdHash>;

        wolvrix::lib::core::ValueId createReplacementConstant(wolvrix::lib::core::Graph &graph,
                                                             ConstantPool &pool,
                                                             ConstantStoreLocal &constants,
                                                             bool protectDeclaredSymbols,
                                                             const wolvrix::lib::core::Operation &sourceOp,
                                                             std::size_t resultIndex,
                                                             wolvrix::lib::core::ValueId resultValueId,
                                                             const slang::SVInt &value)
        {
            wolvrix::lib::core::ValueId newValue =
                createConstant(graph, pool, sourceOp, resultIndex, resultValueId, value);
            if (protectDeclaredSymbols && isDeclaredValue(graph, newValue))
            {
                ConstantKey key = makeConstantKey(graph, resultValueId, value);
                newValue = createConstantClone(graph, resultValueId, value, "clone_const");
                pool.insert_or_assign(std::move(key), newValue);
            }
            constants[newValue] = ConstantValue{value, value.hasUnknown()};
            return newValue;
        }

        void replaceUsers(wolvrix::lib::core::Graph &graph, wolvrix::lib::core::ValueId oldValue, wolvrix::lib::core::ValueId newValue, const std::function<void(std::string)> &onError)
        {
            // Type-honest aliasing: when the replacement's type differs from
            // the replaced value's, a grh.assign view keeps the retype explicit.
            wolvrix::lib::core::ValueId aliased = newValue;
            try
            {
                const auto replacement = ingest::node::redirectRoots(graph, oldValue, newValue);
                aliased = ::wolvrix::lib::dialect::grh::replaceAllUsesWithView(graph, oldValue, replacement);
            }
            catch (const std::exception &ex)
            {
                onError(std::string("Failed to replace operands for constant folding: ") + ex.what());
            }

            std::vector<std::string> outputPortsToUpdate;
            if (graph.valueIsOutput(oldValue))
            {
                for (const auto &port : graph.outputPorts())
                {
                    if (port.value == oldValue)
                    {
                        outputPortsToUpdate.push_back(port.name);
                    }
                }
            }

            for (const auto &portName : outputPortsToUpdate)
            {
                try
                {
                    graph.bindOutputPort(portName, aliased);
                }
                catch (const std::exception &ex)
                {
                    onError(std::string("Failed to rebind output port during constant folding: ") + ex.what());
                }
            }
        }

    } // namespace

    std::optional<slang::SVInt> detail::evaluateLogicOperation(
        const core::Graph& graph, core::OperationId operation, std::span<const slang::SVInt> operands,
        core::OperationKind kind)
    {
        if (kind == dialect::grhsim::op::packedLogic) {
            if (operands.empty() || operands.size() > 3 || graph.opOperands(operation).size() != operands.size() ||
                !core::verifyOpDefinition(graph, operation).empty()) return {};
            using grhsim_packed::Op;
            const auto op = static_cast<Op>(core::readAttribute<int64_t>(graph, operation, "packedOpcode").value());
            const auto result = graph.opResults(operation).front();
            const auto width = graph.valueWidth(result);
            const auto bits = (grhsim_packed::outputWidth(op) ? width : operands[0].getBitWidth()) / 2;
            std::uint64_t args[3]{};
            for (std::size_t i = 0; i < operands.size(); ++i) {
                if (operands[i].hasUnknown()) return {};
                args[i] = operands[i].getRawPtr()[0];
            }
            return slang::SVInt(width, grhsim_packed::apply(op, bits, args[0], args[1], args[2]),
                                graph.valueSigned(result));
        }
        if (!isFoldable(kind) || graph.opOperands(operation).size() != operands.size() ||
            graph.opResults(operation).size() != 1 ||
            graph.valueType(graph.opResults(operation)[0]) != core::ValueType::Logic) return {};
        for (const auto arg : graph.opOperands(operation))
            if (graph.valueType(arg) != core::ValueType::Logic) return {};
        const auto ignore = [](std::string) {};
        auto result = foldLogicOperands(graph, operation, kind, operands, ignore);
        if (!result) return std::nullopt;
        const auto id = graph.opResults(operation).front();
        return normalizeToValue(std::move(*result), graph.valueWidth(id), graph.valueSigned(id));
    }

    std::optional<slang::SVInt> detail::evaluateReplayLogicOperation(
        const core::Graph& graph, core::OperationId operation, std::span<const slang::SVInt> operands,
        core::OperationKind kind)
    {
        namespace grh = dialect::grh::op;
        if ((!isFoldable(kind) && kind != grh::combArrayUpdate && kind != grh::constant) ||
            graph.opOperands(operation).size() != operands.size() || graph.opResults(operation).size() != 1)
            return std::nullopt;
        const auto destination = graph.opResults(operation).front();
        const auto arguments = graph.opOperands(operation);
        if (graph.valueType(destination) != core::ValueType::Logic ||
            std::ranges::any_of(arguments, [&](core::ValueId id) { return graph.valueType(id) != core::ValueType::Logic; }))
            return std::nullopt;
        if (kind == grh::constant)
            return logicLiteral(graph, destination, slang::SVInt::MAX_BITS);
        if (kind == grh::combArrayUpdate)
            return dialect::grh::evaluateCombArrayUpdate(graph, operation, operands);

        const auto width = graph.valueWidth(destination);
        const bool isSigned = graph.valueSigned(destination);
        const auto ignore = [](std::string) {};
        if (graph.valueDomain(destination) == core::LogicDomain::FourState)
            return evaluateLogicOperation(graph, operation, operands, kind);

        const auto convertOperand = [&](std::size_t index, slang::bitwidth_t operandWidth, bool signedOperand) {
            slang::SVInt bits = operands[index];
            bits.setSigned(signedOperand);
            if (bits.getBitWidth() != operandWidth)
                bits = bits.resize(operandWidth);
            return bits;
        };
        std::optional<slang::SVInt> result;
        switch (kind) {
            case grh::add: case grh::sub: case grh::mul: case grh::div: case grh::mod:
            case grh::bitAnd: case grh::bitOr: case grh::bitXor: case grh::bitXnor:
            case grh::eq: case grh::ne: case grh::caseEq: case grh::caseNe:
            case grh::wildcardEq: case grh::wildcardNe: case grh::lt: case grh::le:
            case grh::gt: case grh::ge: {
                const bool sign = operands[0].isSigned() && operands[1].isSigned();
                const auto operandWidth = std::max(operands[0].getBitWidth(), operands[1].getBitWidth());
                auto evaluationWidth = operandWidth;
                if (kind == grh::add || kind == grh::sub || kind == grh::mul || kind == grh::div || kind == grh::mod ||
                    kind == grh::bitAnd || kind == grh::bitOr || kind == grh::bitXor || kind == grh::bitXnor)
                    evaluationWidth = std::max(evaluationWidth, static_cast<slang::bitwidth_t>(width));
                if (sign && (kind == grh::div || kind == grh::mod)) {
                    if (evaluationWidth >= slang::SVInt::MAX_BITS) return std::nullopt;
                    ++evaluationWidth;
                }
                if (operands[0].getBitWidth() == evaluationWidth && operands[1].getBitWidth() == evaluationWidth) {
                    result = foldLogicOperands(graph, operation, kind, operands, ignore);
                } else {
                    const slang::SVInt converted[] = {convertOperand(0, evaluationWidth, sign),
                                                       convertOperand(1, evaluationWidth, sign)};
                    result = foldLogicOperands(graph, operation, kind, converted, ignore);
                }
                break;
            }
            case grh::shl: case grh::lShr: case grh::aShr: {
                const auto sourceWidth = operands[0].getBitWidth();
                const auto evaluationWidth = kind == grh::shl
                    ? std::max(sourceWidth, static_cast<slang::bitwidth_t>(width)) : sourceWidth;
                const bool arithmetic = kind == grh::aShr && operands[0].isSigned();
                auto amount = operands[1];
                amount.setSigned(false);
                const auto index = amount.as<uint64_t>();
                if (!index || *index >= evaluationWidth) {
                    const bool negative = arithmetic && static_cast<bool>(operands[0][sourceWidth - 1]);
                    result = slang::SVInt(static_cast<slang::bitwidth_t>(width), 0, false);
                    if (negative) result = ~*result;
                } else {
                    const slang::SVInt converted[] = {convertOperand(0, evaluationWidth, arithmetic), std::move(amount)};
                    result = foldLogicOperands(graph, operation, kind, converted, ignore);
                }
                break;
            }
            case grh::mux: {
                const auto condition = static_cast<slang::logic_t>(operands.front());
                result = convertOperand(static_cast<bool>(condition) ? 1 : 2, static_cast<slang::bitwidth_t>(width), false);
                break;
            }
            case grh::bitNot: {
                result = foldUnary(kind, convertOperand(0, static_cast<slang::bitwidth_t>(width), false));
                break;
            }
            default:
                result = foldLogicOperands(graph, operation, kind, operands, ignore, true);
                break;
        }
        if (!result) return std::nullopt;
        result->flattenUnknowns();
        return normalizeToValue(std::move(*result), width, isSigned);
    }

    ConstantFoldPass::ConstantFoldPass()
        : core::Pass("const-fold", "const-fold", {}, detail::validateRtlInputWithoutSemanticPartitions), options_({})
    {
    }

    ConstantFoldPass::ConstantFoldPass(ConstantFoldOptions options)
        : core::Pass("const-fold", "const-fold", {}, detail::validateRtlInputWithoutSemanticPartitions), options_(options)
    {
    }

    bool ConstantFoldPass::collectConstants(GraphFoldContext &ctx)
    {
        bool dedupedConstants = false;

        for (const auto opId : ctx.graph.operations())
        {
            ++ctx.constantsVisited;
            // Lean screening: no Operation/Value materialization per op —
            // aggregate reset literals make the constValue attribute strings
            // huge, and the fat copies dominated this sweep (stage-07).
            if (ctx.graph.opKind(opId) != ::wolvrix::lib::dialect::grh::op::constant)
            {
                continue;
            }
            for (const auto resId : ctx.graph.opResults(opId))
            {
                if (!resId.valid())
                {
                    error(ctx.graph, ctx.graph.getOperation(opId), "grh.constant missing result");
                    ctx.failed = true;
                    continue;
                }
                if (ctx.constants.find(resId) != ctx.constants.end())
                {
                    continue;
                }
                if (ctx.graph.valueType(resId) != wolvrix::lib::core::ValueType::Logic)
                {
                    continue;
                }
                auto reportError = [&](const std::string &msg)
                { this->error(ctx.graph, ctx.graph.getOperation(opId), msg); ctx.failed = true; };
                auto parsed = parseConstValueLean(ctx.graph, opId, resId, reportError);
                if (!parsed)
                {
                    continue;
                }
                ctx.constants.emplace(resId, *parsed);
                ConstantKey key = makeConstantKey(ctx.graph, resId, parsed->value);
                if (auto it = ctx.pool->find(key); it != ctx.pool->end())
                {
                    if (it->second != resId && !ctx.graph.valueIsInput(resId) && !ctx.graph.valueIsInout(resId))
                    {
                        if (ctx.protectDeclaredSymbols && isDeclaredValue(ctx.graph, resId))
                        {
                            continue;
                        }
                        // Union the deduped constant's origins into the pooled one.
                        if (const auto origins = core::detail::getOriginModules(ctx.graph, opId))
                        {
                            if (const wolvrix::lib::core::OperationId poolOp = ctx.graph.valueDef(it->second);
                                poolOp.valid())
                            {
                                core::detail::mergeOriginModules(ctx.graph, poolOp, *origins);
                            }
                        }
                        replaceUsers(ctx.graph, resId, it->second, reportError);
                        dedupedConstants = true;
                        ++ctx.dedupedConstants;
                    }
                    continue;
                }
                ctx.pool->emplace(std::move(key), resId);
            }
        }

        return dedupedConstants;
    }

    bool ConstantFoldPass::iterativeFolding(GraphFoldContext &ctx)
    {
        bool anyChanged = false;
        FoldOptions foldOpts{options_.xFold, options_.semantics};
        if (options_.semantics == ConstantFoldOptions::Semantics::TwoState)
        {
            foldOpts.xFold = ConstantFoldOptions::XFoldMode::Strict;
        }

        bool iterationChanged = false;
        std::deque<wolvrix::lib::core::OperationId> worklist;
        enum : uint8_t { Idle, Queued, Folded };
        std::vector<uint8_t> queued;
        auto enqueue = [&](wolvrix::lib::core::OperationId opId) {
            if (opId.index >= queued.size())
            {
                queued.resize(static_cast<std::size_t>(opId.index) + 1, Idle);
            }
            if (queued[opId.index] == Idle && isFoldable(ctx.graph.opKind(opId)))
            {
                queued[opId.index] = Queued;
                worklist.push_back(opId);
                ++ctx.worklistEnqueued;
            }
        };
        for (const auto opId : ctx.graph.operations())
        {
            enqueue(opId);
        }
        std::vector<wolvrix::lib::core::OperationId> opsToErase;
        DeclaredMaterializationMap declaredAssigns;

        while (!worklist.empty())
        {
            const auto opId = worklist.front();
            worklist.pop_front();
            ++ctx.worklistPopped;
            if (queued[opId.index] == Folded)
            {
                continue;
            }
            queued[opId.index] = Idle;
            // Lean screening first (stage-07): kind/result-type/constant-operand
            // checks read id/span accessors only; the fat Operation is
            // materialized once the op is known to fold.
            const wolvrix::lib::core::OperationKind opKind = ctx.graph.opKind(opId);
            if (opKind == ::wolvrix::lib::dialect::grh::op::constant || !isFoldable(opKind))
            {
                continue;
            }
            bool nonLogicResult = false;
            for (const auto resId : ctx.graph.opResults(opId))
            {
                if (resId.valid() &&
                    ctx.graph.valueType(resId) != wolvrix::lib::core::ValueType::Logic)
                {
                    nonLogicResult = true;
                    break;
                }
            }
            if (nonLogicResult)
            {
                continue;
            }
            bool allConstant = true;
            for (const auto operandId : ctx.graph.opOperands(opId))
            {
                if (!operandId.valid() || ctx.constants.find(operandId) == ctx.constants.end())
                {
                    allConstant = false;
                    break;
                }
            }
            if (!allConstant)
            {
                continue;
            }
            const wolvrix::lib::core::Operation op = ctx.graph.getOperation(opId);
            auto onError = [&](const std::string &msg)
            { this->error(ctx.graph, op, msg); ctx.failed = true; };
            auto onWarning = [&](const std::string &msg)
            { this->warning(ctx.graph, op, msg); };

            std::optional<std::vector<slang::SVInt>> folded = foldOperation(ctx.graph, op, ctx.constants, foldOpts, onError, onWarning);
            if (!folded)
            {
                continue;
            }

            bool createdAllResults = true;
            for (std::size_t idx = 0; idx < folded->size(); ++idx)
            {
                const slang::SVInt &sv = (*folded)[idx];
                const auto resId = op.results()[idx];
                if (!resId.valid())
                {
                    error(ctx.graph, op, "Result missing during folding");
                    ctx.failed = true;
                    createdAllResults = false;
                    continue;
                }
                wolvrix::lib::core::ValueId newValue =
                    createReplacementConstant(ctx.graph, *ctx.pool, ctx.constants,
                                              ctx.protectDeclaredSymbols, op, idx, resId, sv);
                // Queue before replacing uses: the old result loses its user
                // list during the rewrite. Erasure is deferred until drained.
                for (const auto &use : ctx.graph.valueUsers(resId))
                {
                    enqueue(use.operation);
                }
                replaceUsers(ctx.graph, resId, newValue, [&](const std::string &msg)
                             { this->error(ctx.graph, op, msg); ctx.failed = true; });
                if (ctx.protectDeclaredSymbols && isDeclaredValue(ctx.graph, resId))
                {
                    recordDeclaredConst(declaredAssigns, op, resId, formatConstLiteral(sv));
                }
                iterationChanged = true;
                // The folded op is about to be erased; the replacement
                // constant inherits its origins.
                if (const auto origins = core::detail::getOriginModules(ctx.graph, opId))
                {
                    if (const wolvrix::lib::core::OperationId newConstOp = ctx.graph.valueDef(newValue);
                        newConstOp.valid())
                    {
                        core::detail::mergeOriginModules(ctx.graph, newConstOp, *origins);
                    }
                }
            }

            if (createdAllResults)
            {
                queued[opId.index] = Folded;
                opsToErase.push_back(opId);
                ++ctx.foldedOpsCount;
            }
        }

        for (const auto opId : opsToErase)
        {
            if (!ctx.graph.eraseOp(opId))
            {
                const wolvrix::lib::core::Operation op = ctx.graph.getOperation(opId);
                error(ctx.graph, op, "Failed to erase folded operation");
                ctx.failed = true;
            }
            else
            {
                ++ctx.opsErased;
                materializeDeclaredSymbols(ctx.graph, declaredAssigns, opId,
                                           [&](const std::string &msg)
                                           { this->error(ctx.graph, msg); ctx.failed = true; });
            }
        }

        anyChanged = anyChanged || iterationChanged;

        return anyChanged;
    }

    bool ConstantFoldPass::simplifySlices(GraphFoldContext &ctx)
    {
        bool simplifiedSlices = false;
        std::vector<wolvrix::lib::core::OperationId> opOrder(ctx.graph.operations().begin(), ctx.graph.operations().end());
        std::vector<wolvrix::lib::core::OperationId> opsToErase;
        DeclaredMaterializationMap declaredAssigns;
        // Computed once per sweep; remains a valid topological order across the
        // sweep's mutations (see TopoValueRanks), so the per-candidate cycle
        // guard becomes O(1) instead of a fresh cone DFS per candidate.
        const topo_guard::TopoValueRanks topoRanks = topo_guard::computeTopoValueRanks(ctx.graph);
        topo_guard::ConeDfsScratch dfsScratch;

        for (const auto opId : opOrder)
        {
            ++ctx.sliceCandidates;
            // Lean read-only screening through the Graph's id/span accessors
            // (no fat Value/Operation materialization); the fat Operation is
            // fetched only for accepted candidates (error/declared-assign
            // reporting) and the erase pass below.
            if (ctx.graph.opKind(opId) != ::wolvrix::lib::dialect::grh::op::sliceStatic)
            {
                continue;
            }
            const auto operands = ctx.graph.opOperands(opId);
            const auto results = ctx.graph.opResults(opId);
            if (operands.size() != 1 || results.size() != 1)
            {
                continue;
            }
            auto sliceStart = getAttr<int64_t>(ctx.graph, opId, "sliceStart");
            auto sliceEnd = getAttr<int64_t>(ctx.graph, opId, "sliceEnd");
            if (!sliceStart || !sliceEnd)
            {
                continue;
            }
            const int64_t low = *sliceStart;
            const int64_t high = *sliceEnd;
            if (low < 0 || high < low)
            {
                continue;
            }
            const wolvrix::lib::core::ValueId baseValueId = operands[0];
            if (!baseValueId.valid())
            {
                continue;
            }
            const wolvrix::lib::core::OperationId baseDefId = ctx.graph.valueDef(baseValueId);
            if (!baseDefId.valid())
            {
                continue;
            }
            if (!ingest::node::mayInline(ctx.graph, opId, baseDefId) ||
                ctx.graph.opKind(baseDefId) != ::wolvrix::lib::dialect::grh::op::concat)
            {
                continue;
            }
            const auto concatOperands = ctx.graph.opOperands(baseDefId);
            if (concatOperands.empty())
            {
                continue;
            }
            std::vector<int64_t> widths;
            widths.reserve(concatOperands.size());
            int64_t totalWidth = 0;
            bool widthsOk = true;
            for (const auto operandId : concatOperands)
            {
                if (!operandId.valid())
                {
                    widthsOk = false;
                    break;
                }
                const int64_t width = ctx.graph.valueWidth(operandId);
                if (width <= 0)
                {
                    widthsOk = false;
                    break;
                }
                widths.push_back(width);
                totalWidth += width;
            }
            if (!widthsOk || totalWidth <= 0)
            {
                continue;
            }
            if (high >= totalWidth)
            {
                continue;
            }
            const wolvrix::lib::core::ValueId resultId = results[0];
            if (!resultId.valid())
            {
                continue;
            }
            const int64_t resultWidth = ctx.graph.valueWidth(resultId);
            const bool resultSigned = ctx.graph.valueSigned(resultId);
            int64_t cursor = totalWidth;
            for (std::size_t i = 0; i < concatOperands.size(); ++i)
            {
                const int64_t width = widths[i];
                const int64_t hi = cursor - 1;
                const int64_t lo = cursor - width;
                cursor = lo;
                if (lo != low || hi != high)
                {
                    continue;
                }
                const wolvrix::lib::core::ValueId operandId = concatOperands[i];
                if (!operandId.valid())
                {
                    break;
                }
                if (!topoRanks.definitelyNotDependent(operandId, resultId)
                    && topo_guard::dependsTransitivelyOn(ctx.graph, operandId, resultId, dfsScratch))
                {
                    break;
                }
                if (ctx.graph.valueWidth(operandId) != resultWidth ||
                    ctx.graph.valueSigned(operandId) != resultSigned)
                {
                    break;
                }
                if (!topo_guard::shapesAliasable(ctx.graph, resultId, operandId))
                {
                    break;
                }
                const wolvrix::lib::core::Operation op = ctx.graph.getOperation(opId);
                auto onError = [&](const std::string &msg)
                { this->error(ctx.graph, op, msg); ctx.failed = true; };
                replaceUsers(ctx.graph, resultId, operandId, onError);
                if (ctx.protectDeclaredSymbols && isDeclaredValue(ctx.graph, resultId))
                {
                    recordDeclaredAssign(declaredAssigns, op, resultId, operandId);
                }
                if (ctx.graph.valueUsers(resultId).empty())
                {
                    opsToErase.push_back(opId);
                }
                else
                {
                    debug(ctx.graph, "Skipping erase of simplified grh.sliceStatic (still has users)");
                }
                simplifiedSlices = true;
                ++ctx.simplifiedSlices;
                break;
            }
        }

        for (const auto opId : opsToErase)
        {
            const wolvrix::lib::core::Operation op = ctx.graph.getOperation(opId);
            if (!ctx.graph.eraseOp(opId))
            {
                debug(ctx.graph, op, "Failed to erase simplified grh.sliceStatic op (still used)");
            }
            else
            {
                ++ctx.opsErased;
                materializeDeclaredSymbols(ctx.graph, declaredAssigns, opId,
                                           [&](const std::string &msg)
                                           { this->error(ctx.graph, msg); ctx.failed = true; });
            }
        }

        if (std::getenv("WOLVRIX_CONST_FOLD_GUARD_STATS") != nullptr)
        {
            std::fprintf(stderr,
                         "[const-fold-guard] graph=%s values=%zu unranked=%zu guardFastSafe=%zu guardDfsFallback=%zu\n",
                         ctx.graph.symbol().c_str(), topoRanks.totalValues, topoRanks.unrankedValues,
                         topoRanks.fastSafe, topoRanks.dfsFallback);
        }

        return simplifiedSlices;
    }

    bool ConstantFoldPass::eliminateDeadConstants(GraphFoldContext &ctx)
    {
        bool removedDeadConstants = false;
        std::vector<wolvrix::lib::core::OperationId> deadConstOps;

        for (const auto opId : ctx.graph.operations())
        {
            ++ctx.deadConstantCandidates;
            if (ctx.graph.opKind(opId) != ::wolvrix::lib::dialect::grh::op::constant)
            {
                continue;
            }
            const auto results = ctx.graph.opResults(opId);
            if (results.empty())
            {
                error(ctx.graph, ctx.graph.getOperation(opId), "grh.constant missing result");
                ctx.failed = true;
                continue;
            }
            bool live = false;
            for (const auto resId : results)
            {
                if (!resId.valid())
                {
                    error(ctx.graph, ctx.graph.getOperation(opId), "grh.constant missing result");
                    ctx.failed = true;
                    live = true;
                    break;
                }
                if (ctx.protectDeclaredSymbols && isDeclaredValue(ctx.graph, resId))
                {
                    live = true;
                    break;
                }
                if (isValuePortBound(ctx.graph, resId))
                {
                    live = true;
                    break;
                }
                if (!ctx.graph.valueUsers(resId).empty())
                {
                    live = true;
                    break;
                }
            }
            if (!live)
            {
                deadConstOps.push_back(opId);
            }
        }

        for (const auto opId : deadConstOps)
        {
            if (!ctx.graph.eraseOp(opId))
            {
                error(ctx.graph, ctx.graph.getOperation(opId), "Failed to erase dead grh.constant op");
                ctx.failed = true;
            }
            else
            {
                removedDeadConstants = true;
                ++ctx.deadConstantsRemoved;
                ++ctx.opsErased;
            }
        }

        return removedDeadConstants;
    }

    bool ConstantFoldPass::simplifyUnsignedComparisons(GraphFoldContext &ctx)
    {
        bool simplified = false;
        std::vector<wolvrix::lib::core::OperationId> opOrder(ctx.graph.operations().begin(), ctx.graph.operations().end());
        std::vector<wolvrix::lib::core::OperationId> opsToErase;
        DeclaredMaterializationMap declaredAssigns;

        for (const auto opId : opOrder)
        {
            ++ctx.comparisonCandidates;
            const auto kind = ctx.graph.opKind(opId);
            
            // Handle unsigned >= 0 (always true) and unsigned <= max (always true)
            bool isGe = (kind == ::wolvrix::lib::dialect::grh::op::ge);
            bool isLe = (kind == ::wolvrix::lib::dialect::grh::op::le);
            bool isGt = (kind == ::wolvrix::lib::dialect::grh::op::gt);
            bool isLt = (kind == ::wolvrix::lib::dialect::grh::op::lt);
            const bool isTwoState =
                options_.semantics == ConstantFoldOptions::Semantics::TwoState;
            
            if (!isGe && !isLe && !(isTwoState && (isGt || isLt)))
            {
                continue;
            }
            
            const auto operands = ctx.graph.opOperands(opId);
            const auto results = ctx.graph.opResults(opId);
            if (operands.size() < 2 || results.empty())
            {
                continue;
            }
            
            const wolvrix::lib::core::ValueId lhsId = operands[0];
            const wolvrix::lib::core::ValueId rhsId = operands[1];
            const wolvrix::lib::core::ValueId resultId = results[0];
            
            if (!lhsId.valid() || !rhsId.valid() || !resultId.valid())
            {
                continue;
            }
            
            const bool lhsSigned = ctx.graph.valueSigned(lhsId);
            const bool rhsSigned = ctx.graph.valueSigned(rhsId);

            const auto isConstZero = [&](wolvrix::lib::core::ValueId valueId) -> bool {
                auto it = ctx.constants.find(valueId);
                if (it == ctx.constants.end())
                {
                    return false;
                }
                if (it->second.hasUnknown)
                {
                    return false;
                }
                const auto &sv = it->second.value;
                return sv.getBitWidth() > 0 && sv.getActiveBits() == 0;
            };

            const auto foldToBool = [&](bool value) {
                // The accepted rewrite needs an owning snapshot: constant
                // creation and root redirection mutate the graph below.
                const wolvrix::lib::core::Operation op = ctx.graph.getOperation(opId);
                slang::SVInt foldedValue(1, value ? 1 : 0, false);
                auto onError = [&](const std::string &msg)
                { this->error(ctx.graph, op, msg); ctx.failed = true; };
                wolvrix::lib::core::ValueId newValue =
                    createReplacementConstant(ctx.graph, *ctx.pool, ctx.constants,
                                              ctx.protectDeclaredSymbols, op, 0, resultId, foldedValue);
                replaceUsers(ctx.graph, resultId, newValue, onError);
                if (ctx.protectDeclaredSymbols && isDeclaredValue(ctx.graph, resultId))
                {
                    recordDeclaredConst(declaredAssigns, op, resultId, formatConstLiteral(foldedValue));
                }
                opsToErase.push_back(opId);
                simplified = true;
                ++ctx.unsignedCmpSimplified;
            };

            if (isTwoState && !(lhsSigned && rhsSigned))
            {
                // In 2-state semantics, unsigned 0 > x and x < 0 are always false.
                if ((isGt && isConstZero(lhsId)) || (isLt && isConstZero(rhsId)))
                {
                    foldToBool(false);
                    continue;
                }
                // In 2-state semantics, unsigned 0 <= x and x >= 0 are always true.
                if ((isLe && isConstZero(lhsId)) || (isGe && isConstZero(rhsId)))
                {
                    foldToBool(true);
                    continue;
                }
            }
            
            // Check for unsigned >= 0 (always true for unsigned)
            // LHS must be unsigned, RHS must be constant 0
            if (isGe && !lhsSigned)
            {
                auto rhsConstIt = ctx.constants.find(rhsId);
                if (rhsConstIt != ctx.constants.end())
                {
                    const auto &rhsSv = rhsConstIt->second.value;
                    // Check if RHS is zero
                    if (rhsSv.getBitWidth() > 0 && rhsSv.getActiveBits() == 0)
                    {
                        foldToBool(true);
                        continue;
                    }
                }
            }
            
            // Check for unsigned <= max_value (always true for unsigned)
            // LHS must be unsigned, RHS must be constant with all 1s at LHS width
            if (isLe && !lhsSigned)
            {
                auto rhsConstIt = ctx.constants.find(rhsId);
                if (rhsConstIt != ctx.constants.end())
                {
                    const auto &rhsSv = rhsConstIt->second.value;
                    int64_t lhsWidth = ctx.graph.valueWidth(lhsId);
                    
                    if (lhsWidth > 0 && rhsSv.getBitWidth() > 0)
                    {
                        // Check if RHS is all 1s up to LHS width
                        // Resize RHS to LHS width and check if all bits are 1
                        slang::SVInt resizedRhs = rhsSv.resize(static_cast<slang::bitwidth_t>(lhsWidth));
                        bool allOnes = true;
                        for (int i = 0; i < lhsWidth; ++i)
                        {
                            if (!resizedRhs[i])
                            {
                                allOnes = false;
                                break;
                            }
                        }
                        
                        if (allOnes)
                        {
                            foldToBool(true);
                        }
                    }
                }
            }
        }
        
        for (const auto opId : opsToErase)
        {
            if (!ctx.graph.eraseOp(opId))
            {
                const wolvrix::lib::core::Operation op = ctx.graph.getOperation(opId);
                error(ctx.graph, op, "Failed to erase simplified unsigned comparison op");
                ctx.failed = true;
            }
            else
            {
                ++ctx.opsErased;
                materializeDeclaredSymbols(ctx.graph, declaredAssigns, opId,
                                           [&](const std::string &msg)
                                           { this->error(ctx.graph, msg); ctx.failed = true; });
            }
        }
        
        return simplified;
    }

    bool ConstantFoldPass::processSingleGraph(GraphFoldContext &ctx)
    {
        bool graphChanged = false;

        const bool phaseTiming = std::getenv("WOLVRIX_SIMPLIFY_PHASE_TIMING") != nullptr;
        auto phaseStart = std::chrono::steady_clock::now();
        auto phaseTick = [&](const char *name) {
            if (!phaseTiming)
            {
                return;
            }
            const auto now = std::chrono::steady_clock::now();
            std::fprintf(stderr, "[const-fold-phase] graph=%s phase=%s %lldms\n",
                         ctx.graph.symbol().c_str(), name,
                         static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                    now - phaseStart)
                                                    .count()));
            phaseStart = now;
        };

        // Phase 1: Collect constants from existing grh.constant ops and dedupe
        graphChanged = collectConstants(ctx) || graphChanged;
        phaseTick("collectConstants");

        // Phase 2: Drain the folding worklist, independent of storage order.
        graphChanged = iterativeFolding(ctx) || graphChanged;
        phaseTick("iterativeFolding");

        // Phase 3: Simplify slice operations
        const bool slicesChanged = simplifySlices(ctx);
        graphChanged = slicesChanged || graphChanged;
        phaseTick("simplifySlices");

        // Keep the pool's values alive until all constant creation is done.
        const bool comparisonsChanged = simplifyUnsignedComparisons(ctx);
        graphChanged = comparisonsChanged || graphChanged;
        needsRevisit_ = needsRevisit_ || slicesChanged || comparisonsChanged;
        phaseTick("simplifyUnsignedComparisons");

        graphChanged = eliminateDeadConstants(ctx) || graphChanged;
        phaseTick("eliminateDeadConstants");

        return graphChanged;
    }

    core::PassResult ConstantFoldPass::run()
    {
        needsRevisit_ = false;
        stats_ = {};
        core::PassResult result;
        ConstantStore constants;
        bool failed = false;
        const std::size_t graphCount = design().graphs().size();
        auto *dirty = getSessionValue<detail::DirtyWorklist>("simplify.dirty");
        const auto activeGraphs = dirty ? dirty->take(id()) : std::nullopt;
        if (dirty && dirty->active && !activeGraphs) return {};
        std::unordered_set<std::string> changedGraphNames;
        logDebug("begin graphs=" + std::to_string(graphCount));
        std::size_t changedGraphs = 0;
        std::size_t totalDedupedConstants = 0;
        std::size_t totalFoldedOps = 0;
        std::size_t totalSimplifiedSlices = 0;
        std::size_t totalDeadConstants = 0;
        std::size_t totalUnsignedCmp = 0;
        std::size_t totalOpsErased = 0;

        auto handleException = [&](const std::exception &ex)
        {
            this->error(std::string("Unhandled exception: ") + ex.what());
            failed = true;
        };

        try
        {
            // Iterate over all graphs
            for (const auto &graphEntry : design().graphs())
            {
                if (activeGraphs && !activeGraphs->contains(graphEntry.first)) continue;
                wolvrix::lib::core::Graph &graph = *graphEntry.second;
                if (auto *cache = getSessionValue<ingest::node::ValidationCache>("firrtl.node.validation"))
                    ingest::node::requireValid(graph, *cache);
                else
                    ingest::node::requireValid(graph);

                // Create per-graph context with fresh state
                GraphFoldContext ctx{
                    graph,
                    constants,  // Shared across graphs (constants can reference values from other graphs)
                    std::make_unique<ConstantPool>(),  // Fresh constant pool for this graph
                    failed
                };
                ctx.protectDeclaredSymbols = keepDeclaredSymbols();

                // Process the graph
                bool graphChanged = processSingleGraph(ctx);
                result.changed = result.changed || graphChanged;
                if (graphChanged)
                {
                    ++changedGraphs;
                    changedGraphNames.insert(graphEntry.first);
                }
                totalDedupedConstants += ctx.dedupedConstants;
                totalFoldedOps += ctx.foldedOpsCount;
                totalSimplifiedSlices += ctx.simplifiedSlices;
                totalDeadConstants += ctx.deadConstantsRemoved;
                totalUnsignedCmp += ctx.unsignedCmpSimplified;
                totalOpsErased += ctx.opsErased;
                stats_.constantsVisited += ctx.constantsVisited;
                stats_.worklistEnqueued += ctx.worklistEnqueued;
                stats_.worklistPopped += ctx.worklistPopped;
                stats_.sliceCandidates += ctx.sliceCandidates;
                stats_.comparisonCandidates += ctx.comparisonCandidates;
                stats_.deadConstantCandidates += ctx.deadConstantCandidates;
            }

            if (failed)
            {
                result.failed = true;
            }

            if (dirty) {
                for (const auto& graph : changedGraphNames) {
                    dirty->enqueue("redundant-elim", graph);
                    dirty->enqueue("dead-code-elim", graph);
                    if (needsRevisit_) dirty->enqueue("const-fold", graph);
                }
            }

            std::string message = "graphs=" + std::to_string(graphCount);
            message.append(", changedGraphs=");
            message.append(std::to_string(changedGraphs));
            message.append(", foldedOps=");
            message.append(std::to_string(totalFoldedOps));
            message.append(", dedupedConsts=");
            message.append(std::to_string(totalDedupedConstants));
            message.append(", sliceSimplified=");
            message.append(std::to_string(totalSimplifiedSlices));
            message.append(", deadConsts=");
            message.append(std::to_string(totalDeadConstants));
            message.append(", unsignedCmp=");
            message.append(std::to_string(totalUnsignedCmp));
            message.append(", opsErased=");
            message.append(std::to_string(totalOpsErased));
            message.append(result.failed ? ", failed=true" : ", failed=false");
            logDebug(std::move(message));
            stats_.graphs = graphCount;
            stats_.changedGraphs = changedGraphs;
            stats_.foldedOps = totalFoldedOps;
            stats_.dedupedConstants = totalDedupedConstants;
            stats_.simplifiedSlices = totalSimplifiedSlices;
            stats_.deadConstants = totalDeadConstants;
            stats_.unsignedComparisons = totalUnsignedCmp;
            stats_.opsErased = totalOpsErased;
            return result;
        }
        catch (const std::exception &ex)
        {
            handleException(ex);
            logError(std::string("aborted: ") + ex.what());
            result.failed = true;
            return result;
        }
    }

} // namespace wolvrix::lib::transform
