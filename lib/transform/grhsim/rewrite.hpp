#ifndef WOLVRIX_TRANSFORM_GRHSIM_REWRITE_HPP
#define WOLVRIX_TRANSFORM_GRHSIM_REWRITE_HPP

#include "transform/grhsim/ops.hpp"
#include "core/transform.hpp"
#include "ingest/node_attributes.hpp"
#include "slang/numeric/SVInt.h"

#include <algorithm>
#include <array>
#include <iomanip>
#include <limits>
#include <set>
#include <sstream>

namespace wolvrix::lib::transform::grhsim::detail {
using namespace grh;
using Owner = std::vector<std::string>;

// Per-round counters used to explain convergence cost without changing the
// rewrite contract.  The counters are deliberately kept on the transient
// Scope rather than in Graph metadata, so profiling never affects identity or
// serialized output.
struct SimplifyMetrics {
    std::size_t foldVisits = 0;
    std::size_t foldChanges = 0;
    std::size_t constantLookups = 0;
    std::size_t canonicalizeVisits = 0;
    std::size_t canonicalizeChanges = 0;
    std::size_t muxVisits = 0;
    std::size_t muxChains = 0;
    std::size_t muxChanges = 0;
    std::size_t cseKeys = 0;
    std::size_t cseMerges = 0;
    std::size_t nodeMerges = 0;
    std::size_t aliases = 0;
    std::size_t dceVisited = 0;
    std::size_t dceEnqueued = 0;
    std::size_t dceErased = 0;
    std::size_t topoVisited = 0;
    std::size_t topoEnqueued = 0;
    std::size_t topoRebuilds = 0;
    std::size_t ownersVisited = 0;
    std::size_t ownersSkipped = 0;
    std::size_t cseKeyInterns = 0;
    std::size_t cseKeyBytes = 0;

    void reset() noexcept { *this = {}; }
};

inline bool supports(std::string_view dialect) {
    return dialect == "grh" || dialect == "grhsim" || dialect == "grhsim.cpu";
}

inline Graph& selectGraph(Design& design, std::string_view top) {
    if (top.empty()) {
        if (design.topGraphs().size() != 1) throw std::invalid_argument("Select exactly one top graph with -top");
        top = design.topGraphs()[0];
    }
    auto* graph = design.findGraph(top);
    if (!graph) throw std::invalid_argument("Top graph does not exist: " + std::string(top));
    if (!graph->metadata(kStage)) throw std::invalid_argument("Run grh-to-grhsim before simulation optimizations");
    // All callers immediately run GrhVerifyPass, which includes verifyGraph
    // and every descriptor. Do not repeat those full-graph traversals here.
    return *graph;
}

inline Owner owner(const Graph& graph, OperationId op) {
    return attribute<Owner>(graph, op, kPartition).value_or(Owner{});
}

// Valid only until graph mutation. Never persist this view in a session slot.
inline StringListView ownerView(const Graph& graph, OperationId op) {
    for (const auto entry : graph.opAttrRange(op)) if (entry.key() == kPartition) {
        if (const auto path = entry.value().get<Owner>()) return *path;
        throw std::invalid_argument("Wrong attribute type: " + std::string(kPartition));
    }
    return {};
}

template <typename Left, typename Right>
inline bool sameOwner(const Left& left, const Right& right) {
    if (left.size() != right.size()) return false;
    for (std::size_t i = 0; i < left.size(); ++i) if (left[i] != right[i]) return false;
    return true;
}

template <typename Left, typename Right>
inline bool ownerLess(const Left& left, const Right& right) {
    const auto common = std::min(left.size(), right.size());
    for (std::size_t i = 0; i < common; ++i) {
        if (left[i] != right[i]) return left[i] < right[i];
    }
    return left.size() < right.size();
}

struct OwnerLess {
    using is_transparent = void;
    template <typename Left, typename Right>
    bool operator()(const Left& left, const Right& right) const { return ownerLess(left, right); }
};

inline Owner copyOwner(StringListView path) {
    Owner result;
    result.reserve(path.size());
    for (const auto component : path) result.emplace_back(component);
    return result;
}

inline bool twoState(const LogicalType& type) {
    return type.kind == ValueType::Logic && type.domain == LogicDomain::TwoState;
}

inline std::optional<slang::SVInt> constantBits(const Graph& graph, ValueId value) {
    const auto op = graph.valueDef(value);
    if (!op || graph.opKind(op) != OperationKind::kConstant || graph.valueType(value) != ValueType::Logic) return {};
    const auto literal = attribute<std::string>(graph, op, "constValue");
    if (!literal) return {};
    try {
        auto bits = slang::SVInt::fromString(*literal);
        bits.setSigned(graph.valueSigned(value));
        bits = bits.resize(graph.valueWidth(value));
        if (graph.valueDomain(value) == LogicDomain::TwoState) bits.flattenUnknowns();
        return bits;
    } catch (const std::exception&) { return {}; }
}

inline bool isZero(const slang::SVInt& bits) { return !bits.hasUnknown() && bits == 0; }
inline bool isOnes(const slang::SVInt& bits) { return !bits.hasUnknown() && (~bits) == 0; }

inline void recordOperationRewrite(Graph& graph, OperationId op, std::string_view reason,
                                   ValueId result = {}) {
    auto* observer = graph.semanticExchangeObserver();
    if (!observer || observer->diagnosticOperationRemovalOnly()) return;
    for (const auto owner : graph.opSemanticIds(op)) {
        observer->decision(owner, "replace", reason, {}, {}, {}, {result.index, op.index, 0});
        observer->touch(owner, false);
    }
    for (const auto value : graph.opResults(op)) observer->valueDependenciesChanged(value);
}

// Record a surviving operand at its actual successor slot before the caller
// erases the other operands and shifts the surviving use.
inline void recordOperandSelection(Graph& graph, OperationId op, std::size_t kept,
                                   std::string_view reason) {
    auto* observer = graph.semanticExchangeObserver();
    if (!observer || observer->diagnosticOperationRemovalOnly()) return;
    constexpr auto noSlot = std::numeric_limits<uint32_t>::max();
    const auto operands = graph.opOperands(op);
    for (uint32_t slot = 0; slot < operands.size(); ++slot) {
        if (slot != kept) observer->operandRewritten(op, slot, operands[slot], noSlot, {}, reason);
        else if (slot != 0) observer->operandRewritten(op, slot, operands[slot], 0, operands[slot], reason);
    }
}

// The caller's replacement preserves slot indices and changes the suffix
// length. Callers that deliberately transport a use use the selection hook.
inline void recordOperandReplacement(Graph& graph, OperationId op, std::span<const ValueId> replacement,
                                     std::string_view reason) {
    auto* observer = graph.semanticExchangeObserver();
    if (!observer || observer->diagnosticOperationRemovalOnly()) return;
    constexpr auto noSlot = std::numeric_limits<uint32_t>::max();
    const auto original = graph.opOperands(op);
    for (uint32_t slot = 0; slot < std::max(original.size(), replacement.size()); ++slot) {
        const ValueId before = slot < original.size() ? original[slot] : ValueId{};
        const ValueId after = slot < replacement.size() ? replacement[slot] : ValueId{};
        if (before != after)
            observer->operandRewritten(op, before ? slot : noSlot, before, after ? slot : noSlot, after, reason);
    }
}

inline void replaceOperands(Graph& graph, OperationId op, std::span<const ValueId> operands) {
    // The input may alias this operation's own operand storage. Snapshot it
    // before editing, and leave unchanged uses in place (notably clock/enable
    // values whose fanout can span the complete expanded graph).
    const std::vector<ValueId> replacement(operands.begin(), operands.end());
    while (graph.opOperands(op).size() > replacement.size())
        graph.eraseOperand(op, graph.opOperands(op).size() - 1);
    const auto common = graph.opOperands(op).size();
    for (std::size_t i = 0; i < common; ++i)
        graph.replaceOperand(op, i, replacement[i]);
    for (std::size_t i = common; i < replacement.size(); ++i)
        graph.addOperand(op, replacement[i]);
}

inline void rewrite(Graph& graph, OperationId op, OperationKind kind, std::span<const ValueId> operands) {
    std::vector<std::string> erase;
    for (const auto attr : graph.opAttrRange(op))
        if (attr.key() != kPartition && attr.key() != kOriginModulesKey && attr.key() != "grhsim.nodeClone" && !ingest::node::isAttribute(attr.key()))
            erase.emplace_back(attr.key());
    for (const auto& key : erase) graph.eraseAttr(op, key);
    replaceOperands(graph, op, operands);
    graph.setOpKind(op, kind);
}

inline void mergeOrigins(Graph& graph, OperationId target, std::initializer_list<OperationId> sources) {
    for (const auto source : sources)
        if (source) {
            if (const auto origins = getOriginModules(graph, source)) mergeOriginModules(graph, target, *origins);
            // Source-level SemanticTree identities are independent of the
            // legacy FIRRTL node attributes above.  Rewrites that fold or
            // share an operation must carry both identities to the surviving
            // operation and its corresponding result values.  Keep result
            // positions aligned; all current GrhSIM rewrites are
            // single-result or preserve their result arity.
            if (target) {
                graph.mergeOpSemanticIds(target, source);
                const auto targetResults = graph.opResults(target);
                const auto sourceResults = graph.opResults(source);
                const auto count = std::min(targetResults.size(), sourceResults.size());
                for (std::size_t i = 0; i < count; ++i)
                    graph.mergeValueSemanticIds(targetResults[i], sourceResults[i]);
            }
            if (source != target && ingest::node::annotated(graph, source)) {
                auto hints = ingest::node::read(graph, source); hints.roots.clear();
                ingest::node::write(graph, target, ingest::node::unite(ingest::node::read(graph, target),
                    hints, ingest::node::MergeReason::SameComputation));
            }
        }
}

inline ValueId makeOperation(Graph& graph, OperationId source, OperationKind kind,
                             const LogicalType& type, std::span<const ValueId> operands,
                             std::string_view transformName = "grh-transform") {
    const auto op = graph.createOperation(kind);
    const auto result = graph.createValue(type);
    for (const auto input : operands) graph.addOperand(op, input);
    graph.addResult(op, result);
    if (const auto partition = attribute<Owner>(graph, source, kPartition)) graph.setAttr(op, kPartition, *partition);
    inheritOrigin(graph, op, {source});
    graph.mergeOpSemanticIds(op, source);
    if (const auto sourceResults = graph.opResults(source); !sourceResults.empty())
        graph.mergeValueSemanticIds(result, sourceResults.front());
    ingest::node::copyMembers(graph, source, op);
    graph.setOpSrcLoc(op, makeTransformSrcLoc(transformName));
    return result;
}

inline ValueId lowBits(Graph& graph, OperationId source, ValueId input, int32_t width,
                       std::string_view transformName = "grh-transform") {
    if (graph.valueWidth(input) <= width) return input;
    auto type = graph.valueLogicalType(input);
    if (type.kind != ValueType::Logic || !type.shape.empty()) throw std::invalid_argument("Cannot prefix-narrow an aggregate");
    type.width = width;
    const auto value = makeOperation(graph, source, OperationKind::kSliceStatic, type,
                                     std::array{input}, transformName);
    graph.setAttr(graph.valueDef(value), "sliceStart", int64_t{0});
    graph.setAttr(graph.valueDef(value), "sliceEnd", int64_t{width - 1});
    return value;
}

inline void encode(std::ostream& out, const AttributeValue& attribute) {
    out << attribute.index() << ':';
    const auto element = [&](const auto& value) {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, std::string>) out << value.size() << ':' << value;
        else out << std::setprecision(17) << value << ';';
    };
    std::visit([&](const auto& value) {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, std::string> || std::is_arithmetic_v<T>) element(value);
        else { out << value.size() << '['; for (const auto& entry : value) element(entry); out << ']'; }
    }, attribute);
}

inline void encode(std::ostream& out, AttrValueView attribute) {
    out << static_cast<unsigned>(attribute.kind()) << ':';
    const auto element = [&](const auto& value) {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, std::string_view>) out << value.size() << ':' << value;
        else out << std::setprecision(17) << value << ';';
    };
    const auto list = [&](const auto& values) {
        out << values.size() << '[';
        for (const auto value : values) element(value);
        out << ']';
    };
    switch (attribute.kind()) {
    case AttrValueKind::Bool: element(attribute.asBool()); break;
    case AttrValueKind::Int: element(attribute.asInt()); break;
    case AttrValueKind::Double: element(attribute.asDouble()); break;
    case AttrValueKind::String: element(attribute.asString()); break;
    case AttrValueKind::BoolList: list(attribute.asBoolList()); break;
    case AttrValueKind::IntList: list(attribute.asIntList()); break;
    case AttrValueKind::DoubleList: list(attribute.asDoubleList()); break;
    case AttrValueKind::StringList: list(attribute.asStringList()); break;
    }
}

inline void encode(std::ostream& out, const LogicalType& type) {
    out << static_cast<unsigned>(type.kind) << ',' << type.width << ',' << type.isSigned << ','
        << static_cast<unsigned>(type.domain) << ',';
    for (const auto dim : type.shape) out << dim << ',';
    out << ';';
}

inline std::string expressionKey(const Graph& graph, OperationId op, bool history = false) {
    std::ostringstream out;
    out << static_cast<unsigned>(graph.opKind(op)) << ';';
    for (const auto value : graph.opOperands(op)) {
        out << value.index << ',' << value.generation << ';';
        encode(out, graph.valueLogicalType(value));
    }
    out << '/';
    for (const auto value : graph.opResults(op)) encode(out, graph.valueLogicalType(value));
    std::vector<AttrRef> attrs;
    for (const auto entry : graph.opAttrRange(op)) {
        if (entry.key() == kPartition || entry.key() == kOriginModulesKey || entry.key() == "grhsim.nodeClone" || ingest::node::isAttribute(entry.key()) ||
            (history && entry.key() == "prevInitFallback")) continue;
        attrs.push_back(entry);
    }
    std::sort(attrs.begin(), attrs.end(), [](const auto a, const auto b) { return a.key() < b.key(); });
    for (const auto entry : attrs) {
        out << entry.key().size() << ':' << entry.key();
        if (history && entry.key() == "prevInit")
            encode(out, AttributeValue(slang::SVInt::fromString(entry.value().asString()).toString()));
        else encode(out, entry.value());
    }
    return out.str();
}

struct Scope {
    Graph& graph;
    bool twoStateSemantics = false;
    Owner ownedPartition;
    const Owner& partition;
    std::unordered_set<uint32_t> anchors;
    const std::unordered_set<uint32_t>* sharedAnchors = nullptr;
    std::optional<std::span<const OperationId>> members;
    const bool verifiedUnpartitioned;
    SimplifyMetrics* metrics = nullptr;
    ingest::node::NodeKeyInterner* keyInterner = nullptr;
    std::unordered_set<OperationId, OperationIdHash> erased;

    Scope(Graph& graph, const Owner& partition, std::optional<std::span<const OperationId>> members = std::nullopt,
          const std::unordered_set<uint32_t>* sharedAnchors = nullptr, const Owner* sharedPartition = nullptr,
          bool verifiedUnpartitioned = false, SimplifyMetrics* metrics = nullptr,
          ingest::node::NodeKeyInterner* keyInterner = nullptr)
        : graph(graph), ownedPartition(sharedPartition ? Owner{} : partition),
          partition(sharedPartition ? *sharedPartition : ownedPartition),
          sharedAnchors(sharedAnchors), members(members),
          verifiedUnpartitioned(verifiedUnpartitioned && this->partition.empty()), metrics(metrics), keyInterner(keyInterner) {
        if (!sharedAnchors) {
            for (const auto symbol : graph.declaredSymbols()) anchors.insert(symbol.value);
            for (const auto& group : graph.generateGroups())
                for (const auto symbol : group.symbols) anchors.insert(symbol.value);
        }
    }
    std::vector<OperationId> operations() const {
        if (!members) return {graph.operations().begin(), graph.operations().end()};
        std::vector<OperationId> result;
        for (const auto op : *members) if (!erased.contains(op)) result.push_back(op);
        return result;
    }
    std::span<const OperationId> operationRange(std::vector<OperationId>& buffer) const {
        if (members && erased.empty()) return *members;
        buffer = operations();
        return buffer;
    }
    bool contains(OperationId op) const {
        if (!op || erased.contains(op)) return false;
        if (verifiedUnpartitioned) {
            // Full verification proved that converted operations have no
            // owner. Keep the original ID and erased-operation checks.
            (void)graph.opKind(op);
            return true;
        }
        for (const auto entry : graph.opAttrRange(op)) if (entry.key() == kPartition) {
            if (const auto path = entry.value().get<Owner>()) return sameOwner(*path, partition);
            throw std::invalid_argument("Wrong attribute type: " + std::string(kPartition));
        }
        return partition.empty();
    }
    bool local(ValueId value) const { return contains(graph.valueDef(value)); }
    bool mayInline(OperationId consumer, OperationId producer) const {
        return contains(producer) && ingest::node::mayInline(graph, consumer, producer);
    }
    bool anchored(ValueId value) const { return (sharedAnchors ? *sharedAnchors : anchors).contains(graph.valueSymbol(value).value); }
    bool anchored(OperationId op) const { return (sharedAnchors ? *sharedAnchors : anchors).contains(graph.operationSymbol(op).value); }
    bool exported(ValueId value) const {
        if (graph.valueIsInput(value) || graph.valueIsOutput(value) || graph.valueIsInout(value) || anchored(value)) return true;
        // The converted graph is one complete scope: no use can escape it.
        if (partition.empty()) return false;
        for (const auto& use : graph.valueUsers(value)) if (!contains(use.operation)) return true;
        return false;
    }
    // Replace an operation by an equivalent input.  The GSIM ExprOpt pass
    // rewrites its expression tree and leaves unreachable rows for the
    // caller's explicit RemoveDeadNodes/DCE stage; the broader simplify pass
    // keeps the historical eager cleanup through the default argument.
    bool alias(OperationId op, ValueId input, bool eraseInternal = true) {
        const auto result = graph.opResults(op)[0];
        if (result == input) return false;
        if (!graph.sameValueType(result, input)) {
            const auto type = graph.valueLogicalType(result), from = graph.valueLogicalType(input);
            if (type.width != from.width || type.kind != from.kind || type.domain != from.domain) return false;
        }
        const auto args = graph.opOperands(op);
        if (graph.opKind(op) == OperationKind::kAssign && args.size() == 1 && args[0] == input &&
            (exported(result) || anchored(op) || !local(input) || !graph.sameValueType(result, input))) return false;
        // An externally visible alias keeps its operation/value rows alive,
        // so carry the source value identity before rewriting the operation
        // in place.  Internal aliases take the same union before their rows
        // are erased below.
        graph.mergeValueSemanticIds(result, input);
        if (const auto producer = graph.valueDef(input)) mergeOrigins(graph, op, {producer});
        if (!eraseInternal || exported(result) || anchored(op) || !local(input) || !graph.sameValueType(result, input)) {
            graph.mergeValueSemanticIds(input, result);
            rewrite(graph, op, OperationKind::kAssign, std::array{input});
        } else {
            // The result may carry a source declaration/expression identity
            // even when the operation is erased as an internal alias. Move
            // that identity onto the surviving input before deleting the
            // value row.
            graph.mergeValueSemanticIds(input, result);
            mergeOrigins(graph, graph.valueDef(input), {op});
            const auto replacement = ingest::node::redirectRoots(graph, result, input);
            graph.replaceAllUses(result, replacement);
            graph.eraseOp(op);
            erased.insert(op);
            graph.eraseValue(result);
        }
        if (metrics) ++metrics->aliases;
        return true;
    }
    bool dce(ingest::node::DeadRootBatch* sharedDeadRoots = nullptr) {
        ingest::node::DeadRootBatch localDeadRoots(graph);
        auto& deadRoots = sharedDeadRoots ? *sharedDeadRoots : localDeadRoots;
        bool changed = false;
        auto queue = operations();
        if (metrics) metrics->dceEnqueued += queue.size();
        while (!queue.empty()) {
            const auto op = queue.back(); queue.pop_back();
            if (metrics) ++metrics->dceVisited;
            if (!contains(op) || anchored(op)) continue;
            const auto effect = operationEffect(graph, op);
            if (effect != OpEffect::Pure && effect != OpEffect::ReadState) continue;
            const auto outputs = graph.opResults(op);
            if (std::any_of(outputs.begin(), outputs.end(), [&](auto value) {
                return !graph.valueUsers(value).empty() || exported(value);
            })) continue;
            const std::vector<ValueId> results(outputs.begin(), outputs.end());
            const std::vector<ValueId> args(graph.opOperands(op).begin(), graph.opOperands(op).end());
            deadRoots.record(op);
            if (!graph.eraseOp(op)) continue;
            erased.insert(op);
            for (const auto value : results) graph.eraseValue(value);
            for (const auto arg : args) if (const auto producer = graph.valueDef(arg)) {
                queue.push_back(producer);
                if (metrics) ++metrics->dceEnqueued;
            }
            if (metrics) ++metrics->dceErased;
            changed = true;
        }
        if (!sharedDeadRoots) deadRoots.flush();
        return changed;
    }
};

bool simplifyUsedBits(Scope& scope);
bool mergeEquivalentStates(Scope& scope);

// Transfer the original declaration symbol to a live value view. All state
// ports must already reference the replacement declaration or that view.
inline ValueId replaceStateWithView(Graph& graph, OperationId declaration, ValueId source, int32_t offset) {
    const auto type = stateLogicalType(graph, declaration);
    const auto symbol = graph.operationSymbol(declaration);
    const auto location = graph.opSrcLoc(declaration);
    graph.setOpSymbol(declaration, graph.makeInternalOpSym());
    const auto value = graph.createValue(symbol, type);
    const auto op = graph.createOperation(type.width == graph.valueWidth(source) && offset == 0
        ? OperationKind::kAssign : OperationKind::kSliceStatic);
    graph.addOperand(op, source); graph.addResult(op, value);
    if (graph.opKind(op) == OperationKind::kSliceStatic) {
        graph.setAttr(op, "sliceStart", static_cast<int64_t>(offset));
        graph.setAttr(op, "sliceEnd", static_cast<int64_t>(offset + type.width - 1));
    }
    graph.mergeOpSemanticIds(op, declaration);
    graph.mergeValueSemanticIds(value, source);
    if (const auto semantics = graph.opSemanticIds(declaration); !semantics.empty())
        graph.addValueSemanticIds(value, semantics);
    if (location) { graph.setOpSrcLoc(op, *location); graph.setValueSrcLoc(value, *location); }
    inheritOrigin(graph, op, {declaration});
    graph.eraseOp(declaration);
    return value;
}

} // namespace wolvrix::lib::transform::grhsim::detail
#endif
