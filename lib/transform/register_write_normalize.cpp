#include "transform/register_write_normalize.hpp"
#include "core/attributes.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "input_validation.hpp"

#include "register_write_internal.hpp"

#include <algorithm>
#include <array>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace wolvrix::lib::transform
{
    namespace
    {
        using namespace write_detail;
        namespace grh = dialect::grh;

        // A returned DPI/system effect may produce its value during the event.
        // Such a value cannot move into an earlier combinational selection.
        using EffectValues = std::unordered_set<ValueId, core::ValueIdHash>;
        EffectValues findEffectValues(const Graph &graph)
        {
            std::vector<ValueId> pending;
            for (const auto id : graph.operations()) {
                if (graph.opResults(id).empty()) continue;
                const auto effect = core::operationEffect(graph, id);
                if (effect == core::OpEffect::External || effect == core::OpEffect::History ||
                    core::readAttribute<bool>(graph, id, "hasSideEffects").value_or(false)) {
                    const auto values = graph.opResults(id);
                    pending.insert(pending.end(), values.begin(), values.end());
                }
            }
            EffectValues reached;
            while (!pending.empty()) {
                const auto value = pending.back();
                pending.pop_back();
                if (!reached.insert(value).second) continue;
                for (const auto user : graph.valueUsers(value)) {
                    const auto values = graph.opResults(user.operation);
                    pending.insert(pending.end(), values.begin(), values.end());
                }
            }
            return reached;
        }

        bool sameWriterAttributes(const Graph &graph, OperationId from, OperationId to)
        {
            const auto target = graph.opAttrRange(to);
            for (const auto attr : graph.opAttrRange(from)) {
                if (attr.key() == "writerOrder" || attr.key() == "firrtl.resetWriter") continue;
                const auto other = target.find(attr.key());
                if (!other || other->value() != attr.value()) return false;
            }
            return true;
        }

        struct ScalarWrite {
            int64_t order;
            OperationId id;
            ValueId enable;
            ValueId data;
        };

        bool planScalarWrites(const Graph &graph, OperationId declaration,
                              std::span<const OperationId> ports, const EffectValues &effectValues,
                              std::vector<ScalarWrite> &writes)
        {
            const auto type = grh::stateLogicalType(graph, declaration);
            if (type.kind != core::ValueType::Logic || !type.shape.empty() ||
                graph.opAttrRange(declaration).find("firrtl.memory")) return false;
            const auto first = ports.front();
            if (graph.opKind(first) != grh::op::registerWritePort ||
                core::readAttribute<int64_t>(graph, first, "firrtl.clockOperand") != 2) return false;
            const auto events = graph.opOperands(first);
            const auto edges = findAttr(graph, first, "eventEdge");
            if (!edges || edges->kind() != core::AttrValueKind::StringList ||
                edges->asStringList().empty() || events.size() != 2 + edges->asStringList().size())
                return false;
            for (const auto port : ports) {
                if (graph.opKind(port) != grh::op::registerWritePort ||
                    graph.isDeclaredSymbol(graph.operationSymbol(port)) ||
                    core::readAttribute<bool>(graph, port, "hasSideEffects").value_or(false))
                    return false;
                const auto args = graph.opOperands(port);
                const auto order = core::readAttribute<int64_t>(graph, port, "writerOrder");
                if (!order || *order < 0 || args.size() != events.size() ||
                    !std::equal(args.begin() + 2, args.end(), events.begin() + 2) ||
                    !sameWriterAttributes(graph, first, port) || !sameWriterAttributes(graph, port, first) ||
                    graph.valueLogicalType(args[1]) != type || graph.valueWidth(args[0]) != 1 ||
                    graph.valueType(args[0]) != core::ValueType::Logic || !graph.valueShape(args[0]).empty() ||
                    !graph.sameValueType(events[0], args[0]) ||
                    std::any_of(args.begin(), args.end(), [&](ValueId v) { return effectValues.contains(v); }))
                    return false;
                // An exact source endpoint for an individual guarded write cannot
                // describe the selected payload of the combined writer.
                if (!graph.semanticBindingsForOperation(port).empty()) return false;
                for (const auto &use : graph.semanticBoundaryUsesForOperation(port)) {
                    if (use.kind == "state_update" && !use.value &&
                        use.operandIndex == std::numeric_limits<uint32_t>::max()) continue;
                    if (use.operandIndex < 2 || use.operandIndex >= args.size() ||
                        use.value != args[use.operandIndex]) return false;
                }
                writes.push_back({*order, port, args[0], args[1]});
            }
            std::sort(writes.begin(), writes.end(),
                      [](const auto &a, const auto &b) { return a.order < b.order; });
            return std::adjacent_find(writes.begin(), writes.end(),
                [](const auto &a, const auto &b) { return a.order == b.order; }) == writes.end();
        }

        ValueId writerExpression(Graph &graph, OperationKind kind, ValueId exemplar,
                                 std::span<const ValueId> operands, OperationId source)
        {
            const auto type = graph.valueLogicalType(exemplar);
            const auto result = graph.createTemporaryValue(type);
            const auto op = graph.createTemporaryOperation(kind);
            for (const auto input : operands) graph.addOperand(op, input);
            graph.addResult(op, result);
            graph.copyOpSrcLoc(op, graph, source);
            graph.mergeOpSemanticIds(op, source);
            return result;
        }

        Literal predicate(const Graph &graph, ValueId value)
        {
            bool positive = true;
            value = strip(graph, value);
            for (unsigned depth = 0; depth < 64; ++depth) {
                const auto op = graph.valueDef(value);
                if (!op.valid() || (graph.opKind(op) != grh::op::bitNot &&
                                    graph.opKind(op) != grh::op::logicNot)) break;
                const auto args = graph.opOperands(op);
                if (args.size() != 1 || graph.valueWidth(args.front()) != 1) break;
                positive = !positive;
                value = strip(graph, args.front());
            }
            return {value, positive};
        }

        using TrueEnables = std::map<std::pair<core::LogicDomain, bool>, ValueId>;

        // A disjunction is unconditional when the two one-bit predicates
        // cover both polarities. The pass explicitly runs with two-state semantics.
        ValueId simplifyEnableOr(Graph &graph, ValueId lhs, ValueId rhs,
                                 ValueId exemplar, TrueEnables &trueEnables)
        {
            const auto a = constant(graph, lhs), b = constant(graph, rhs);
            if (a == 1 || b == 0) return lhs;
            if (a == 0 || b == 1) return rhs;
            const auto [atomA, positiveA] = predicate(graph, lhs);
            const auto [atomB, positiveB] = predicate(graph, rhs);
            if (atomA != atomB) return {};
            if (positiveA == positiveB) return lhs;
            auto &one = trueEnables[{graph.valueDomain(exemplar), graph.valueSigned(exemplar)}];
            if (!one.valid()) {
                one = graph.createTemporaryValue(graph.valueLogicalType(exemplar));
                const auto op = graph.createTemporaryOperation(grh::op::constant);
                graph.addResult(op, one);
                graph.setAttr(op, "constValue", std::string("1'b1"));
            }
            return one;
        }

        void simplifyScalarWrite(Graph &graph, ScalarWrite &write, TrueEnables &trueEnables)
        {
            const auto enableOp = graph.valueDef(strip(graph, write.enable));
            if (enableOp.valid() && graph.opKind(enableOp) == grh::op::bitOr) {
                const auto args = graph.opOperands(enableOp);
                if (args.size() == 2 && graph.sameValueType(write.enable, args[0]) &&
                    graph.sameValueType(write.enable, args[1])) {
                    const auto enable = simplifyEnableOr(graph, args[0], args[1], write.enable, trueEnables);
                    if (enable.valid()) write.enable = enable;
                }
            }
            // Only the enabled branch can supply data, including when the
            // other arm reads the old register to hold it.
            const auto guard = predicate(graph, write.enable);
            for (unsigned depth = 0; depth < 64; ++depth) {
                const auto op = graph.valueDef(strip(graph, write.data));
                if (!op.valid() || graph.opKind(op) != grh::op::mux) break;
                const auto args = graph.opOperands(op);
                if (args.size() != 3 || graph.valueWidth(args[0]) != 1) break;
                const auto selector = predicate(graph, args[0]);
                if (guard.first != selector.first) break;
                const auto selected = args[guard.second == selector.second ? 1 : 2];
                if (!graph.sameValueType(write.data, selected)) break;
                write.data = selected;
            }
        }

        bool holdsWhole(const Graph &graph, ValueId data, const std::string &attrName,
                        const std::string &symbol, int32_t width);

        // Apply this only to the winning payload of the entire family. A
        // higher-priority write of the old value can suppress an earlier write.
        void extractScalarHold(Graph &graph, const std::string &symbol, ScalarWrite &write)
        {
            const auto width = graph.valueWidth(write.data);
            for (unsigned depth = 0; depth < 64; ++depth) {
                const auto op = graph.valueDef(strip(graph, write.data));
                if (!op.valid() || graph.opKind(op) != grh::op::mux) break;
                const auto args = graph.opOperands(op);
                if (args.size() != 3 || !graph.sameValueType(args[0], write.enable)) break;
                const auto holdYes = holdsWhole(graph, args[1], "regSymbol", symbol, width);
                const auto holdNo = holdsWhole(graph, args[2], "regSymbol", symbol, width);
                if (holdYes == holdNo) break;
                const auto data = args[holdYes ? 2 : 1];
                if (!graph.sameValueType(data, write.data)) break;
                auto active = args[0];
                if (holdYes)
                    active = writerExpression(graph, grh::op::bitNot, active, std::array{active}, op);
                if (constant(graph, write.enable) != 1 && write.enable != active)
                    active = writerExpression(graph, grh::op::bitAnd, write.enable,
                                              std::array{write.enable, active}, write.id);
                write.enable = active;
                write.data = data;
            }
        }

        ScalarWrite combineScalarWrites(Graph &graph, const std::vector<ScalarWrite> &writes, TrueEnables &trueEnables)
        {
            const auto final = writes.back().id;
            for (const auto &write : writes) {
                if (write.id == final) continue;
                graph.mergeOpSemanticIds(final, write.id);
                for (auto use : graph.semanticBoundaryUsesForOperation(write.id)) {
                    use.user = final;
                    graph.addSemanticBoundaryUse(std::move(use));
                }
            }
            auto level = writes;
            // Each pair represents a contiguous priority interval. Its payload
            // is observed only when at least one original writer was enabled.
            while (level.size() > 1) {
                std::size_t output = 0;
                for (std::size_t i = 0; i < level.size(); i += 2) {
                    auto merged = level[i];
                    if (i + 1 < level.size()) {
                        const auto high = level[i + 1];
                        if (merged.data != high.data)
                            merged.data = writerExpression(graph, grh::op::mux, high.data,
                                std::array{high.enable, high.data, merged.data}, high.id);
                        if (merged.enable != high.enable) {
                            const auto enable = simplifyEnableOr(graph, merged.enable, high.enable, high.enable, trueEnables);
                            merged.enable = enable.valid() ? enable :
                                writerExpression(graph, grh::op::bitOr, high.enable,
                                    std::array{merged.enable, high.enable}, high.id);
                        }
                        merged.id = high.id;
                    }
                    level[output++] = merged;
                }
                level.resize(output);
            }
            return level.front();
        }

        std::size_t foldScalarFamilies(Graph &graph, std::size_t &families, std::size_t &simplified)
        {
            std::map<std::string, std::vector<OperationId>, std::less<>> groups;
            for (const auto id : graph.operations()) {
                if (!grh::isRegisterWritePortKind(graph.opKind(id))) continue;
                const auto symbol = findAttr(graph, id, "regSymbol");
                if (symbol && symbol->kind() == core::AttrValueKind::String)
                    groups[std::string(symbol->asString())].push_back(id);
            }
            const auto effectValues = findEffectValues(graph);
            std::size_t removed = 0;
            TrueEnables trueEnables;
            for (const auto &[symbol, ports] : groups) {
                const auto decl = graph.findOperation(symbol);
                if (!decl || graph.opKind(decl) != grh::op::registerDecl) continue;
                std::vector<ScalarWrite> writes;
                if (!planScalarWrites(graph, decl, ports, effectValues, writes)) continue;
                for (auto &write : writes) {
                    const auto before = write;
                    simplifyScalarWrite(graph, write, trueEnables);
                    if (write.enable == before.enable && write.data == before.data) continue;
                    ++simplified;
                }
                auto final = writes.size() == 1 ? writes.front() : combineScalarWrites(graph, writes, trueEnables);
                const auto beforeHold = final.data;
                extractScalarHold(graph, symbol, final);
                simplified += final.data != beforeHold;
                const auto args = graph.opOperands(final.id);
                const bool newEnable = final.enable != args[0], newData = final.data != args[1];
                if (newEnable) graph.replaceOperand(final.id, 0, final.enable);
                if (newData) graph.replaceOperand(final.id, 1, final.data);
                if (writes.size() > 1) {
                    graph.eraseAttr(final.id, "firrtl.resetWriter");
                    for (const auto &write : writes)
                        if (write.id != final.id) graph.eraseOp(write.id);
                    ++families;
                    removed += writes.size() - 1;
                }
            }
            return removed;
        }

        struct Arm
        {
            ValueId data;
            std::vector<Literal> path;
            bool hold = false;
        };

        struct Plan
        {
            std::vector<Arm> arms;
            std::optional<uint64_t> row;
            std::size_t dataIndex = 0;
        };

        std::optional<std::string> storageAttr(OperationKind kind)
        {
            if (kind == ::wolvrix::lib::dialect::grh::op::latchWritePort ||
                kind == ::wolvrix::lib::dialect::grh::op::latchReadPort)
                return "latchSymbol";
            if (::wolvrix::lib::dialect::grh::isRegisterWritePortKind(kind) ||
                kind == ::wolvrix::lib::dialect::grh::op::registerReadPort ||
                kind == ::wolvrix::lib::dialect::grh::op::registerReadArrayPort)
                return "regSymbol";
            return std::nullopt;
        }

        bool holdsElement(const Graph &graph, ValueId data, const std::string &symbol,
                          uint64_t row, int32_t width)
        {
            data = strip(graph, data);
            const auto def = graph.valueDef(data);
            if (!def.valid() || graph.valueWidth(data) != width) return false;
            if (graph.opKind(def) != ::wolvrix::lib::dialect::grh::op::registerReadArrayPort) return false;
            const auto operands = graph.opOperands(def);
            const auto attr = findAttr(graph, def, "regSymbol");
            const auto reg = attr ? attr->get<std::string>() : std::nullopt;
            return operands.size() == 1 && reg && *reg == symbol &&
                   constant(graph, operands[0]) == row;
        }

        bool holdsWhole(const Graph &graph, ValueId data, const std::string &attrName,
                        const std::string &symbol, int32_t width)
        {
            data = strip(graph, data);
            const auto def = graph.valueDef(data);
            if (!def.valid() || graph.valueWidth(data) != width) return false;
            const auto kind = graph.opKind(def);
            const auto attr = findAttr(graph, def, attrName);
            const auto storage = attr ? attr->get<std::string>() : std::nullopt;
            const bool readKind = attrName == "latchSymbol"
                ? kind == ::wolvrix::lib::dialect::grh::op::latchReadPort
                : kind == ::wolvrix::lib::dialect::grh::op::registerReadPort;
            return readKind && graph.opOperands(def).empty() && storage && *storage == symbol;
        }

        bool holdsIdentity(const Graph &graph, ValueId data, const std::string &attrName,
                           const std::string &symbol, const std::optional<uint64_t> &row,
                           int32_t width)
        {
            return row ? holdsElement(graph, data, symbol, *row, width)
                       : holdsWhole(graph, data, attrName, symbol, width);
        }

        bool collectArms(const Graph &graph, ValueId data, const std::string &attrName,
                         const std::string &symbol, const std::optional<uint64_t> &row,
                         int32_t width, std::vector<Literal> &path,
                         std::vector<Arm> &arms, unsigned &budget)
        {
            if (budget == 0 || path.size() > 64) return false;
            --budget;
            data = strip(graph, data);
            const auto def = graph.valueDef(data);
            if (def.valid() && graph.opKind(def) == ::wolvrix::lib::dialect::grh::op::mux)
            {
                const auto operands = graph.opOperands(def);
                if (operands.size() != 3 || graph.valueWidth(operands[0]) != 1) return false;
                // Copy operands: recursive clients may eventually mutate the graph.
                const auto cond = operands[0], yes = operands[1], no = operands[2];
                path.emplace_back(cond, true);
                if (!collectArms(graph, yes, attrName, symbol, row, width, path, arms, budget)) return false;
                path.back().second = false;
                if (!collectArms(graph, no, attrName, symbol, row, width, path, arms, budget)) return false;
                path.pop_back();
                return true;
            }
            arms.push_back({data, path, holdsIdentity(graph, data, attrName, symbol, row, width)});
            return arms.size() <= 64;
        }

        struct Payload
        {
            ValueId data, active;
        };

        Payload pruneHolds(Graph &graph, BooleanBuilder &booleans, ValueId data,
                           const std::string &attrName, const std::string &symbol,
                           const std::optional<uint64_t> &row, int32_t width)
        {
            data = strip(graph, data);
            if (holdsIdentity(graph, data, attrName, symbol, row, width))
                return {{}, booleans.literal(false)};
            const auto def = graph.valueDef(data);
            if (!def.valid() || graph.opKind(def) != ::wolvrix::lib::dialect::grh::op::mux) return {data, booleans.literal(true)};
            const auto operands = graph.opOperands(def);
            // Recursive pruning can thaw or grow the graph.
            const auto cond = operands[0], yesInput = operands[1], noInput = operands[2];
            const auto sourceLoc = graph.opSrcLoc(def);
            const auto yes = pruneHolds(graph, booleans, yesInput, attrName, symbol, row, width);
            const auto no = pruneHolds(graph, booleans, noInput, attrName, symbol, row, width);
            ValueId active;
            if (yes.active == no.active) active = yes.active;
            else if (constant(graph, yes.active) == 1)
                active = booleans.combine(::wolvrix::lib::dialect::grh::op::bitOr, cond, no.active);
            else if (constant(graph, no.active) == 0)
                active = booleans.combine(::wolvrix::lib::dialect::grh::op::bitAnd, cond, yes.active);
            else if (constant(graph, yes.active) == 0)
                active = booleans.combine(::wolvrix::lib::dialect::grh::op::bitAnd, booleans.negate(cond), no.active);
            else if (constant(graph, no.active) == 1)
                active = booleans.combine(::wolvrix::lib::dialect::grh::op::bitOr, booleans.negate(cond), yes.active);
            else
                active = booleans.combine(::wolvrix::lib::dialect::grh::op::bitOr,
                    booleans.combine(::wolvrix::lib::dialect::grh::op::bitAnd, cond, yes.active),
                    booleans.combine(::wolvrix::lib::dialect::grh::op::bitAnd, booleans.negate(cond), no.active));
            // On a removed branch the new write enable is false, so either
            // surviving payload is a valid don't-care replacement there.
            if (!yes.data.valid()) return {no.data, active};
            if (!no.data.valid() || yes.data == no.data) return {yes.data, active};
            if (yes.data == yesInput && no.data == noInput) return {data, active};
            const auto result = graph.createValue(width, graph.valueSigned(data),
                                                  graph.valueType(data), graph.valueShape(data));
            const auto mux = graph.createOperation(::wolvrix::lib::dialect::grh::op::mux, graph.makeInternalOpSym());
            graph.addOperand(mux, cond);
            graph.addOperand(mux, yes.data);
            graph.addOperand(mux, no.data);
            graph.addResult(mux, result);
            if (sourceLoc) graph.setOpSrcLoc(mux, *sourceLoc);
            return {result, active};
        }

        std::optional<uint64_t> writeRow(const Graph &graph, OperationId op)
        {
            if (graph.opKind(op) != ::wolvrix::lib::dialect::grh::op::registerWriteArrayPort &&
                graph.opKind(op) != ::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort) return std::nullopt;
            const auto count = ::wolvrix::lib::dialect::grh::arrayPortIndexCount(graph, op);
            const auto operands = graph.opOperands(op);
            if (!count || *count != 1 || operands.size() < 2) return std::nullopt;
            return constant(graph, operands[1]);
        }

        bool readsStorage(const Graph &graph, ValueId value, const std::string &attrName,
                          const std::string &symbol,
                          std::unordered_map<ValueId, bool, core::ValueIdHash> &memo,
                           unsigned &budget, unsigned depth = 0)
        {
            value = strip(graph, value);
            if (const auto it = memo.find(value); it != memo.end()) return it->second;
            if (!budget || depth > 64) return true;
            --budget;
            const auto def = graph.valueDef(value);
            bool reads = false;
            if (def.valid())
            {
                const auto attr = findAttr(graph, def, attrName);
                if (const auto reg = attr ? attr->get<std::string>() : std::nullopt)
                    reads = *reg == symbol;
                for (auto input : graph.opOperands(def))
                    if (readsStorage(graph, input, attrName, symbol, memo, budget, depth + 1))
                    { reads = true; break; }
            }
            memo.emplace(value, reads);
            return reads;
        }
    }

    RegisterWriteNormalizePass::RegisterWriteNormalizePass(bool twoState)
        : RegisterWriteNormalizePass(twoState, Mode::ExtractGuards)
    {
    }

    RegisterWriteNormalizePass::RegisterWriteNormalizePass(bool twoState, Mode mode)
        : core::Pass("register-write-normalize", "register-write-normalize",
               "Normalize guarded writes and same-event scalar write priorities",
               mode == Mode::FoldScalarWrites ? detail::validateRtlInput : detail::validateRtlInputWithoutSemanticPartitions),
          twoState_(twoState), mode_(mode)
    {
    }

    core::PassResult RegisterWriteNormalizePass::run()
    {
        core::PassResult result;
        if (!twoState_) return result;
        for (Graph* selected : graphs())
        {
            auto &graph = *selected;
            if (mode_ == Mode::FoldScalarWrites) {
                std::size_t families = 0, simplified = 0;
                const auto removed = foldScalarFamilies(graph, families, simplified);
                result.changed |= removed != 0 || simplified != 0;
                logInfo("register-write-normalize [" + graph.symbol() + "] foldedScalarFamilies=" +
                        std::to_string(families) + " removedWrites=" + std::to_string(removed) +
                        " simplifiedScalarWrites=" + std::to_string(simplified));
                continue;
            }
            std::map<std::pair<std::string, std::string>, std::vector<OperationId>> groups;
            for (const auto id : graph.operations())
            {
                const auto kind = graph.opKind(id);
                if (!(::wolvrix::lib::dialect::grh::isRegisterWritePortKind(kind) || kind == ::wolvrix::lib::dialect::grh::op::latchWritePort)) continue;
                const auto attrName = storageAttr(kind);
                if (!attrName) continue;
                const auto attr = findAttr(graph, id, *attrName);
                if (const auto symbol = attr ? attr->get<std::string>() : std::nullopt)
                    groups[{*attrName, std::string(*symbol)}].push_back(id);
            }
            BooleanBuilder booleans(graph);
            std::size_t normalized = 0, removedHolds = 0;
            for (auto &[groupKey, writes] : groups)
            {
                const auto &attrName = groupKey.first;
                const auto &symbol = groupKey.second;
                const auto order = [&](const OperationId id) {
                    const auto attr = findAttr(graph, id, "writerOrder");
                    const auto priority = attr ? attr->get<int64_t>() : std::nullopt;
                    if (!priority || *priority < 0) throw std::invalid_argument("Writer requires nonnegative writerOrder");
                    return *priority;
                };
                std::sort(writes.begin(), writes.end(), [&](const auto lhs, const auto rhs) {
                    return order(lhs) < order(rhs);
                });
                std::map<uint32_t, Plan> plans;
                std::unordered_map<ValueId, bool, core::ValueIdHash> readDependencies;
                std::map<uint64_t, std::vector<std::size_t>> byRow;
                std::vector<std::size_t> unknownRows;
                for (std::size_t pos = 0; pos < writes.size(); ++pos)
                {
                    if (auto row = writeRow(graph, writes[pos]))
                        byRow[*row].push_back(pos);
                    else unknownRows.push_back(pos);
                }
                for (std::size_t pos = 0; pos < writes.size(); ++pos)
                {
                    const auto kind = graph.opKind(writes[pos]);
                    const auto operands = graph.opOperands(writes[pos]);
                    const auto indexCount = ::wolvrix::lib::dialect::grh::arrayPortIndexCount(graph, writes[pos]);
                    const bool arrayCandidate =
                        (kind == ::wolvrix::lib::dialect::grh::op::registerWriteArrayPort ||
                         kind == ::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort) &&
                        indexCount && *indexCount == 1 && operands.size() >= 3;
                    const bool wholeCandidate =
                        (attrName == "latchSymbol" && kind == ::wolvrix::lib::dialect::grh::op::latchWritePort &&
                         operands.size() >= 3) ||
                        (attrName == "regSymbol" &&
                         ((kind == ::wolvrix::lib::dialect::grh::op::registerWritePort &&
                           operands.size() >= 2) ||
                          (kind == ::wolvrix::lib::dialect::grh::op::registerWriteMaskPort &&
                           operands.size() >= 3)));
                    if (!arrayCandidate && !wholeCandidate) continue;
                    const std::optional<uint64_t> row = arrayCandidate
                        ? constant(graph, operands[1]) : std::nullopt;
                    if (arrayCandidate && !row) continue;
                    const auto enable = operands[0];
                    const std::size_t dataIndex = arrayCandidate ? 1 + *indexCount : 1;
                    if (dataIndex >= operands.size()) continue;
                    const auto data = operands[dataIndex];
                    std::vector<Arm> arms;
                    std::vector<Literal> path;
                    unsigned budget = 256;
                    if (!collectArms(graph, data, attrName, symbol, row, graph.valueWidth(data),
                                     path, arms, budget)) continue;
                    if (std::none_of(arms.begin(), arms.end(), [](const Arm &arm) { return arm.hold; })) continue;
                    // Read/modify/write payloads still need the state read and
                    // cannot become sparse overwrite ports. Retain their mux
                    // instead of multiplying per-row arithmetic write paths.
                    bool modifiesOld = false;
                    for (const auto &arm : arms)
                    {
                        if (arm.hold) continue;
                        unsigned dataBudget = 512;
                        if (readsStorage(graph, arm.data, attrName, symbol, readDependencies, dataBudget))
                        { modifiesOld = true; break; }
                    }
                    if (modifiesOld) continue;
                    bool safe = true;
                    for (const auto &arm : arms)
                    {
                        if (!arm.hold) continue;
                        auto facts = arm.path;
                        facts.emplace_back(enable, true);
                        const auto checkPrior = [&](const std::vector<std::size_t> &positions) {
                            for (auto before : positions)
                            {
                                if (before >= pos) break;
                                const auto priorOperands = graph.opOperands(writes[before]);
                                if (priorOperands.empty()) continue;
                                facts.emplace_back(priorOperands[0], true);
                                const bool disjoint = contradictory(graph, facts);
                                facts.pop_back();
                                if (!disjoint) { safe = false; break; }
                            }
                        };
                        if (row)
                        {
                            checkPrior(byRow[*row]);
                            if (safe) checkPrior(unknownRows);
                        }
                        else
                        {
                            std::vector<std::size_t> allPrior;
                            allPrior.reserve(pos);
                            for (std::size_t before = 0; before < pos; ++before)
                                allPrior.push_back(before);
                            checkPrior(allPrior);
                        }
                        if (!safe) break;
                    }
                    if (safe) plans.emplace(writes[pos].index,
                                            Plan{std::move(arms), row, dataIndex});
                }
                if (plans.empty()) continue;
                for (const auto id : writes)
                {
                    const auto op = graph.getOperation(id);
                    std::vector<ValueId> operands(op.operands().begin(), op.operands().end());
                    const auto plan = plans.find(id.index);
                    if (plan == plans.end())
                        copyWrite(graph, op, operands);
                    else
                    {
                        ++normalized;
                        for (const auto &arm : plan->second.arms)
                            if (arm.hold) ++removedHolds;
                        const auto &planData = plan->second;
                        const auto payload = pruneHolds(graph, booleans,
                            op.operands()[planData.dataIndex], attrName, symbol,
                            planData.row, graph.valueWidth(op.operands()[planData.dataIndex]));
                        if (payload.data.valid())
                        {
                            operands[0] = booleans.combine(::wolvrix::lib::dialect::grh::op::bitAnd, op.operands()[0], payload.active);
                            operands[planData.dataIndex] = payload.data;
                            copyWrite(graph, op, operands);
                        }
                    }
                }
                for (const auto id : writes) graph.eraseOp(id);
                result.changed = true;
            }
            if (normalized)
                logInfo("register-write-normalize [" + graph.symbol() + "] writes=" +
                        std::to_string(normalized) + " holdPaths=" + std::to_string(removedHolds));
        }
        return result;
    }
}
