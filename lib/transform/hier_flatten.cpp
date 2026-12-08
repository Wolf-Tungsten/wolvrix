#include "transform/hier_flatten.hpp"

#include "core/grh.hpp"

#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace wolvrix::lib::transform
{

    namespace
    {
        struct ValueMap
        {
            std::vector<wolvrix::lib::grh::ValueId> dense;
            bool identityMode = false;

            void initForGraph(const wolvrix::lib::grh::Graph &graph)
            {
                uint32_t maxIdx = 0;
                for (const auto valueId : graph.values())
                {
                    if (valueId.valid() && valueId.index > maxIdx)
                    {
                        maxIdx = valueId.index;
                    }
                }
                dense.assign(static_cast<std::size_t>(maxIdx) + 1, wolvrix::lib::grh::ValueId::invalid());
                identityMode = false;
            }

            wolvrix::lib::grh::ValueId lookup(wolvrix::lib::grh::ValueId src) const noexcept
            {
                if (!src.valid())
                {
                    return wolvrix::lib::grh::ValueId::invalid();
                }
                if (identityMode)
                {
                    return src;
                }
                if (src.index < dense.size())
                {
                    return dense[src.index];
                }
                return wolvrix::lib::grh::ValueId::invalid();
            }

            bool set(wolvrix::lib::grh::ValueId src, wolvrix::lib::grh::ValueId dst)
            {
                if (!src.valid())
                {
                    return false;
                }
                if (src.index >= dense.size())
                {
                    dense.resize(static_cast<std::size_t>(src.index) + 1, wolvrix::lib::grh::ValueId::invalid());
                }
                if (dense[src.index].valid())
                {
                    return false;
                }
                dense[src.index] = dst;
                return true;
            }
        };

        struct PendingAttr
        {
            wolvrix::lib::grh::OperationId op;
            std::string key;
            std::string oldValue;
        };

        struct InstanceInfo
        {
            std::string moduleName;
            std::string instanceName;
            std::vector<wolvrix::lib::grh::ValueId> operands;
            std::vector<wolvrix::lib::grh::ValueId> results;
            std::optional<std::vector<std::string>> inputPortNames;
            std::optional<std::vector<std::string>> outputPortNames;
            std::optional<std::vector<std::string>> inoutPortNames;
        };

        struct InlineState
        {
            wolvrix::lib::grh::Design &design;
            std::unordered_set<const wolvrix::lib::grh::Graph *> stack;
            std::unordered_map<std::string, int> instanceCounts;
            std::unordered_map<wolvrix::lib::grh::ValueId, std::string,
                               wolvrix::lib::grh::ValueIdHash> renamedValues;
            std::function<void(const wolvrix::lib::grh::Graph &, std::string)> graphError;
            std::function<void(const wolvrix::lib::grh::Graph &, const wolvrix::lib::grh::Operation &,
                               std::string)> opError;
            HierFlattenOptions::SymProtectMode symProtect = HierFlattenOptions::SymProtectMode::All;
            bool failed = false;
            bool changed = false;
        };

        std::optional<std::string> getAttrString(const wolvrix::lib::grh::Operation &op,
                                                 std::string_view key)
        {
            auto attr = op.attr(key);
            if (!attr)
            {
                return std::nullopt;
            }
            if (auto value = std::get_if<std::string>(&*attr))
            {
                return *value;
            }
            return std::nullopt;
        }

        std::optional<std::vector<std::string>> getAttrStrings(const wolvrix::lib::grh::Operation &op,
                                                                std::string_view key)
        {
            auto attr = op.attr(key);
            if (!attr)
            {
                return std::nullopt;
            }
            if (auto values = std::get_if<std::vector<std::string>>(&*attr))
            {
                return *values;
            }
            return std::nullopt;
        }

        bool attrsEqual(const wolvrix::lib::grh::Operation &lhs,
                        const wolvrix::lib::grh::Operation &rhs)
        {
            const auto lhsAttrs = lhs.attrs();
            const auto rhsAttrs = rhs.attrs();
            if (lhsAttrs.size() != rhsAttrs.size())
            {
                return false;
            }
            for (const auto &attr : lhsAttrs)
            {
                auto rhsAttr = rhs.attr(attr.key);
                if (!rhsAttr || *rhsAttr != attr.value)
                {
                    return false;
                }
            }
            return true;
        }

        std::string normalizeComponent(std::string_view text)
        {
            std::string normalized = wolvrix::lib::grh::Graph::normalizeComponent(text);
            if (normalized.empty())
            {
                normalized = "inst";
            }
            if (!normalized.empty() && normalized.front() >= '0' && normalized.front() <= '9')
            {
                normalized.insert(normalized.begin(), '_');
            }
            return normalized;
        }

        std::string makeHierName(std::string_view prefix, std::string_view base)
        {
            if (prefix.empty())
            {
                return std::string(base);
            }
            std::string out(prefix);
            out.push_back('$');
            out.append(base);
            return out;
        }

        std::string uniqueInstanceComponent(InlineState &state,
                                             std::string_view parentPrefix,
                                             std::string base)
        {
            std::string key;
            key.reserve(parentPrefix.size() + base.size() + 1);
            key.append(parentPrefix);
            key.push_back('|');
            key.append(base);
            int &count = state.instanceCounts[key];
            count += 1;
            if (count == 1)
            {
                return base;
            }
            return base + "_" + std::to_string(count);
        }

        wolvrix::lib::grh::SymbolId internUniqueSymbol(wolvrix::lib::grh::Graph &graph, const std::string &base)
        {
            std::string candidate = base;
            int suffix = 0;
            while (true)
            {
                wolvrix::lib::grh::SymbolId sym = graph.internSymbol(candidate);
                if (sym.valid())
                {
                    return sym;
                }
                candidate = base + "_" + std::to_string(++suffix);
            }
        }

        bool addResultChecked(InlineState &state,
                              wolvrix::lib::grh::Graph &target,
                              wolvrix::lib::grh::OperationId op,
                              wolvrix::lib::grh::ValueId value,
                              const wolvrix::lib::grh::Graph &source,
                              wolvrix::lib::grh::OperationId srcOpId,
                              wolvrix::lib::grh::ValueId srcValue,
                              std::string_view prefix)
        {
            if (!value.valid())
            {
                const wolvrix::lib::grh::Operation srcOp = source.getOperation(srcOpId);
                state.opError(source, srcOp, "Flatten mapping produced invalid result value");
                return false;
            }
            const wolvrix::lib::grh::OperationId existingDef = target.valueDef(value);
            if (!existingDef.valid())
            {
                target.addResult(op, value);
                return true;
            }
            auto describePort = [&](const wolvrix::lib::grh::Graph &graph,
                                    wolvrix::lib::grh::ValueId valueId) -> std::string {
                if (!valueId.valid())
                {
                    return std::string();
                }
                for (const auto &port : graph.inputPorts())
                {
                    if (port.value == valueId)
                    {
                        return "input:" + port.name;
                    }
                }
                for (const auto &port : graph.outputPorts())
                {
                    if (port.value == valueId)
                    {
                        return "output:" + port.name;
                    }
                }
                for (const auto &port : graph.inoutPorts())
                {
                    if (port.in == valueId)
                    {
                        return "inout.in:" + port.name;
                    }
                    if (port.out == valueId)
                    {
                        return "inout.out:" + port.name;
                    }
                    if (port.oe == valueId)
                    {
                        return "inout.oe:" + port.name;
                    }
                }
                return std::string();
            };
            const wolvrix::lib::grh::Value dstValue = target.getValue(value);
            const wolvrix::lib::grh::Operation existing = target.getOperation(existingDef);
            const wolvrix::lib::grh::Operation srcOp = source.getOperation(srcOpId);
            std::string message = "Flatten result value already has defining op";
            message.append(" target_value=");
            message.append(dstValue.symbolText());
            message.append(" target_graph=");
            message.append(target.symbol());
            if (srcValue.valid())
            {
                const wolvrix::lib::grh::Value srcVal = source.getValue(srcValue);
                message.append(" source_value=");
                message.append(srcVal.symbolText());
                const std::string portDesc = describePort(source, srcValue);
                if (!portDesc.empty())
                {
                    message.append(" source_port=");
                    message.append(portDesc);
                }
            }
            if (!prefix.empty())
            {
                message.append(" instance_path=");
                message.append(prefix);
            }
            message.append(" existing_def=");
            message.append(existing.symbolText());
            message.append(" existing_kind=");
            message.append(std::string(wolvrix::lib::grh::toString(existing.kind())));
            state.opError(source, srcOp, std::move(message));
            return false;
        }

        bool inlineGraphContents(const wolvrix::lib::grh::Graph &source,
                                 wolvrix::lib::grh::Graph &target,
                                 const std::string &prefix,
                                 const ValueMap &portMap,
                                 InlineState &state);

        bool isStatefulKind(wolvrix::lib::grh::OperationKind kind);

        bool inlineInstanceInfo(const wolvrix::lib::grh::Graph &sourceGraph,
                                const InstanceInfo &info,
                                const ValueMap &valueMap,
                                wolvrix::lib::grh::Graph &target,
                                const std::string &prefix,
                                InlineState &state)
        {
            if (info.moduleName.empty())
            {
                state.graphError(sourceGraph, "Instance missing moduleName");
                return false;
            }
            wolvrix::lib::grh::Graph *child = state.design.findGraph(info.moduleName);
            if (!child)
            {
                state.graphError(sourceGraph, "Instance module not found: " + info.moduleName);
                return false;
            }

            const std::size_t inputCount = info.inputPortNames
                                               ? info.inputPortNames->size()
                                               : child->inputPorts().size();
            const std::size_t outputCount = info.outputPortNames
                                                ? info.outputPortNames->size()
                                                : child->outputPorts().size();
            const std::size_t inoutCount = info.inoutPortNames
                                               ? info.inoutPortNames->size()
                                               : child->inoutPorts().size();

            if (child->inputPorts().size() != inputCount ||
                child->outputPorts().size() != outputCount ||
                child->inoutPorts().size() != inoutCount)
            {
                std::string message = "Instance port list does not match module ports";
                message.append(" module=");
                message.append(info.moduleName);
                if (!info.instanceName.empty())
                {
                    message.append(" instance=");
                    message.append(info.instanceName);
                }
                message.append(" child_in=");
                message.append(std::to_string(child->inputPorts().size()));
                message.append(" attr_in=");
                message.append(std::to_string(inputCount));
                message.append(" child_out=");
                message.append(std::to_string(child->outputPorts().size()));
                message.append(" attr_out=");
                message.append(std::to_string(outputCount));
                message.append(" child_inout=");
                message.append(std::to_string(child->inoutPorts().size()));
                message.append(" attr_inout=");
                message.append(std::to_string(inoutCount));
                state.graphError(sourceGraph, std::move(message));
                return false;
            }

            const std::size_t expectedOperands = inputCount + inoutCount;
            const std::size_t expectedResults = outputCount + inoutCount * 2;
            if (info.operands.size() != expectedOperands ||
                info.results.size() != expectedResults)
            {
                state.graphError(sourceGraph, "Instance operand/result count mismatch during flatten");
                return false;
            }

            std::string baseName = !info.instanceName.empty() ? info.instanceName : info.moduleName;
            std::string component = normalizeComponent(baseName);
            component = uniqueInstanceComponent(state, prefix, component);
            const std::string childPrefix = makeHierName(prefix, component);

            auto mapValue = [&](wolvrix::lib::grh::ValueId src) -> std::optional<wolvrix::lib::grh::ValueId> {
                const auto mapped = valueMap.lookup(src);
                if (!mapped.valid())
                {
                    return std::nullopt;
                }
                return mapped;
            };

            const bool renamePorts =
                state.symProtect == HierFlattenOptions::SymProtectMode::All ||
                state.symProtect == HierFlattenOptions::SymProtectMode::Hierarchy;

            auto maybeRenameMappedValue = [&](wolvrix::lib::grh::ValueId childValue,
                                              wolvrix::lib::grh::ValueId targetValue,
                                              std::string_view baseName) {
                if (!renamePorts)
                {
                    return;
                }
                if (!childValue.valid() || !targetValue.valid())
                {
                    return;
                }
                std::string_view baseView = !baseName.empty()
                                                ? baseName
                                                : child->symbolText(child->valueSymbol(childValue));
                if (baseView.empty())
                {
                    return;
                }
                const auto targetSym = target.valueSymbol(targetValue);
                const std::string_view targetSymText = target.symbolText(targetSym);
                if (target.isDeclaredSymbol(targetSym) &&
                    !targetSymText.starts_with("_val_"))
                {
                    return;
                }
                const std::string desiredName = makeHierName(childPrefix, baseView);
                if (desiredName.empty() || targetSymText == desiredName)
                {
                    return;
                }
                auto renamedIt = state.renamedValues.find(targetValue);
                if (renamedIt != state.renamedValues.end())
                {
                    if (renamedIt->second != desiredName)
                    {
                        state.graphError(sourceGraph,
                                         "Flatten port maps share value with different names: " +
                                             renamedIt->second + " vs " + desiredName);
                        state.failed = true;
                    }
                    return;
                }
                wolvrix::lib::grh::SymbolId sym = internUniqueSymbol(target, desiredName);
                target.setValueSymbol(targetValue, sym);
                target.addDeclaredSymbol(sym);
                state.renamedValues.emplace(targetValue, std::string(target.symbolText(sym)));
                state.changed = true;
            };

            ValueMap childPortMap;
            childPortMap.initForGraph(*child);

            const auto childInputs = child->inputPorts();
            std::unordered_map<std::string_view, wolvrix::lib::grh::ValueId> childInputByName;
            if (info.inputPortNames)
            {
                childInputByName.reserve(childInputs.size());
                for (const auto &port : childInputs)
                {
                    childInputByName.emplace(port.name, port.value);
                }
            }
            for (std::size_t i = 0; i < inputCount; ++i)
            {
                wolvrix::lib::grh::ValueId childValue = wolvrix::lib::grh::ValueId::invalid();
                std::string_view portName;
                if (info.inputPortNames)
                {
                    portName = (*info.inputPortNames)[i];
                    auto it = childInputByName.find(portName);
                    if (it == childInputByName.end())
                    {
                        state.graphError(sourceGraph, "Flatten missing input port: " + std::string(portName));
                        return false;
                    }
                    childValue = it->second;
                }
                else
                {
                    portName = childInputs[i].name;
                    childValue = childInputs[i].value;
                }
                auto targetValue = mapValue(info.operands[i]);
                if (!targetValue)
                {
                    state.graphError(sourceGraph, "Flatten missing mapping for instance input operand");
                    return false;
                }
                maybeRenameMappedValue(childValue, *targetValue, portName);
                childPortMap.set(childValue, *targetValue);
            }

            const auto childOutputs = child->outputPorts();
            std::unordered_map<std::string_view, wolvrix::lib::grh::ValueId> childOutputByName;
            if (info.outputPortNames)
            {
                childOutputByName.reserve(childOutputs.size());
                for (const auto &port : childOutputs)
                {
                    childOutputByName.emplace(port.name, port.value);
                }
            }
            for (std::size_t i = 0; i < outputCount; ++i)
            {
                wolvrix::lib::grh::ValueId childValue = wolvrix::lib::grh::ValueId::invalid();
                std::string_view portName;
                if (info.outputPortNames)
                {
                    portName = (*info.outputPortNames)[i];
                    auto it = childOutputByName.find(portName);
                    if (it == childOutputByName.end())
                    {
                        state.graphError(sourceGraph, "Flatten missing output port: " + std::string(portName));
                        return false;
                    }
                    childValue = it->second;
                }
                else
                {
                    portName = childOutputs[i].name;
                    childValue = childOutputs[i].value;
                }
                auto targetValue = mapValue(info.results[i]);
                if (!targetValue)
                {
                    state.graphError(sourceGraph, "Flatten missing mapping for instance output result");
                    return false;
                }
                maybeRenameMappedValue(childValue, *targetValue, portName);
                const auto existingMapped = childPortMap.lookup(childValue);
                if (!existingMapped.valid())
                {
                    childPortMap.set(childValue, *targetValue);
                }
                else if (existingMapped != *targetValue)
                {
                    // Multiple output ports can legally alias the same child value (e.g. XMR read ports
                    // tied to an existing output). Preserve the first mapping and explicitly drive
                    // the duplicate output from it.
                    if (target.valueDef(*targetValue).valid())
                    {
                        state.graphError(sourceGraph,
                                         "Flatten duplicate output mapping already has defining op");
                        return false;
                    }
                    wolvrix::lib::grh::SymbolId opSym = target.makeInternalOpSym();
                    wolvrix::lib::grh::OperationId assign =
                        target.createOperation(wolvrix::lib::grh::OperationKind::kAssign, opSym);
                    target.addOperand(assign, existingMapped);
                    target.addResult(assign, *targetValue);
                    state.changed = true;
                }
            }

            const auto childInouts = child->inoutPorts();
            std::unordered_map<std::string_view, std::size_t> childInoutByName;
            if (info.inoutPortNames)
            {
                childInoutByName.reserve(childInouts.size());
                for (std::size_t i = 0; i < childInouts.size(); ++i)
                {
                    childInoutByName.emplace(childInouts[i].name, i);
                }
            }
            for (std::size_t i = 0; i < inoutCount; ++i)
            {
                std::size_t childIndex = i;
                if (info.inoutPortNames)
                {
                    const std::string_view portName = (*info.inoutPortNames)[i];
                    auto it = childInoutByName.find(portName);
                    if (it == childInoutByName.end())
                    {
                        state.graphError(sourceGraph, "Flatten missing inout port: " + std::string(portName));
                        return false;
                    }
                    childIndex = it->second;
                }
                const std::size_t inIndex = inputCount + i;
                const std::size_t outIndex = outputCount + i;
                const std::size_t oeIndex = outputCount + inoutCount + i;
                auto inValue = mapValue(info.operands[inIndex]);
                auto outValue = mapValue(info.results[outIndex]);
                auto oeValue = mapValue(info.results[oeIndex]);
                if (!outValue || !oeValue || !inValue)
                {
                    state.graphError(sourceGraph, "Flatten missing mapping for instance inout port");
                    return false;
                }
                const auto &childInout = childInouts[childIndex];
                maybeRenameMappedValue(childInout.out, *outValue, std::string_view());
                maybeRenameMappedValue(childInout.oe, *oeValue, std::string_view());
                maybeRenameMappedValue(childInout.in, *inValue, std::string_view());
                childPortMap.set(childInout.out, *outValue);
                childPortMap.set(childInout.oe, *oeValue);
                childPortMap.set(childInout.in, *inValue);
            }
            if (state.failed)
            {
                return false;
            }

            return inlineGraphContents(*child, target, childPrefix, childPortMap, state);
        }

        InstanceInfo buildInstanceInfo(const wolvrix::lib::grh::Operation &op)
        {
            InstanceInfo info;
            info.moduleName = getAttrString(op, "moduleName").value_or(std::string());
            info.instanceName = getAttrString(op, "instanceName").value_or(std::string());
            info.operands.assign(op.operands().begin(), op.operands().end());
            info.results.assign(op.results().begin(), op.results().end());
            info.inputPortNames = getAttrStrings(op, "inputPortName");
            info.outputPortNames = getAttrStrings(op, "outputPortName");
            info.inoutPortNames = getAttrStrings(op, "inoutPortName");
            return info;
        }

        bool inlineGraphContents(const wolvrix::lib::grh::Graph &source,
                                 wolvrix::lib::grh::Graph &target,
                                 const std::string &prefix,
                                 const ValueMap &portMap,
                                 InlineState &state)
        {
            if (state.failed)
            {
                return false;
            }
            if (state.stack.find(&source) != state.stack.end())
            {
                state.graphError(source, "Recursive instance detected during hier-flatten");
                state.failed = true;
                return false;
            }
            state.stack.insert(&source);

            auto shouldProtectValue = [&](wolvrix::lib::grh::ValueId valueId) -> bool {
                switch (state.symProtect)
                {
                case HierFlattenOptions::SymProtectMode::All:
                    return source.isDeclaredSymbol(source.valueSymbol(valueId));
                case HierFlattenOptions::SymProtectMode::Hierarchy:
                    return source.valueIsInput(valueId) || source.valueIsOutput(valueId) || source.valueIsInout(valueId);
                case HierFlattenOptions::SymProtectMode::Stateful:
                case HierFlattenOptions::SymProtectMode::None:
                    return false;
                }
                return false;
            };
            auto shouldProtectOp = [&](wolvrix::lib::grh::OperationId opId,
                                       wolvrix::lib::grh::OperationKind kind) -> bool {
                switch (state.symProtect)
                {
                case HierFlattenOptions::SymProtectMode::All:
                    return source.isDeclaredSymbol(source.operationSymbol(opId));
                case HierFlattenOptions::SymProtectMode::Hierarchy:
                case HierFlattenOptions::SymProtectMode::Stateful:
                    return isStatefulKind(kind);
                case HierFlattenOptions::SymProtectMode::None:
                    return false;
                }
                return false;
            };

            ValueMap valueMap = portMap;
            auto requireMappedPort = [&](wolvrix::lib::grh::ValueId valueId, std::string_view role) -> bool {
                if (!valueMap.lookup(valueId).valid())
                {
                    state.graphError(source, "Flatten missing mapping for port value (" + std::string(role) + ")");
                    return false;
                }
                return true;
            };
            for (const auto &port : source.inputPorts())
            {
                if (!requireMappedPort(port.value, "input"))
                {
                    state.failed = true;
                    state.stack.erase(&source);
                    return false;
                }
            }
            for (const auto &port : source.outputPorts())
            {
                if (!requireMappedPort(port.value, "output"))
                {
                    state.failed = true;
                    state.stack.erase(&source);
                    return false;
                }
            }
            for (const auto &port : source.inoutPorts())
            {
                if (!requireMappedPort(port.in, "inout.in") ||
                    !requireMappedPort(port.out, "inout.out") ||
                    !requireMappedPort(port.oe, "inout.oe"))
                {
                    state.failed = true;
                    state.stack.erase(&source);
                    return false;
                }
            }

            for (const auto valueId : source.values())
            {
                if (!valueId.valid())
                {
                    continue;
                }
                if (valueMap.lookup(valueId).valid())
                {
                    continue;
                }
                wolvrix::lib::grh::SymbolId newSym = wolvrix::lib::grh::SymbolId::invalid();
                if (shouldProtectValue(valueId))
                {
                    const std::string_view base = source.symbolText(source.valueSymbol(valueId));
                    if (!base.empty())
                    {
                        const std::string hierName = makeHierName(prefix, base);
                        newSym = internUniqueSymbol(target, hierName);
                        target.addDeclaredSymbol(newSym);
                    }
                }
                if (!newSym.valid())
                {
                    newSym = target.makeInternalValSym();
                }
                wolvrix::lib::grh::ValueId newValue =
                    target.createValue(newSym,
                                       source.valueWidth(valueId),
                                       source.valueSigned(valueId),
                                       source.valueType(valueId));
                if (auto loc = source.valueSrcLoc(valueId))
                {
                    target.setValueSrcLoc(newValue, *loc);
                }
                valueMap.set(valueId, newValue);
                state.changed = true;
            }

            std::unordered_map<std::string, std::string> opRename;
            std::vector<PendingAttr> pendingAttrs;

            auto rewriteAttr = [&](wolvrix::lib::grh::OperationId newOp,
                                   const std::string &key,
                                   const wolvrix::lib::grh::AttributeValue &value) {
                target.setAttr(newOp, key, value);
                if (key != "regSymbol" && key != "memSymbol" &&
                    key != "latchSymbol" && key != "targetImportSymbol")
                {
                    return;
                }
                if (const auto *strValue = std::get_if<std::string>(&value))
                {
                    auto it = opRename.find(*strValue);
                    if (it != opRename.end())
                    {
                        target.setAttr(newOp, key, it->second);
                    }
                    else
                    {
                        pendingAttrs.push_back(PendingAttr{newOp, key, *strValue});
                    }
                }
            };

            for (const auto opId : source.operations())
            {
                if (!opId.valid())
                {
                    continue;
                }
                const auto kind = source.opKind(opId);
                if (kind == wolvrix::lib::grh::OperationKind::kInstance)
                {
                    const wolvrix::lib::grh::Operation op = source.getOperation(opId);
                    const InstanceInfo info = buildInstanceInfo(op);
                    if (!inlineInstanceInfo(source, info, valueMap, target, prefix, state))
                    {
                        state.failed = true;
                        break;
                    }
                    state.changed = true;
                    continue;
                }

                if (kind == wolvrix::lib::grh::OperationKind::kDpicImport)
                {
                    const wolvrix::lib::grh::Operation op = source.getOperation(opId);
                    const std::string opName = std::string(op.symbolText());
                    if (opName.empty())
                    {
                        state.opError(source, op, "kDpicImport missing symbol");
                        state.failed = true;
                        break;
                    }
                    const wolvrix::lib::grh::OperationId existing = target.findOperation(opName);
                    if (existing.valid())
                    {
                        const wolvrix::lib::grh::Operation existingOp = target.getOperation(existing);
                        if (existingOp.kind() != wolvrix::lib::grh::OperationKind::kDpicImport)
                        {
                            state.opError(source, op,
                                          "kDpicImport symbol conflicts with existing operation");
                            state.failed = true;
                            break;
                        }
                        if (!attrsEqual(op, existingOp))
                        {
                            state.opError(source, op,
                                          "kDpicImport attributes conflict for symbol " + opName);
                            state.failed = true;
                            break;
                        }
                        opRename.emplace(opName, opName);
                        continue;
                    }
                    if (target.findValue(opName).valid())
                    {
                        state.opError(source, op,
                                      "kDpicImport symbol conflicts with existing value");
                        state.failed = true;
                        break;
                    }
                    wolvrix::lib::grh::SymbolId sym = target.internSymbol(opName);
                    if (!sym.valid())
                    {
                        state.opError(source, op,
                                      "kDpicImport symbol collision during flatten");
                        state.failed = true;
                        break;
                    }
                    wolvrix::lib::grh::OperationId newOp =
                        target.createOperation(wolvrix::lib::grh::OperationKind::kDpicImport, sym);
                    if (op.srcLoc())
                    {
                        target.setOpSrcLoc(newOp, *op.srcLoc());
                    }
                    for (const auto &attr : op.attrs())
                    {
                        target.setAttr(newOp, attr.key, attr.value);
                    }
                    opRename.emplace(opName, opName);
                    state.changed = true;
                    continue;
                }

                wolvrix::lib::grh::SymbolId newSym = wolvrix::lib::grh::SymbolId::invalid();
                const bool protectOp = shouldProtectOp(opId, kind);
                const std::string_view oldOpNameView = source.symbolText(source.operationSymbol(opId));
                if (protectOp && !oldOpNameView.empty())
                {
                    const std::string hierName = makeHierName(prefix, oldOpNameView);
                    newSym = internUniqueSymbol(target, hierName);
                    target.addDeclaredSymbol(newSym);
                }
                if (!newSym.valid())
                {
                    newSym = target.makeInternalOpSym();
                }

                if (isStatefulKind(kind) && !oldOpNameView.empty())
                {
                    const std::string_view newOpNameView = target.symbolText(newSym);
                    if (!newOpNameView.empty())
                    {
                        opRename.emplace(std::string(oldOpNameView), std::string(newOpNameView));
                    }
                }

                wolvrix::lib::grh::OperationId newOp =
                    target.createOperation(kind, newSym);
                if (auto loc = source.opSrcLoc(opId))
                {
                    target.setOpSrcLoc(newOp, *loc);
                }

                for (const auto &attr : source.opAttrs(opId))
                {
                    rewriteAttr(newOp, attr.key, attr.value);
                }

                for (const auto operand : source.opOperands(opId))
                {
                    const auto mapped = valueMap.lookup(operand);
                    if (!mapped.valid())
                    {
                        const wolvrix::lib::grh::Operation op = source.getOperation(opId);
                        state.opError(source, op, "Flatten missing operand mapping");
                        state.failed = true;
                        break;
                    }
                    target.addOperand(newOp, mapped);
                }
                if (state.failed)
                {
                    break;
                }
                for (const auto result : source.opResults(opId))
                {
                    const auto mapped = valueMap.lookup(result);
                    if (!mapped.valid())
                    {
                        const wolvrix::lib::grh::Operation op = source.getOperation(opId);
                        state.opError(source, op, "Flatten missing result mapping");
                        state.failed = true;
                        break;
                    }
                    if (!addResultChecked(state, target, newOp, mapped, source, opId, result, prefix))
                    {
                        state.failed = true;
                        break;
                    }
                }
                if (state.failed)
                {
                    break;
                }
                state.changed = true;
            }

            if (!state.failed && !pendingAttrs.empty())
            {
                for (const auto &pending : pendingAttrs)
                {
                    auto it = opRename.find(pending.oldValue);
                    if (it == opRename.end())
                    {
                        state.graphError(source, "Flatten unresolved symbol reference: " + pending.oldValue);
                        state.failed = true;
                        break;
                    }
                    target.setAttr(pending.op, pending.key, it->second);
                }
            }

            state.stack.erase(&source);
            return !state.failed;
        }

        bool hasXmrOps(const wolvrix::lib::grh::Graph &graph)
        {
            for (const auto opId : graph.operations())
            {
                if (!opId.valid())
                {
                    continue;
                }
                const auto kind = graph.opKind(opId);
                if (kind == wolvrix::lib::grh::OperationKind::kXMRRead ||
                    kind == wolvrix::lib::grh::OperationKind::kXMRWrite)
                {
                    return true;
                }
            }
            return false;
        }

        struct FlattenedSizeEstimate
        {
            std::size_t values = 0;
            std::size_t ops = 0;
            std::size_t declared = 0;
        };

        FlattenedSizeEstimate estimateFlattenedSize(
            const wolvrix::lib::grh::Design &design,
            const wolvrix::lib::grh::Graph &graph,
            std::unordered_map<const wolvrix::lib::grh::Graph *, FlattenedSizeEstimate> &memo,
            std::unordered_set<const wolvrix::lib::grh::Graph *> &visiting)
        {
            if (auto it = memo.find(&graph); it != memo.end())
            {
                return it->second;
            }
            if (!visiting.insert(&graph).second)
            {
                return FlattenedSizeEstimate{};
            }
            FlattenedSizeEstimate est;
            const std::size_t portCount = graph.inputPorts().size() + graph.outputPorts().size() + graph.inoutPorts().size() * 3;
            est.values = graph.values().size() > portCount ? (graph.values().size() - portCount) : 0;
            est.declared = graph.declaredSymbols().size();
            for (const auto opId : graph.operations())
            {
                if (!opId.valid())
                {
                    continue;
                }
                if (graph.opKind(opId) == wolvrix::lib::grh::OperationKind::kInstance)
                {
                    if (const auto *attr = graph.opAttr(opId, "moduleName"))
                    {
                        if (const auto *modName = std::get_if<std::string>(attr))
                        {
                            if (const auto *child = design.findGraph(*modName))
                            {
                                const auto childEst = estimateFlattenedSize(design, *child, memo, visiting);
                                est.values += childEst.values;
                                est.ops += childEst.ops;
                                est.declared += childEst.declared;
                            }
                        }
                    }
                }
                else
                {
                    ++est.ops;
                }
            }
            visiting.erase(&graph);
            memo.emplace(&graph, est);
            return est;
        }

        bool isStatefulKind(wolvrix::lib::grh::OperationKind kind)
        {
            switch (kind)
            {
            case wolvrix::lib::grh::OperationKind::kRegister:
            case wolvrix::lib::grh::OperationKind::kMemory:
            case wolvrix::lib::grh::OperationKind::kLatch:
                return true;
            default:
                return false;
            }
        }

    } // namespace

    HierFlattenPass::HierFlattenPass()
        : Pass("hier-flatten", "hier-flatten", "Flatten module hierarchy into a single graph"),
          options_({})
    {
    }

    HierFlattenPass::HierFlattenPass(HierFlattenOptions options)
        : Pass("hier-flatten", "hier-flatten", "Flatten module hierarchy into a single graph"),
          options_(options)
    {
    }

    PassResult HierFlattenPass::run()
    {
        PassResult result;
        const std::size_t graphCount = design().graphs().size();
        logDebug("begin graphs=" + std::to_string(graphCount));

        for (const auto &entry : design().graphs())
        {
            if (!entry.second)
            {
                continue;
            }
            if (hasXmrOps(*entry.second))
            {
                error(*entry.second, "hier-flatten requires xmr-resolve before flatten");
                result.failed = true;
                return result;
            }
        }

        wolvrix::lib::grh::Graph *top = nullptr;
        const auto &tops = design().topGraphs();
        if (tops.size() == 1)
        {
            top = design().findGraph(tops.front());
        }
        else if (tops.empty() && design().graphs().size() == 1)
        {
            top = design().graphs().begin()->second.get();
        }
        else
        {
            error("hier-flatten requires exactly one top module");
            result.failed = true;
            return result;
        }
        if (!top)
        {
            error("hier-flatten failed to resolve top module");
            result.failed = true;
            return result;
        }

        InlineState state{design()};
        state.symProtect = options_.symProtect;
        state.graphError = [this](const wolvrix::lib::grh::Graph &graph, std::string message) {
            error(graph, std::move(message));
        };
        state.opError = [this](const wolvrix::lib::grh::Graph &graph,
                               const wolvrix::lib::grh::Operation &op,
                               std::string message) {
            error(graph, op, std::move(message));
        };

        ValueMap identity;
        identity.identityMode = true;

        std::vector<wolvrix::lib::grh::OperationId> instanceOps;
        for (const auto opId : top->operations())
        {
            if (!opId.valid())
            {
                continue;
            }
            if (top->opKind(opId) == wolvrix::lib::grh::OperationKind::kInstance)
            {
                instanceOps.push_back(opId);
            }
        }

        if (!instanceOps.empty())
        {
            std::unordered_map<const wolvrix::lib::grh::Graph *, FlattenedSizeEstimate> sizeMemo;
            std::unordered_set<const wolvrix::lib::grh::Graph *> visiting;
            const auto est = estimateFlattenedSize(design(), *top, sizeMemo, visiting);
            const std::size_t totalVals = top->values().size() + est.values;
            const std::size_t totalOps = top->operations().size() + est.ops;
            top->reserveValueCapacity(totalVals);
            top->reserveOperationCapacity(totalOps);
            top->reserveSymbolCapacity(totalVals + totalOps);
            top->reserveDeclaredSymbolCapacity(top->declaredSymbols().size() + est.declared);
        }

        for (const auto opId : instanceOps)
        {
            if (state.failed)
            {
                break;
            }
            const wolvrix::lib::grh::Operation op = top->getOperation(opId);
            const InstanceInfo info = buildInstanceInfo(op);
            top->eraseOpUnchecked(opId);
            state.changed = true;
            if (!inlineInstanceInfo(*top, info, identity, *top, std::string(), state))
            {
                state.failed = true;
                break;
            }
        }

        if (state.failed)
        {
            result.failed = true;
            return result;
        }

        if (!options_.preserveFlattenedModules)
        {
            const std::string topName = top->symbol();
            std::unordered_set<std::string> keepModules;
            for (const auto opId : top->operations())
            {
                if (top->opKind(opId) != wolvrix::lib::grh::OperationKind::kBlackbox)
                {
                    continue;
                }
                const auto *attr = top->opAttr(opId, "moduleName");
                if (!attr)
                {
                    continue;
                }
                if (const auto *value = std::get_if<std::string>(attr))
                {
                    if (!value->empty())
                    {
                        keepModules.insert(*value);
                    }
                }
            }
            std::vector<std::string> toDelete;
            toDelete.reserve(design().graphs().size());
            for (const auto &entry : design().graphs())
            {
                if (!entry.second)
                {
                    continue;
                }
                if (entry.first != topName && keepModules.find(entry.first) == keepModules.end())
                {
                    toDelete.push_back(entry.first);
                }
            }
            for (const auto &name : toDelete)
            {
                design().deleteGraph(name);
            }
        }

        result.changed = state.changed;
        return result;
    }

} // namespace wolvrix::lib::transform
