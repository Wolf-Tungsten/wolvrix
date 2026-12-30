#include "transform/instance_inline.hpp"
#include "core/detail/rewrite_provenance.hpp"
#include "dialect/grh/ops.hpp"
#include "input_validation.hpp"

#include "core/wolvrix.hpp"
#include "core/transform.hpp"

#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace wolvrix::lib::transform
{

    namespace
    {
        using ValueMap = std::unordered_map<wolvrix::lib::core::ValueId,
                                            wolvrix::lib::core::ValueId,
                                            wolvrix::lib::core::ValueIdHash>;

        struct PendingAttr
        {
            wolvrix::lib::core::OperationId op;
            std::string key;
            std::string oldValue;
        };

        struct AliasOutput
        {
            wolvrix::lib::core::ValueId source;
            wolvrix::lib::core::ValueId target;
        };

        struct ResolvedTarget
        {
            wolvrix::lib::core::Graph *rootGraph = nullptr;
            wolvrix::lib::core::Graph *parentGraph = nullptr;
            wolvrix::lib::core::Graph *childGraph = nullptr;
            wolvrix::lib::core::OperationId instanceOp = wolvrix::lib::core::OperationId::invalid();
            std::vector<std::string> segments;
            std::string prefix;
            std::string localHierScope;
        };

        struct CloneStats
        {
            std::size_t valuesCloned = 0;
            std::size_t opsCloned = 0;
            std::size_t attrsRewritten = 0;
            std::size_t aliasAssigns = 0;
        };

        struct Reporter
        {
            std::function<void(const wolvrix::lib::core::Graph &, std::string)> graphError;
            std::function<void(const wolvrix::lib::core::Graph &, const wolvrix::lib::core::Operation &, std::string)> opError;
        };

        std::optional<std::string> getAttrString(const wolvrix::lib::core::Operation &op,
                                                 std::string_view key)
        {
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

        std::optional<std::vector<std::string>> getAttrStrings(const wolvrix::lib::core::Operation &op,
                                                               std::string_view key)
        {
            auto attr = op.attr(key);
            if (!attr)
            {
                return std::nullopt;
            }
            if (const auto *values = std::get_if<std::vector<std::string>>(&*attr))
            {
                return *values;
            }
            return std::nullopt;
        }

        std::vector<std::string> splitPath(std::string_view path)
        {
            std::vector<std::string> out;
            std::string current;
            for (const char ch : path)
            {
                if (ch == '.')
                {
                    if (!current.empty())
                    {
                        out.push_back(current);
                        current.clear();
                    }
                    continue;
                }
                current.push_back(ch);
            }
            if (!current.empty())
            {
                out.push_back(current);
            }
            return out;
        }

        bool hasXmrOps(const wolvrix::lib::core::Graph &graph)
        {
            for (const auto opId : graph.operations())
            {
                if (!opId.valid())
                {
                    continue;
                }
                const auto op = graph.getOperation(opId);
                if (op.kind() == ::wolvrix::lib::dialect::grh::op::xmrRead ||
                    op.kind() == ::wolvrix::lib::dialect::grh::op::xmrWrite)
                {
                    return true;
                }
            }
            return false;
        }

        bool isStatefulKind(wolvrix::lib::core::OperationKind kind)
        {
            switch (kind)
            {
            case ::wolvrix::lib::dialect::grh::op::registerDecl:
            case ::wolvrix::lib::dialect::grh::op::latch:
                return true;
            default:
                return false;
            }
        }

        std::string normalizeComponent(std::string_view text)
        {
            std::string normalized = wolvrix::lib::core::Graph::normalizeComponent(text);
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

        wolvrix::lib::core::SymbolId internUniqueSymbol(wolvrix::lib::core::Graph &graph,
                                                       const std::string &base)
        {
            std::string candidate = base;
            int suffix = 0;
            while (true)
            {
                wolvrix::lib::core::SymbolId sym = graph.internSymbol(candidate);
                if (sym.valid())
                {
                    return sym;
                }
                candidate = base + "_" + std::to_string(++suffix);
            }
        }

        bool attrsEqual(const wolvrix::lib::core::Operation &lhs,
                        const wolvrix::lib::core::Operation &rhs)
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

        // DPI import equivalence is a signature check: provenance attrs such
        // as originModules differ per defining module and must not block the
        // merge of duplicate import declarations.
        bool dpiAttrsEqual(const wolvrix::lib::core::Operation &lhs,
                           const wolvrix::lib::core::Operation &rhs)
        {
            auto attrCount = [](const wolvrix::lib::core::Operation &op)
            {
                std::size_t count = 0;
                for (const auto &attr : op.attrs())
                {
                    if (attr.key != core::detail::kOriginModulesKey)
                    {
                        ++count;
                    }
                }
                return count;
            };
            if (attrCount(lhs) != attrCount(rhs))
            {
                return false;
            }
            for (const auto &attr : lhs.attrs())
            {
                if (attr.key == core::detail::kOriginModulesKey)
                {
                    continue;
                }
                auto rhsAttr = rhs.attr(attr.key);
                if (!rhsAttr || *rhsAttr != attr.value)
                {
                    return false;
                }
            }
            return true;
        }

        std::string joinPrefix(const std::vector<std::string> &segments)
        {
            std::string prefix;
            for (std::size_t i = 1; i < segments.size(); ++i)
            {
                const std::string part = normalizeComponent(segments[i]);
                if (part.empty())
                {
                    continue;
                }
                if (!prefix.empty())
                {
                    prefix.push_back('$');
                }
                prefix.append(part);
            }
            return prefix;
        }

        wolvrix::lib::core::OperationId findUniqueInstance(const wolvrix::lib::core::Graph &graph,
                                                          std::string_view instanceName,
                                                          std::string &error)
        {
            wolvrix::lib::core::OperationId found = wolvrix::lib::core::OperationId::invalid();
            for (const auto opId : graph.operations())
            {
                if (!opId.valid())
                {
                    continue;
                }
                const auto op = graph.getOperation(opId);
                if (op.kind() != ::wolvrix::lib::dialect::grh::op::instance)
                {
                    continue;
                }
                const auto name = getAttrString(op, "instanceName");
                if (!name || *name != instanceName)
                {
                    continue;
                }
                if (found.valid())
                {
                    error = "duplicate instanceName in graph: " + std::string(instanceName);
                    return wolvrix::lib::core::OperationId::invalid();
                }
                found = opId;
            }
            if (!found.valid())
            {
                error = "instance not found: " + std::string(instanceName);
            }
            return found;
        }

        std::optional<ResolvedTarget> resolveTargetPath(wolvrix::lib::core::Design &design,
                                                        std::string_view path,
                                                        std::string &error)
        {
            std::vector<std::string> segments = splitPath(path);
            if (segments.size() < 2)
            {
                error = "instance-inline path must be <root>.<inst>...";
                return std::nullopt;
            }

            wolvrix::lib::core::Graph *root = design.findGraph(segments.front());
            if (root == nullptr)
            {
                error = "instance-inline root graph not found: " + segments.front();
                return std::nullopt;
            }

            wolvrix::lib::core::Graph *current = root;
            for (std::size_t i = 1; i < segments.size(); ++i)
            {
                std::string hopError;
                const auto instOp = findUniqueInstance(*current, segments[i], hopError);
                if (!instOp.valid())
                {
                    error = "instance-inline path resolution failed at " + segments[i] + ": " + hopError;
                    return std::nullopt;
                }
                const auto op = current->getOperation(instOp);
                const auto moduleName = getAttrString(op, "moduleName");
                if (!moduleName || moduleName->empty())
                {
                    error = "instance-inline instance missing moduleName: " + segments[i];
                    return std::nullopt;
                }
                wolvrix::lib::core::Graph *child = design.findGraph(*moduleName);
                if (child == nullptr)
                {
                    error = "instance-inline child graph not found: " + *moduleName;
                    return std::nullopt;
                }
                if (i + 1 == segments.size())
                {
                    const std::string prefix = joinPrefix(segments);
                    const std::string localHierScope =
                        getAttrString(op, "sv.hierPath").value_or(segments.back());
                    return ResolvedTarget{root, current, child, instOp, std::move(segments), prefix, localHierScope};
                }
                current = child;
            }

            error = "instance-inline internal resolution error";
            return std::nullopt;
        }

        bool addResultChecked(const Reporter &reporter,
                              const wolvrix::lib::core::Graph &source,
                              wolvrix::lib::core::Graph &target,
                              wolvrix::lib::core::OperationId newOp,
                              wolvrix::lib::core::ValueId newValue,
                              const wolvrix::lib::core::Operation &srcOp,
                              std::string_view path)
        {
            if (!newValue.valid())
            {
                reporter.opError(source, srcOp, "instance-inline produced invalid result value");
                return false;
            }
            const auto dstValue = target.getValue(newValue);
            if (dstValue.definingOp().valid())
            {
                std::string message = "instance-inline result already has defining op";
                if (!path.empty())
                {
                    message.append(" path=");
                    message.append(path);
                }
                reporter.opError(source, srcOp, std::move(message));
                return false;
            }
            target.addResult(newOp, newValue);
            return true;
        }

        wolvrix::lib::core::ValueId mapInputPortType(wolvrix::lib::core::Graph &parent,
                                                     const wolvrix::lib::core::Graph &child,
                                                     wolvrix::lib::core::ValueId childValue,
                                                     wolvrix::lib::core::ValueId parentValue,
                                                     std::string &error)
        {
            const auto expected = child.valueLogicalType(childValue);
            const auto actual = parent.valueLogicalType(parentValue);
            if (actual == expected)
            {
                return parentValue;
            }
            if (actual.width != expected.width || actual.kind != expected.kind || actual.domain != expected.domain)
            {
                error = "instance-inline input port requires equal width and compatible kind/domain";
                return {};
            }
            const wolvrix::lib::core::ValueId view = parent.createTemporaryValue(expected);
            const wolvrix::lib::core::OperationId assign =
                parent.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::assign);
            parent.addOperand(assign, parentValue);
            parent.addResult(assign, view);
            return view;
        }

        bool mapOutputPortType(wolvrix::lib::core::Graph &parent,
                               const wolvrix::lib::core::Graph &child,
                               wolvrix::lib::core::ValueId childValue,
                               wolvrix::lib::core::ValueId parentValue,
                               ValueMap &portMap, std::vector<AliasOutput> &aliases,
                               std::string &error)
        {
            const auto sourceType = child.valueLogicalType(childValue);
            const auto targetType = parent.valueLogicalType(parentValue);
            if (sourceType.width != targetType.width || sourceType.kind != targetType.kind ||
                sourceType.domain != targetType.domain)
            {
                error = "instance-inline output port requires equal width and compatible kind/domain";
                return false;
            }
            auto found = portMap.find(childValue);
            if (found == portMap.end())
            {
                const auto value = sourceType == targetType ? parentValue : parent.createTemporaryValue(sourceType);
                found = portMap.emplace(childValue, value).first;
            }
            if (found->second != parentValue) aliases.push_back({found->second, parentValue});
            return true;
        }

        bool buildPortMap(const wolvrix::lib::core::Graph &child,
                          wolvrix::lib::core::Graph &parent,
                          const wolvrix::lib::core::Operation &instOp,
                          ValueMap &portMap,
                          std::vector<AliasOutput> &aliasOutputs,
                          std::string &error)
        {
            const auto inputNames = getAttrStrings(instOp, "inputPortName");
            const auto outputNames = getAttrStrings(instOp, "outputPortName");
            const auto inoutNames = getAttrStrings(instOp, "inoutPortName");

            const std::size_t inputCount = inputNames ? inputNames->size() : child.inputPorts().size();
            const std::size_t outputCount = outputNames ? outputNames->size() : child.outputPorts().size();
            const std::size_t inoutCount = inoutNames ? inoutNames->size() : child.inoutPorts().size();

            if (child.inputPorts().size() != inputCount ||
                child.outputPorts().size() != outputCount ||
                child.inoutPorts().size() != inoutCount)
            {
                error = "instance-inline port list does not match child graph ports";
                return false;
            }

            if (instOp.operands().size() != inputCount + inoutCount)
            {
                error = "instance-inline operand count mismatch";
                return false;
            }
            if (instOp.results().size() != outputCount + inoutCount * 2)
            {
                error = "instance-inline result count mismatch";
                return false;
            }

            std::unordered_map<std::string_view, wolvrix::lib::core::ValueId> childInputsByName;
            if (inputNames)
            {
                childInputsByName.reserve(child.inputPorts().size());
                for (const auto &port : child.inputPorts())
                {
                    childInputsByName.emplace(port.name, port.value);
                }
            }

            for (std::size_t i = 0; i < inputCount; ++i)
            {
                wolvrix::lib::core::ValueId childValue = wolvrix::lib::core::ValueId::invalid();
                if (inputNames)
                {
                    auto it = childInputsByName.find((*inputNames)[i]);
                    if (it == childInputsByName.end())
                    {
                        error = "instance-inline missing child input port: " + (*inputNames)[i];
                        return false;
                    }
                    childValue = it->second;
                }
                else
                {
                    childValue = child.inputPorts()[i].value;
                }
                const auto mapped = mapInputPortType(parent, child, childValue, instOp.operands()[i], error);
                if (!mapped) return false;
                portMap.emplace(childValue, mapped);
            }

            std::unordered_map<std::string_view, wolvrix::lib::core::ValueId> childOutputsByName;
            if (outputNames)
            {
                childOutputsByName.reserve(child.outputPorts().size());
                for (const auto &port : child.outputPorts())
                {
                    childOutputsByName.emplace(port.name, port.value);
                }
            }

            for (std::size_t i = 0; i < outputCount; ++i)
            {
                wolvrix::lib::core::ValueId childValue = wolvrix::lib::core::ValueId::invalid();
                if (outputNames)
                {
                    auto it = childOutputsByName.find((*outputNames)[i]);
                    if (it == childOutputsByName.end())
                    {
                        error = "instance-inline missing child output port: " + (*outputNames)[i];
                        return false;
                    }
                    childValue = it->second;
                }
                else
                {
                    childValue = child.outputPorts()[i].value;
                }
                const auto mapped = instOp.results()[i];
                if (!mapOutputPortType(parent, child, childValue, mapped, portMap, aliasOutputs, error))
                    return false;
            }

            std::unordered_map<std::string_view, std::size_t> childInoutsByName;
            if (inoutNames)
            {
                childInoutsByName.reserve(child.inoutPorts().size());
                for (std::size_t i = 0; i < child.inoutPorts().size(); ++i)
                {
                    childInoutsByName.emplace(child.inoutPorts()[i].name, i);
                }
            }

            for (std::size_t i = 0; i < inoutCount; ++i)
            {
                std::size_t childIndex = i;
                if (inoutNames)
                {
                    auto it = childInoutsByName.find((*inoutNames)[i]);
                    if (it == childInoutsByName.end())
                    {
                        error = "instance-inline missing child inout port: " + (*inoutNames)[i];
                        return false;
                    }
                    childIndex = it->second;
                }
                const auto &port = child.inoutPorts()[childIndex];
                const auto operandIndex = inputCount + i;
                const auto outIndex = outputCount + i;
                const auto oeIndex = outputCount + inoutCount + i;
                const auto mappedInput = mapInputPortType(parent, child, port.in, instOp.operands()[operandIndex], error);
                if (!mappedInput) return false;
                portMap.emplace(port.in, mappedInput);
                if (!mapOutputPortType(parent, child, port.out, instOp.results()[outIndex], portMap, aliasOutputs, error) ||
                    !mapOutputPortType(parent, child, port.oe, instOp.results()[oeIndex], portMap, aliasOutputs, error))
                    return false;
            }

            return true;
        }

        bool cloneChildOneLevel(const Reporter &reporter,
                                const ResolvedTarget &targetInfo,
                                ValueMap &portMap,
                                const std::vector<AliasOutput> &aliasOutputs,
                                CloneStats &stats)
        {
            auto &source = *targetInfo.childGraph;
            auto &target = *targetInfo.parentGraph;

            auto requireMappedPort = [&](wolvrix::lib::core::ValueId valueId, std::string_view role) {
                if (portMap.find(valueId) == portMap.end())
                {
                    reporter.graphError(source, "instance-inline missing mapping for port value (" + std::string(role) + ")");
                    return false;
                }
                return true;
            };

            for (const auto &port : source.inputPorts())
            {
                if (!requireMappedPort(port.value, "input"))
                {
                    return false;
                }
            }
            for (const auto &port : source.outputPorts())
            {
                if (!requireMappedPort(port.value, "output"))
                {
                    return false;
                }
            }
            for (const auto &port : source.inoutPorts())
            {
                if (!requireMappedPort(port.in, "inout.in") ||
                    !requireMappedPort(port.out, "inout.out") ||
                    !requireMappedPort(port.oe, "inout.oe"))
                {
                    return false;
                }
            }

            for (const auto valueId : source.values())
            {
                if (!valueId.valid() || portMap.find(valueId) != portMap.end())
                {
                    continue;
                }
                const auto value = source.getValue(valueId);
                wolvrix::lib::core::SymbolId newSym = wolvrix::lib::core::SymbolId::invalid();
                if (source.isDeclaredSymbol(value.symbol()))
                {
                    const std::string base = std::string(value.symbolText());
                    if (!base.empty())
                    {
                        newSym = internUniqueSymbol(target, makeHierName(targetInfo.prefix, base));
                        target.addDeclaredSymbol(newSym);
                    }
                }
                if (!newSym.valid())
                {
                    newSym = target.makeInternalValSym();
                }
                // stage-04: preserve the array view on cloned values.
                const auto newValue = target.createValue(newSym, value.width(), value.isSigned(),
                                                         value.type(), value.shape(), value.domain());
                if (value.srcLoc())
                {
                    target.setValueSrcLoc(newValue, *value.srcLoc());
                }
                portMap.emplace(valueId, newValue);
                ++stats.valuesCloned;
            }

            std::unordered_map<std::string, std::string> opRename;
            std::vector<PendingAttr> pendingAttrs;

            auto rewriteAttr = [&](wolvrix::lib::core::OperationId newOp,
                                   const std::string &key,
                                   const wolvrix::lib::core::AttributeValue &value) {
                target.setAttr(newOp, key, value);
                if (key != "regSymbol" &&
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
                        ++stats.attrsRewritten;
                    }
                    else
                    {
                        pendingAttrs.push_back(PendingAttr{newOp, key, *strValue});
                    }
                }
            };

            const std::string &localHierScope = targetInfo.localHierScope;
            for (const auto opId : source.operations())
            {
                if (!opId.valid())
                {
                    continue;
                }
                const auto op = source.getOperation(opId);

                if (op.kind() == ::wolvrix::lib::dialect::grh::op::dpicImport)
                {
                    const std::string opName = std::string(op.symbolText());
                    if (opName.empty())
                    {
                        reporter.opError(source, op, "instance-inline encountered grh.dpicImport without symbol");
                        return false;
                    }
                    const auto existingId = target.findOperation(opName);
                    if (existingId.valid())
                    {
                        const auto existing = target.getOperation(existingId);
                        if (existing.kind() != ::wolvrix::lib::dialect::grh::op::dpicImport ||
                            !dpiAttrsEqual(existing, op))
                        {
                            reporter.opError(source, op, "instance-inline DPI import conflicts with existing operation");
                            return false;
                        }
                        // Same import declared in another module: union the
                        // provenance instead of dropping it. A child op
                        // without originModules belongs to the graph being
                        // inlined.
                        std::vector<std::string> origins =
                            core::detail::getOriginModules(source, opId).value_or(std::vector<std::string>{targetInfo.prefix});
                        if (!origins.empty())
                        {
                            std::vector<std::string> merged =
                                core::detail::getOriginModules(target, existingId).value_or(std::vector<std::string>{});
                            for (const std::string &module : origins)
                            {
                                core::detail::appendOriginModule(merged, module);
                            }
                            target.setAttr(existingId, core::detail::kOriginModulesKey, std::move(merged));
                        }
                        opRename.emplace(opName, opName);
                        continue;
                    }
                    if (target.findValue(opName).valid())
                    {
                        reporter.opError(source, op, "instance-inline DPI import conflicts with existing value");
                        return false;
                    }
                    const auto sym = target.internSymbol(opName);
                    if (!sym.valid())
                    {
                        reporter.opError(source, op, "instance-inline DPI import symbol collision");
                        return false;
                    }
                    const auto newOp = target.createOperation(::wolvrix::lib::dialect::grh::op::dpicImport, sym);
                    if (op.srcLoc())
                    {
                        target.setOpSrcLoc(newOp, *op.srcLoc());
                    }
                    for (const auto &attr : op.attrs())
                    {
                        target.setAttr(newOp, attr.key, attr.value);
                    }
                    opRename.emplace(opName, opName);
                    ++stats.opsCloned;
                    continue;
                }

                wolvrix::lib::core::SymbolId newSym = wolvrix::lib::core::SymbolId::invalid();
                if ((op.symbol().valid() && source.isDeclaredSymbol(op.symbol())) || isStatefulKind(op.kind()))
                {
                    const std::string base = std::string(op.symbolText());
                    if (!base.empty())
                    {
                        newSym = internUniqueSymbol(target, makeHierName(targetInfo.prefix, base));
                        target.addDeclaredSymbol(newSym);
                    }
                }
                if (!newSym.valid())
                {
                    newSym = target.makeInternalOpSym();
                }

                const std::string oldName = std::string(op.symbolText());
                const std::string newName = std::string(target.symbolText(newSym));
                if (!oldName.empty() && !newName.empty())
                {
                    opRename.emplace(oldName, newName);
                }

                const auto newOp = target.createOperation(op.kind(), newSym);
                if (op.srcLoc())
                {
                    target.setOpSrcLoc(newOp, *op.srcLoc());
                }
                for (const auto &attr : op.attrs())
                {
                    rewriteAttr(newOp, attr.key, attr.value);
                }
                if (!localHierScope.empty() &&
                    ::wolvrix::lib::dialect::grh::operationMayUseHierScope(source, opId))
                {
                    const auto existing = getAttrString(op, ::wolvrix::lib::dialect::grh::kHierScope);
                    target.setAttr(newOp, ::wolvrix::lib::dialect::grh::kHierScope,
                                   ::wolvrix::lib::dialect::grh::composeHierScope(
                                       localHierScope, existing.value_or(std::string{})));
                }
                // originModules rides along with the copied attrs; prepend the
                // inlined instance's path (dedup, stable order).
                {
                    std::vector<std::string> origins =
                        core::detail::getOriginModules(target, newOp).value_or(std::vector<std::string>{});
                    if (origins.empty())
                    {
                        origins.push_back(targetInfo.prefix);
                    }
                    else
                    {
                        core::detail::prependOriginModule(origins, targetInfo.prefix);
                    }
                    target.setAttr(newOp, core::detail::kOriginModulesKey, std::move(origins));
                }
                for (const auto operand : op.operands())
                {
                    auto it = portMap.find(operand);
                    if (it == portMap.end())
                    {
                        reporter.opError(source, op, "instance-inline missing operand mapping");
                        return false;
                    }
                    target.addOperand(newOp, it->second);
                }
                for (const auto result : op.results())
                {
                    auto it = portMap.find(result);
                    if (it == portMap.end())
                    {
                        reporter.opError(source, op, "instance-inline missing result mapping");
                        return false;
                    }
                    if (!addResultChecked(reporter, source, target, newOp, it->second, op, targetInfo.prefix))
                    {
                        return false;
                    }
                }
                ++stats.opsCloned;
            }

            for (const auto &pending : pendingAttrs)
            {
                auto it = opRename.find(pending.oldValue);
                if (it == opRename.end())
                {
                    reporter.graphError(source, "instance-inline unresolved symbol reference: " + pending.oldValue);
                    return false;
                }
                target.setAttr(pending.op, pending.key, it->second);
                ++stats.attrsRewritten;
            }

            for (const auto &alias : aliasOutputs)
            {
                if (!alias.source.valid() || !alias.target.valid())
                {
                    reporter.graphError(source, "instance-inline invalid output alias mapping");
                    return false;
                }
                if (target.getValue(alias.target).definingOp().valid())
                {
                    reporter.graphError(source, "instance-inline duplicate output already defined");
                    return false;
                }
                const auto assignOp =
                    target.createOperation(::wolvrix::lib::dialect::grh::op::assign, target.makeInternalOpSym());
                target.addOperand(assignOp, alias.source);
                target.addResult(assignOp, alias.target);
                target.setOpSrcLoc(assignOp, core::detail::makeTransformSrcLoc("instance-inline", "alias_output"));
                // Synthetic alias assign exists because of this instance.
                target.setAttr(assignOp, core::detail::kOriginModulesKey,
                               std::vector<std::string>{targetInfo.prefix});
                ++stats.aliasAssigns;
                ++stats.opsCloned;
            }

            return true;
        }

    } // namespace

    InstanceInlinePass::InstanceInlinePass()
        : InstanceInlinePass(InstanceInlineOptions{})
    {
    }

    InstanceInlinePass::InstanceInlinePass(InstanceInlineOptions options)
        : core::Pass("instance-inline", "instance-inline", "Inline one selected instance without recursive flatten", detail::validateRtlInputWithoutSemanticPartitions),
          options_(std::move(options))
    {
    }

    core::PassResult InstanceInlinePass::run()
    {
        core::PassResult result;

        if (options_.path.empty())
        {
            error("instance-inline requires -path");
            result.failed = true;
            return result;
        }

        for (const auto &entry : design().graphs())
        {
            if (entry.second && hasXmrOps(*entry.second))
            {
                error(*entry.second, "instance-inline requires xmr-resolve before inline");
                result.failed = true;
                return result;
            }
        }

        std::string resolveError;
        auto resolved = resolveTargetPath(design(), options_.path, resolveError);
        if (!resolved)
        {
            error(std::move(resolveError));
            result.failed = true;
            return result;
        }

        const auto instOp = resolved->parentGraph->getOperation(resolved->instanceOp);
        ValueMap portMap;
        std::vector<AliasOutput> aliasOutputs;
        std::string mapError;
        if (!buildPortMap(*resolved->childGraph, *resolved->parentGraph, instOp, portMap,
                          aliasOutputs, mapError))
        {
            error(*resolved->parentGraph, instOp, std::move(mapError));
            result.failed = true;
            return result;
        }

        if (!resolved->parentGraph->eraseOpUnchecked(resolved->instanceOp))
        {
            error(*resolved->parentGraph, instOp, "instance-inline failed to remove target instance");
            result.failed = true;
            return result;
        }

        CloneStats stats;
        const Reporter reporter{
            [this](const wolvrix::lib::core::Graph &graph, std::string message) {
                error(graph, std::move(message));
            },
            [this](const wolvrix::lib::core::Graph &graph,
                   const wolvrix::lib::core::Operation &op,
                   std::string message) {
                error(graph, op, std::move(message));
            }};

        if (!cloneChildOneLevel(reporter, *resolved, portMap, aliasOutputs, stats))
        {
            result.failed = true;
            return result;
        }

        result.changed = true;
        logInfo("instance-inline: path=" + options_.path +
                " values_cloned=" + std::to_string(stats.valuesCloned) +
                " ops_cloned=" + std::to_string(stats.opsCloned) +
                " attrs_rewritten=" + std::to_string(stats.attrsRewritten) +
                " alias_assigns=" + std::to_string(stats.aliasAssigns));
        return result;
    }

} // namespace wolvrix::lib::transform
