#include "grhsim_repcut_unit.hpp"

#include "core/grh.hpp"

#include <algorithm>
#include <array>
#include <optional>
#include <unordered_map>
#include <variant>
#include <vector>

namespace wolvrix::lib::emit::detail
{
    namespace
    {
        using namespace wolvrix::lib::grh;

        // The table belongs to one clone. No values are allocated during the
        // sweep, so indices cannot be reused. Index zero denotes an unused slot.
        struct LogicKey
        {
            OperationKind kind;
            std::int32_t width;
            bool isSigned;
            std::array<std::uint32_t, 3> inputs{};
            std::int32_t sliceStart = 0;
            bool operator==(const LogicKey &) const = default;
        };

        struct LogicKeyHash
        {
            std::size_t operator()(const LogicKey &key) const noexcept
            {
                std::size_t hash = static_cast<std::size_t>(key.kind);
                const auto add = [&](std::size_t field) { hash = (hash ^ field) * 1099511628211ULL; };
                add(key.width);
                add(key.isSigned);
                for (const auto input : key.inputs) add(input);
                add(key.sliceStart);
                return hash;
            }
        };

        bool hasStorageIntent(const Graph &graph, ValueId id)
        {
            const auto def = graph.valueDef(id);
            return def.valid() && graph.opAttr(def, "regToMem.intent.group");
        }

        bool sameShape(const Graph &graph, ValueId a, ValueId b)
        {
            return graph.valueType(a) == graph.valueType(b) && graph.valueWidth(a) == graph.valueWidth(b) &&
                   graph.valueSigned(a) == graph.valueSigned(b);
        }

        std::optional<LogicKey> makeLogicKey(const Graph &graph, OperationId op,
                                             std::span<const ValueId> inputs, ValueId result)
        {
            if (inputs.empty() || inputs.size() > 3 || graph.valueType(result) != ValueType::Logic ||
                graph.valueWidth(result) <= 0 || graph.valueIsInput(result) ||
                graph.valueIsOutput(result) || graph.valueIsInout(result))
                return std::nullopt;

            LogicKey key{graph.opKind(op), graph.valueWidth(result), graph.valueSigned(result)};
            bool commutative = false;
            switch (key.kind)
            {
            case OperationKind::kAnd:
            case OperationKind::kOr:
            case OperationKind::kXor:
            case OperationKind::kXnor:
            case OperationKind::kLogicAnd:
            case OperationKind::kLogicOr:
            case OperationKind::kEq:
            case OperationKind::kNe:
                commutative = true;
                [[fallthrough]];
            case OperationKind::kLt:
            case OperationKind::kLe:
            case OperationKind::kGt:
            case OperationKind::kGe:
                if (inputs.size() != 2) return std::nullopt;
                break;
            case OperationKind::kNot:
            case OperationKind::kLogicNot:
            case OperationKind::kReduceOr:
            case OperationKind::kReduceAnd:
            case OperationKind::kReduceXor:
            case OperationKind::kSliceStatic:
                if (inputs.size() != 1) return std::nullopt;
                break;
            case OperationKind::kMux:
                if (inputs.size() != 3) return std::nullopt;
                break;
            case OperationKind::kConcat:
                break;
            default:
                return std::nullopt;
            }

            bool singleBit = key.width == 1;
            for (std::size_t i = 0; i < inputs.size(); ++i)
            {
                const auto id = inputs[i];
                if (!id.valid() || id == result || graph.valueType(id) != ValueType::Logic ||
                    graph.valueWidth(id) <= 0 || hasStorageIntent(graph, id))
                    return std::nullopt;
                key.inputs[i] = id.index;
                singleBit &= graph.valueWidth(id) == 1;
            }
            if (key.kind == OperationKind::kSliceStatic)
            {
                const auto *lo = std::get_if<std::int64_t>(graph.opAttr(op, "sliceStart"));
                const auto *hi = std::get_if<std::int64_t>(graph.opAttr(op, "sliceEnd"));
                if (graph.opAttrs(op).size() != 2 || !lo || !hi || *lo < 0 || *hi < *lo ||
                    *hi >= graph.valueWidth(inputs.front()) || *hi - *lo + 1 != key.width)
                    return std::nullopt;
                key.sliceStart = static_cast<std::int32_t>(*lo);
            }
            else if (!graph.opAttrs(op).empty())
                return std::nullopt;

            // GrhSIM uses two-state values. Logical and bitwise operators
            // coincide only when the result and every operand are one bit.
            if (singleBit)
            {
                if (key.kind == OperationKind::kLogicAnd) key.kind = OperationKind::kAnd;
                if (key.kind == OperationKind::kLogicOr) key.kind = OperationKind::kOr;
                if (key.kind == OperationKind::kLogicNot) key.kind = OperationKind::kNot;
            }
            if (commutative && key.inputs[1] < key.inputs[0] && sameShape(graph, inputs[0], inputs[1]))
                std::swap(key.inputs[0], key.inputs[1]);
            return key;
        }

        ValueId identitySource(const Graph &graph, const LogicKey &key, std::span<const ValueId> inputs)
        {
            const auto first = inputs.front();
            switch (key.kind)
            {
            case OperationKind::kAnd:
            case OperationKind::kOr:
                if (first == inputs[1]) return first;
                break;
            case OperationKind::kMux:
                if (inputs[1] == inputs[2]) return inputs[1];
                break;
            case OperationKind::kConcat:
                if (inputs.size() == 1) return first;
                break;
            case OperationKind::kSliceStatic:
                if (key.sliceStart == 0) return first;
                break;
            case OperationKind::kReduceOr:
            case OperationKind::kReduceAnd:
            case OperationKind::kReduceXor:
                if (key.width == 1) return first;
                break;
            case OperationKind::kNot:
            {
                const auto inner = graph.valueDef(first);
                if (!inner.valid() || graph.opKind(inner) != OperationKind::kNot ||
                    !graph.opAttrs(inner).empty() || graph.opOperands(inner).size() != 1)
                    break;
                const auto source = graph.opOperands(inner).front();
                if (source.valid() && sameShape(graph, first, source) && !hasStorageIntent(graph, source))
                    return source;
                break;
            }
            default:
                break;
            }
            return ValueId::invalid();
        }
    }

    RepCutLogicStats deduplicateRepCutLogic(wolvrix::lib::grh::Graph &graph)
    {
        // Snapshot the operation IDs before erasing anything. Look up live
        // operands on each visit so consumers see earlier replacements.
        const auto ids = graph.operations();
        const std::vector<OperationId> ops(ids.begin(), ids.end());
        std::unordered_map<LogicKey, ValueId, LogicKeyHash> seen;
        seen.reserve(ops.size() / 2);
        RepCutLogicStats stats;
        for (const auto op : ops)
        {
            const auto results = graph.opResults(op);
            if (results.size() != 1) continue;
            const auto result = results.front();
            const auto inputs = graph.opOperands(op);
            const auto key = makeLogicKey(graph, op, inputs, result);
            if (!key) continue;

            ValueId source = identitySource(graph, *key, inputs);
            const bool identity = source.valid() && sameShape(graph, source, result);
            if (!identity)
            {
                const auto [it, inserted] = seen.emplace(*key, result);
                if (inserted) continue;
                source = it->second;
            }
            if (source == result || !graph.eraseOp(op, std::array<ValueId, 1>{source})) continue;
            graph.eraseValue(result);
            if (identity) ++stats.identities;
            else ++stats.duplicates;
        }
        return stats;
    }
}
