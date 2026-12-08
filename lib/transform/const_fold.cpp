#include "core/decode_table.hpp"
#include "transform/const_fold.hpp"

#include "core/grh.hpp"

#include "slang/numeric/SVInt.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace wolvrix::lib::transform
{

    // The decode-table frontend selects this explicitly for a build.  Keep the
    // old research name as a compatibility fallback for diagnostic fixtures and
    // frozen experiments created before the option became a normal build input.
    static bool foldConstantDecode() {
        const char* value = std::getenv("WOLVRIX_FOLD_CONSTANT_DECODE");
        if (!value)
            value = std::getenv("WOLVRIX_RESEARCH_FOLD_CONSTANT_DECODE");
        return value && std::string_view(value) == "1";
    }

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

        bool operator==(const ConstantKey &other) const
        {
            return width == other.width &&
                   isSigned == other.isSigned &&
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

        using ConstantStore = std::unordered_map<wolvrix::lib::grh::ValueId, ConstantValue, wolvrix::lib::grh::ValueIdHash>;
        using ConstantPool = std::unordered_map<ConstantKey, wolvrix::lib::grh::ValueId, ConstantKeyHash>;

        bool isFoldable(wolvrix::lib::grh::OperationKind kind)
        {
            switch (kind)
            {
            case wolvrix::lib::grh::OperationKind::kSystemFunction:
            case wolvrix::lib::grh::OperationKind::kAdd:
            case wolvrix::lib::grh::OperationKind::kSub:
            case wolvrix::lib::grh::OperationKind::kMul:
            case wolvrix::lib::grh::OperationKind::kDiv:
            case wolvrix::lib::grh::OperationKind::kMod:
            case wolvrix::lib::grh::OperationKind::kEq:
            case wolvrix::lib::grh::OperationKind::kNe:
            case wolvrix::lib::grh::OperationKind::kCaseEq:
            case wolvrix::lib::grh::OperationKind::kCaseNe:
            case wolvrix::lib::grh::OperationKind::kWildcardEq:
            case wolvrix::lib::grh::OperationKind::kWildcardNe:
            case wolvrix::lib::grh::OperationKind::kLt:
            case wolvrix::lib::grh::OperationKind::kLe:
            case wolvrix::lib::grh::OperationKind::kGt:
            case wolvrix::lib::grh::OperationKind::kGe:
            case wolvrix::lib::grh::OperationKind::kAnd:
            case wolvrix::lib::grh::OperationKind::kOr:
            case wolvrix::lib::grh::OperationKind::kXor:
            case wolvrix::lib::grh::OperationKind::kXnor:
            case wolvrix::lib::grh::OperationKind::kNot:
            case wolvrix::lib::grh::OperationKind::kLogicAnd:
            case wolvrix::lib::grh::OperationKind::kLogicOr:
            case wolvrix::lib::grh::OperationKind::kLogicNot:
            case wolvrix::lib::grh::OperationKind::kCountTrailingZeros:
            case wolvrix::lib::grh::OperationKind::kCountOnes:
            case wolvrix::lib::grh::OperationKind::kDecodeTable:
            case wolvrix::lib::grh::OperationKind::kGrayDecode:
            case wolvrix::lib::grh::OperationKind::kReduceAnd:
            case wolvrix::lib::grh::OperationKind::kReduceOr:
            case wolvrix::lib::grh::OperationKind::kReduceXor:
            case wolvrix::lib::grh::OperationKind::kReduceNor:
            case wolvrix::lib::grh::OperationKind::kReduceNand:
            case wolvrix::lib::grh::OperationKind::kReduceXnor:
            case wolvrix::lib::grh::OperationKind::kShl:
            case wolvrix::lib::grh::OperationKind::kLShr:
            case wolvrix::lib::grh::OperationKind::kAShr:
            case wolvrix::lib::grh::OperationKind::kMux:
            case wolvrix::lib::grh::OperationKind::kAssign:
            case wolvrix::lib::grh::OperationKind::kConcat:
            case wolvrix::lib::grh::OperationKind::kReplicate:
            case wolvrix::lib::grh::OperationKind::kSliceStatic:
            case wolvrix::lib::grh::OperationKind::kSliceDynamic:
            case wolvrix::lib::grh::OperationKind::kSliceArray:
                return true;
            default:
                return false;
            }
        }

        std::optional<std::string> getStringAttr(const wolvrix::lib::grh::Graph &graph, const wolvrix::lib::grh::Operation &op, std::string_view key)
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

        std::optional<bool> getBoolAttr(const wolvrix::lib::grh::Graph &graph, const wolvrix::lib::grh::Operation &op, std::string_view key)
        {
            (void)graph;
            auto attr = op.attr(key);
            if (!attr)
            {
                return std::nullopt;
            }
            if (const auto *value = std::get_if<bool>(&*attr))
            {
                return *value;
            }
            return std::nullopt;
        }

        std::optional<int64_t> getIntAttr(const wolvrix::lib::grh::Graph &graph, const wolvrix::lib::grh::Operation &op, std::string_view key)
        {
            (void)graph;
            auto attr = op.attr(key);
            if (!attr)
            {
                return std::nullopt;
            }
            if (const auto *value = std::get_if<int64_t>(&*attr))
            {
                return *value;
            }
            return std::nullopt;
        }

        bool isGraphAcyclic(const wolvrix::lib::grh::Graph &graph)
        {
            const auto ops = graph.operations();
            if (ops.empty())
            {
                return true;
            }
            uint32_t maxOpIdx = 0;
            for (const auto opId : ops)
            {
                if (opId.valid() && opId.index > maxOpIdx)
                {
                    maxOpIdx = opId.index;
                }
            }
            const std::size_t n = static_cast<std::size_t>(maxOpIdx) + 1;
            std::vector<uint8_t> alive(n, 0);
            std::vector<uint32_t> inDegree(n, 0);
            std::vector<uint32_t> outCount(n, 0);
            std::size_t opCount = 0;
            for (const auto opId : ops)
            {
                if (!opId.valid())
                {
                    continue;
                }
                alive[opId.index] = 1;
                ++opCount;
            }
            std::size_t edgeCount = 0;
            for (const auto opId : ops)
            {
                if (!opId.valid())
                {
                    continue;
                }
                for (const auto operandId : graph.opOperands(opId))
                {
                    if (!operandId.valid())
                    {
                        continue;
                    }
                    const auto defOpId = graph.valueDef(operandId);
                    if (defOpId.valid() && defOpId.index < n && alive[defOpId.index])
                    {
                        ++inDegree[opId.index];
                        ++outCount[defOpId.index];
                        ++edgeCount;
                    }
                }
            }
            std::vector<uint32_t> offset(n + 1, 0);
            for (std::size_t i = 0; i < n; ++i)
            {
                offset[i + 1] = offset[i] + outCount[i];
            }
            std::vector<uint32_t> edges(edgeCount);
            std::vector<uint32_t> cursor = offset;
            for (const auto opId : ops)
            {
                if (!opId.valid())
                {
                    continue;
                }
                for (const auto operandId : graph.opOperands(opId))
                {
                    if (!operandId.valid())
                    {
                        continue;
                    }
                    const auto defOpId = graph.valueDef(operandId);
                    if (defOpId.valid() && defOpId.index < n && alive[defOpId.index])
                    {
                        edges[cursor[defOpId.index]++] = opId.index;
                    }
                }
            }
            std::vector<uint32_t> queue;
            queue.reserve(opCount);
            for (const auto opId : ops)
            {
                if (opId.valid() && inDegree[opId.index] == 0)
                {
                    queue.push_back(opId.index);
                }
            }
            std::size_t head = 0;
            while (head < queue.size())
            {
                const uint32_t u = queue[head++];
                for (uint32_t e = offset[u]; e < offset[u + 1]; ++e)
                {
                    const uint32_t v = edges[e];
                    if (--inDegree[v] == 0)
                    {
                        queue.push_back(v);
                    }
                }
            }
            return queue.size() == opCount;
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

        bool isValuePortBound(const wolvrix::lib::grh::Graph &graph, wolvrix::lib::grh::ValueId value)
        {
            return value.valid() &&
                   (graph.valueIsInput(value) || graph.valueIsOutput(value) || graph.valueIsInout(value));
        }

        std::optional<ConstantValue> parseConstLiteral(const wolvrix::lib::grh::Graph &graph, const wolvrix::lib::grh::Operation &op, const wolvrix::lib::grh::Value &value, const std::string &literal, const std::function<void(std::string)> &onError)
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
                    onError("Value width must be positive for constant propagation: " + std::string(value.symbolText()));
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

        std::optional<ConstantValue> parseConstValue(const wolvrix::lib::grh::Graph &graph, const wolvrix::lib::grh::Operation &op, const wolvrix::lib::grh::Value &value, const std::function<void(std::string)> &onError)
        {
            auto literalOpt = getStringAttr(graph, op, "constValue");
            if (!literalOpt)
            {
                onError("kConstant missing constValue attribute");
                return std::nullopt;
            }
            return parseConstLiteral(graph, op, value, *literalOpt, onError);
        }

        bool operandsAreConstant(std::span<const wolvrix::lib::grh::ValueId> operands, const ConstantStore &store)
        {
            for (const auto valId : operands)
            {
                if (!valId.valid())
                {
                    return false;
                }
                if (store.find(valId) == store.end())
                {
                    return false;
                }
            }
            return true;
        }

        bool operandsAreConstant(const wolvrix::lib::grh::Operation &op, const ConstantStore &store)
        {
            return operandsAreConstant(op.operands(), store);
        }

        slang::SVInt normalizeToValue(const wolvrix::lib::grh::Value &value, const slang::SVInt &raw)
        {
            slang::SVInt adjusted = raw;
            adjusted.setSigned(value.isSigned());
            adjusted = adjusted.resize(static_cast<slang::bitwidth_t>(value.width()));
            adjusted.setSigned(value.isSigned());
            return adjusted;
        }

        std::optional<slang::SVInt> foldBinary(const wolvrix::lib::grh::Operation &op, wolvrix::lib::grh::OperationKind kind, const std::vector<slang::SVInt> &operands)
        {
            const slang::SVInt &lhs = operands[0];
            const slang::SVInt &rhs = operands[1];
            switch (kind)
            {
            case wolvrix::lib::grh::OperationKind::kAdd:
                return lhs + rhs;
            case wolvrix::lib::grh::OperationKind::kSub:
                return lhs - rhs;
            case wolvrix::lib::grh::OperationKind::kMul:
                return lhs * rhs;
            case wolvrix::lib::grh::OperationKind::kDiv:
                return lhs / rhs;
            case wolvrix::lib::grh::OperationKind::kMod:
                return lhs % rhs;
            case wolvrix::lib::grh::OperationKind::kAnd:
                return lhs & rhs;
            case wolvrix::lib::grh::OperationKind::kOr:
                return lhs | rhs;
            case wolvrix::lib::grh::OperationKind::kXor:
                return lhs ^ rhs;
            case wolvrix::lib::grh::OperationKind::kXnor:
                return ~(lhs ^ rhs);
            case wolvrix::lib::grh::OperationKind::kEq:
                return slang::SVInt(lhs == rhs);
            case wolvrix::lib::grh::OperationKind::kNe:
                return slang::SVInt(lhs != rhs);
            case wolvrix::lib::grh::OperationKind::kCaseEq:
                return slang::SVInt(exactlyEqual(lhs, rhs));
            case wolvrix::lib::grh::OperationKind::kCaseNe:
                return slang::SVInt(!exactlyEqual(lhs, rhs));
            case wolvrix::lib::grh::OperationKind::kWildcardEq:
                return slang::SVInt(caseXWildcardEqual(lhs, rhs));
            case wolvrix::lib::grh::OperationKind::kWildcardNe:
                return slang::SVInt(!caseXWildcardEqual(lhs, rhs));
            case wolvrix::lib::grh::OperationKind::kLt:
                return slang::SVInt(lhs < rhs);
            case wolvrix::lib::grh::OperationKind::kLe:
                return slang::SVInt(lhs <= rhs);
            case wolvrix::lib::grh::OperationKind::kGt:
                return slang::SVInt(lhs > rhs);
            case wolvrix::lib::grh::OperationKind::kGe:
                return slang::SVInt(lhs >= rhs);
            case wolvrix::lib::grh::OperationKind::kLogicAnd:
                return slang::SVInt(lhs && rhs);
            case wolvrix::lib::grh::OperationKind::kLogicOr:
                return slang::SVInt(lhs || rhs);
            case wolvrix::lib::grh::OperationKind::kShl:
                return lhs.shl(rhs);
            case wolvrix::lib::grh::OperationKind::kLShr:
                return lhs.lshr(rhs);
            case wolvrix::lib::grh::OperationKind::kAShr:
                return lhs.ashr(rhs);
            default:
                (void)op;
                return std::nullopt;
            }
        }

        std::optional<slang::SVInt> foldUnary(const wolvrix::lib::grh::Operation &op, wolvrix::lib::grh::OperationKind kind, const slang::SVInt &operand)
        {
            switch (kind)
            {
            case wolvrix::lib::grh::OperationKind::kNot:
                return ~operand;
            case wolvrix::lib::grh::OperationKind::kLogicNot:
                return slang::SVInt(!operand);
            case wolvrix::lib::grh::OperationKind::kCountTrailingZeros: {
                if (operand.hasUnknown()) return std::nullopt;
                uint64_t count = 0;
                while (count < operand.getBitWidth() &&
                       operand[static_cast<int32_t>(count)].value == 0) ++count;
                return slang::SVInt(count);
            }
            case wolvrix::lib::grh::OperationKind::kCountOnes: {
                if (operand.hasUnknown()) return std::nullopt;
                uint64_t count = 0;
                for (int32_t i = 0; i < operand.getBitWidth(); ++i)
                    count += operand[i].value != 0;
                return slang::SVInt(count);
            }
            case wolvrix::lib::grh::OperationKind::kDecodeTable: {
                if (operand.hasUnknown()) return std::nullopt;
                auto attr=op.attr("decode.table");
                if (!attr || !std::holds_alternative<std::string>(*attr)) return std::nullopt;
                auto table=wolvrix::lib::decode::parse(std::get<std::string>(*attr));
                wolvrix::lib::decode::Words input((table.input+63)/64,0);
                for(int i=0;i<table.input;++i) if(operand[i].value) input[i/64]|=uint64_t(1)<<(i%64);
                auto words=wolvrix::lib::decode::evaluate(table,input);
                slang::SVInt result(table.output,0,false);
                for(int i=0;i<table.output;++i) if((words[i/64]>>(i%64))&1) result.set(i,i,slang::SVInt(1,1,false));
                return result;
            }
            case wolvrix::lib::grh::OperationKind::kGrayDecode: {
                if (operand.hasUnknown()) return std::nullopt;
                slang::SVInt result(operand.getBitWidth(), 0, false);
                bool prefix = false;
                for (int32_t i = operand.getBitWidth() - 1; i >= 0; --i) {
                    prefix ^= operand[i].value != 0;
                    result.set(i, i, slang::SVInt(1, prefix ? 1u : 0u, false));
                }
                return result;
            }
            case wolvrix::lib::grh::OperationKind::kReduceAnd:
                return slang::SVInt(operand.reductionAnd());
            case wolvrix::lib::grh::OperationKind::kReduceOr:
                return slang::SVInt(operand.reductionOr());
            case wolvrix::lib::grh::OperationKind::kReduceXor:
                return slang::SVInt(operand.reductionXor());
            case wolvrix::lib::grh::OperationKind::kReduceNor:
                return slang::SVInt(!operand.reductionOr());
            case wolvrix::lib::grh::OperationKind::kReduceNand:
                return slang::SVInt(!operand.reductionAnd());
            case wolvrix::lib::grh::OperationKind::kReduceXnor:
                return slang::SVInt(!operand.reductionXor());
            default:
                (void)op;
                return std::nullopt;
            }
        }

        std::optional<std::vector<slang::SVInt>> foldOperation(const wolvrix::lib::grh::Graph &graph, const wolvrix::lib::grh::Operation &op, const ConstantStore &store, const FoldOptions options, const std::function<void(std::string)> &onError, const std::function<void(std::string)> &onWarning)
        {
            if (op.results().empty())
            {
                return std::nullopt;
            }

            if ((op.kind() == wolvrix::lib::grh::OperationKind::kCountTrailingZeros ||
                 op.kind() == wolvrix::lib::grh::OperationKind::kCountOnes ||
                 op.kind() == wolvrix::lib::grh::OperationKind::kGrayDecode ||
                 op.kind() == wolvrix::lib::grh::OperationKind::kDecodeTable) &&
                (op.operands().size() != 1 || op.results().size() != 1))
            {
                onError("unary intrinsic requires one input and one result");
                return std::nullopt;
            }
            if (op.kind() == wolvrix::lib::grh::OperationKind::kDecodeTable &&
                options.semantics == ConstantFoldOptions::Semantics::TwoState && foldConstantDecode()) {
                try {
                    const auto attr = getStringAttr(graph, op, "decode.table");
                    if (!attr) {
                        onError("kDecodeTable missing decode.table attribute");
                        return std::nullopt;
                    }
                    const auto table = wolvrix::lib::decode::parse(*attr);
                    if (graph.getValue(op.operands()[0]).width() != table.input ||
                        graph.getValue(op.results()[0]).width() != table.output) {
                        onError("kDecodeTable width mismatch");
                        return std::nullopt;
                    }
                    if (const auto words = wolvrix::lib::decode::constantOutput(table)) {
                        slang::SVInt value(table.output, 0, false);
                        for (int bit = 0; bit < table.output; ++bit) {
                            if (((*words)[bit / 64] >> (bit % 64)) & 1) {
                                value.set(bit, bit, slang::SVInt(1, 1, false));
                            }
                        }
                        return std::vector<slang::SVInt>{normalizeToValue(graph.getValue(op.results()[0]), value)};
                    }
                } catch (const std::exception &e) {
                    onError(std::string("Invalid decode table during folding: ") + e.what());
                    return std::nullopt;
                }
            }
            std::vector<slang::SVInt> operands;
            operands.reserve(op.operands().size());
            bool hasUnknown = false;
            for (std::size_t i = 0; i < op.operands().size(); ++i)
            {
                const auto valId = op.operands()[i];
                if (!valId.valid())
                {
                    onError("Operand missing during constant propagation");
                    return std::nullopt;
                }
                auto it = store.find(valId);
                if (it == store.end())
                {
                    return std::nullopt;
                }
                hasUnknown = hasUnknown || it->second.hasUnknown;
                operands.push_back(it->second.value);
            }

            if (options.xFold == ConstantFoldOptions::XFoldMode::Strict && hasUnknown)
            {
                return std::nullopt;
            }

            std::optional<slang::SVInt> folded;
            switch (op.kind())
            {
            case wolvrix::lib::grh::OperationKind::kSystemFunction: {
                auto name = getStringAttr(graph, op, "name");
                if (!name || name->empty())
                {
                    return std::nullopt;
                }
                if (auto sideEffect = getBoolAttr(graph, op, "hasSideEffects"); sideEffect && *sideEffect)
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
            case wolvrix::lib::grh::OperationKind::kAdd:
            case wolvrix::lib::grh::OperationKind::kSub:
            case wolvrix::lib::grh::OperationKind::kMul:
            case wolvrix::lib::grh::OperationKind::kDiv:
            case wolvrix::lib::grh::OperationKind::kMod:
            case wolvrix::lib::grh::OperationKind::kEq:
            case wolvrix::lib::grh::OperationKind::kNe:
            case wolvrix::lib::grh::OperationKind::kCaseEq:
            case wolvrix::lib::grh::OperationKind::kCaseNe:
            case wolvrix::lib::grh::OperationKind::kWildcardEq:
            case wolvrix::lib::grh::OperationKind::kWildcardNe:
            case wolvrix::lib::grh::OperationKind::kLt:
            case wolvrix::lib::grh::OperationKind::kLe:
            case wolvrix::lib::grh::OperationKind::kGt:
            case wolvrix::lib::grh::OperationKind::kGe:
            case wolvrix::lib::grh::OperationKind::kAnd:
            case wolvrix::lib::grh::OperationKind::kOr:
            case wolvrix::lib::grh::OperationKind::kXor:
            case wolvrix::lib::grh::OperationKind::kXnor:
            case wolvrix::lib::grh::OperationKind::kLogicAnd:
            case wolvrix::lib::grh::OperationKind::kLogicOr:
            case wolvrix::lib::grh::OperationKind::kShl:
            case wolvrix::lib::grh::OperationKind::kLShr:
            case wolvrix::lib::grh::OperationKind::kAShr:
                folded = foldBinary(op, op.kind(), operands);
                break;
            case wolvrix::lib::grh::OperationKind::kNot:
            case wolvrix::lib::grh::OperationKind::kLogicNot:
            case wolvrix::lib::grh::OperationKind::kCountTrailingZeros:
            case wolvrix::lib::grh::OperationKind::kCountOnes:
            case wolvrix::lib::grh::OperationKind::kDecodeTable:
            case wolvrix::lib::grh::OperationKind::kGrayDecode:
            case wolvrix::lib::grh::OperationKind::kReduceAnd:
            case wolvrix::lib::grh::OperationKind::kReduceOr:
            case wolvrix::lib::grh::OperationKind::kReduceXor:
            case wolvrix::lib::grh::OperationKind::kReduceNor:
            case wolvrix::lib::grh::OperationKind::kReduceNand:
            case wolvrix::lib::grh::OperationKind::kReduceXnor:
                folded = foldUnary(op, op.kind(), operands[0]);
                break;
            case wolvrix::lib::grh::OperationKind::kAssign:
                folded = operands[0];
                break;
            case wolvrix::lib::grh::OperationKind::kConcat:
                folded = slang::SVInt::concat(operands);
                break;
            case wolvrix::lib::grh::OperationKind::kReplicate:
            {
                auto repOpt = getIntAttr(graph, op, "rep");
                if (!repOpt)
                {
                    onError("kReplicate missing required 'rep' attribute");
                    return std::nullopt;
                }
                if (*repOpt <= 0)
                {
                    onError("kReplicate requires positive rep attribute");
                    return std::nullopt;
                }
                slang::SVInt times(static_cast<uint64_t>(*repOpt));
                folded = operands[0].replicate(times);
                break;
            }
            case wolvrix::lib::grh::OperationKind::kMux:
                folded = slang::SVInt::conditional(operands[0], operands[1], operands[2]);
                break;
            case wolvrix::lib::grh::OperationKind::kSliceStatic:
            {
                auto startOpt = getIntAttr(graph, op, "sliceStart");
                auto endOpt = getIntAttr(graph, op, "sliceEnd");
                if (!startOpt || !endOpt)
                {
                    onError("kSliceStatic missing sliceStart/sliceEnd attributes");
                    return std::nullopt;
                }
                int64_t start = *startOpt;
                int64_t end = *endOpt;
                if (start < 0 || end < start)
                {
                    onError("kSliceStatic has invalid slice range");
                    return std::nullopt;
                }
                uint64_t width = static_cast<uint64_t>(end - start + 1);
                folded = operands[0].lshr(static_cast<slang::bitwidth_t>(start)).trunc(static_cast<slang::bitwidth_t>(width));
                break;
            }
            case wolvrix::lib::grh::OperationKind::kSliceDynamic:
            case wolvrix::lib::grh::OperationKind::kSliceArray:
            {
                auto widthOpt = getIntAttr(graph, op, "sliceWidth");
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
                slang::SVInt shifted = input.lshr(offset);
                folded = shifted.trunc(static_cast<slang::bitwidth_t>(width));
                break;
            }
            default:
                return std::nullopt;
            }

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

        bool isDeclaredValue(const wolvrix::lib::grh::Graph &graph, wolvrix::lib::grh::ValueId valueId)
        {
            if (!valueId.valid())
            {
                return false;
            }
            return graph.isDeclaredSymbol(graph.valueSymbol(valueId));
        }

        struct DeclaredMaterialization
        {
            wolvrix::lib::grh::ValueId result;
            wolvrix::lib::grh::ValueId operand;
            std::optional<std::string> constLiteral;
            std::optional<wolvrix::lib::grh::SrcLoc> srcLoc;
        };

        using DeclaredMaterializationMap =
            std::unordered_map<wolvrix::lib::grh::OperationId,
                               std::vector<DeclaredMaterialization>,
                               wolvrix::lib::grh::OperationIdHash>;

        void recordDeclaredAssign(DeclaredMaterializationMap &assigns,
                                  const wolvrix::lib::grh::Operation &op,
                                  wolvrix::lib::grh::ValueId result,
                                  wolvrix::lib::grh::ValueId operand)
        {
            DeclaredMaterialization entry{result, operand, std::nullopt, op.srcLoc()};
            if (!entry.srcLoc)
            {
                entry.srcLoc = makeTransformSrcLoc("const-fold", "declared_assign");
            }
            assigns[op.id()].push_back(std::move(entry));
        }

        void recordDeclaredConst(DeclaredMaterializationMap &assigns,
                                 const wolvrix::lib::grh::Operation &op,
                                 wolvrix::lib::grh::ValueId result,
                                 std::string_view literal)
        {
            DeclaredMaterialization entry{result, wolvrix::lib::grh::ValueId::invalid(),
                                          std::string(literal), op.srcLoc()};
            if (!entry.srcLoc)
            {
                entry.srcLoc = makeTransformSrcLoc("const-fold", "declared_const");
            }
            assigns[op.id()].push_back(std::move(entry));
        }

        void materializeDeclaredSymbols(wolvrix::lib::grh::Graph &graph,
                                        const DeclaredMaterializationMap &assigns,
                                        wolvrix::lib::grh::OperationId opId,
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
                        const wolvrix::lib::grh::OperationId constOp =
                            graph.createOperation(wolvrix::lib::grh::OperationKind::kConstant);
                        if (entry.srcLoc)
                        {
                            graph.setOpSrcLoc(constOp, *entry.srcLoc);
                        }
                        graph.addResult(constOp, entry.result);
                        graph.setAttr(constOp, "constValue", *entry.constLiteral);
                    }
                    else
                    {
                        if (!entry.operand.valid())
                        {
                            onError("Declared assign missing operand");
                            continue;
                        }
                        const wolvrix::lib::grh::OperationId assignOp =
                            graph.createOperation(wolvrix::lib::grh::OperationKind::kAssign);
                        graph.addOperand(assignOp, entry.operand);
                        graph.addResult(assignOp, entry.result);
                        if (entry.srcLoc)
                        {
                            graph.setOpSrcLoc(assignOp, *entry.srcLoc);
                        }
                    }
                }
                catch (const std::exception &ex)
                {
                    onError(std::string("Failed to materialize declared symbol: ") + ex.what());
                }
            }
        }

        ConstantKey makeConstantKey(const wolvrix::lib::grh::Value &value, const slang::SVInt &sv)
        {
            ConstantKey key;
            key.width = value.width();
            key.isSigned = value.isSigned();
            key.literal = formatConstLiteral(sv);
            return key;
        }

        wolvrix::lib::grh::ValueId createConstant(wolvrix::lib::grh::Graph &graph, ConstantPool &pool,
                                        const wolvrix::lib::grh::Operation &sourceOp, std::size_t resultIndex,
                                        const wolvrix::lib::grh::Value &resultValue,
                                        const slang::SVInt &value)
        {
            ConstantKey key = makeConstantKey(resultValue, value);
            if (auto it = pool.find(key); it != pool.end())
            {
                return it->second;
            }

            const wolvrix::lib::grh::SymbolId valueSym = graph.makeInternalValSym();
            const wolvrix::lib::grh::SymbolId opSym = graph.makeInternalOpSym();
            int32_t width = resultValue.width();
            if (width <= 0)
            {
                width = static_cast<int32_t>(value.getBitWidth());
            }
            const wolvrix::lib::grh::ValueId newValue =
                graph.createValue(valueSym, width, resultValue.isSigned(),
                                  resultValue.type());
            const wolvrix::lib::grh::OperationId constOp = graph.createOperation(wolvrix::lib::grh::OperationKind::kConstant, opSym);
            graph.addResult(constOp, newValue);
            graph.setAttr(constOp, "constValue", formatConstLiteral(value));
            std::string note = "from_";
            note.append(wolvrix::lib::grh::toString(sourceOp.kind()));
            auto genLoc = makeTransformSrcLoc("const-fold", note);
            if (sourceOp.kind() == wolvrix::lib::grh::OperationKind::kDecodeTable && sourceOp.srcLoc() && foldConstantDecode()) {
                genLoc = *sourceOp.srcLoc();
                genLoc.pass = "const-fold";
                genLoc.note += (genLoc.note.empty() ? "" : "; ") + note;
            }
            graph.setValueSrcLoc(newValue, genLoc);
            graph.setOpSrcLoc(constOp, genLoc);
            pool.emplace(std::move(key), newValue);
            return newValue;
        }

        wolvrix::lib::grh::ValueId createConstantClone(wolvrix::lib::grh::Graph &graph,
                                                       const wolvrix::lib::grh::Value &resultValue,
                                                       const slang::SVInt &value,
                                                       std::string_view note)
        {
            const wolvrix::lib::grh::SymbolId valueSym = graph.makeInternalValSym();
            const wolvrix::lib::grh::SymbolId opSym = graph.makeInternalOpSym();
            int32_t width = resultValue.width();
            if (width <= 0)
            {
                width = static_cast<int32_t>(value.getBitWidth());
            }
            const wolvrix::lib::grh::ValueId newValue =
                graph.createValue(valueSym, width, resultValue.isSigned(),
                                  resultValue.type());
            const wolvrix::lib::grh::OperationId constOp =
                graph.createOperation(wolvrix::lib::grh::OperationKind::kConstant, opSym);
            graph.addResult(constOp, newValue);
            graph.setAttr(constOp, "constValue", formatConstLiteral(value));
            const wolvrix::lib::grh::SrcLoc genLoc = makeTransformSrcLoc("const-fold", note);
            graph.setValueSrcLoc(newValue, genLoc);
            graph.setOpSrcLoc(constOp, genLoc);
            return newValue;
        }

        using ConstantStoreLocal = std::unordered_map<wolvrix::lib::grh::ValueId,
                                                      ConstantValue,
                                                      wolvrix::lib::grh::ValueIdHash>;

        wolvrix::lib::grh::ValueId createReplacementConstant(wolvrix::lib::grh::Graph &graph,
                                                             ConstantPool &pool,
                                                             ConstantStoreLocal &constants,
                                                             bool protectDeclaredSymbols,
                                                             const wolvrix::lib::grh::Operation &sourceOp,
                                                             std::size_t resultIndex,
                                                             const wolvrix::lib::grh::Value &resultValue,
                                                             const slang::SVInt &value)
        {
            wolvrix::lib::grh::ValueId newValue =
                createConstant(graph, pool, sourceOp, resultIndex, resultValue, value);
            if (protectDeclaredSymbols && isDeclaredValue(graph, newValue))
            {
                ConstantKey key = makeConstantKey(resultValue, value);
                newValue = createConstantClone(graph, resultValue, value, "clone_const");
                pool.insert_or_assign(std::move(key), newValue);
            }
            constants[newValue] = ConstantValue{value, value.hasUnknown()};
            return newValue;
        }

        void replaceUsers(wolvrix::lib::grh::Graph &graph, wolvrix::lib::grh::ValueId oldValue, wolvrix::lib::grh::ValueId newValue, const std::function<void(std::string)> &onError)
        {
            try
            {
                graph.replaceAllUses(oldValue, newValue);
            }
            catch (const std::exception &ex)
            {
                onError(std::string("Failed to replace operands for constant folding: ") + ex.what());
            }

            if (!graph.valueIsOutput(oldValue))
            {
                return;
            }

            std::vector<std::string> outputPortsToUpdate;
            for (const auto &port : graph.outputPorts())
            {
                if (port.value == oldValue)
                {
                    outputPortsToUpdate.push_back(port.name);
                }
            }

            for (const auto &portName : outputPortsToUpdate)
            {
                try
                {
                    graph.bindOutputPort(portName, newValue);
                }
                catch (const std::exception &ex)
                {
                    onError(std::string("Failed to rebind output port during constant folding: ") + ex.what());
                }
            }
        }

    } // namespace

    ConstantFoldPass::ConstantFoldPass()
        : Pass("const-fold", "const-fold"), options_({})
    {
    }

    ConstantFoldPass::ConstantFoldPass(ConstantFoldOptions options)
        : Pass("const-fold", "const-fold"), options_(options)
    {
    }

    bool ConstantFoldPass::collectConstants(GraphFoldContext &ctx)
    {
        bool dedupedConstants = false;

        struct RawConstKey
        {
            std::string_view literal;
            int32_t width = 0;
            bool isSigned = false;

            bool operator==(const RawConstKey &other) const noexcept
            {
                return width == other.width && isSigned == other.isSigned && literal == other.literal;
            }
        };
        struct RawConstKeyHash
        {
            std::size_t operator()(const RawConstKey &k) const noexcept
            {
                std::size_t h = std::hash<std::string_view>{}(k.literal);
                h ^= std::hash<int32_t>{}(k.width) + 0x9e3779b9 + (h << 6) + (h >> 2);
                h ^= std::hash<bool>{}(k.isSigned) + 0x9e3779b9 + (h << 6) + (h >> 2);
                return h;
            }
        };
        struct CachedParsedConst
        {
            ConstantValue parsed;
            ConstantKey poolKey;
        };
        std::unordered_map<RawConstKey, CachedParsedConst, RawConstKeyHash> parseCache;
        parseCache.reserve(4096);

        for (const auto opId : ctx.graph.operations())
        {
            if (ctx.graph.opKind(opId) != wolvrix::lib::grh::OperationKind::kConstant)
            {
                continue;
            }
            const auto results = ctx.graph.opResults(opId);
            const auto *literalAttr = ctx.graph.opAttr(opId, "constValue");
            const auto *literalPtr = literalAttr ? std::get_if<std::string>(literalAttr) : nullptr;
            for (const auto resId : results)
            {
                if (!resId.valid())
                {
                    const wolvrix::lib::grh::Operation op = ctx.graph.getOperation(opId);
                    error(ctx.graph, op, "kConstant missing result");
                    ctx.failed = true;
                    continue;
                }
                if (ctx.constants.find(resId) != ctx.constants.end())
                {
                    continue;
                }
                if (ctx.graph.valueType(resId) != wolvrix::lib::grh::ValueType::Logic)
                {
                    continue;
                }
                if (!literalPtr)
                {
                    const wolvrix::lib::grh::Operation op = ctx.graph.getOperation(opId);
                    error(ctx.graph, op, "kConstant missing constValue attribute");
                    ctx.failed = true;
                    continue;
                }
                const int32_t width = ctx.graph.valueWidth(resId);
                const bool isSigned = ctx.graph.valueSigned(resId);
                const RawConstKey rawKey{std::string_view(*literalPtr), width, isSigned};
                const CachedParsedConst *cached = nullptr;
                if (auto cacheIt = parseCache.find(rawKey); cacheIt != parseCache.end())
                {
                    cached = &cacheIt->second;
                }
                else
                {
                    const wolvrix::lib::grh::Operation op = ctx.graph.getOperation(opId);
                    const wolvrix::lib::grh::Value res = ctx.graph.getValue(resId);
                    auto reportError = [&](const std::string &msg)
                    { this->error(ctx.graph, op, msg); ctx.failed = true; };
                    auto parsed = parseConstLiteral(ctx.graph, op, res, *literalPtr, reportError);
                    if (!parsed)
                    {
                        continue;
                    }
                    ConstantKey key = makeConstantKey(res, parsed->value);
                    auto [insIt, _] = parseCache.emplace(rawKey, CachedParsedConst{*parsed, std::move(key)});
                    cached = &insIt->second;
                }
                ctx.constants.emplace(resId, cached->parsed);
                if (auto it = ctx.pool->find(cached->poolKey); it != ctx.pool->end())
                {
                    if (it->second != resId && !ctx.graph.valueIsInput(resId) && !ctx.graph.valueIsInout(resId))
                    {
                        if (ctx.protectDeclaredSymbols && isDeclaredValue(ctx.graph, resId))
                        {
                            continue;
                        }
                        auto reportError = [&](const std::string &msg)
                        {
                            const wolvrix::lib::grh::Operation op = ctx.graph.getOperation(opId);
                            this->error(ctx.graph, op, msg);
                            ctx.failed = true;
                        };
                        replaceUsers(ctx.graph, resId, it->second, reportError);
                        dedupedConstants = true;
                        ++ctx.dedupedConstants;
                    }
                    continue;
                }
                ctx.pool->emplace(cached->poolKey, resId);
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
        std::vector<wolvrix::lib::grh::OperationId> opOrder(ctx.graph.operations().begin(), ctx.graph.operations().end());
        std::vector<wolvrix::lib::grh::OperationId> opsToErase;
        DeclaredMaterializationMap declaredAssigns;

        const wolvrix::lib::grh::GraphId graphId = ctx.graph.id();
        std::size_t maxValIdx = 1;
        for (const auto valId : ctx.graph.values())
        {
            if (valId.valid() && static_cast<std::size_t>(valId.index) + 1 > maxValIdx)
            {
                maxValIdx = static_cast<std::size_t>(valId.index) + 1;
            }
        }
        std::vector<uint8_t> isConstVal(maxValIdx, 0);
        for (const auto &entry : ctx.constants)
        {
            if (entry.first.valid() && entry.first.graph == graphId && entry.first.index < isConstVal.size())
            {
                isConstVal[entry.first.index] = 1;
            }
        }
        auto operandsAreConstantFast = [&](std::span<const wolvrix::lib::grh::ValueId> operands) -> bool {
            for (const auto valId : operands)
            {
                if (!valId.valid())
                {
                    return false;
                }
                if (valId.graph == graphId)
                {
                    if (valId.index >= isConstVal.size() || !isConstVal[valId.index])
                    {
                        return false;
                    }
                }
                else if (ctx.constants.find(valId) == ctx.constants.end())
                {
                    return false;
                }
            }
            return true;
        };

        for (const auto opId : opOrder)
        {
            const auto kind = ctx.graph.opKind(opId);
            if (kind == wolvrix::lib::grh::OperationKind::kConstant || !isFoldable(kind))
            {
                continue;
            }
            if (ctx.foldedOps.find(opId) != ctx.foldedOps.end())
            {
                continue;
            }
            if (!operandsAreConstantFast(ctx.graph.opOperands(opId)) &&
                !(kind == wolvrix::lib::grh::OperationKind::kDecodeTable && foldConstantDecode()))
            {
                continue;
            }
            bool nonLogicResult = false;
            for (const auto resId : ctx.graph.opResults(opId))
            {
                if (resId.valid() &&
                    ctx.graph.valueType(resId) != wolvrix::lib::grh::ValueType::Logic)
                {
                    nonLogicResult = true;
                    break;
                }
            }
            if (nonLogicResult)
            {
                continue;
            }
            const wolvrix::lib::grh::Operation op = ctx.graph.getOperation(opId);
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
                const wolvrix::lib::grh::Value resValue = ctx.graph.getValue(resId);
                wolvrix::lib::grh::ValueId newValue =
                    createReplacementConstant(ctx.graph, *ctx.pool, ctx.constants,
                                              ctx.protectDeclaredSymbols, op, idx, resValue, sv);
                if (newValue.valid() && newValue.graph == graphId)
                {
                    if (newValue.index >= isConstVal.size())
                    {
                        isConstVal.resize(static_cast<std::size_t>(newValue.index) + 1, 0);
                    }
                    isConstVal[newValue.index] = 1;
                }
                replaceUsers(ctx.graph, resId, newValue, [&](const std::string &msg)
                             { this->error(ctx.graph, op, msg); ctx.failed = true; });
                if (ctx.protectDeclaredSymbols && isDeclaredValue(ctx.graph, resId))
                {
                    recordDeclaredConst(declaredAssigns, op, resId, formatConstLiteral(sv));
                }
                iterationChanged = true;
            }

            if (createdAllResults)
            {
                ctx.foldedOps.insert(opId);
                opsToErase.push_back(opId);
                ++ctx.foldedOpsCount;
            }
        }

        for (const auto opId : opsToErase)
        {
            if (!ctx.graph.eraseOp(opId))
            {
                const wolvrix::lib::grh::Operation op = ctx.graph.getOperation(opId);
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
        std::optional<bool> acyclicOpt;
        std::vector<wolvrix::lib::grh::OperationId> opOrder(ctx.graph.operations().begin(), ctx.graph.operations().end());
        std::vector<wolvrix::lib::grh::OperationId> opsToErase;
        DeclaredMaterializationMap declaredAssigns;

        for (const auto opId : opOrder)
        {
            if (ctx.graph.opKind(opId) != wolvrix::lib::grh::OperationKind::kSliceStatic)
            {
                continue;
            }
            const auto operands = ctx.graph.opOperands(opId);
            const auto results = ctx.graph.opResults(opId);
            if (operands.size() != 1 || results.size() != 1)
            {
                continue;
            }
            const wolvrix::lib::grh::ValueId baseValueId = operands[0];
            if (!baseValueId.valid())
            {
                continue;
            }
            const wolvrix::lib::grh::OperationId baseDefId = ctx.graph.valueDef(baseValueId);
            if (!baseDefId.valid() || ctx.graph.opKind(baseDefId) != wolvrix::lib::grh::OperationKind::kConcat)
            {
                continue;
            }
            const auto *startAttr = ctx.graph.opAttr(opId, "sliceStart");
            const auto *endAttr = ctx.graph.opAttr(opId, "sliceEnd");
            const auto *sliceStart = startAttr ? std::get_if<int64_t>(startAttr) : nullptr;
            const auto *sliceEnd = endAttr ? std::get_if<int64_t>(endAttr) : nullptr;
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
            const wolvrix::lib::grh::ValueId resultId = results[0];
            if (!resultId.valid())
            {
                continue;
            }
            const int32_t resultWidth = ctx.graph.valueWidth(resultId);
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
                const wolvrix::lib::grh::ValueId operandId = concatOperands[i];
                if (!operandId.valid())
                {
                    break;
                }
                if (!acyclicOpt.has_value())
                {
                    acyclicOpt = isGraphAcyclic(ctx.graph);
                }
                if (!*acyclicOpt && dependsTransitivelyOn(ctx.graph, operandId, resultId))
                {
                    break;
                }
                if (ctx.graph.valueWidth(operandId) != resultWidth ||
                    ctx.graph.valueSigned(operandId) != resultSigned)
                {
                    break;
                }
                const wolvrix::lib::grh::Operation op = ctx.graph.getOperation(opId);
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
                    debug(ctx.graph, "Skipping erase of simplified kSliceStatic (still has users)");
                }
                simplifiedSlices = true;
                ++ctx.simplifiedSlices;
                break;
            }
        }

        for (const auto opId : opsToErase)
        {
            if (!ctx.graph.eraseOp(opId))
            {
                const wolvrix::lib::grh::Operation op = ctx.graph.getOperation(opId);
                debug(ctx.graph, op, "Failed to erase simplified kSliceStatic op (still used)");
            }
            else
            {
                ++ctx.opsErased;
                materializeDeclaredSymbols(ctx.graph, declaredAssigns, opId,
                                           [&](const std::string &msg)
                                           { this->error(ctx.graph, msg); ctx.failed = true; });
            }
        }

        return simplifiedSlices;
    }

    bool ConstantFoldPass::eliminateDeadConstants(GraphFoldContext &ctx)
    {
        bool removedDeadConstants = false;
        std::vector<wolvrix::lib::grh::OperationId> deadConstOps;

        for (const auto opId : ctx.graph.operations())
        {
            if (ctx.graph.opKind(opId) != wolvrix::lib::grh::OperationKind::kConstant)
            {
                continue;
            }
            const auto results = ctx.graph.opResults(opId);
            if (results.empty())
            {
                const wolvrix::lib::grh::Operation op = ctx.graph.getOperation(opId);
                error(ctx.graph, op, "kConstant missing result");
                ctx.failed = true;
                continue;
            }
            bool live = false;
            for (const auto resId : results)
            {
                if (!resId.valid())
                {
                    const wolvrix::lib::grh::Operation op = ctx.graph.getOperation(opId);
                    error(ctx.graph, op, "kConstant missing result");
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
                const wolvrix::lib::grh::Operation op = ctx.graph.getOperation(opId);
                error(ctx.graph, op, "Failed to erase dead kConstant op");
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
        std::vector<wolvrix::lib::grh::OperationId> opOrder(ctx.graph.operations().begin(), ctx.graph.operations().end());
        std::vector<wolvrix::lib::grh::OperationId> opsToErase;
        DeclaredMaterializationMap declaredAssigns;
        const bool isTwoState =
            options_.semantics == ConstantFoldOptions::Semantics::TwoState;

        for (const auto opId : opOrder)
        {
            const auto kind = ctx.graph.opKind(opId);

            // Handle unsigned >= 0 (always true) and unsigned <= max (always true)
            const bool isGe = (kind == wolvrix::lib::grh::OperationKind::kGe);
            const bool isLe = (kind == wolvrix::lib::grh::OperationKind::kLe);
            const bool isGt = (kind == wolvrix::lib::grh::OperationKind::kGt);
            const bool isLt = (kind == wolvrix::lib::grh::OperationKind::kLt);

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

            const wolvrix::lib::grh::ValueId lhsId = operands[0];
            const wolvrix::lib::grh::ValueId rhsId = operands[1];
            const wolvrix::lib::grh::ValueId resultId = results[0];

            if (!lhsId.valid() || !rhsId.valid() || !resultId.valid())
            {
                continue;
            }

            const bool lhsSigned = ctx.graph.valueSigned(lhsId);
            const bool rhsSigned = ctx.graph.valueSigned(rhsId);
            const bool unsignedCompare = !(lhsSigned && rhsSigned);

            const auto isConstZero = [&](wolvrix::lib::grh::ValueId valueId) -> bool {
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
                const wolvrix::lib::grh::Operation op = ctx.graph.getOperation(opId);
                slang::SVInt foldedValue(1, value ? 1 : 0, false);
                auto onError = [&](const std::string &msg)
                { this->error(ctx.graph, op, msg); ctx.failed = true; };
                const wolvrix::lib::grh::Value resValue = ctx.graph.getValue(resultId);
                wolvrix::lib::grh::ValueId newValue =
                    createReplacementConstant(ctx.graph, *ctx.pool, ctx.constants,
                                              ctx.protectDeclaredSymbols, op, 0, resValue, foldedValue);
                replaceUsers(ctx.graph, resultId, newValue, onError);
                if (ctx.protectDeclaredSymbols && isDeclaredValue(ctx.graph, resultId))
                {
                    recordDeclaredConst(declaredAssigns, op, resultId, formatConstLiteral(foldedValue));
                }
                opsToErase.push_back(opId);
                simplified = true;
                ++ctx.unsignedCmpSimplified;
            };

            if (isTwoState && unsignedCompare)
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
                const wolvrix::lib::grh::Operation op = ctx.graph.getOperation(opId);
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

        // Phase 1: Collect constants from existing kConstant ops and dedupe
        graphChanged = collectConstants(ctx) || graphChanged;

        // Phase 2: Iterative folding until convergence or max iterations
        graphChanged = iterativeFolding(ctx) || graphChanged;

        // Phase 3: Simplify slice operations
        graphChanged = simplifySlices(ctx) || graphChanged;

        // Phase 4: Eliminate dead constants
        graphChanged = eliminateDeadConstants(ctx) || graphChanged;

        // Phase 5: Simplify unsigned comparisons (e.g., x >= 0, x <= MAX)
        graphChanged = simplifyUnsignedComparisons(ctx) || graphChanged;

        return graphChanged;
    }

    PassResult ConstantFoldPass::run()
    {
        PassResult result;
        ConstantStore constants;
        bool failed = false;
        const std::size_t graphCount = design().graphs().size();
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
                wolvrix::lib::grh::Graph &graph = *graphEntry.second;

                // Create per-graph context with fresh state
                GraphFoldContext ctx{
                    graph,
                    constants,  // Shared across graphs (constants can reference values from other graphs)
                    std::make_unique<ConstantPool>(),  // Fresh constant pool for this graph
                    {},         // Fresh folded operations set
                    failed
                };
                ctx.protectDeclaredSymbols = keepDeclaredSymbols();

                // Process the graph
                bool graphChanged = processSingleGraph(ctx);
                result.changed = result.changed || graphChanged;
                if (graphChanged)
                {
                    ++changedGraphs;
                }
                totalDedupedConstants += ctx.dedupedConstants;
                totalFoldedOps += ctx.foldedOpsCount;
                totalSimplifiedSlices += ctx.simplifiedSlices;
                totalDeadConstants += ctx.deadConstantsRemoved;
                totalUnsignedCmp += ctx.unsignedCmpSimplified;
                totalOpsErased += ctx.opsErased;
            }

            if (failed)
            {
                result.failed = true;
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
