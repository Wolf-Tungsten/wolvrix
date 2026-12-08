#include "transform/accumulate_sink.hpp"

#include "core/grh.hpp"
#include "slang/numeric/SVInt.h"
#include "transform/dead_code_elim.hpp"

#include <algorithm>
#include <cctype>
#include <deque>
#include <fstream>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace wolvrix::lib::transform
{

    namespace
    {
        using wolvrix::lib::grh::Graph;
        using wolvrix::lib::grh::Operation;
        using wolvrix::lib::grh::OperationId;
        using wolvrix::lib::grh::OperationIdHash;
        using wolvrix::lib::grh::OperationKind;
        using wolvrix::lib::grh::Value;
        using wolvrix::lib::grh::ValueId;
        using wolvrix::lib::grh::ValueIdHash;
        using wolvrix::lib::grh::ValueUser;

        using OpSet = std::unordered_set<OperationId, OperationIdHash>;
        using ValueSet = std::unordered_set<ValueId, ValueIdHash>;

        template <typename T>
        std::optional<T> getAttr(const Operation &op, std::string_view key)
        {
            auto attr = op.attr(key);
            if (!attr)
            {
                return std::nullopt;
            }
            if (const auto *value = std::get_if<T>(&*attr))
            {
                return *value;
            }
            return std::nullopt;
        }

        std::size_t eventCount(const Operation &op)
        {
            auto attr = op.attr("eventEdge");
            if (!attr)
            {
                return 0;
            }
            if (const auto *edges = std::get_if<std::vector<std::string>>(&*attr))
            {
                return edges->size();
            }
            return 0;
        }

        std::size_t eventCountOp(const Graph &graph, OperationId opId)
        {
            const auto *attr = graph.opAttr(opId, "eventEdge");
            if (!attr)
            {
                return 0;
            }
            if (const auto *edges = std::get_if<std::vector<std::string>>(attr))
            {
                return edges->size();
            }
            return 0;
        }

        bool isConstant(const Graph &graph, ValueId value)
        {
            if (!value.valid())
            {
                return false;
            }
            const OperationId def = graph.valueDef(value);
            return def.valid() && graph.opKind(def) == OperationKind::kConstant;
        }

        std::optional<slang::SVInt> constantValue(const Graph &graph, ValueId value)
        {
            if (!value.valid())
            {
                return std::nullopt;
            }
            const OperationId def = graph.valueDef(value);
            if (!def.valid() || graph.opKind(def) != OperationKind::kConstant)
            {
                return std::nullopt;
            }
            const auto *attr = graph.opAttr(def, "constValue");
            const auto *literal = attr ? std::get_if<std::string>(attr) : nullptr;
            if (!literal)
            {
                return std::nullopt;
            }
            std::string compact;
            for (char ch : *literal)
            {
                if (ch != '_' && !std::isspace(static_cast<unsigned char>(ch)))
                {
                    compact.push_back(ch);
                }
            }
            try
            {
                slang::SVInt parsed = slang::SVInt::fromString(compact);
                if (parsed.hasUnknown())
                {
                    return std::nullopt;
                }
                return parsed;
            }
            catch (const std::exception &)
            {
                return std::nullopt;
            }
        }

        bool isAllOnesConstant(const Graph &graph, ValueId value, int32_t width)
        {
            const auto parsed = constantValue(graph, value);
            return parsed && width > 0 && parsed->getBitWidth() == static_cast<slang::bitwidth_t>(width) &&
                   parsed->countOnes() == static_cast<slang::bitwidth_t>(width);
        }

        std::optional<bool> constantBit(const Graph &graph, ValueId value)
        {
            if (!value.valid() || graph.valueWidth(value) != 1)
            {
                return std::nullopt;
            }
            const auto parsed = constantValue(graph, value);
            if (!parsed)
            {
                return std::nullopt;
            }
            return parsed->countOnes() != 0;
        }

        ValueId stripAssign(const Graph &graph, ValueId value)
        {
            while (value.valid())
            {
                const OperationId def = graph.valueDef(value);
                if (!def.valid() || graph.opKind(def) != OperationKind::kAssign)
                {
                    break;
                }
                const auto operands = graph.opOperands(def);
                if (operands.size() != 1 || !operands[0].valid() ||
                    graph.valueWidth(operands[0]) != graph.valueWidth(value))
                {
                    break;
                }
                value = operands[0];
            }
            return value;
        }

        bool isPureCombinational(OperationKind kind) noexcept
        {
            switch (kind)
            {
            case OperationKind::kAdd:
            case OperationKind::kSub:
            case OperationKind::kMul:
            case OperationKind::kDiv:
            case OperationKind::kMod:
            case OperationKind::kEq:
            case OperationKind::kNe:
            case OperationKind::kCaseEq:
            case OperationKind::kCaseNe:
            case OperationKind::kWildcardEq:
            case OperationKind::kWildcardNe:
            case OperationKind::kLt:
            case OperationKind::kLe:
            case OperationKind::kGt:
            case OperationKind::kGe:
            case OperationKind::kAnd:
            case OperationKind::kOr:
            case OperationKind::kXor:
            case OperationKind::kXnor:
            case OperationKind::kNot:
            case OperationKind::kLogicAnd:
            case OperationKind::kLogicOr:
            case OperationKind::kLogicNot:
            case OperationKind::kReduceAnd:
            case OperationKind::kReduceOr:
            case OperationKind::kReduceXor:
            case OperationKind::kReduceNor:
            case OperationKind::kReduceNand:
            case OperationKind::kReduceXnor:
            case OperationKind::kShl:
            case OperationKind::kLShr:
            case OperationKind::kAShr:
            case OperationKind::kMux:
            case OperationKind::kAssign:
            case OperationKind::kConcat:
            case OperationKind::kReplicate:
            case OperationKind::kSliceStatic:
            case OperationKind::kSliceDynamic:
            case OperationKind::kSliceArray:
            case OperationKind::kCountTrailingZeros:
            case OperationKind::kCountOnes:
            case OperationKind::kGrayDecode:
            case OperationKind::kDecodeTable:
                return true;
            default:
                return false;
            }
        }

        struct RegisterPorts
        {
            OperationId regOp;
            std::vector<OperationId> reads;
            std::vector<OperationId> writes;
        };

        enum class ConeResult
        {
            Sink,
            Escapes,
            Limit
        };

        // Follow every use of the register value. It may only reach the
        // register's own write port and system tasks through pure operations.
        ConeResult traceCone(const Graph &graph,
                             const RegisterPorts &ports,
                             OperationId writeOp,
                             std::size_t maxConeOps,
                             std::vector<OperationId> &coneOps,
                             std::vector<OperationId> &observers,
                             bool &observesCondition)
        {
            OpSet seenOps;
            OpSet seenObservers;
            ValueSet seenValues;
            std::deque<ValueId> pending;
            for (OperationId read : ports.reads)
            {
                for (ValueId result : graph.opResults(read))
                {
                    if (seenValues.insert(result).second)
                    {
                        pending.push_back(result);
                    }
                }
            }
            while (!pending.empty())
            {
                const ValueId valueId = pending.front();
                pending.pop_front();
                if (graph.valueIsOutput(valueId) || graph.valueIsInout(valueId))
                {
                    return ConeResult::Escapes;
                }
                for (const ValueUser &user : graph.valueUsers(valueId))
                {
                    const OperationId op = user.operation;
                    if (op == writeOp)
                    {
                        if (user.operandIndex > 1)
                        {
                            return ConeResult::Escapes;
                        }
                        continue;
                    }
                    const OperationKind kind = graph.opKind(op);
                    if (kind == OperationKind::kSystemTask)
                    {
                        const std::size_t events = eventCountOp(graph, op);
                        const auto taskOperands = graph.opOperands(op);
                        if (taskOperands.size() < events ||
                            user.operandIndex >= taskOperands.size() - events)
                        {
                            return ConeResult::Escapes;
                        }
                        observesCondition = observesCondition || user.operandIndex == 0;
                        if (seenObservers.insert(op).second)
                        {
                            observers.push_back(op);
                        }
                        continue;
                    }
                    if (!isPureCombinational(kind))
                    {
                        return ConeResult::Escapes;
                    }
                    if (!seenOps.insert(op).second)
                    {
                        continue;
                    }
                    coneOps.push_back(op);
                    if (coneOps.size() > maxConeOps)
                    {
                        return ConeResult::Limit;
                    }
                    for (ValueId result : graph.opResults(op))
                    {
                        if (seenValues.insert(result).second)
                        {
                            pending.push_back(result);
                        }
                    }
                }
            }
            return ConeResult::Sink;
        }

        bool dependsOnCone(const Graph &graph, ValueId value, const OpSet &cone, const ValueSet &reads)
        {
            if (!value.valid())
            {
                return false;
            }
            if (reads.find(value) != reads.end())
            {
                return true;
            }
            const OperationId def = graph.valueDef(value);
            return def.valid() && cone.find(def) != cone.end();
        }

        // Compact next-value shape for registers that are sinks of another form.
        std::string shapeOf(const Graph &graph, ValueId value, const ValueSet &reads, int depth)
        {
            value = stripAssign(graph, value);
            if (!value.valid())
            {
                return "?";
            }
            if (reads.find(value) != reads.end())
            {
                return "SELF";
            }
            const OperationId def = graph.valueDef(value);
            if (!def.valid())
            {
                return "in";
            }
            const OperationKind kind = graph.opKind(def);
            if (kind == OperationKind::kConstant)
            {
                return "K";
            }
            std::string out(wolvrix::lib::grh::toString(kind));
            const auto operands = graph.opOperands(def);
            if (depth == 0 || operands.empty())
            {
                return out;
            }
            out.push_back('(');
            for (std::size_t i = 0; i < operands.size(); ++i)
            {
                if (i != 0)
                {
                    out.push_back(',');
                }
                out.append(shapeOf(graph, operands[i], reads, depth - 1));
            }
            out.push_back(')');
            return out;
        }

        std::string valueName(const Graph &graph, ValueId value)
        {
            if (!value.valid())
            {
                return {};
            }
            return std::string(graph.symbolText(graph.valueSymbol(value)));
        }

        // One-bit operations that the condition helpers may look through.
        bool booleanNode(const Graph &graph, ValueId value, OperationKind &kind, std::span<const ValueId> &operands)
        {
            const OperationId def = value.valid() ? graph.valueDef(value) : OperationId{};
            if (!def.valid() || graph.valueWidth(value) != 1)
            {
                return false;
            }
            kind = graph.opKind(def);
            switch (kind)
            {
            case OperationKind::kAnd:
            case OperationKind::kOr:
            case OperationKind::kNot:
            case OperationKind::kLogicAnd:
            case OperationKind::kLogicOr:
            case OperationKind::kLogicNot:
            case OperationKind::kAssign:
                break;
            default:
                return false;
            }
            operands = graph.opOperands(def);
            const std::size_t expected =
                kind == OperationKind::kNot || kind == OperationKind::kLogicNot || kind == OperationKind::kAssign ? 1 : 2;
            if (operands.size() != expected)
            {
                return false;
            }
            for (ValueId operand : operands)
            {
                if (!operand.valid() || graph.valueWidth(operand) != 1)
                {
                    return false;
                }
            }
            return true;
        }

        bool collectAtoms(const Graph &graph, ValueId value, std::vector<ValueId> &atoms, std::size_t &nodes)
        {
            if (++nodes > 64)
            {
                return false;
            }
            if (constantBit(graph, value))
            {
                return true;
            }
            OperationKind kind{};
            std::span<const ValueId> operands;
            if (booleanNode(graph, value, kind, operands))
            {
                for (ValueId operand : operands)
                {
                    if (!collectAtoms(graph, operand, atoms, nodes))
                    {
                        return false;
                    }
                }
                return true;
            }
            if (std::find(atoms.begin(), atoms.end(), value) == atoms.end())
            {
                atoms.push_back(value);
            }
            return atoms.size() <= 6;
        }

        bool evalBoolean(const Graph &graph, ValueId value, const std::vector<ValueId> &atoms, unsigned assignment)
        {
            if (const auto bit = constantBit(graph, value))
            {
                return *bit;
            }
            OperationKind kind{};
            std::span<const ValueId> operands;
            if (booleanNode(graph, value, kind, operands))
            {
                switch (kind)
                {
                case OperationKind::kAnd:
                case OperationKind::kLogicAnd:
                    return evalBoolean(graph, operands[0], atoms, assignment) &&
                           evalBoolean(graph, operands[1], atoms, assignment);
                case OperationKind::kOr:
                case OperationKind::kLogicOr:
                    return evalBoolean(graph, operands[0], atoms, assignment) ||
                           evalBoolean(graph, operands[1], atoms, assignment);
                case OperationKind::kAssign:
                    return evalBoolean(graph, operands[0], atoms, assignment);
                default:
                    return !evalBoolean(graph, operands[0], atoms, assignment);
                }
            }
            const auto it = std::find(atoms.begin(), atoms.end(), value);
            return ((assignment >> (it - atoms.begin())) & 1u) != 0;
        }

        // True when `lhs && rhs` cannot hold, judged by a truth table over the
        // atoms of `lhs` and those conjuncts of `rhs` that only use these atoms.
        bool provablyDisjoint(const Graph &graph, ValueId lhs, ValueId rhs)
        {
            std::vector<ValueId> atoms;
            std::size_t nodes = 0;
            if (!collectAtoms(graph, lhs, atoms, nodes))
            {
                return false;
            }
            std::vector<ValueId> conjuncts;
            std::vector<ValueId> pending{rhs};
            while (!pending.empty() && conjuncts.size() + pending.size() <= 32)
            {
                const ValueId value = pending.back();
                pending.pop_back();
                OperationKind kind{};
                std::span<const ValueId> operands;
                if (booleanNode(graph, value, kind, operands) &&
                    (kind == OperationKind::kAnd || kind == OperationKind::kLogicAnd || kind == OperationKind::kAssign))
                {
                    pending.insert(pending.end(), operands.begin(), operands.end());
                    continue;
                }
                std::vector<ValueId> local = atoms;
                std::size_t localNodes = 0;
                if (collectAtoms(graph, value, local, localNodes) && local.size() == atoms.size())
                {
                    conjuncts.push_back(value);
                }
            }
            if (!pending.empty())
            {
                return false;
            }
            for (unsigned assignment = 0; assignment < (1u << atoms.size()); ++assignment)
            {
                bool satisfied = evalBoolean(graph, lhs, atoms, assignment);
                for (ValueId conjunct : conjuncts)
                {
                    satisfied = satisfied && evalBoolean(graph, conjunct, atoms, assignment);
                }
                if (satisfied)
                {
                    return false;
                }
            }
            return true;
        }

        // Builds one-bit conditions, sharing structurally equal ones so that
        // registers with the same reset and clear logic get the same value.
        class ConditionBuilder
        {
        public:
            explicit ConditionBuilder(Graph &graph) : graph_(graph) {}

            ValueId constant(bool bit)
            {
                ValueId &slot = bit ? true_ : false_;
                if (!slot.valid())
                {
                    slot = graph_.createValue(graph_.makeInternalValSym(), 1, false);
                    const OperationId op = graph_.createOperation(OperationKind::kConstant, graph_.makeInternalOpSym());
                    graph_.addResult(op, slot);
                    graph_.setAttr(op, "constValue", std::string(bit ? "1'b1" : "1'b0"));
                }
                return slot;
            }

            ValueId negate(ValueId value)
            {
                if (const auto bit = constantBit(graph_, value))
                {
                    return constant(!*bit);
                }
                OperationKind kind{};
                std::span<const ValueId> operands;
                if (booleanNode(graph_, value, kind, operands) &&
                    (kind == OperationKind::kNot || kind == OperationKind::kLogicNot))
                {
                    return operands[0];
                }
                return make(OperationKind::kNot, value, ValueId{});
            }

            ValueId conj(ValueId lhs, ValueId rhs)
            {
                const auto lhsBit = constantBit(graph_, lhs);
                const auto rhsBit = constantBit(graph_, rhs);
                if (lhsBit)
                {
                    return *lhsBit ? rhs : constant(false);
                }
                if (rhsBit)
                {
                    return *rhsBit ? lhs : constant(false);
                }
                return lhs == rhs ? lhs : make(OperationKind::kAnd, lhs, rhs);
            }

            ValueId disj(ValueId lhs, ValueId rhs)
            {
                const auto lhsBit = constantBit(graph_, lhs);
                const auto rhsBit = constantBit(graph_, rhs);
                if (lhsBit)
                {
                    return *lhsBit ? constant(true) : rhs;
                }
                if (rhsBit)
                {
                    return *rhsBit ? constant(true) : lhs;
                }
                return lhs == rhs ? lhs : make(OperationKind::kOr, lhs, rhs);
            }

            ValueId path(const std::vector<std::pair<ValueId, bool>> &steps)
            {
                ValueId result = constant(true);
                for (const auto &step : steps)
                {
                    result = conj(result, step.second ? step.first : negate(step.first));
                }
                return result;
            }

        private:
            ValueId make(OperationKind kind, ValueId lhs, ValueId rhs)
            {
                if (rhs.valid() && rhs.index < lhs.index)
                {
                    std::swap(lhs, rhs);
                }
                const std::string key = std::to_string(static_cast<int>(kind)) + ":" + std::to_string(lhs.index) + ":" +
                                        std::to_string(lhs.generation) + ":" + std::to_string(rhs.index) + ":" +
                                        std::to_string(rhs.generation);
                auto it = cache_.find(key);
                if (it != cache_.end())
                {
                    return it->second;
                }
                const ValueId value = graph_.createValue(graph_.makeInternalValSym(), 1, false);
                const OperationId op = graph_.createOperation(kind, graph_.makeInternalOpSym());
                graph_.addOperand(op, lhs);
                if (rhs.valid())
                {
                    graph_.addOperand(op, rhs);
                }
                graph_.addResult(op, value);
                graph_.setOpSrcLoc(op, makeTransformSrcLoc("accumulate-sink", "bank-condition"));
                cache_.emplace(key, value);
                return value;
            }

            Graph &graph_;
            ValueId true_;
            ValueId false_;
            std::unordered_map<std::string, ValueId> cache_;
        };

        struct BankStats
        {
            std::size_t banked = 0;
            std::size_t constantsDiffer = 0;
            std::size_t demandUnsupported = 0;
            std::size_t gated = 0;
            std::size_t widthUnsupported = 0;
            std::size_t intentBacked = 0;
            std::size_t clearing = 0;
            std::size_t disjointProofs = 0;
            std::size_t demandOps = 0;
            ValueSet clearConditions;
        };

        // Operations a task may need evaluated on demand. Anything else keeps
        // the register in its ordinary form.
        bool demandSupported(const Graph &graph, OperationId op)
        {
            const auto results = graph.opResults(op);
            if (results.size() != 1 || graph.valueWidth(results[0]) > 64)
            {
                return false;
            }
            for (ValueId operand : graph.opOperands(op))
            {
                if (!operand.valid() || graph.valueWidth(operand) > 64)
                {
                    return false;
                }
            }
            switch (graph.opKind(op))
            {
            case OperationKind::kAssign:
            case OperationKind::kAdd:
            case OperationKind::kSub:
                return true;
            case OperationKind::kDiv:
                return !graph.valueSigned(results[0]) && !graph.valueSigned(graph.opOperands(op)[0]) &&
                       !graph.valueSigned(graph.opOperands(op)[1]);
            default:
                return false;
            }
        }

        bool bankSink(Graph &graph,
                      const AccumulateSink &sink,
                      ConditionBuilder &conditions,
                      std::unordered_map<int32_t, ValueId> &zeros,
                      BankStats &stats,
                      OpSet &erased)
        {
            // The bank is one array of 64-bit words.
            const Operation reg = graph.getOperation(sink.regOp);
            if (sink.width != 64 || graph.valueSigned(sink.increment) ||
                getAttr<int64_t>(reg, "width") != 64 || getAttr<bool>(reg, "isSigned") != false)
            {
                ++stats.widthUnsupported;
                return false;
            }
            if (reg.attr("regToMem.intent.group"))
            {
                ++stats.intentBacked;
                return false;
            }
            // All constant leaves must agree, so that one clear value suffices.
            const AccumulateSinkLeaf *addLeaf = nullptr;
            ValueId clearValue;
            bool hasHold = false;
            for (const AccumulateSinkLeaf &leaf : sink.leaves)
            {
                if (leaf.kind == AccumulateSinkLeaf::Kind::Add)
                {
                    addLeaf = &leaf;
                }
                else if (leaf.kind == AccumulateSinkLeaf::Kind::Hold)
                {
                    hasHold = true;
                }
                else if (!clearValue.valid())
                {
                    clearValue = leaf.constant;
                }
                else
                {
                    const auto lhs = constantValue(graph, clearValue);
                    const auto rhs = constantValue(graph, leaf.constant);
                    if (!lhs || !rhs || lhs->getBitWidth() != rhs->getBitWidth() || !exactlyEqual(*lhs, *rhs))
                    {
                        ++stats.constantsDiffer;
                        return false;
                    }
                }
            }
            if (addLeaf == nullptr)
            {
                return false;
            }

            // Cone operations that tasks read must be evaluable on demand.
            const OpSet cone(sink.coneOps.begin(), sink.coneOps.end());
            OpSet needed;
            std::vector<OperationId> pending;
            for (OperationId task : sink.observers)
            {
                // A bank update does not wake readers. Only event-driven tasks
                // can sample on demand; final tasks have a separate emit path.
                const Operation observer = graph.getOperation(task);
                if (eventCount(observer) == 0 || getAttr<std::string>(observer, "procKind") == "final")
                {
                    ++stats.demandUnsupported;
                    return false;
                }
                for (ValueId operand : graph.opOperands(task))
                {
                    const OperationId def = operand.valid() ? graph.valueDef(operand) : OperationId{};
                    if (def.valid() && cone.find(def) != cone.end())
                    {
                        pending.push_back(def);
                    }
                }
            }
            while (!pending.empty())
            {
                const OperationId op = pending.back();
                pending.pop_back();
                if (!needed.insert(op).second)
                {
                    continue;
                }
                if (!demandSupported(graph, op))
                {
                    ++stats.demandUnsupported;
                    return false;
                }
                for (ValueId operand : graph.opOperands(op))
                {
                    const OperationId def = graph.valueDef(operand);
                    if (def.valid() && cone.find(def) != cone.end())
                    {
                        pending.push_back(def);
                    }
                }
            }

            // gate: the accumulate leaf is selected. clear: a constant leaf is.
            ValueId gate = conditions.path(addLeaf->path);
            ValueId clear = conditions.constant(false);
            if (clearValue.valid())
            {
                if (!hasHold)
                {
                    clear = conditions.negate(gate);
                }
                else
                {
                    for (const AccumulateSinkLeaf &leaf : sink.leaves)
                    {
                        if (leaf.kind == AccumulateSinkLeaf::Kind::Constant)
                        {
                            clear = conditions.disj(clear, conditions.path(leaf.path));
                        }
                    }
                }
            }
            const bool updateAlways = constantBit(graph, sink.updateCond).value_or(false);
            if (!updateAlways)
            {
                // `update = other || gate` is how a write enable looks after
                // simplification; then the gate already implies the update.
                OperationKind kind{};
                std::span<const ValueId> operands;
                ValueId other;
                if (!hasHold && booleanNode(graph, sink.updateCond, kind, operands) &&
                    (kind == OperationKind::kOr || kind == OperationKind::kLogicOr))
                {
                    other = operands[0] == gate ? operands[1] : operands[1] == gate ? operands[0] : ValueId{};
                }
                if (other.valid())
                {
                    if (clearValue.valid())
                    {
                        // With a hold leaf, excluding the add leaf is not
                        // sufficient to prove that a clear leaf was selected.
                        if (!hasHold && provablyDisjoint(graph, other, gate))
                        {
                            clear = other;
                            ++stats.disjointProofs;
                        }
                        else
                        {
                            clear = conditions.conj(other, clear);
                        }
                    }
                }
                else
                {
                    gate = conditions.conj(sink.updateCond, gate);
                    clear = conditions.conj(sink.updateCond, clear);
                }
            }

            // Every port gets an increment value of its own, so that the
            // emitter can lay the increments out in bank order. The value is
            // gated only when the register can also hold: without a hold
            // state, whenever the register is not cleared it accumulates.
            const ValueId increment = graph.createValue(graph.makeInternalValSym(), sink.width, false);
            if ((hasHold || !updateAlways) && !constantBit(graph, gate).value_or(false))
            {
                ValueId &zero = zeros[sink.width];
                if (!zero.valid())
                {
                    zero = graph.createValue(graph.makeInternalValSym(), sink.width, false);
                    const OperationId op = graph.createOperation(OperationKind::kConstant, graph.makeInternalOpSym());
                    graph.addResult(op, zero);
                    graph.setAttr(op, "constValue", std::to_string(sink.width) + "'h0");
                }
                const OperationId mux = graph.createOperation(OperationKind::kMux, graph.makeInternalOpSym());
                graph.addOperand(mux, gate);
                graph.addOperand(mux, sink.increment);
                graph.addOperand(mux, zero);
                graph.addResult(mux, increment);
                graph.setOpSrcLoc(mux, makeTransformSrcLoc("accumulate-sink", "bank-increment"));
                ++stats.gated;
            }
            else
            {
                const OperationId copy = graph.createOperation(OperationKind::kAssign, graph.makeInternalOpSym());
                graph.addOperand(copy, sink.increment);
                graph.addResult(copy, increment);
                graph.setOpSrcLoc(copy, makeTransformSrcLoc("accumulate-sink", "bank-increment"));
            }

            graph.replaceOperand(sink.writeOp, 0, clear);
            graph.replaceOperand(sink.writeOp, 1, increment);
            // The clear value matters unless the clear condition is constant false.
            std::string clearLiteral;
            if (clearValue.valid() && constantBit(graph, clear).value_or(true))
            {
                clearLiteral = getAttr<std::string>(graph.getOperation(graph.valueDef(clearValue)), "constValue").value_or("");
            }
            graph.setAttr(sink.writeOp, std::string(kAccumulateAttr), true);
            graph.setAttr(sink.writeOp, std::string(kAccumulateClearAttr), clearLiteral);
            if (!constantBit(graph, clear))
            {
                stats.clearConditions.insert(clear);
                ++stats.clearing;
            }

            // Keep what tasks read as on-demand expressions, drop the rest of
            // the old next-value logic.
            for (OperationId op : needed)
            {
                graph.setAttr(op, kAccumulateDemandAttr, true);
            }
            stats.demandOps += needed.size();
            for (bool progress = true; progress;)
            {
                progress = false;
                for (auto it = sink.coneOps.rbegin(); it != sink.coneOps.rend(); ++it)
                {
                    if (needed.find(*it) != needed.end() || erased.find(*it) != erased.end())
                    {
                        continue;
                    }
                    bool unused = true;
                    for (ValueId value : graph.opResults(*it))
                    {
                        unused = unused && graph.getValue(value).users().empty();
                    }
                    if (!unused)
                    {
                        continue;
                    }
                    const std::vector<ValueId> results(graph.opResults(*it).begin(), graph.opResults(*it).end());
                    graph.eraseOpUnchecked(*it);
                    for (ValueId value : results)
                    {
                        graph.eraseValueUnchecked(value);
                    }
                    erased.insert(*it);
                    progress = true;
                }
            }
            ++stats.banked;
            return true;
        }

        std::string jsonEscape(std::string_view text)
        {
            std::string out;
            out.reserve(text.size());
            for (char ch : text)
            {
                if (ch == '"' || ch == '\\')
                {
                    out.push_back('\\');
                }
                out.push_back(ch);
            }
            return out;
        }

    } // namespace

    std::vector<AccumulateSink> findAccumulateSinks(const Graph &graph,
                                                    const AccumulateSinkOptions &options,
                                                    AccumulateSinkStats *stats)
    {
        AccumulateSinkStats local;
        std::unordered_map<std::string, RegisterPorts> registers;
        std::vector<std::string> order;
        for (OperationId opId : graph.operations())
        {
            const OperationKind kind = graph.opKind(opId);
            if (kind == OperationKind::kRegister)
            {
                std::string symbol(graph.symbolText(graph.operationSymbol(opId)));
                auto [it, inserted] = registers.try_emplace(symbol);
                it->second.regOp = opId;
                if (inserted)
                {
                    order.push_back(std::move(symbol));
                }
            }
            else if (kind == OperationKind::kRegisterReadPort || kind == OperationKind::kRegisterWritePort)
            {
                const auto *symAttr = graph.opAttr(opId, "regSymbol");
                const auto *symbol = symAttr ? std::get_if<std::string>(symAttr) : nullptr;
                if (!symbol)
                {
                    continue;
                }
                auto [it, inserted] = registers.try_emplace(*symbol);
                if (inserted)
                {
                    order.push_back(*symbol);
                }
                (kind == OperationKind::kRegisterReadPort ? it->second.reads : it->second.writes).push_back(opId);
            }
        }

        std::unordered_map<uint64_t, bool> allOnesCache;
        auto isAllOnesCached = [&](ValueId v, int32_t w) -> bool {
            if (!v.valid() || w <= 0) return false;
            const uint64_t key = (static_cast<uint64_t>(v.index) << 32) | static_cast<uint32_t>(w);
            auto [it, inserted] = allOnesCache.try_emplace(key, false);
            if (inserted)
            {
                it->second = isAllOnesConstant(graph, v, w);
            }
            return it->second;
        };

        std::unordered_map<std::string, std::pair<std::size_t, std::string>> otherShapes;
        std::vector<AccumulateSink> sinks;
        for (const std::string &symbol : order)
        {
            const RegisterPorts &ports = registers.at(symbol);
            if (!ports.regOp.valid())
            {
                continue;
            }
            ++local.registers;
            if (ports.reads.empty())
            {
                ++local.noRead;
                continue;
            }
            if (ports.writes.size() != 1)
            {
                ++local.writePorts;
                continue;
            }
            const OperationId writeOp = ports.writes.front();
            const auto operands = graph.opOperands(writeOp);
            const std::size_t events = eventCountOp(graph, writeOp);
            if (operands.size() != 3 + events || events == 0 || !operands[0].valid() || !operands[1].valid())
            {
                ++local.writeShape;
                continue;
            }
            const int32_t width = graph.valueWidth(operands[1]);
            if (!isAllOnesCached(operands[2], width))
            {
                ++local.writeShape;
                continue;
            }

            AccumulateSink sink;
            sink.regSymbol = symbol;
            sink.width = width;
            sink.regOp = ports.regOp;
            sink.writeOp = writeOp;
            sink.readOps = ports.reads;
            sink.updateCond = operands[0];

            const bool bankFastPath =
                (options.mode == AccumulateSinkOptions::Mode::Bank && options.reportPath.empty());
            if (bankFastPath)
            {
                // Bank mode only rewrites unsigned 64-bit non-intent registers
                // with a valid `self + increment` mux tree. Check these O(1)
                // invariants before walking up to 256 forward cone ops so large
                // non-counter register islands (e.g. P00 FTQ/SRAM arrays) exit
                // immediately with bit-identical banked output.
                const auto *wAttr = graph.opAttr(ports.regOp, "width");
                const auto *sAttr = graph.opAttr(ports.regOp, "isSigned");
                if (width != 64 ||
                    !wAttr || !std::holds_alternative<int64_t>(*wAttr) || std::get<int64_t>(*wAttr) != 64 ||
                    !sAttr || !std::holds_alternative<bool>(*sAttr) || std::get<bool>(*sAttr) != false ||
                    graph.opAttr(ports.regOp, "regToMem.intent.group") != nullptr)
                {
                    ++local.otherSinks;
                    continue;
                }
            }

            ValueSet reads;
            for (OperationId read : ports.reads)
            {
                for (ValueId result : graph.opResults(read))
                {
                    reads.insert(result);
                }
            }
            auto rejectShape = [&]() {
                ++local.otherSinks;
                if (stats != nullptr && !bankFastPath)
                {
                    auto &entry = otherShapes[shapeOf(graph, operands[1], reads, 3)];
                    if (entry.first++ == 0)
                    {
                        entry.second = symbol;
                    }
                }
            };
            // Walk the mux tree. Leaves are the register itself (hold), a
            // constant, or the single `self + increment`.
            bool shapeOk = true;
            std::size_t addLeaves = 0;
            std::vector<std::pair<ValueId, bool>> path;
            auto walk = [&](auto &&self, ValueId value) -> void {
                if (!shapeOk)
                {
                    return;
                }
                value = stripAssign(graph, value);
                AccumulateSinkLeaf leaf;
                leaf.path = path;
                if (reads.find(value) != reads.end())
                {
                    leaf.kind = AccumulateSinkLeaf::Kind::Hold;
                }
                else if (isConstant(graph, value))
                {
                    leaf.kind = AccumulateSinkLeaf::Kind::Constant;
                    leaf.constant = value;
                }
                else
                {
                    const OperationId def = graph.valueDef(value);
                    const OperationKind kind = def.valid() ? graph.opKind(def) : OperationKind::kConstant;
                    const auto inputs = def.valid() ? graph.opOperands(def) : std::span<const ValueId>();
                    if (kind == OperationKind::kMux && inputs.size() == 3 && path.size() < options.maxLeaves)
                    {
                        path.emplace_back(inputs[0], true);
                        self(self, inputs[1]);
                        path.back().second = false;
                        self(self, inputs[2]);
                        path.pop_back();
                        return;
                    }
                    if (kind != OperationKind::kAdd || inputs.size() != 2 || graph.valueWidth(value) != width)
                    {
                        shapeOk = false;
                        return;
                    }
                    const bool lhsSelf = reads.find(stripAssign(graph, inputs[0])) != reads.end();
                    const bool rhsSelf = reads.find(stripAssign(graph, inputs[1])) != reads.end();
                    if (lhsSelf == rhsSelf)
                    {
                        shapeOk = false;
                        return;
                    }
                    leaf.kind = AccumulateSinkLeaf::Kind::Add;
                    sink.addOp = def;
                    sink.increment = lhsSelf ? inputs[1] : inputs[0];
                    ++addLeaves;
                }
                sink.leaves.push_back(std::move(leaf));
                if (sink.leaves.size() > options.maxLeaves)
                {
                    shapeOk = false;
                }
            };

            const bool walkFirst = bankFastPath || (stats == nullptr);
            if (walkFirst)
            {
                walk(walk, operands[1]);
                if (!shapeOk || addLeaves != 1 || (bankFastPath && graph.valueSigned(sink.increment)))
                {
                    ++local.core;
                    rejectShape();
                    continue;
                }
            }

            const ConeResult cone = traceCone(graph, ports, writeOp, options.maxConeOps, sink.coneOps, sink.observers,
                                              sink.observesCondition);
            if (cone != ConeResult::Sink)
            {
                ++(cone == ConeResult::Limit ? local.coneLimit : local.escapes);
                continue;
            }

            if (!walkFirst)
            {
                walk(walk, operands[1]);
                if (!shapeOk || addLeaves != 1)
                {
                    ++local.core;
                    rejectShape();
                    continue;
                }
            }

            // The increment and every condition must be independent of the
            // register itself, otherwise the update is not a plain accumulate.
            OpSet coneSet(sink.coneOps.begin(), sink.coneOps.end());
            bool selfDependent = graph.valueWidth(sink.increment) != width ||
                                 dependsOnCone(graph, sink.increment, coneSet, reads) ||
                                 dependsOnCone(graph, stripAssign(graph, sink.increment), coneSet, reads) ||
                                 dependsOnCone(graph, sink.updateCond, coneSet, reads);
            for (const AccumulateSinkLeaf &leaf : sink.leaves)
            {
                for (const auto &step : leaf.path)
                {
                    selfDependent = selfDependent || dependsOnCone(graph, step.first, coneSet, reads);
                }
            }
            if (selfDependent)
            {
                ++local.selfDependent;
                rejectShape();
                continue;
            }
            ++local.accepted;
            local.conditionObservers += sink.observesCondition;
            sinks.push_back(std::move(sink));
        }
        if (stats)
        {
            std::vector<std::pair<std::string, std::pair<std::size_t, std::string>>> ranked(otherShapes.begin(), otherShapes.end());
            std::sort(ranked.begin(), ranked.end(), [](const auto &lhs, const auto &rhs) {
                return lhs.second.first != rhs.second.first ? lhs.second.first > rhs.second.first : lhs.first < rhs.first;
            });
            if (ranked.size() > 24)
            {
                ranked.resize(24);
            }
            for (const auto &entry : ranked)
            {
                local.otherShapes.emplace_back(entry.first, entry.second.first);
                local.otherExamples.push_back(entry.second.second);
            }
            *stats = local;
        }
        return sinks;
    }

    AccumulateSinkPass::AccumulateSinkPass()
        : Pass("accumulate-sink",
               "accumulate-sink",
               "Find accumulator registers that are only observed by system tasks"),
          options_({})
    {
    }

    AccumulateSinkPass::AccumulateSinkPass(AccumulateSinkOptions options)
        : Pass("accumulate-sink",
               "accumulate-sink",
               "Find accumulator registers that are only observed by system tasks"),
          options_(std::move(options))
    {
    }

    PassResult AccumulateSinkPass::run()
    {
        PassResult result;
        if (options_.maxConeOps == 0)
        {
            error("accumulate-sink max_cone_ops must be >= 1");
            result.failed = true;
            return result;
        }
        if (!options_.path.empty() && design().findGraph(options_.path) == nullptr)
        {
            error("accumulate-sink target graph not found: " + options_.path);
            result.failed = true;
            return result;
        }

        std::ofstream report;
        if (!options_.reportPath.empty())
        {
            report.open(options_.reportPath);
            if (!report)
            {
                error("accumulate-sink cannot write report: " + options_.reportPath);
                result.failed = true;
                return result;
            }
            report << "{\"mode\":\""
                   << (options_.mode == AccumulateSinkOptions::Mode::Drop ? "drop"
                       : options_.mode == AccumulateSinkOptions::Mode::Bank ? "bank" : "audit")
                   << "\",\"graphs\":[";
        }

        bool firstGraph = true;
        bool banked = false;
        for (const auto &entry : design().graphs())
        {
            if (!options_.path.empty() && entry.first != options_.path)
            {
                continue;
            }
            Graph &graph = *entry.second;
            AccumulateSinkStats stats;
            const std::vector<AccumulateSink> found = findAccumulateSinks(graph, options_, &stats);
            // Only registers that are printed, never tested, are rewritten.
            std::vector<AccumulateSink> sinks;
            OpSet observers;
            for (const AccumulateSink &sink : found)
            {
                if (sink.observesCondition)
                {
                    continue;
                }
                observers.insert(sink.observers.begin(), sink.observers.end());
                sinks.push_back(sink);
            }
            info(graph,
                 "accumulate-sink registers=" + std::to_string(stats.registers) +
                     " accepted=" + std::to_string(stats.accepted) +
                     " condition-observers=" + std::to_string(stats.conditionObservers) +
                     " observers=" + std::to_string(observers.size()) +
                     " other-sinks=" + std::to_string(stats.otherSinks) +
                     " escapes=" + std::to_string(stats.escapes) +
                     " cone-limit=" + std::to_string(stats.coneLimit) +
                     " write-shape=" + std::to_string(stats.writeShape) +
                     " write-ports=" + std::to_string(stats.writePorts) +
                     " no-read=" + std::to_string(stats.noRead));

            if (report)
            {
                report << (firstGraph ? "" : ",") << "\n{\"graph\":\"" << jsonEscape(graph.symbol())
                       << "\",\"registers\":" << stats.registers << ",\"accepted\":" << stats.accepted
                       << ",\"conditionObservers\":" << stats.conditionObservers
                       << ",\"observers\":" << observers.size() << ",\"otherSinks\":" << stats.otherSinks
                       << ",\"escapes\":" << stats.escapes << ",\"coneLimit\":" << stats.coneLimit
                       << ",\"writeShape\":" << stats.writeShape << ",\"writePorts\":" << stats.writePorts
                       << ",\"noRead\":" << stats.noRead << ",\"selfDependent\":" << stats.selfDependent
                       << ",\"core\":" << stats.core << ",\"otherShapes\":[";
                for (std::size_t i = 0; i < stats.otherShapes.size(); ++i)
                {
                    report << (i == 0 ? "" : ",") << "\n{\"shape\":\"" << jsonEscape(stats.otherShapes[i].first)
                           << "\",\"count\":" << stats.otherShapes[i].second
                           << ",\"example\":\"" << jsonEscape(stats.otherExamples[i]) << "\"}";
                }
                // Operations that tasks read directly, by kind, and how the
                // update condition is built: both decide what a rewrite needs.
                std::unordered_map<std::string, std::size_t> taskOps;
                std::unordered_map<std::string, std::size_t> condShapes;
                for (const AccumulateSink &sink : found)
                {
                    for (OperationId read : sink.readOps)
                    {
                        for (ValueId value : graph.opResults(read))
                        {
                            const Value info = graph.getValue(value);
                            for (const ValueUser &user : info.users())
                            {
                                taskOps["direct-read"] += graph.opKind(user.operation) == OperationKind::kSystemTask;
                            }
                        }
                    }
                    for (OperationId op : sink.coneOps)
                    {
                        bool feedsTask = false;
                        for (ValueId value : graph.opResults(op))
                        {
                            const Value info = graph.getValue(value);
                            for (const ValueUser &user : info.users())
                            {
                                feedsTask = feedsTask || graph.opKind(user.operation) == OperationKind::kSystemTask;
                            }
                        }
                        if (feedsTask)
                        {
                            ++taskOps[std::string(wolvrix::lib::grh::toString(graph.opKind(op)))];
                        }
                    }
                    ++condShapes[shapeOf(graph, sink.updateCond, ValueSet{}, 2)];
                }
                auto dump = [&](const char *key, const std::unordered_map<std::string, std::size_t> &counts) {
                    report << "],\"" << key << "\":[";
                    bool first = true;
                    for (const auto &entry : counts)
                    {
                        report << (first ? "" : ",") << "{\"name\":\"" << jsonEscape(entry.first) << "\",\"count\":" << entry.second << "}";
                        first = false;
                    }
                };
                dump("taskOps", taskOps);
                dump("updateConds", condShapes);
                report << "],\"sinks\":[";
                bool firstSink = true;
                for (const AccumulateSink &sink : found)
                {
                    report << (firstSink ? "" : ",") << "\n{\"reg\":\"" << jsonEscape(sink.regSymbol)
                           << "\",\"condition\":" << (sink.observesCondition ? "true" : "false")
                           << ",\"width\":" << sink.width
                           << ",\"increment\":\"" << jsonEscape(valueName(graph, sink.increment))
                           << "\",\"updateCond\":\"" << jsonEscape(valueName(graph, sink.updateCond))
                           << "\",\"leaves\":" << sink.leaves.size()
                           << ",\"reads\":" << sink.readOps.size()
                           << ",\"coneOps\":" << sink.coneOps.size()
                           << ",\"observers\":" << sink.observers.size() << "}";
                    firstSink = false;
                }
                report << "]}";
                firstGraph = false;
            }

            if (options_.mode == AccumulateSinkOptions::Mode::Bank && !sinks.empty())
            {
                ConditionBuilder conditions(graph);
                std::unordered_map<int32_t, ValueId> zeros;
                BankStats bank;
                OpSet erasedOps;
                for (const AccumulateSink &sink : sinks)
                {
                    bankSink(graph, sink, conditions, zeros, bank, erasedOps);
                }
                info(graph,
                     "accumulate-sink banked registers=" + std::to_string(bank.banked) +
                         " gated=" + std::to_string(bank.gated) +
                         " clearing=" + std::to_string(bank.clearing) +
                         " clear-conditions=" + std::to_string(bank.clearConditions.size()) +
                         " disjoint-proofs=" + std::to_string(bank.disjointProofs) +
                         " demand-ops=" + std::to_string(bank.demandOps) +
                         " constants-differ=" + std::to_string(bank.constantsDiffer) +
                         " demand-unsupported=" + std::to_string(bank.demandUnsupported) +
                         " width-unsupported=" + std::to_string(bank.widthUnsupported) +
                         " intent-backed=" + std::to_string(bank.intentBacked));
                logInfo("accumulate-sink banked registers=" + std::to_string(bank.banked) +
                        " clear-conditions=" + std::to_string(bank.clearConditions.size()) +
                        " demand-ops=" + std::to_string(bank.demandOps) +
                        " demand-unsupported=" + std::to_string(bank.demandUnsupported));
                banked = banked || bank.banked != 0;
                result.changed = result.changed || bank.banked != 0;
                continue;
            }
            if (options_.mode != AccumulateSinkOptions::Mode::Drop || sinks.empty())
            {
                continue;
            }

            // Drop the registers. The tasks that print them stay and read
            // zero instead, so the forward cone loses its last users.
            ValueSet dropped;
            for (const AccumulateSink &sink : sinks)
            {
                for (OperationId read : sink.readOps)
                {
                    dropped.insert(graph.opResults(read).begin(), graph.opResults(read).end());
                }
                for (OperationId op : sink.coneOps)
                {
                    dropped.insert(graph.opResults(op).begin(), graph.opResults(op).end());
                }
            }
            std::unordered_map<int64_t, ValueId> zeros;
            auto zeroLike = [&](ValueId like) {
                const int32_t width = graph.valueWidth(like);
                const bool isSigned = graph.valueSigned(like);
                const int64_t key = static_cast<int64_t>(width) * 2 + (isSigned ? 1 : 0);
                auto it = zeros.find(key);
                if (it != zeros.end())
                {
                    return it->second;
                }
                const ValueId value = graph.createValue(graph.makeInternalValSym(), width, isSigned, graph.valueType(like));
                const OperationId op = graph.createOperation(OperationKind::kConstant, graph.makeInternalOpSym());
                graph.addResult(op, value);
                graph.setAttr(op, "constValue", std::to_string(width) + "'h0");
                zeros.emplace(key, value);
                return value;
            };
            std::size_t rewired = 0;
            for (OperationId task : observers)
            {
                const std::vector<ValueId> operands(graph.opOperands(task).begin(), graph.opOperands(task).end());
                for (std::size_t i = 0; i < operands.size(); ++i)
                {
                    if (dropped.find(operands[i]) != dropped.end())
                    {
                        graph.replaceOperand(task, i, zeroLike(operands[i]));
                        ++rewired;
                    }
                }
            }
            for (const AccumulateSink &sink : sinks)
            {
                graph.eraseOpUnchecked(sink.writeOp);
            }
            OpSet erased;
            auto unused = [&](OperationId op) {
                for (ValueId value : graph.opResults(op))
                {
                    const Value info = graph.getValue(value);
                    if (info.isOutput() || info.isInout() || !info.users().empty())
                    {
                        return false;
                    }
                }
                return true;
            };
            auto eraseWithResults = [&](OperationId op) {
                const std::vector<ValueId> results(graph.opResults(op).begin(), graph.opResults(op).end());
                graph.eraseOpUnchecked(op);
                for (ValueId value : results)
                {
                    graph.eraseValueUnchecked(value);
                }
                erased.insert(op);
            };
            std::size_t keptRegisters = 0;
            for (const AccumulateSink &sink : sinks)
            {
                // Consumers go before producers; repeat because the recorded
                // order is breadth first, not topological.
                for (bool progress = true; progress;)
                {
                    progress = false;
                    for (auto it = sink.coneOps.rbegin(); it != sink.coneOps.rend(); ++it)
                    {
                        if (erased.find(*it) == erased.end() && unused(*it))
                        {
                            eraseWithResults(*it);
                            progress = true;
                        }
                    }
                }
                bool readsGone = true;
                for (OperationId read : sink.readOps)
                {
                    if (unused(read))
                    {
                        eraseWithResults(read);
                    }
                    else
                    {
                        readsGone = false;
                    }
                }
                if (readsGone)
                {
                    graph.eraseOpUnchecked(sink.regOp);
                }
                else
                {
                    ++keptRegisters;
                }
            }
            info(graph,
                 "accumulate-sink dropped registers=" + std::to_string(sinks.size() - keptRegisters) +
                     " tasks=" + std::to_string(observers.size()) +
                     " task-operands=" + std::to_string(rewired) +
                     " cone-ops=" + std::to_string(erased.size()) +
                     " kept-registers=" + std::to_string(keptRegisters));
            result.changed = true;
        }
        if (report)
        {
            report << "\n]}\n";
        }
        if (banked)
        {
            // The old enable and reset logic is dead now. Remove it, otherwise
            // it would still be scheduled and evaluated.
            PassManagerOptions cleanupOptions;
            cleanupOptions.stopOnError = true;
            cleanupOptions.emitTiming = false;
            cleanupOptions.verbosity = verbosity();
            cleanupOptions.logLevel = LogLevel::Warn;
            cleanupOptions.keepDeclaredSymbols = keepDeclaredSymbols();
            cleanupOptions.logSink = [this](LogLevel level, std::string_view tag, std::string_view message) {
                this->log(level, tag, std::string(message));
            };
            PassManager cleanup(cleanupOptions);
            DeadCodeElimOptions dceOptions;
            dceOptions.path = options_.path;
            cleanup.addPass(std::make_unique<DeadCodeElimPass>(dceOptions));
            if (!cleanup.run(design(), diags()).success)
            {
                result.failed = true;
            }
        }
        return result;
    }

} // namespace wolvrix::lib::transform
