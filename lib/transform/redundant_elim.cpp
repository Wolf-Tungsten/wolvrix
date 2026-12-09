#include "transform/redundant_elim.hpp"
#include "core/detail/rewrite_provenance.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "input_validation.hpp"
#include "dirty_worklist.hpp"

#include "core/wolvrix.hpp"
#include "core/transform.hpp"
#include "ingest/node_attributes.hpp"

#include "topo_guard.hpp"
#include "slang/numeric/SVInt.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <variant>
#include <vector>

namespace wolvrix::lib::transform
{

    namespace
    {
        std::size_t hashCombine(std::size_t seed, std::size_t value)
        {
            return seed ^ (value + 0x9e3779b97f4a7c15ULL + (seed << 6) + (seed >> 2));
        }

        std::size_t hashAttributeValue(const wolvrix::lib::core::AttributeValue &value)
        {
            const std::size_t typeTag = value.index();
            const std::size_t payload = std::visit(
                [](const auto &val) -> std::size_t
                {
                    using T = std::decay_t<decltype(val)>;
                    if constexpr (std::is_same_v<T, bool>)
                    {
                        return std::hash<bool>{}(val);
                    }
                    else if constexpr (std::is_same_v<T, int64_t>)
                    {
                        return std::hash<int64_t>{}(val);
                    }
                    else if constexpr (std::is_same_v<T, double>)
                    {
                        return std::hash<double>{}(val);
                    }
                    else if constexpr (std::is_same_v<T, std::string>)
                    {
                        return std::hash<std::string>{}(val);
                    }
                    else if constexpr (std::is_same_v<T, std::vector<bool>>)
                    {
                        std::size_t seed = 0;
                        for (const bool bit : val)
                        {
                            seed = hashCombine(seed, std::hash<bool>{}(bit));
                        }
                        return seed;
                    }
                    else if constexpr (std::is_same_v<T, std::vector<int64_t>>)
                    {
                        std::size_t seed = 0;
                        for (const int64_t item : val)
                        {
                            seed = hashCombine(seed, std::hash<int64_t>{}(item));
                        }
                        return seed;
                    }
                    else if constexpr (std::is_same_v<T, std::vector<double>>)
                    {
                        std::size_t seed = 0;
                        for (const double item : val)
                        {
                            seed = hashCombine(seed, std::hash<double>{}(item));
                        }
                        return seed;
                    }
                    else if constexpr (std::is_same_v<T, std::vector<std::string>>)
                    {
                        std::size_t seed = 0;
                        for (const auto &item : val)
                        {
                            seed = hashCombine(seed, std::hash<std::string>{}(item));
                        }
                        return seed;
                    }
                    else
                    {
                        return 0U;
                    }
                },
                value);
            return hashCombine(typeTag, payload);
        }

        struct OpSignature
        {
            wolvrix::lib::core::OperationKind kind = ::wolvrix::lib::dialect::grh::op::constant;
            std::vector<wolvrix::lib::core::ValueId> operands;
            std::vector<wolvrix::lib::core::AttrKV> attrs;
            int32_t width = 0;
            bool isSigned = false;
            wolvrix::lib::core::ValueType type = wolvrix::lib::core::ValueType::Logic;
            wolvrix::lib::core::LogicDomain domain = wolvrix::lib::core::LogicDomain::FourState;
            std::vector<int64_t> shape;

            bool operator==(const OpSignature &other) const
            {
                if (kind != other.kind || width != other.width || isSigned != other.isSigned ||
                    type != other.type || domain != other.domain || shape != other.shape)
                {
                    return false;
                }
                if (operands != other.operands)
                {
                    return false;
                }
                if (attrs.size() != other.attrs.size())
                {
                    return false;
                }
                for (std::size_t i = 0; i < attrs.size(); ++i)
                {
                    if (attrs[i].key != other.attrs[i].key || attrs[i].value != other.attrs[i].value)
                    {
                        return false;
                    }
                }
                return true;
            }
        };

        struct OpSignatureHash
        {
            std::size_t operator()(const OpSignature &sig) const
            {
                std::size_t seed = static_cast<std::size_t>(sig.kind);
                seed = hashCombine(seed, std::hash<int32_t>{}(sig.width));
                seed = hashCombine(seed, std::hash<bool>{}(sig.isSigned));
                seed = hashCombine(seed, static_cast<std::size_t>(sig.type));
                seed = hashCombine(seed, static_cast<std::size_t>(sig.domain));
                for (int64_t dim : sig.shape) seed = hashCombine(seed, std::hash<int64_t>{}(dim));
                seed = hashCombine(seed, std::hash<std::size_t>{}(sig.operands.size()));
                for (const auto &operand : sig.operands)
                {
                    seed = hashCombine(seed, wolvrix::lib::core::ValueIdHash{}(operand));
                }
                seed = hashCombine(seed, std::hash<std::size_t>{}(sig.attrs.size()));
                for (const auto &attr : sig.attrs)
                {
                    seed = hashCombine(seed, std::hash<std::string>{}(attr.key));
                    seed = hashCombine(seed, hashAttributeValue(attr.value));
                }
                return seed;
            }
        };

        // Lean screening helpers (stage-07): all read through the Graph id/span
        // accessors instead of materializing fat Value/Operation copies.
        bool isOutputPortValue(const wolvrix::lib::core::Graph &graph,
                               wolvrix::lib::core::ValueId valueId)
        {
            return graph.valueIsOutput(valueId) && !graph.valueIsInput(valueId) &&
                   !graph.valueIsInout(valueId);
        }

        bool hasOtherUsers(const wolvrix::lib::core::Graph &graph,
                           wolvrix::lib::core::ValueId valueId)
        {
            return !graph.valueUsers(valueId).empty();
        }

        bool isTemporarySymbol(const wolvrix::lib::core::Graph &graph,
                               wolvrix::lib::core::ValueId valueId)
        {
            if (graph.valueIsInput(valueId) || graph.valueIsOutput(valueId) ||
                graph.valueIsInout(valueId))
            {
                return false;
            }
            const wolvrix::lib::core::SymbolId symbol = graph.valueSymbol(valueId);
            if (graph.isDeclaredSymbol(symbol))
            {
                return false;
            }
            // F18.2 temporary entities deliberately have no SymbolId. Their
            // absence is the semantic marker that the old `_val_` prefix
            // check provided for generated intermediates.
            if (!symbol.valid())
            {
                return true;
            }
            const std::string_view name = graph.symbolText(symbol);
            if (name.rfind("_val_", 0) == 0)
            {
                return true;
            }
            return false;
        }

        bool isSideEffectFreeOp(wolvrix::lib::core::OperationKind kind)
        {
            switch (kind)
            {
            case ::wolvrix::lib::dialect::grh::op::registerDecl:
            case ::wolvrix::lib::dialect::grh::op::registerReadPort:
            case ::wolvrix::lib::dialect::grh::op::registerReadArrayPort:
            case ::wolvrix::lib::dialect::grh::op::registerWritePort:
            case ::wolvrix::lib::dialect::grh::op::registerWriteMaskPort:
            case ::wolvrix::lib::dialect::grh::op::registerWriteArrayPort:
            case ::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort:
            case ::wolvrix::lib::dialect::grh::op::registerFillPort:
            case ::wolvrix::lib::dialect::grh::op::latch:
            case ::wolvrix::lib::dialect::grh::op::latchReadPort:
            case ::wolvrix::lib::dialect::grh::op::latchWritePort:
            case ::wolvrix::lib::dialect::grh::op::instance:
            case ::wolvrix::lib::dialect::grh::op::blackbox:
            case ::wolvrix::lib::dialect::grh::op::systemFunction:
            case ::wolvrix::lib::dialect::grh::op::systemTask:
            case ::wolvrix::lib::dialect::grh::op::dpicImport:
            case ::wolvrix::lib::dialect::grh::op::dpicCall:
                return false;
            default:
                return true;
            }
        }

        bool isCseCandidate(const wolvrix::lib::core::Graph &graph,
                            wolvrix::lib::core::OperationId opId)
        {
            const wolvrix::lib::core::OperationKind kind = graph.opKind(opId);
            if (!isSideEffectFreeOp(kind))
            {
                return false;
            }
            // stage-07: constants stay out of CSE — constant dedup is
            // const-fold's ConstantPool job (it runs before RE in the simplify
            // pipeline), and copying/hashing their constValue literals into
            // OpSignature (aggregate reset literals reach ~140KB) dominated
            // this pass. A standalone RE run simply loses constant dedup;
            // that semantic-safe trade-off is accepted.
            if (kind == ::wolvrix::lib::dialect::grh::op::constant)
            {
                return false;
            }
            const std::span<const wolvrix::lib::core::ValueId> results = graph.opResults(opId);
            if (results.size() != 1)
            {
                return false;
            }
            const wolvrix::lib::core::ValueId resultId = results[0];
            if (!resultId.valid())
            {
                return false;
            }
            if (graph.valueIsInput(resultId) || graph.valueIsOutput(resultId) ||
                graph.valueIsInout(resultId))
            {
                return false;
            }
            if (!isTemporarySymbol(graph, resultId))
            {
                return false;
            }
            for (const auto operandId : graph.opOperands(opId))
            {
                if (!operandId.valid())
                {
                    return false;
                }
            }
            return true;
        }

        std::optional<OpSignature> makeSignature(const wolvrix::lib::core::Graph &graph,
                                                 wolvrix::lib::core::OperationId opId)
        {
            OpSignature sig;
            sig.kind = graph.opKind(opId);
            const std::span<const wolvrix::lib::core::ValueId> operands = graph.opOperands(opId);
            sig.operands.assign(operands.begin(), operands.end());
            const auto attrs = graph.opAttrRange(opId);
            // Defensive (stage-07): refuse to copy/hash a large string
            // attribute into the signature; the op simply skips CSE.
            // grh.constant, the known offender, is already excluded upstream.
            for (const auto &kv : attrs)
            {
                if (const auto text = kv.value().get<std::string>();
                    text.has_value() && text->size() > 1024)
                {
                    return std::nullopt;
                }
            }
            // originModules is def-site bookkeeping, not semantics: keep it
            // out of equality/hash so structurally identical ops from
            // different instance paths still CSE (R1); the merge unions it.
            sig.attrs.reserve(attrs.size());
            for (const auto &kv : attrs)
            {
                if (kv.key() == core::detail::kOriginModulesKey || ingest::node::isAttribute(kv.key()))
                {
                    continue;
                }
                sig.attrs.push_back({std::string(kv.key()), kv.value().toOwned()});
            }
            std::stable_sort(sig.attrs.begin(), sig.attrs.end(),
                             [](const wolvrix::lib::core::AttrKV &lhs, const wolvrix::lib::core::AttrKV &rhs)
                             { return lhs.key < rhs.key; });
            const wolvrix::lib::core::ValueId resultId = graph.opResults(opId)[0];
            sig.width = graph.valueWidth(resultId);
            sig.isSigned = graph.valueSigned(resultId);
            sig.type = graph.valueType(resultId);
            sig.domain = graph.valueDomain(resultId);
            const auto shape = graph.valueShape(resultId);
            sig.shape.assign(shape.begin(), shape.end());
            return sig;
        }

        bool isSingleUser(const wolvrix::lib::core::Graph &graph,
                          wolvrix::lib::core::ValueId valueId,
                          wolvrix::lib::core::OperationId user)
        {
            std::size_t count = 0;
            for (const auto &use : graph.valueUsers(valueId))
            {
                if (use.operation == user)
                {
                    ++count;
                }
                else
                {
                    return false;
                }
            }
            return count > 0;
        }

        bool isLogicNotOf(const wolvrix::lib::core::Graph &graph,
                          wolvrix::lib::core::OperationId consumer,
                          wolvrix::lib::core::ValueId maybeNot,
                          wolvrix::lib::core::ValueId operand)
        {
            if (!maybeNot.valid() || !operand.valid())
            {
                return false;
            }
            const wolvrix::lib::core::OperationId defOpId = graph.valueDef(maybeNot);
            if (!defOpId.valid() || !ingest::node::mayInline(graph, consumer, defOpId))
            {
                return false;
            }
            const wolvrix::lib::core::OperationKind defKind = graph.opKind(defOpId);
            if (defKind != ::wolvrix::lib::dialect::grh::op::logicNot &&
                defKind != ::wolvrix::lib::dialect::grh::op::bitNot)
            {
                return false;
            }
            const std::span<const wolvrix::lib::core::ValueId> ops = graph.opOperands(defOpId);
            return !ops.empty() && ops.front() == operand;
        }

        // Lean overload: reads the attribute span directly (no Operation
        // materialization) for hot screening loops.
        std::optional<int64_t> getIntAttr(const wolvrix::lib::core::Graph &graph,
                                          wolvrix::lib::core::OperationId op,
                                          std::string_view key)
        {
            for (const auto &kv : graph.opAttrRange(op))
            {
                if (kv.key() == key)
                {
                    if (const auto value = kv.value().get<int64_t>())
                    {
                        return *value;
                    }
                    return std::nullopt;
                }
            }
            return std::nullopt;
        }

        std::string makeInlineConstName(const wolvrix::lib::core::Graph &graph,
                                        std::string_view kind,
                                        std::string_view baseName,
                                        uint32_t &counter)
        {
            (void)baseName;
            std::string base = wolvrix::lib::core::Graph::makeInternalBase(kind);
            for (;;)
            {
                std::string candidate = base + "_" + std::to_string(counter++);
                if (!graph.findOperation(candidate).valid() &&
                    !graph.findValue(candidate).valid())
                {
                    return candidate;
                }
            }
        }

        wolvrix::lib::core::ValueId createInlineConst(wolvrix::lib::core::Graph &graph,
                                           std::string_view baseName,
                                           int32_t width,
                                           bool isSigned,
                                           std::string_view literal,
                                           uint32_t &counter,
                                           wolvrix::lib::core::LogicDomain domain)
        {
            std::string base;
            if (!baseName.empty())
            {
                base = std::string(baseName);
            }
            const std::string valueName = makeInlineConstName(graph, "val", base, counter);
            const std::string opName = makeInlineConstName(graph, "op", base, counter);
            const wolvrix::lib::core::SymbolId valueSym = graph.internSymbol(valueName);
            const wolvrix::lib::core::SymbolId opSym = graph.internSymbol(opName);
            const wolvrix::lib::core::ValueId val =
                graph.createValue(valueSym, width, isSigned, wolvrix::lib::core::ValueType::Logic, {}, domain);
            const wolvrix::lib::core::OperationId op =
                graph.createOperation(::wolvrix::lib::dialect::grh::op::constant, opSym);
            graph.addResult(op, val);
            graph.setAttr(op, "constValue", std::string(literal));
            const wolvrix::lib::core::SrcLoc genLoc = core::detail::makeTransformSrcLoc("redundant-elim", "inline_const");
            graph.setValueSrcLoc(val, genLoc);
            graph.setOpSrcLoc(op, genLoc);
            return val;
        }

        void replaceUsers(wolvrix::lib::core::Graph &graph,
                          wolvrix::lib::core::ValueId from,
                          wolvrix::lib::core::ValueId to,
                          const std::function<void(std::string)> &onError)
        {
            // Type-honest aliasing: when the replacement's type differs from
            // the replaced value's, a grh.assign view keeps the retype explicit.
            wolvrix::lib::core::ValueId aliased = to;
            try
            {
                const auto replacement = ingest::node::redirectRoots(graph, from, to);
                aliased = ::wolvrix::lib::dialect::grh::replaceAllUsesWithView(graph, from, replacement);
            }
            catch (const std::exception &ex)
            {
                onError(std::string("Failed to replace operands: ") + ex.what());
                return;
            }

            std::vector<std::string> outputPortsToUpdate;
            if (graph.valueIsOutput(from))
            {
                for (const auto &port : graph.outputPorts())
                {
                    if (port.value == from)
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
                    onError(std::string("Failed to rebind output port: ") + ex.what());
                }
            }
        }

    } // namespace

    RedundantElimPass::RedundantElimPass()
        : core::Pass("redundant-elim", "redundant-elim",
               "Inline trivial assigns and eliminate redundant temps", detail::validateRtlInputWithoutSemanticPartitions)
    {
    }

    core::PassResult RedundantElimPass::run()
    {
        const auto timingStart = std::chrono::steady_clock::now();
        stats_ = {};
        core::PassResult result;
        bool anyChanged = false;
        const std::size_t graphCount = design().graphs().size();
        auto *dirty = getSessionValue<detail::DirtyWorklist>("simplify.dirty");
        const auto activeGraphs = dirty ? dirty->take(id()) : std::nullopt;
        if (dirty && dirty->active && !activeGraphs) return {};
        std::unordered_set<std::string> changedGraphNames;
        logDebug("begin graphs=" + std::to_string(graphCount));
        std::size_t changedGraphs = 0;
        std::size_t opsRemoved = 0;
        std::size_t valuesRemoved = 0;

        for (const auto &entry : design().graphs())
        {
            if (activeGraphs && !activeGraphs->contains(entry.first)) continue;
            wolvrix::lib::core::Graph &graph = *entry.second;
            const auto nodeErrors = [&]() {
                if (auto *cache = getSessionValue<ingest::node::ValidationCache>("firrtl.node.validation"))
                    return ingest::node::scanAttributeErrors(graph, *cache);
                return ingest::node::scanAttributeErrors(graph);
            }();
            if (!nodeErrors.empty()) {
                for (const auto& problem : nodeErrors) this->error(graph, problem);
                result.failed = true;
                return result;
            }
            bool graphChanged = false;
            uint32_t inlineConstCounter = 0;
            auto eraseOp = [&](auto opId, auto... args) -> bool {
                if (graph.eraseOp(opId, args...))
                {
                    ++opsRemoved;
                    return true;
                }
                return false;
            };

            // Stage-07 compile-time fix: one topological ranking per graph
            // sweep turns the per-candidate cycle guard into an O(1) check
            // (see lib/transform/topo_guard.hpp); the lean DFS remains as the
            // fallback for unranked (residual comb cycle) values.
            const topo_guard::TopoValueRanks topoRanks = topo_guard::computeTopoValueRanks(graph);
            topo_guard::ConeDfsScratch dfsScratch;
            std::size_t guardDfsTrue = 0;
            std::size_t guardDfsFalse = 0;
            auto dependsTransitivelyOn = [&](const wolvrix::lib::core::Graph &graph_,
                                             wolvrix::lib::core::ValueId valueId,
                                             wolvrix::lib::core::ValueId targetId) {
                if (topoRanks.definitelyNotDependent(valueId, targetId))
                {
                    return false;
                }
                const bool dependent =
                    topo_guard::dependsTransitivelyOn(graph_, valueId, targetId, dfsScratch);
                if (dependent)
                {
                    ++guardDfsTrue;
                }
                else
                {
                    ++guardDfsFalse;
                }
                return dependent;
            };

            std::vector<wolvrix::lib::core::OperationId> ops(graph.operations().begin(),
                                                  graph.operations().end());
            for (const auto opId : ops)
            {
                ++stats_.operationsVisited;
                // Lean screening (stage-07): kind/operand/result/attr reads go
                // through the Graph id/span accessors; a fat Operation is
                // materialized only on rewrite error paths that need one for
                // diagnostics.
                const wolvrix::lib::core::OperationKind opKind = graph.opKind(opId);
                const std::span<const wolvrix::lib::core::ValueId> operands = graph.opOperands(opId);
                const std::span<const wolvrix::lib::core::ValueId> results = graph.opResults(opId);

                if (opKind == ::wolvrix::lib::dialect::grh::op::assign &&
                    operands.size() == 1 && results.size() == 1)
                {
                    using namespace wolvrix::lib::core;
                    const OperationId concat = graph.valueDef(operands[0]);
                    if (concat.valid() && ingest::node::mayInline(graph, opId, concat) &&
                        graph.opKind(concat) == ::wolvrix::lib::dialect::grh::op::concat)
                    {
                        const auto parts = graph.opOperands(concat);
                        if (!parts.empty())
                        {
                            const Value first = graph.getValue(parts[0]);
                            const Value result = graph.getValue(results[0]);
                            std::vector<int64_t> shape{static_cast<int64_t>(parts.size())};
                            shape.insert(shape.end(), first.shape().begin(), first.shape().end());
                            bool exact = result.type() == ValueType::Logic && first.type() == ValueType::Logic &&
                                result.width() == static_cast<int64_t>(first.width()) * parts.size() &&
                                result.isSigned() == first.isSigned() &&
                                result.domain() == first.domain() &&
                                std::ranges::equal(result.shape(), shape);
                            for (ValueId part : parts)
                            {
                                const Value value = graph.getValue(part);
                                exact = exact && value.type() == first.type() && value.width() == first.width() &&
                                    value.isSigned() == first.isSigned() && value.domain() == first.domain() &&
                                    std::ranges::equal(value.shape(), first.shape());
                            }
                            if (exact)
                            {
                                const std::vector<ValueId> elements(parts.rbegin(), parts.rend());
                                graph.eraseOperand(opId, 0);
                                for (ValueId element : elements) graph.addOperand(opId, element);
                                graph.setOpKind(opId, ::wolvrix::lib::dialect::grh::op::arrayCreate);
                                core::detail::inheritOrigin(graph, opId, {concat});
                                graphChanged = true;
                                continue;
                            }
                        }
                    }
                }
                if (opKind == ::wolvrix::lib::dialect::grh::op::sliceArray &&
                    operands.size() >= 2 && results.size() == 1)
                {
                    using namespace wolvrix::lib::core;
                    const OperationId base = graph.valueDef(operands[0]);
                    const OperationId index = graph.valueDef(operands[1]);
                    if (base.valid() && index.valid() && ingest::node::mayInline(graph, opId, base) &&
                        graph.opKind(base) == ::wolvrix::lib::dialect::grh::op::arrayCreate &&
                        graph.opKind(index) == ::wolvrix::lib::dialect::grh::op::constant)
                    {
                        std::optional<uint64_t> selected;
                        for (const auto &attr : graph.opAttrRange(index))
                            if (attr.key() == "constValue")
                                if (const auto text = attr.value().get<std::string>())
                                {
                                    try { selected = slang::SVInt::fromString(*text).as<uint64_t>(); }
                                    catch (const std::exception &) {}
                                }
                        const auto parts = graph.opOperands(base);
                        if (selected && *selected < parts.size())
                        {
                            const ValueId element = parts[*selected];
                            const bool whole = operands.size() == 2;
                            if (!whole || graph.sameValueType(element, results[0]))
                            {
                                std::vector<ValueId> args{element};
                                args.insert(args.end(), operands.begin() + 2, operands.end());
                                while (!graph.opOperands(opId).empty()) graph.eraseOperand(opId, 0);
                                for (ValueId arg : args) graph.addOperand(opId, arg);
                                graph.setOpKind(opId, whole ? ::wolvrix::lib::dialect::grh::op::assign : ::wolvrix::lib::dialect::grh::op::sliceArray);
                                core::detail::inheritOrigin(graph, opId, {base});
                                graphChanged = true;
                                continue;
                            }
                        }
                    }
                }

                if (opKind == ::wolvrix::lib::dialect::grh::op::assign &&
                    operands.size() == 1 && results.size() == 1)
                {
                    const wolvrix::lib::core::ValueId srcId = operands[0];
                    const wolvrix::lib::core::ValueId dstId = results[0];
                    if (!srcId.valid() || !dstId.valid())
                    {
                        continue;
                    }

                    if (isOutputPortValue(graph, dstId) && !hasOtherUsers(graph, dstId) &&
                        graph.sameValueType(srcId, dstId))
                    {
                        const wolvrix::lib::core::OperationId constOpId = graph.valueDef(srcId);
                        if (constOpId.valid())
                        {
                            if (graph.opKind(constOpId) == ::wolvrix::lib::dialect::grh::op::constant &&
                                graph.opResults(constOpId).size() == 1)
                            {
                                // Copy the literal text up front: eraseOp
                                // mutates builder storage, so the borrowed
                                // attribute span is not held across it.
                                std::string literalText;
                                bool literalFound = false;
                                for (const auto &kv : graph.opAttrRange(constOpId))
                                {
                                    if (kv.key() == "constValue")
                                    {
                                        if (const auto text = kv.value().get<std::string>())
                                        {
                                            literalText = *text;
                                            literalFound = true;
                                        }
                                        break;
                                    }
                                }
                                if (!literalFound)
                                {
                                    continue;
                                }
                                const bool reparent = isSingleUser(graph, srcId, opId) &&
                                    !graph.valueIsOutput(srcId);
                                std::vector<std::string> origins;
                                if (const auto source = core::detail::getOriginModules(graph, opId))
                                    core::detail::appendOriginModules(origins, *source);
                                if (const auto source = core::detail::getOriginModules(graph, constOpId))
                                    core::detail::appendOriginModules(origins, *source);
                                const auto nodeAttributes = ingest::node::unite(
                                    ingest::node::read(graph, constOpId),
                                    ingest::node::read(graph, opId),
                                    ingest::node::MergeReason::SameComputation);
                                const auto restoreAttributes = [&](auto target) {
                                    if (!origins.empty()) graph.setAttr(target, core::detail::kOriginModulesKey, origins);
                                    ingest::node::write(graph, target, nodeAttributes);
                                };
                                if (!eraseOp(opId))
                                {
                                    continue;
                                }
                                if (reparent)
                                {
                                    bool reparented = false;
                                    try
                                    {
                                        graph.replaceResult(constOpId, 0, dstId);
                                        reparented = true;
                                    }
                                    catch (const std::exception &)
                                    {
                                        // Fall through to clone path.
                                    }
                                    if (reparented)
                                    {
                                        restoreAttributes(constOpId);
                                        graphChanged = true;
                                        continue;
                                    }
                                }

                                const std::string opName =
                                    makeInlineConstName(graph, "op",
                                                        graph.symbolText(graph.valueSymbol(dstId)),
                                                        inlineConstCounter);
                                wolvrix::lib::core::SymbolId opSym = graph.internSymbol(opName);
                                wolvrix::lib::core::OperationId newConst =
                                    graph.createOperation(::wolvrix::lib::dialect::grh::op::constant,
                                                          opSym);
                                graph.addResult(newConst, dstId);
                                graph.setAttr(newConst, "constValue", literalText);
                                restoreAttributes(newConst);
                                graph.setOpSrcLoc(newConst,
                                                  core::detail::makeTransformSrcLoc("redundant-elim", "clone_const"));
                                graphChanged = true;
                                continue;
                            }
                        }
                    }
                }

                if (opKind == ::wolvrix::lib::dialect::grh::op::concat &&
                    operands.size() == 1 && results.size() == 1)
                {
                    const wolvrix::lib::core::ValueId operandId = operands[0];
                    const wolvrix::lib::core::ValueId resultId = results[0];
                    if (!operandId.valid() || !resultId.valid())
                    {
                        continue;
                    }
                    if (!isTemporarySymbol(graph, resultId))
                    {
                        continue;
                    }
                    if (graph.valueWidth(operandId) != graph.valueWidth(resultId) ||
                        graph.valueSigned(operandId) != graph.valueSigned(resultId))
                    {
                        continue;
                    }
                    if (!topo_guard::shapesAliasable(graph, resultId, operandId))
                    {
                        continue;
                    }
                    auto onError = [&](const std::string &msg)
                    { this->error(graph, graph.getOperation(opId), msg); };
                    replaceUsers(graph, resultId, operandId, onError);
                    if (eraseOp(opId))
                    {
                        graphChanged = true;
                    }
                    continue;
                }

                if (opKind == ::wolvrix::lib::dialect::grh::op::concat &&
                    operands.size() >= 2 && results.size() == 1)
                {
                    using namespace wolvrix::lib::core;
                    const ValueId resultId = results[0];
                    if (!resultId.valid())
                    {
                        continue;
                    }

                    std::vector<wolvrix::lib::core::ValueId> flattenedOperands;
                    flattenedOperands.reserve(operands.size());
                    bool changed = false;
                    bool failed = false;
                    int64_t flattenedWidth = 0;

                    for (const auto operandId : operands)
                    {
                        if (!operandId.valid())
                        {
                            failed = true;
                            break;
                        }
                        const wolvrix::lib::core::OperationId operandDefId = graph.valueDef(operandId);
                        if (!operandDefId.valid())
                        {
                            flattenedOperands.push_back(operandId);
                            flattenedWidth += graph.valueWidth(operandId);
                            continue;
                        }

                        if (!ingest::node::mayInline(graph, opId, operandDefId) ||
                            graph.opKind(operandDefId) != ::wolvrix::lib::dialect::grh::op::concat ||
                            !isTemporarySymbol(graph, operandId) ||
                            !isSingleUser(graph, operandId, opId))
                        {
                            flattenedOperands.push_back(operandId);
                            flattenedWidth += graph.valueWidth(operandId);
                            continue;
                        }

                        const std::span<const wolvrix::lib::core::ValueId> innerOperands =
                            graph.opOperands(operandDefId);
                        if (innerOperands.empty())
                        {
                            flattenedOperands.push_back(operandId);
                            flattenedWidth += graph.valueWidth(operandId);
                            continue;
                        }

                        int64_t innerWidth = 0;
                        bool canFlatten = true;
                        for (const auto innerOperandId : innerOperands)
                        {
                            if (!innerOperandId.valid() ||
                                dependsTransitivelyOn(graph, innerOperandId, resultId))
                            {
                                canFlatten = false;
                                break;
                            }
                            const int64_t width = graph.valueWidth(innerOperandId);
                            if (width <= 0)
                            {
                                canFlatten = false;
                                break;
                            }
                            innerWidth += width;
                        }
                        if (!canFlatten || innerWidth != graph.valueWidth(operandId))
                        {
                            flattenedOperands.push_back(operandId);
                            flattenedWidth += graph.valueWidth(operandId);
                            continue;
                        }

                        flattenedOperands.insert(flattenedOperands.end(),
                                                 innerOperands.begin(),
                                                 innerOperands.end());
                        flattenedWidth += innerWidth;
                        changed = true;
                    }

                    if (failed || flattenedWidth != graph.valueWidth(resultId))
                    {
                        continue;
                    }

                    if (graph.valueType(resultId) == ValueType::Logic &&
                        graph.valueShape(resultId).empty())
                    {
                        struct SliceRange
                        {
                            ValueId source;
                            int64_t low;
                            int64_t high;
                        };
                        const auto sliceRange = [&](ValueId value) -> std::optional<SliceRange>
                        {
                            const OperationId def = graph.valueDef(value);
                            if (!def.valid() ||
                                graph.opKind(def) != ::wolvrix::lib::dialect::grh::op::sliceStatic ||
                                !ingest::node::mayInline(graph, opId, def) ||
                                graph.valueType(value) != ValueType::Logic ||
                                !graph.valueShape(value).empty())
                            {
                                return std::nullopt;
                            }
                            const auto args = graph.opOperands(def);
                            const auto sliceResults = graph.opResults(def);
                            if (args.size() != 1 || !args[0].valid() ||
                                sliceResults.size() != 1 || sliceResults[0] != value)
                            {
                                return std::nullopt;
                            }
                            const ValueId source = args[0];
                            const auto low = getIntAttr(graph, def, "sliceStart");
                            const auto high = getIntAttr(graph, def, "sliceEnd");
                            if (!low || !high || *low < 0 || *high < *low ||
                                *high >= graph.valueWidth(source) ||
                                *high - *low + 1 != graph.valueWidth(value) ||
                                graph.valueType(source) != ValueType::Logic ||
                                graph.valueDomain(value) != graph.valueDomain(source) ||
                                !graph.valueShape(source).empty())
                            {
                                return std::nullopt;
                            }
                            return SliceRange{source, *low, *high};
                        };

                        std::size_t kept = 0;
                        for (std::size_t first = 0; first < flattenedOperands.size();)
                        {
                            auto range = sliceRange(flattenedOperands[first]);
                            std::size_t end = first + 1;
                            if (range)
                            {
                                while (end < flattenedOperands.size())
                                {
                                    const auto next = sliceRange(flattenedOperands[end]);
                                    // Concat operands run from the most significant bits to the least.
                                    if (!next || next->source != range->source ||
                                        next->high + 1 != range->low)
                                    {
                                        break;
                                    }
                                    range->low = next->low;
                                    ++end;
                                }
                            }
                            if (end == first + 1 || range->source == resultId ||
                                dependsTransitivelyOn(graph, range->source, resultId))
                            {
                                for (; first < end; ++first)
                                {
                                    flattenedOperands[kept++] = flattenedOperands[first];
                                }
                                continue;
                            }

                            ValueId merged = range->source;
                            if (range->low != 0 || range->high + 1 != graph.valueWidth(range->source))
                            {
                                const auto domain = graph.valueDomain(range->source);
                                const auto width = static_cast<int32_t>(range->high - range->low + 1);
                                merged = graph.createValue(width, false, ValueType::Logic, {}, domain);
                                const OperationId slice =
                                    graph.createOperation(::wolvrix::lib::dialect::grh::op::sliceStatic);
                                graph.addOperand(slice, range->source);
                                graph.addResult(slice, merged);
                                graph.setAttr(slice, "sliceStart", range->low);
                                graph.setAttr(slice, "sliceEnd", range->high);
                                const auto loc = core::detail::makeTransformSrcLoc("redundant-elim", "concat_slices");
                                graph.setOpSrcLoc(slice, loc);
                                graph.setValueSrcLoc(merged, loc);
                                core::detail::inheritOrigin(graph, slice, {opId});
                                ingest::node::copyMembers(graph, opId, slice);
                            }
                            flattenedOperands[kept++] = merged;
                            changed = true;
                            first = end;
                        }
                        flattenedOperands.resize(kept);
                    }

                    if (!changed)
                    {
                        continue;
                    }

                    try
                    {
                        for (std::size_t i = 0; i < flattenedOperands.size(); ++i)
                        {
                            if (graph.opOperands(opId).size() > i)
                            {
                                graph.replaceOperand(opId, i, flattenedOperands[i]);
                            }
                            else
                            {
                                graph.addOperand(opId, flattenedOperands[i]);
                            }
                        }
                        while (graph.opOperands(opId).size() > flattenedOperands.size())
                        {
                            graph.eraseOperand(opId, graph.opOperands(opId).size() - 1);
                        }
                        graphChanged = true;
                    }
                    catch (const std::exception &ex)
                    {
                        this->error(graph, graph.getOperation(opId),
                                    std::string("Failed to simplify concat operands: ") + ex.what());
                    }
                    continue;
                }

                if (opKind == ::wolvrix::lib::dialect::grh::op::sliceStatic &&
                    operands.size() == 1 && results.size() == 1)
                {
                    const wolvrix::lib::core::ValueId baseId = operands[0];
                    const wolvrix::lib::core::ValueId resultId = results[0];
                    if (!baseId.valid() || !resultId.valid())
                    {
                        continue;
                    }
                    const auto sliceStart = getIntAttr(graph, opId, "sliceStart");
                    const auto sliceEnd = getIntAttr(graph, opId, "sliceEnd");
                    if (!sliceStart || !sliceEnd || *sliceStart < 0 || *sliceEnd < *sliceStart)
                    {
                        continue;
                    }

                    const bool isIdentitySlice =
                        *sliceStart == 0 &&
                        *sliceEnd + 1 == graph.valueWidth(baseId) &&
                        graph.valueWidth(baseId) == graph.valueWidth(resultId) &&
                        graph.valueSigned(baseId) == graph.valueSigned(resultId);
                    if (isIdentitySlice &&
                        !dependsTransitivelyOn(graph, baseId, resultId) &&
                        topo_guard::shapesAliasable(graph, resultId, baseId) &&
                        (isTemporarySymbol(graph, resultId) || isOutputPortValue(graph, resultId)))
                    {
                        auto onError = [&](const std::string &msg)
                        { this->error(graph, graph.getOperation(opId), msg); };
                        replaceUsers(graph, resultId, baseId, onError);
                        if (eraseOp(opId))
                        {
                            graphChanged = true;
                        }
                        continue;
                    }

                    const wolvrix::lib::core::OperationId baseDefId = graph.valueDef(baseId);
                    if (!baseDefId.valid() || !ingest::node::mayInline(graph, opId, baseDefId))
                    {
                        continue;
                    }
                    const wolvrix::lib::core::OperationKind baseDefKind = graph.opKind(baseDefId);
                    if (baseDefKind == ::wolvrix::lib::dialect::grh::op::sliceStatic &&
                        graph.opOperands(baseDefId).size() == 1)
                    {
                        const auto innerStart = getIntAttr(graph, baseDefId, "sliceStart");
                        const auto innerEnd = getIntAttr(graph, baseDefId, "sliceEnd");
                        if (innerStart && innerEnd && *innerStart >= 0 && *innerEnd >= *innerStart)
                        {
                            const int64_t combinedStart = *innerStart + *sliceStart;
                            const int64_t combinedEnd = *innerStart + *sliceEnd;
                            if (combinedEnd <= *innerEnd)
                            {
                                const wolvrix::lib::core::ValueId innerBaseId =
                                    graph.opOperands(baseDefId)[0];
                                if (innerBaseId.valid() &&
                                    !dependsTransitivelyOn(graph, innerBaseId, resultId))
                                {
                                    try
                                    {
                                        graph.replaceOperand(opId, 0, innerBaseId);
                                        graph.setAttr(opId, "sliceStart", combinedStart);
                                        graph.setAttr(opId, "sliceEnd", combinedEnd);
                                        graphChanged = true;
                                        continue;
                                    }
                                    catch (const std::exception &ex)
                                    {
                                        this->error(graph, graph.getOperation(opId),
                                                    std::string("Failed to combine nested slice: ") + ex.what());
                                    }
                                }
                            }
                        }
                    }
                    if (baseDefKind != ::wolvrix::lib::dialect::grh::op::concat)
                    {
                        continue;
                    }
                    const std::span<const wolvrix::lib::core::ValueId> concatOperands =
                        graph.opOperands(baseDefId);
                    if (concatOperands.empty())
                    {
                        continue;
                    }

                    int64_t totalWidth = 0;
                    std::vector<int64_t> operandWidths;
                    operandWidths.reserve(concatOperands.size());
                    bool widthsOk = true;
                    for (const auto operandId : concatOperands)
                    {
                        if (!operandId.valid())
                        {
                            widthsOk = false;
                            break;
                        }
                        const int64_t width = graph.valueWidth(operandId);
                        if (width <= 0)
                        {
                            widthsOk = false;
                            break;
                        }
                        operandWidths.push_back(width);
                        totalWidth += width;
                    }
                    if (!widthsOk || totalWidth <= 0 || totalWidth != graph.valueWidth(baseId) || *sliceEnd >= totalWidth)
                    {
                        continue;
                    }

                    int64_t cursor = totalWidth;
                    for (std::size_t i = 0; i < concatOperands.size(); ++i)
                    {
                        const int64_t width = operandWidths[i];
                        const int64_t operandHigh = cursor - 1;
                        const int64_t operandLow = cursor - width;
                        cursor = operandLow;
                        if (*sliceStart < operandLow || *sliceEnd > operandHigh)
                        {
                            continue;
                        }

                        const wolvrix::lib::core::ValueId selectedOperandId = concatOperands[i];
                        if (!selectedOperandId.valid() ||
                            dependsTransitivelyOn(graph, selectedOperandId, resultId))
                        {
                            break;
                        }
                        const int64_t newLow = *sliceStart - operandLow;
                        const int64_t newHigh = *sliceEnd - operandLow;
                        const bool selectsWholeOperand =
                            newLow == 0 &&
                            newHigh + 1 == graph.valueWidth(selectedOperandId) &&
                            graph.valueWidth(selectedOperandId) == graph.valueWidth(resultId) &&
                            graph.valueSigned(selectedOperandId) == graph.valueSigned(resultId);

                        if (selectsWholeOperand &&
                            topo_guard::shapesAliasable(graph, resultId, selectedOperandId) &&
                            (isTemporarySymbol(graph, resultId) || isOutputPortValue(graph, resultId)))
                        {
                            auto onError = [&](const std::string &msg)
                            { this->error(graph, graph.getOperation(opId), msg); };
                            replaceUsers(graph, resultId, selectedOperandId, onError);
                            if (eraseOp(opId))
                            {
                                graphChanged = true;
                            }
                            break;
                        }

                        try
                        {
                            bool changed = false;
                            if (selectedOperandId != baseId)
                            {
                                graph.replaceOperand(opId, 0, selectedOperandId);
                                changed = true;
                            }
                            if (newLow != *sliceStart)
                            {
                                graph.setAttr(opId, "sliceStart", newLow);
                                changed = true;
                            }
                            if (newHigh != *sliceEnd)
                            {
                                graph.setAttr(opId, "sliceEnd", newHigh);
                                changed = true;
                            }
                            if (changed)
                            {
                                graphChanged = true;
                            }
                        }
                        catch (const std::exception &ex)
                        {
                            this->error(graph, graph.getOperation(opId),
                                        std::string("Failed to retarget slice through concat: ") + ex.what());
                        }
                        break;
                    }
                    continue;
                }

                if (opKind == ::wolvrix::lib::dialect::grh::op::logicOr &&
                    operands.size() >= 2 && results.size() == 1)
                {
                    const wolvrix::lib::core::ValueId resultId = results[0];
                    if (!resultId.valid())
                    {
                        continue;
                    }
                    if (graph.valueWidth(resultId) != 1)
                    {
                        continue;
                    }
                    bool alwaysTrue = false;
                    for (std::size_t i = 0; i < operands.size() && !alwaysTrue; ++i)
                    {
                        const wolvrix::lib::core::ValueId lhs = operands[i];
                        if (!lhs.valid())
                        {
                            continue;
                        }
                        for (std::size_t j = i + 1; j < operands.size(); ++j)
                        {
                            const wolvrix::lib::core::ValueId rhs = operands[j];
                            if (!rhs.valid())
                            {
                                continue;
                            }
                            if (isLogicNotOf(graph, opId, lhs, rhs) ||
                                isLogicNotOf(graph, opId, rhs, lhs))
                            {
                                alwaysTrue = true;
                                break;
                            }
                        }
                    }
                    if (alwaysTrue &&
                        (isTemporarySymbol(graph, resultId) || isOutputPortValue(graph, resultId)))
                    {
                        auto onError = [&](const std::string &msg)
                        { this->error(graph, graph.getOperation(opId), msg); };
                        wolvrix::lib::core::ValueId constOne =
                            createInlineConst(graph, graph.symbolText(graph.valueSymbol(resultId)),
                                              1, graph.valueSigned(resultId), "1'b1",
                                              inlineConstCounter, graph.valueDomain(resultId));
                        replaceUsers(graph, resultId, constOne, onError);
                        eraseOp(opId);
                        graphChanged = true;
                        continue;
                    }
                }

                if (opKind == ::wolvrix::lib::dialect::grh::op::assign &&
                    operands.size() == 1 && results.size() == 1)
                {
                    const wolvrix::lib::core::ValueId srcId = operands[0];
                    const wolvrix::lib::core::ValueId dstId = results[0];
                    if (!srcId.valid() || !dstId.valid())
                    {
                        continue;
                    }
                    if (isOutputPortValue(graph, dstId) && !hasOtherUsers(graph, dstId))
                    {
                        if (graph.valueIsInput(srcId) || graph.valueIsOutput(srcId) ||
                            graph.valueIsInout(srcId))
                        {
                            continue;
                        }
                        const wolvrix::lib::core::OperationId dstDefId = graph.valueDef(dstId);
                        if (!dstDefId.valid() || dstDefId != opId)
                        {
                            continue;
                        }
                        if (!isSingleUser(graph, srcId, opId))
                        {
                            continue;
                        }
                        if (!graph.sameValueType(srcId, dstId))
                        {
                            continue;
                        }
                        // The assign may be an aggregate pack/unpack rather than
                        // a pure rename: a mismatched shape would backfill the
                        // aggregate shape onto the (flat) output port value via
                        // replaceResult, corrupting the port's declared type.
                        const std::span<const int64_t> srcShape = graph.valueShape(srcId);
                        const std::span<const int64_t> dstShape = graph.valueShape(dstId);
                        if (!std::equal(srcShape.begin(), srcShape.end(),
                                        dstShape.begin(), dstShape.end()))
                        {
                            continue;
                        }
                        const wolvrix::lib::core::OperationId defOpId = graph.valueDef(srcId);
                        if (!defOpId.valid() || defOpId == opId)
                        {
                            continue;
                        }
                        const std::span<const wolvrix::lib::core::ValueId> defResults =
                            graph.opResults(defOpId);
                        if (defResults.empty())
                        {
                            continue;
                        }
                        std::size_t defIndex = defResults.size();
                        for (std::size_t i = 0; i < defResults.size(); ++i)
                        {
                            if (defResults[i] == srcId)
                            {
                                defIndex = i;
                                break;
                            }
                        }
                        if (defIndex >= defResults.size())
                        {
                            continue;
                        }
                        if (!eraseOp(opId))
                        {
                            continue;
                        }
                        try
                        {
                            graph.replaceResult(defOpId, defIndex, dstId);
                            graphChanged = true;
                        }
                        catch (const std::exception &ex)
                        {
                            this->error(graph, graph.getOperation(defOpId),
                                        std::string("Failed to inline output assign: ") +
                                            ex.what());
                        }
                        continue;
                    }
                    if (graph.valueIsInput(dstId) || graph.valueIsOutput(dstId) ||
                        graph.valueIsInout(dstId))
                    {
                        continue;
                    }
                    if (!isTemporarySymbol(graph, srcId))
                    {
                        continue;
                    }
                    if (!isSingleUser(graph, srcId, opId))
                    {
                        continue;
                    }
                    if (!graph.sameValueType(srcId, dstId))
                    {
                        continue;
                    }
                    // Same guard as the output-port branch above: a
                    // shape-mismatched assign is an aggregate pack/unpack, and
                    // inlining it backfills the aggregate shape onto a value
                    // that was declared flat.
                    const std::span<const int64_t> srcShape = graph.valueShape(srcId);
                    const std::span<const int64_t> dstShape = graph.valueShape(dstId);
                    if (!std::equal(srcShape.begin(), srcShape.end(),
                                    dstShape.begin(), dstShape.end()))
                    {
                        continue;
                    }
                    const wolvrix::lib::core::OperationId defOpId = graph.valueDef(srcId);
                    if (!defOpId.valid() || defOpId == opId)
                    {
                        continue;
                    }
                    const std::span<const wolvrix::lib::core::ValueId> defResults =
                        graph.opResults(defOpId);
                    if (defResults.empty())
                    {
                        continue;
                    }
                    std::size_t defIndex = defResults.size();
                    for (std::size_t i = 0; i < defResults.size(); ++i)
                    {
                        if (defResults[i] == srcId)
                        {
                            defIndex = i;
                            break;
                        }
                    }
                    if (defIndex >= defResults.size())
                    {
                        continue;
                    }
                    if (!eraseOp(opId, std::array<wolvrix::lib::core::ValueId, 1>{dstId}))
                    {
                        continue;
                    }
                    try
                    {
                        graph.replaceResult(defOpId, defIndex, dstId);
                        graphChanged = true;
                    }
                    catch (const std::exception &ex)
                    {
                        this->error(graph, graph.getOperation(defOpId),
                                    std::string("Failed to inline assign: ") + ex.what());
                    }
                    continue;
                }

                if (opKind == ::wolvrix::lib::dialect::grh::op::bitNot &&
                    operands.size() == 1 && results.size() == 1)
                {
                    const wolvrix::lib::core::ValueId operandId = operands[0];
                    const wolvrix::lib::core::ValueId resultId = results[0];
                    if (!operandId.valid() || !resultId.valid())
                    {
                        continue;
                    }
                    if (!isTemporarySymbol(graph, operandId))
                    {
                        continue;
                    }
                    if (!isSingleUser(graph, operandId, opId))
                    {
                        continue;
                    }
                    const wolvrix::lib::core::OperationId defOpId = graph.valueDef(operandId);
                    if (!defOpId.valid() || !ingest::node::mayInline(graph, opId, defOpId))
                    {
                        continue;
                    }
                    if (graph.opKind(defOpId) != ::wolvrix::lib::dialect::grh::op::bitXor)
                    {
                        continue;
                    }
                    const std::span<const wolvrix::lib::core::ValueId> defResults =
                        graph.opResults(defOpId);
                    if (defResults.empty())
                    {
                        continue;
                    }
                    std::size_t defIndex = defResults.size();
                    for (std::size_t i = 0; i < defResults.size(); ++i)
                    {
                        if (defResults[i] == operandId)
                        {
                            defIndex = i;
                            break;
                        }
                    }
                    if (defIndex >= defResults.size())
                    {
                        continue;
                    }
                    const auto nodeAttributes = ingest::node::read(graph, opId);
                    if (!eraseOp(opId, std::array<wolvrix::lib::core::ValueId, 1>{resultId}))
                    {
                        continue;
                    }
                    graph.setOpKind(defOpId, ::wolvrix::lib::dialect::grh::op::bitXnor);
                    if (!nodeAttributes.members.empty() || !nodeAttributes.roots.empty() || !nodeAttributes.origins.empty()) {
                        const std::array<int64_t, 1> mapping{static_cast<int64_t>(defIndex)};
                        ingest::node::write(graph, defOpId,
                            ingest::node::unite(ingest::node::read(graph, defOpId),
                                ingest::node::remapResults(nodeAttributes, mapping), ingest::node::MergeReason::ExecutionLeaf));
                    }
                    try
                    {
                        graph.replaceResult(defOpId, defIndex, resultId);
                        graphChanged = true;
                    }
                    catch (const std::exception &ex)
                    {
                        this->error(graph, graph.getOperation(defOpId),
                                    std::string("Failed to fold NOT/XOR: ") + ex.what());
                    }
                    continue;
                }
            }

            struct CseEntry
            {
                wolvrix::lib::core::OperationId op;
                wolvrix::lib::core::ValueId value;
                uint64_t revision = 0;
            };

            std::unordered_map<OpSignature, CseEntry, OpSignatureHash> seen;
            std::deque<wolvrix::lib::core::OperationId> cseOps;
            enum : uint8_t { Idle, Queued, Erased };
            std::vector<uint8_t> queued;
            std::vector<uint64_t> revisions;
            auto enqueue = [&](wolvrix::lib::core::OperationId opId) {
                if (opId.index >= queued.size())
                {
                    queued.resize(static_cast<std::size_t>(opId.index) + 1, Idle);
                    revisions.resize(queued.size(), 0);
                }
                if (queued[opId.index] == Idle && isCseCandidate(graph, opId))
                {
                    queued[opId.index] = Queued;
                    cseOps.push_back(opId);
                }
            };
            for (const auto opId : graph.operations())
            {
                enqueue(opId);
            }
            while (!cseOps.empty())
            {
                const auto opId = cseOps.front();
                cseOps.pop_front();
                if (queued[opId.index] == Erased)
                {
                    continue;
                }
                queued[opId.index] = Idle;
                // Lean screening (stage-07): candidate checks read id/span
                // accessors only; grh.constant never enters CSE (see
                // isCseCandidate), so no mega constValue literal is copied
                // into a signature.
                if (!isCseCandidate(graph, opId))
                {
                    continue;
                }
                const wolvrix::lib::core::ValueId resultId = graph.opResults(opId)[0];
                if (graph.valueType(resultId) != wolvrix::lib::core::ValueType::Logic)
                {
                    continue;
                }
                std::optional<OpSignature> sig = makeSignature(graph, opId);
                if (!sig)
                {
                    continue;
                }
                auto [it, inserted] = seen.emplace(std::move(*sig), CseEntry{opId, resultId, revisions[opId.index]});
                if (inserted)
                {
                    continue;
                }
                // Only operand rewrites occur during CSE. Stamp their users so
                // stale entries are rejected without rebuilding the signature
                // of the representative on every collision.
                if (queued[it->second.op.index] == Erased || revisions[it->second.op.index] != it->second.revision)
                {
                    it->second = CseEntry{opId, resultId, revisions[opId.index]};
                    continue;
                }
                const wolvrix::lib::core::ValueId canonicalValue = it->second.value;
                if (canonicalValue == resultId)
                {
                    continue;
                }
                // A flat value may also be used as an array index. Merging it
                // with a shaped result would backfill shape onto every user of
                // the representative, changing those index operands' types.
                const auto resultShape = graph.valueShape(resultId);
                const auto canonicalShape = graph.valueShape(canonicalValue);
                if (!std::equal(resultShape.begin(), resultShape.end(),
                                canonicalShape.begin(), canonicalShape.end()))
                {
                    continue;
                }
                auto onError = [&](const std::string &msg)
                { this->error(graph, graph.getOperation(opId), msg); };
                for (const auto &use : graph.valueUsers(resultId))
                {
                    enqueue(use.operation);
                    // `enqueue` grows both state arrays for operation IDs
                    // discovered through a user edge.  A user need not be a
                    // CSE candidate (and can therefore have been absent from
                    // the initial queue), so the revision stamp must be
                    // written only after that growth has happened.
                    ++revisions[use.operation.index];
                }
                ingest::node::mergeCseOperations(graph, it->second.op, opId);
                replaceUsers(graph, resultId, canonicalValue, onError);
                // Union the erased op's originModules into the canonical op
                // (signature ignores this attr; merge semantics = union).
                if (const auto erasedOrigins = core::detail::getOriginModules(graph, opId))
                {
                    core::detail::mergeOriginModules(graph, it->second.op, *erasedOrigins);
                }
                if (eraseOp(opId))
                {
                    queued[opId.index] = Erased;
                    graphChanged = true;
                }
            }

            // Renaming a frozen graph's first constant output thaws it and
            // releases the view that owns this port span.
            const auto outputPortSpan = graph.outputPorts();
            const std::vector<wolvrix::lib::core::Port> outputPorts(
                outputPortSpan.begin(), outputPortSpan.end());
            for (const auto &port : outputPorts)
            {
                if (port.name.empty() || !port.value.valid())
                {
                    continue;
                }
                if (graph.symbolText(graph.valueSymbol(port.value)) == port.name)
                {
                    continue;
                }
                const wolvrix::lib::core::OperationId def = graph.valueDef(port.value);
                if (!def.valid())
                {
                    continue;
                }
                if (graph.opKind(def) != ::wolvrix::lib::dialect::grh::op::constant)
                {
                    continue;
                }
                wolvrix::lib::core::ValueId existing = graph.findValue(port.name);
                if (existing.valid() && existing != port.value)
                {
                    if (graph.valueIsInput(existing) || graph.valueIsOutput(existing) ||
                        graph.valueIsInout(existing) || graph.valueDef(existing).valid() ||
                        !graph.valueUsers(existing).empty())
                    {
                        continue;
                    }
                    graph.eraseValue(existing);
                    ++valuesRemoved;
                }
                if (graph.findOperation(port.name).valid())
                {
                    continue;
                }
                wolvrix::lib::core::SymbolId portSym = graph.lookupSymbol(port.name);
                if (!portSym.valid())
                {
                    portSym = graph.internSymbol(port.name);
                }
                if (!portSym.valid())
                {
                    continue;
                }
                graph.setValueSymbol(port.value, portSym);
                graphChanged = true;
            }

            anyChanged = anyChanged || graphChanged;
            if (graphChanged)
            {
                ++changedGraphs;
                changedGraphNames.insert(entry.first);
            }
            if (std::getenv("WOLVRIX_SIMPLIFY_PHASE_TIMING") != nullptr)
            {
                std::fprintf(stderr,
                             "[re-guard] graph=%s values=%zu unranked=%zu fastSafe=%zu "
                             "fallbackUnranked=%zu fallbackOrdered=%zu dfsTrue=%zu dfsFalse=%zu "
                             "dfsNodes=%llu\n",
                             std::string(graph.symbol()).c_str(),
                             topoRanks.totalValues,
                             topoRanks.unrankedValues,
                             topoRanks.fastSafe,
                             topoRanks.fallbackUnranked,
                             topoRanks.fallbackOrdered,
                             guardDfsTrue,
                             guardDfsFalse,
                             static_cast<unsigned long long>(dfsScratch.nodesExpanded));
            }
        }

        result.changed = anyChanged;
        result.failed = false;
        if (dirty) {
            for (const auto& graph : changedGraphNames) {
                dirty->enqueue("const-fold", graph);
                dirty->enqueue("redundant-elim", graph);
                dirty->enqueue("dead-code-elim", graph);
            }
        }
        stats_.graphs = graphCount;
        stats_.changedGraphs = changedGraphs;
        stats_.opsRemoved = opsRemoved;
        stats_.valuesRemoved = valuesRemoved;
        std::string message = "graphs=" + std::to_string(graphCount);
        message.append(", changedGraphs=");
        message.append(std::to_string(changedGraphs));
        message.append(result.changed ? ", changed=true" : ", changed=false");
        message.append(", opsRemoved=");
        message.append(std::to_string(opsRemoved));
        message.append(", valuesRemoved=");
        message.append(std::to_string(valuesRemoved));
        logDebug(std::move(message));
        if (std::getenv("WOLVRIX_SIMPLIFY_PHASE_TIMING") != nullptr)
        {
            std::fprintf(stderr, "[simplify-phase] pass=redundant-elim %lldms\n",
                         static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                    std::chrono::steady_clock::now() - timingStart)
                                                    .count()));
        }
        return result;
    }

} // namespace wolvrix::lib::transform
