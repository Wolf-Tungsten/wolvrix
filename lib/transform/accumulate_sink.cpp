#include "transform/accumulate_sink.hpp"

#include "core/detail/rewrite_provenance.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "dirty_worklist.hpp"
#include "input_validation.hpp"
#include "slang/numeric/SVInt.h"
#include "transform/dead_code_elim.hpp"

#include <algorithm>
#include <cctype>
#include <deque>
#include <fstream>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace wolvrix::lib::transform
{

    namespace
    {
        using wolvrix::lib::core::Graph;
        using wolvrix::lib::core::OperationId;
        using wolvrix::lib::core::OperationIdHash;
        using wolvrix::lib::core::OperationKind;
        using wolvrix::lib::core::ValueId;
        using wolvrix::lib::core::ValueIdHash;
        using wolvrix::lib::core::ValueUser;
        using wolvrix::lib::core::ValueType;
        using wolvrix::lib::core::LogicDomain;
        namespace grh = wolvrix::lib::dialect::grh;
        namespace ops = grh::op;

        using OpSet = std::unordered_set<OperationId, OperationIdHash>;
        using ValueSet = std::unordered_set<ValueId, ValueIdHash>;

        template <typename T>
        auto getAttr(const Graph &graph, OperationId op, std::string_view key)
            -> std::optional<core::AttrValueView::Borrowed<T>>
        {
            const auto attr = graph.opAttrRange(op).find(key);
            return attr ? attr->value().get<T>() : std::nullopt;
        }

        std::size_t eventCountOp(const Graph &graph, OperationId opId)
        {
            const auto edges = getAttr<std::vector<std::string>>(graph, opId, "eventEdge");
            return edges ? edges->size() : 0;
        }

        bool scalarLogic(const Graph &graph, ValueId value)
        {
            return value.valid() && graph.valueType(value) == ValueType::Logic &&
                graph.valueShape(value).empty();
        }

        bool isConstant(const Graph &graph, ValueId value)
        {
            if (!value.valid())
            {
                return false;
            }
            const OperationId def = graph.valueDef(value);
            return def.valid() && graph.opKind(def) == ops::constant;
        }

        std::optional<slang::SVInt> constantValue(const Graph &graph, ValueId value)
        {
            if (!value.valid())
            {
                return std::nullopt;
            }
            const OperationId def = graph.valueDef(value);
            if (!def.valid() || graph.opKind(def) != ops::constant)
            {
                return std::nullopt;
            }
            const auto literal = getAttr<std::string>(graph, def, "constValue");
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
            if (!scalarLogic(graph, value) || graph.valueWidth(value) != 1)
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
            std::size_t depth = 0;
            while (value.valid() && depth++ < 256)
            {
                const OperationId def = graph.valueDef(value);
                if (!def.valid() || graph.opKind(def) != ops::assign)
                {
                    break;
                }
                const auto operands = graph.opOperands(def);
                if (operands.size() != 1 || !scalarLogic(graph, operands[0]) ||
                    graph.valueWidth(operands[0]) != graph.valueWidth(value) ||
                    graph.valueDomain(operands[0]) != graph.valueDomain(value))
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
            case ops::add:
            case ops::sub:
            case ops::mul:
            case ops::div:
            case ops::mod:
            case ops::eq:
            case ops::ne:
            case ops::caseEq:
            case ops::caseNe:
            case ops::wildcardEq:
            case ops::wildcardNe:
            case ops::lt:
            case ops::le:
            case ops::gt:
            case ops::ge:
            case ops::bitAnd:
            case ops::bitOr:
            case ops::bitXor:
            case ops::bitXnor:
            case ops::bitNot:
            case ops::logicAnd:
            case ops::logicOr:
            case ops::logicNot:
            case ops::reduceAnd:
            case ops::reduceOr:
            case ops::reduceXor:
            case ops::reduceNor:
            case ops::reduceNand:
            case ops::reduceXnor:
            case ops::shl:
            case ops::lShr:
            case ops::aShr:
            case ops::mux:
            case ops::assign:
            case ops::concat:
            case ops::replicate:
            case ops::sliceStatic:
            case ops::sliceDynamic:
            case ops::sliceArray:
            case ops::arrayCreate:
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

        bool unsignedBankWord(const core::LogicalType &type)
        {
            return type.kind == ValueType::Logic && type.width == 64 &&
                !type.isSigned && type.shape.empty();
        }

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
                if (graph.valueIsOutput(valueId) || graph.valueIsInout(valueId) ||
                    graph.valueType(valueId) != ValueType::Logic)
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
                    if (kind == ops::systemTask)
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
            if (kind == ops::constant)
            {
                return "K";
            }
            std::string out(wolvrix::lib::core::toString(kind));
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
            const OperationId def = scalarLogic(graph, value) ? graph.valueDef(value) : OperationId{};
            if (!def.valid() || graph.valueWidth(value) != 1)
            {
                return false;
            }
            kind = graph.opKind(def);
            switch (kind)
            {
            case ops::bitAnd:
            case ops::bitOr:
            case ops::bitNot:
            case ops::logicAnd:
            case ops::logicOr:
            case ops::logicNot:
            case ops::assign:
                break;
            default:
                return false;
            }
            operands = graph.opOperands(def);
            const std::size_t expected =
                kind == ops::bitNot || kind == ops::logicNot || kind == ops::assign ? 1 : 2;
            if (operands.size() != expected)
            {
                return false;
            }
            for (ValueId operand : operands)
            {
                if (!scalarLogic(graph, operand) || graph.valueWidth(operand) != 1)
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
                case ops::bitAnd:
                case ops::logicAnd:
                    return evalBoolean(graph, operands[0], atoms, assignment) &&
                           evalBoolean(graph, operands[1], atoms, assignment);
                case ops::bitOr:
                case ops::logicOr:
                    return evalBoolean(graph, operands[0], atoms, assignment) ||
                           evalBoolean(graph, operands[1], atoms, assignment);
                case ops::assign:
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
                    (kind == ops::bitAnd || kind == ops::logicAnd || kind == ops::assign))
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
                    slot = graph_.createTemporaryValue(1, false);
                    const OperationId op = graph_.createTemporaryOperation(ops::constant);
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
                    (kind == ops::bitNot || kind == ops::logicNot))
                {
                    return operands[0];
                }
                return make(ops::bitNot, value, ValueId{});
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
                return lhs == rhs ? lhs : make(ops::bitAnd, lhs, rhs);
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
                return lhs == rhs ? lhs : make(ops::bitOr, lhs, rhs);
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
                const auto domain = !rhs.valid() || graph_.valueDomain(lhs) == graph_.valueDomain(rhs) ?
                    graph_.valueDomain(lhs) : LogicDomain::FourState;
                const ValueId value = graph_.createTemporaryValue(1, false, ValueType::Logic, {}, domain);
                const OperationId op = graph_.createTemporaryOperation(kind);
                graph_.addOperand(op, lhs);
                if (rhs.valid())
                {
                    graph_.addOperand(op, rhs);
                }
                graph_.addResult(op, value);
                graph_.setOpSrcLoc(op, core::detail::makeTransformSrcLoc("accumulate-sink", "bank-condition"));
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
            if (results.size() != 1 || !scalarLogic(graph, results[0]) || graph.valueWidth(results[0]) > 64)
            {
                return false;
            }
            for (ValueId operand : graph.opOperands(op))
            {
                if (!scalarLogic(graph, operand) || graph.valueWidth(operand) > 64)
                {
                    return false;
                }
            }
            switch (graph.opKind(op))
            {
            case ops::assign:
            case ops::add:
            case ops::sub:
                return true;
            case ops::div:
                return !graph.valueSigned(results[0]) && !graph.valueSigned(graph.opOperands(op)[0]) &&
                       !graph.valueSigned(graph.opOperands(op)[1]);
            default:
                return false;
            }
        }

        using ZeroValues = std::map<std::pair<LogicDomain, int32_t>, ValueId>;

        bool bankSink(Graph &graph,
                      const AccumulateSink &sink,
                      ConditionBuilder &conditions,
                      ZeroValues &zeros,
                      BankStats &stats,
                      OpSet &erased)
        {
            // The bank is one array of 64-bit words.
            const auto type = grh::stateLogicalType(graph, sink.regOp);
            const auto incrementType = graph.valueLogicalType(sink.increment);
            if (!unsignedBankWord(type) || incrementType != type)
            {
                ++stats.widthUnsupported;
                return false;
            }
            if (graph.opAttrRange(sink.regOp).find("regToMem.intent.group"))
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
            if (addLeaf == nullptr || (clearValue && !constantValue(graph, clearValue)))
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
                if (eventCountOp(graph, task) == 0 || getAttr<std::string>(graph, task, "procKind") == "final")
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
                    (kind == ops::bitOr || kind == ops::logicOr))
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
            const ValueId increment = graph.createTemporaryValue(incrementType);
            if ((hasHold || !updateAlways) && !constantBit(graph, gate).value_or(false))
            {
                ValueId &zero = zeros[{incrementType.domain, sink.width}];
                if (!zero.valid())
                {
                    zero = graph.createTemporaryValue(incrementType);
                    const OperationId op = graph.createTemporaryOperation(ops::constant);
                    graph.addResult(op, zero);
                    graph.setAttr(op, "constValue", std::to_string(sink.width) + "'h0");
                }
                const OperationId mux = graph.createTemporaryOperation(ops::mux);
                graph.addOperand(mux, gate);
                graph.addOperand(mux, sink.increment);
                graph.addOperand(mux, zero);
                graph.addResult(mux, increment);
                graph.setOpSrcLoc(mux, core::detail::makeTransformSrcLoc("accumulate-sink", "bank-increment"));
                ++stats.gated;
            }
            else
            {
                const OperationId copy = graph.createTemporaryOperation(ops::assign);
                graph.addOperand(copy, sink.increment);
                graph.addResult(copy, increment);
                graph.setOpSrcLoc(copy, core::detail::makeTransformSrcLoc("accumulate-sink", "bank-increment"));
            }

            graph.replaceOperand(sink.writeOp, 0, clear);
            graph.replaceOperand(sink.writeOp, 1, increment);
            // The clear value matters unless the clear condition is constant false.
            std::string clearLiteral;
            if (clearValue.valid() && constantBit(graph, clear).value_or(true))
            {
                clearLiteral = getAttr<std::string>(graph, graph.valueDef(clearValue), "constValue").value_or("");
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
                        unused = unused && graph.valueUsers(value).empty();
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
        std::unordered_map<std::string_view, RegisterPorts> registers;
        std::vector<std::string_view> order;
        for (OperationId opId : graph.operations())
        {
            const OperationKind kind = graph.opKind(opId);
            if (kind == ops::registerDecl)
            {
                const auto symbol = graph.symbolText(graph.operationSymbol(opId));
                auto [it, inserted] = registers.try_emplace(symbol);
                it->second.regOp = opId;
                if (inserted)
                {
                    order.push_back(symbol);
                }
            }
            else if (grh::isRegisterReadPortKind(kind) || grh::isRegisterWritePortKind(kind))
            {
                const auto symbol = getAttr<std::string>(graph, opId, "regSymbol");
                if (!symbol)
                {
                    continue;
                }
                auto [it, inserted] = registers.try_emplace(*symbol);
                if (inserted)
                {
                    order.push_back(*symbol);
                }
                (grh::isRegisterReadPortKind(kind) ? it->second.reads : it->second.writes).push_back(opId);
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
        for (const auto symbol : order)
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
            const auto kind = graph.opKind(writeOp);
            const bool masked = kind == ops::registerWriteMaskPort;
            const auto operands = graph.opOperands(writeOp);
            const std::size_t events = eventCountOp(graph, writeOp);
            if ((!masked && kind != ops::registerWritePort) ||
                getAttr<bool>(graph, writeOp, kAccumulateAttr).value_or(false) ||
                operands.size() != (masked ? 3 : 2) + events || events == 0 ||
                !scalarLogic(graph, operands[0]) || graph.valueWidth(operands[0]) != 1 ||
                !scalarLogic(graph, operands[1]))
            {
                ++local.writeShape;
                continue;
            }
            const int32_t width = graph.valueWidth(operands[1]);
            const auto type = grh::stateLogicalType(graph, ports.regOp);
            if (type.kind != ValueType::Logic || !type.shape.empty() || type.width != width ||
                (masked && !isAllOnesCached(operands[2], width)))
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
                if (!unsignedBankWord(type) ||
                    graph.opAttrRange(ports.regOp).find("regToMem.intent.group"))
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
                if (!scalarLogic(graph, value) || graph.valueWidth(value) != width)
                {
                    shapeOk = false;
                    return;
                }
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
                    const OperationKind kind = def.valid() ? graph.opKind(def) : ops::constant;
                    const auto inputs = def.valid() ? graph.opOperands(def) : std::span<const ValueId>();
                    if (kind == ops::mux && inputs.size() == 3 && path.size() < options.maxLeaves &&
                        scalarLogic(graph, inputs[0]) && graph.valueWidth(inputs[0]) == 1)
                    {
                        path.emplace_back(inputs[0], true);
                        self(self, inputs[1]);
                        path.back().second = false;
                        self(self, inputs[2]);
                        path.pop_back();
                        return;
                    }
                    if (kind != ops::add || inputs.size() != 2 || graph.valueWidth(value) != width)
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
                if (!shapeOk || addLeaves != 1 ||
                    (bankFastPath && (!scalarLogic(graph, sink.increment) || graph.valueSigned(sink.increment))))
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
            bool selfDependent = !scalarLogic(graph, sink.increment) ||
                                 graph.valueWidth(sink.increment) != width ||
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

    AccumulateSinkPass::AccumulateSinkPass() : AccumulateSinkPass(AccumulateSinkOptions{}) {}

    AccumulateSinkPass::AccumulateSinkPass(AccumulateSinkOptions options)
        : core::Pass("accumulate-sink",
                     "accumulate-sink",
                     "Find accumulator registers that are only observed by system tasks"),
          options_(std::move(options))
    {
    }

    core::PassResult AccumulateSinkPass::run()
    {
        core::PassResult result;
        if (options_.maxConeOps == 0 || options_.maxLeaves == 0)
        {
            error("accumulate-sink maxConeOps and maxLeaves must be positive");
            result.failed = true;
            return result;
        }
        const Graph *target = options_.path.empty() ? nullptr : design().findGraph(options_.path);
        if (!options_.path.empty() && !target)
        {
            error("accumulate-sink target graph not found: " + options_.path);
            result.failed = true;
            return result;
        }

        auto selected = graphs(true);
        if (target)
        {
            std::erase_if(selected, [&](const Graph *graph) { return graph != target; });
        }
        for (const auto *graph : selected)
        {
            auto problem = detail::validateRtlInputWithoutSemanticPartitions(*graph);
            if (!problem.empty())
            {
                error(*graph, std::move(problem));
                result.failed = true;
                return result;
            }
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
        detail::DirtyWorklist cleanupGraphs;
        cleanupGraphs.active = true;
        for (auto *selectedGraph : selected)
        {
            Graph &graph = *selectedGraph;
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

            if (report.is_open())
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
                            for (const ValueUser &user : graph.valueUsers(value))
                            {
                                taskOps["direct-read"] += graph.opKind(user.operation) == ops::systemTask;
                            }
                        }
                    }
                    for (OperationId op : sink.coneOps)
                    {
                        bool feedsTask = false;
                        for (ValueId value : graph.opResults(op))
                        {
                            for (const ValueUser &user : graph.valueUsers(value))
                            {
                                feedsTask = feedsTask || graph.opKind(user.operation) == ops::systemTask;
                            }
                        }
                        if (feedsTask)
                        {
                            ++taskOps[std::string(wolvrix::lib::core::toString(graph.opKind(op)))];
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
                ZeroValues zeros;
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
                result.changed = result.changed || bank.banked != 0;
                if (bank.banked != 0)
                    cleanupGraphs.enqueue("dead-code-elim", graph.symbol());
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
            std::map<std::tuple<ValueType, int32_t, bool, LogicDomain, std::vector<int64_t>>, ValueId> zeros;
            auto zeroLike = [&](ValueId like) {
                const auto type = graph.valueLogicalType(like);
                const auto key = std::tuple{type.kind, type.width, type.isSigned, type.domain, type.shape};
                auto it = zeros.find(key);
                if (it != zeros.end())
                {
                    return it->second;
                }
                const ValueId value = graph.createTemporaryValue(type);
                const OperationId op = graph.createTemporaryOperation(ops::constant);
                graph.addResult(op, value);
                graph.setAttr(op, "constValue", std::to_string(type.width) + "'h0");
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
                    if (graph.valueIsOutput(value) || graph.valueIsInout(value) ||
                        !graph.valueUsers(value).empty())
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
        if (report.is_open())
        {
            report << "\n]}\n";
            report.close();
            if (report.fail())
            {
                error("accumulate-sink cannot finish report: " + options_.reportPath);
                result.failed = true;
            }
        }
        if (!cleanupGraphs.pending.empty())
        {
            core::SessionStore cleanupSession;
            cleanupSession.emplace("simplify.dirty",
                std::make_unique<core::SessionSlotValue<detail::DirtyWorklist>>(std::move(cleanupGraphs)));
            core::PassManagerOptions cleanupOptions;
            cleanupOptions.session = &cleanupSession;
            cleanupOptions.verbosity = verbosity();
            cleanupOptions.logLevel = core::LogLevel::Warn;
            cleanupOptions.keepDeclaredSymbols = keepDeclaredSymbols();
            core::PassManager cleanup(cleanupOptions);
            cleanup.addPass(std::make_unique<DeadCodeElimPass>());
            result.failed = !cleanup.run(design(), diags()).success || result.failed;
        }
        return result;
    }

} // namespace wolvrix::lib::transform
