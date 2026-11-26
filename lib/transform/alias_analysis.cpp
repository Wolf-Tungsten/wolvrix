#include "transform/alias_analysis.hpp"
#include "transform/node_evolution.hpp"

#include "constant_index.hpp"
#include "core/op_descriptor.hpp"
#include "core/semantic_exchange.hpp"
#include "core/state.hpp"
#include "grhsim/rewrite.hpp"
#include "ingest/node_attributes.hpp"
#include "transform/grhsim/ops.hpp"
#include "transform/verify.hpp"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace wolvrix::lib::transform {
namespace {

using namespace grh;

std::string quotedJson(std::string_view value)
{
    std::ostringstream out;
    out << '"';
    for (const unsigned char ch : value) {
        switch (ch) {
        case '"': out << "\\\""; break;
        case '\\': out << "\\\\"; break;
        case '\n': out << "\\n"; break;
        case '\r': out << "\\r"; break;
        case '\t': out << "\\t"; break;
        default:
            if (ch < 0x20) out << "\\u00" << "0123456789abcdef"[ch >> 4] << "0123456789abcdef"[ch & 15];
            else out.put(static_cast<char>(ch));
        }
    }
    out << '"';
    return out.str();
}

std::string semanticName(const Graph& graph, SemanticId node)
{
    const auto* tree = graph.semanticTree();
    if (!tree || !tree->contains(node)) return {};
    return SemanticTree::qualifiedName(tree->path(node));
}

class AliasMigrationTrace
{
public:
    AliasMigrationTrace(const Graph& graph, const std::string& path, const std::string& inputSha256)
        : graph_(graph)
    {
        if (!path.empty()) {
            const std::filesystem::path target(path);
            if (target.has_parent_path()) std::filesystem::create_directories(target.parent_path());
            out_.open(target, std::ios::trunc);
            if (!out_) throw std::runtime_error("cannot open AliasAnalysis migration trace");
            out_ << "{\"record\":\"header\",\"schema\":\"wolvrix.alias-migration.v1\","
                    "\"engine\":\"grh\",\"pass\":\"alias-analysis\",\"graph\":"
                 << quotedJson(graph.symbol());
            if (!inputSha256.empty()) out_ << ",\"inputIdentity\":{\"sha256\":" << quotedJson(inputSha256) << '}';
            out_ << "}\n";
        }
    }

    bool enabled() const noexcept { return out_.is_open(); }

    void retire(SemanticId node, std::span<const SemanticId> representatives, ValueId value,
                std::string_view reason)
    {
        if (!enabled()) return;
        out_ << "{\"record\":\"migration\",\"seq\":" << ++events_
             << ",\"action\":\"retire\",\"reason\":" << quotedJson(reason)
             << ",\"node\":{\"id\":" << node << ",\"name\":" << quotedJson(semanticName(graph_, node)) << '}'
             << ",\"representatives\":[";
        for (std::size_t i = 0; i < representatives.size(); ++i) {
            if (i) out_ << ',';
            out_ << "{\"id\":" << representatives[i] << ",\"name\":"
                 << quotedJson(semanticName(graph_, representatives[i])) << '}';
        }
        out_ << "],\"value\":{\"id\":" << value.index << ",\"generation\":" << value.generation << "}}\n";
        check();
    }

    void boundaryUse(const SemanticBoundaryUse& before, const SemanticBoundaryUse& after)
    {
        if (!enabled()) return;
        out_ << "{\"record\":\"boundary-use\",\"seq\":" << ++events_
             << ",\"from\":" << before.source << ",\"to\":" << after.source
             << ",\"target\":" << before.target;
        if (before.target != after.target) out_ << ",\"targetAfter\":" << after.target;
        if (before.user != after.user || before.operandIndex != after.operandIndex)
            out_ << ",\"consumerAfter\":{\"id\":" << after.user.index << ",\"generation\":" << after.user.generation
                 << "},\"operandIndexAfter\":" << after.operandIndex;
        out_ << ",\"kind\":" << quotedJson(before.kind)
             << ",\"value\":{\"id\":" << before.value.index << ",\"generation\":" << before.value.generation << "}"
             << ",\"consumer\":{\"id\":" << before.user.index << ",\"generation\":" << before.user.generation << "}"
             << ",\"operandIndex\":" << before.operandIndex << "}\n";
        check();
    }

    void finish(std::size_t retiredNodes)
    {
        if (!enabled()) return;
        out_ << "{\"record\":\"footer\",\"complete\":true,\"eventCount\":" << events_
             << ",\"retiredNodeCount\":" << retiredNodes << "}\n";
        out_.flush();
        check();
    }

private:
    const Graph& graph_;
    std::ofstream out_;
    std::size_t events_ = 0;
    void check() const
    {
        if (!out_) throw std::runtime_error("cannot write AliasAnalysis migration trace");
    }
};

void requireWholeGrh(Graph& graph)
{
    if (graph.metadata(grhsim::kStage))
        throw std::invalid_argument("alias-analysis requires an unpartitioned GRH graph before grh-to-grhsim");
    for (const auto op : graph.operations()) {
        if (grhsim::attribute<std::vector<std::string>>(graph, op, grhsim::kPartition))
            throw std::invalid_argument("alias-analysis requires an unpartitioned GRH graph");
    }
}

void verifyWhole(Graph& graph)
{
    if (const auto problem = grhsim::verifyGraph(graph); !problem.empty())
        throw std::invalid_argument(problem);
    for (const auto op : graph.operations())
        if (const auto problem = verifyOpDescriptor(graph, op); !problem.empty())
            throw std::invalid_argument(problem);
}

bool scalarLogic(const Graph& graph, ValueId value)
{
    const auto type = graph.valueLogicalType(value);
    return type.kind == ValueType::Logic && type.shape.empty() && type.width > 0;
}

bool fullStaticSlice(const Graph& graph, OperationId op)
{
    if (graph.opKind(op) != OperationKind::kSliceStatic || graph.opOperands(op).size() != 1 ||
        graph.opResults(op).size() != 1)
        return false;
    const auto start = grhsim::attribute<int64_t>(graph, op, "sliceStart");
    const auto end = grhsim::attribute<int64_t>(graph, op, "sliceEnd");
    const auto source = graph.opOperands(op)[0];
    const auto result = graph.opResults(op)[0];
    return start && end && *start == 0 && *end == graph.valueWidth(source) - 1 &&
        graph.valueWidth(result) == graph.valueWidth(source);
}

bool identityView(const Graph& graph, OperationId op)
{
    if (!op || graph.opResults(op).size() != 1 || graph.opOperands(op).size() != 1) return false;
    const auto kind = graph.opKind(op);
    if (kind != OperationKind::kAssign && !fullStaticSlice(graph, op)) return false;
    const auto input = graph.opOperands(op)[0], result = graph.opResults(op)[0];
    return input != result && scalarLogic(graph, input) && scalarLogic(graph, result) &&
        graph.sameValueType(input, result) && operationEffect(graph, op) == OpEffect::Pure;
}

bool isPort(const Graph& graph, ValueId value)
{
    return graph.valueIsInput(value) || graph.valueIsOutput(value) || graph.valueIsInout(value);
}

void forwardValue(Graph& graph, OperationId op, ValueId result, ValueId source)
{
    if (const auto producer = graph.valueDef(source)) {
        ingest::node::redirectRoots(graph, result, source);
        grhsim::detail::mergeOrigins(graph, producer, {op});
    }
    graph.replaceAllUses(result, source);
}

std::size_t forwardAnonymousViews(Graph& graph)
{
    // Retain the scalar GRH forwarding route for designs without named Nodes.
    std::vector<OperationId> views;
    std::vector<ValueId> roots(1);
    for (const auto op : graph.operations()) {
        if (!identityView(graph, op) || isPort(graph, graph.opResults(op)[0])) continue;
        if (op.index >= roots.size()) roots.resize(static_cast<std::size_t>(op.index) + 1);
        roots[op.index] = graph.opOperands(op)[0];
        views.push_back(op);
    }
    std::vector<uint8_t> marks(roots.size());
    std::vector<OperationId> chain;
    for (const auto op : views) {
        chain.clear();
        auto cursor = op;
        auto root = roots[op.index];
        while (cursor.index < roots.size() && roots[cursor.index] && marks[cursor.index] != 2) {
            if (marks[cursor.index] == 1) throw std::invalid_argument("cycle in identity aliases");
            marks[cursor.index] = 1;
            chain.push_back(cursor);
            root = roots[cursor.index];
            cursor = graph.valueDef(root);
        }
        if (cursor.index < roots.size() && marks[cursor.index] == 2) root = roots[cursor.index];
        for (const auto member : chain) {
            roots[member.index] = root;
            marks[member.index] = 2;
        }
    }
    for (const auto op : views) forwardValue(graph, op, graph.opResults(op)[0], roots[op.index]);
    return views.size();
}

bool isOrdinaryNode(const Graph& graph, SemanticId node, OperationId sourceRead = {},
                    bool allowOwnedRegisterReads = false)
{
    const auto& tree = *graph.semanticTree();
    for (const auto anchor : tree.anchors(node)) {
        const ValueId value{anchor.index, anchor.generation, graph.id()};
        if (isPort(graph, value)) return false;
        if (const auto def = graph.valueDef(value); def && def != sourceRead &&
            operationEffect(graph, def) != OpEffect::Pure)
            return false;
    }
    for (const auto member : tree.operations(node)) {
        const OperationId operation{member.index, member.generation, graph.id()};
        if (allowOwnedRegisterReads &&
            (graph.opKind(operation) == OperationKind::kRegisterReadPort ||
             graph.opKind(operation) == OperationKind::kRegisterReadArrayPort)) continue;
        if (operation != sourceRead && operationEffect(graph, operation) != OpEffect::Pure) return false;
    }
    for (const auto& binding : graph.semanticBindingsForNode(node)) {
        switch (binding.role) {
        case SemanticBindingRole::RegisterCurrent:
        case SemanticBindingRole::RegisterNext:
        case SemanticBindingRole::MemoryReadAddress:
        case SemanticBindingRole::MemoryStorage:
        case SemanticBindingRole::Effect:
            return false;
        default:
            break;
        }
    }
    return true;
}

bool isWholeArrayAssignment(const Graph& graph, SemanticId node, ValueId anchor)
{
    for (const auto& binding : graph.semanticBindingsForNode(node)) {
        if (binding.role == SemanticBindingRole::Value &&
            (binding.value != anchor || binding.sourceBitWidth != -1 ||
             std::ranges::any_of(binding.projection, [](int64_t coordinate) { return coordinate >= 0; })))
            return false;
    }
    return true;
}

struct NamedReference {
    SemanticId source = 0;
    ValueId value;
    OperationId operation;
    bool indexed = false;
};

struct PackedArrayReference {
    NamedReference reference;
    int64_t offset = 0;
};

PackedArrayReference packedArrayReference(const Graph& graph, SemanticId target, ValueId anchor,
                                          OperationId slice)
{
    if (!scalarLogic(graph, anchor) || !graph.semanticBindingsForNode(target).empty() ||
        !graph.semanticBindingsForValue(anchor).empty() || graph.opOperands(slice).size() != 1 ||
        graph.valueSemanticIds(anchor).size() != 1)
        return {};
    const auto start = grhsim::attribute<int64_t>(graph, slice, "sliceStart");
    const auto end = grhsim::attribute<int64_t>(graph, slice, "sliceEnd");
    const auto width = graph.valueWidth(anchor);
    if (!start || !end || *start < 0 || *end < *start || *end - *start != width - 1) return {};
    auto value = graph.opOperands(slice).front();
    if (graph.valueShape(value).empty()) return {};
    auto offset = *start;
    bool crossesConcat = false;
    for (unsigned depth = 0; depth < 64; ++depth) {
        const auto type = graph.valueLogicalType(value);
        if (offset > type.width - width || type.kind != ValueType::Logic ||
            type.domain != graph.valueDomain(anchor) || type.isSigned != graph.valueSigned(anchor)) return {};
        const auto owners = graph.valueSemanticIds(value);
        const auto definition = graph.valueDef(value);
        if (!definition || isPort(graph, value)) return {};
        const auto kind = graph.opKind(definition);
        if (!owners.empty()) {
            if (!crossesConcat || owners.size() != 1 || owners.front() == target || type.shape.size() != 1 ||
                type.leafWidth() != width || offset % width != 0) return {};
            // The named array represents a single computed value. Preserve the
            // projected element as a slice of that array.
            const auto operands = graph.opOperands(definition);
            const auto calculation = kind == OperationKind::kAssign && operands.size() == 1 &&
                graph.sameValueType(value, operands.front()) ? graph.valueDef(operands.front()) : definition;
            if (!calculation || graph.opKind(calculation) != OperationKind::kMux ||
                std::ranges::find(graph.opSemanticIds(calculation), owners.front()) ==
                    graph.opSemanticIds(calculation).end()) return {};
            const auto source = owners.front();
            const auto rows = graph.semanticBoundaryUseIndicesForNode(target);
            const auto hasSourceBoundary = std::ranges::any_of(rows, [&](std::size_t row) {
                const auto& use = graph.semanticBoundaryUses()[row];
                return use.kind == "data" && use.source == source && use.value == value;
            });
            if (!hasSourceBoundary) return {};
            for (const auto& use : graph.semanticBoundaryUsesForOperation(slice))
                if (use.kind != "data" || use.operandIndex != 0 || use.source != source) return {};
            for (const auto row : graph.semanticBoundaryUseIndicesForSource(target)) {
                const auto& use = graph.semanticBoundaryUses()[row];
                if (use.kind != "data" || use.value != anchor) return {};
            }
            return {{source, value, slice, true}, offset};
        }
        const auto operands = graph.opOperands(definition);
        if (kind == OperationKind::kAssign && operands.size() == 1 &&
            graph.valueWidth(operands.front()) == type.width) {
            value = operands.front();
            continue;
        }
        if (kind == OperationKind::kSliceStatic && operands.size() == 1) {
            const auto low = grhsim::attribute<int64_t>(graph, definition, "sliceStart");
            const auto high = grhsim::attribute<int64_t>(graph, definition, "sliceEnd");
            if (!low || !high || *low < 0 || *high < *low ||
                *high >= graph.valueWidth(operands.front()) || *high - *low != type.width - 1)
                return {};
            offset += *low;
            value = operands.front();
            continue;
        }
        if (kind != OperationKind::kConcat) return {};
        crossesConcat = true;
        int64_t boundary = type.width;
        ValueId selected;
        for (const auto operand : operands) {
            const auto low = boundary - graph.valueWidth(operand);
            if (offset >= low && offset <= boundary - width) {
                selected = operand;
                offset -= low;
                break;
            }
            boundary = low;
        }
        if (!selected) return {};
        value = selected;
    }
    return {};
}

NamedReference registerReadReference(const Graph& graph, SemanticId target, ValueId value, OperationId read,
                                     OperationId elementSlice = {})
{
    if ((!elementSlice && !scalarLogic(graph, value)) || graph.opResults(read).size() != 1) return {};
    const auto indices = graph.opOperands(read);
    constexpr auto noOperand = std::numeric_limits<uint32_t>::max();
    SemanticId source = 0;
    for (const auto row : graph.semanticBoundaryUseIndicesForNode(target)) {
        const auto& use = graph.semanticBoundaryUses()[row];
        if (use.kind != "data" || use.value != value || use.source == target ||
            (use.user && use.user != read) || use.operandIndex != noOperand) continue;
        if (source && source != use.source) return {};
        source = use.source;
    }
    if (!source) return {};
    const auto owners = graph.valueSemanticIds(value);
    if (!elementSlice && std::ranges::find(owners, source) != owners.end()) return {source, value, {}};
    if (indices.empty()) return {};

    const auto symbol = grhsim::attribute<std::string>(graph, read, "regSymbol");
    const auto declaration = symbol ? graph.findOperation(*symbol) : OperationId{};
    if (!declaration || graph.opKind(declaration) != OperationKind::kRegister) return {};
    const auto storageOwners = graph.opSemanticIds(declaration);
    if (std::ranges::find(storageOwners, source) == storageOwners.end()) return {};
    auto type = stateLogicalType(graph, declaration);
    if (indices.size() > type.shape.size()) return {};
    int64_t readWidth = type.width;
    for (std::size_t axis = 0; axis < indices.size(); ++axis) {
        const auto index = detail::constantIndex(graph, indices[axis]);
        if (!index || *index >= static_cast<uint64_t>(type.shape[axis])) return {};
        readWidth /= type.shape[axis];
    }
    const auto readType = graph.valueLogicalType(value);
    if (readType.width != readWidth || readType.kind != type.kind || readType.domain != type.domain ||
        readType.isSigned != type.isSigned ||
        !std::ranges::equal(readType.shape, std::span(type.shape).subspan(indices.size()))) return {};
    type.width = type.leafWidth();
    type.shape.clear();
    if (elementSlice) {
        // SplitStaticArray can select an array element with a packed bit slice.
        // A single aligned leaf of a shaped read is an indexed reference.
        const auto start = grhsim::attribute<int64_t>(graph, elementSlice, "sliceStart");
        const auto end = grhsim::attribute<int64_t>(graph, elementSlice, "sliceEnd");
        if (readType.shape.empty() || !start || !end || *start < 0 || *end < *start || *end >= readWidth ||
            *start % type.width != 0 || *end - *start != type.width - 1 ||
            graph.valueLogicalType(graph.opResults(elementSlice).front()) != type) return {};
    } else if (readType != type) {
        return {};
    }
    return {source, value, read, true};
}

NamedReference rhsReference(const Graph& graph, SemanticId target, ValueId anchor)
{
    slang::SmallVector<ValueId, 4> visited;
    auto value = anchor;
    while (const auto op = graph.valueDef(value)) {
        const auto kind = graph.opKind(op);
        const auto operands = graph.opOperands(op);
        if (kind == OperationKind::kRegisterReadArrayPort)
            return registerReadReference(graph, target, value, op);
        if (kind == OperationKind::kSliceStatic && scalarLogic(graph, value) && operands.size() == 1 &&
            graph.opResults(op).size() == 1 && !graph.valueShape(operands.front()).empty()) {
            const auto base = operands.front();
            const auto read = graph.valueDef(base);
            if (read && graph.opKind(read) == OperationKind::kRegisterReadArrayPort)
                return registerReadReference(graph, target, base, read, op);
            return {};
        }
        if ((kind != OperationKind::kAssign && kind != OperationKind::kSliceArray) ||
            operands.empty() || graph.opResults(op).size() != 1)
            return {};

        const auto input = operands.front();
        const auto source = semanticRhsSource(graph, target, op, input);
        if (kind == OperationKind::kSliceArray) {
            if (!source.name || operands.size() < 2) return {};
            for (const auto index : operands.subspan(1))
                if (!detail::boundedConstantIndex(graph, index)) return {};
            return {source.name, input, op, true};
        }
        // A signedness-changing assignment encodes a FIRRTL sign-conversion
        // expression in the RHS signature. An indexed reference above keeps
        // its native result type independently of the source array type.
        if (graph.valueSigned(value) != graph.valueSigned(input)) {
            if (!source.name || !grhsim::attribute<bool>(graph, op, kNarrowedSliceReference).value_or(false))
                return {};
        }
        if (source.name) return {source.name, input, op, false};
        if (source.boundary || isPort(graph, input) ||
            !graph.semanticBindingsForValue(input).empty() ||
            std::find(visited.begin(), visited.end(), input) != visited.end())
            return {};
        visited.push_back(value);
        value = input;
    }
    return {};
}

OperationId namedSourceRead(const Graph& graph, const NamedReference& reference)
{
    const auto read = graph.valueDef(reference.value);
    if (!read || operationEffect(graph, read) != OpEffect::ReadState) return {};
    const auto anchors = graph.valueSemanticIds(reference.value);
    if (std::ranges::find(anchors, reference.source) == anchors.end()) return {};
    const auto owners = graph.opSemanticIds(read);
    return std::ranges::find(owners, reference.source) != owners.end() ? read : OperationId{};
}

OperationId wholeRegisterStorage(const Graph& graph, ValueId value, OperationId read)
{
    if (!read || graph.opKind(read) != OperationKind::kRegisterReadPort ||
        !graph.opOperands(read).empty()) return {};
    const auto symbol = grhsim::attribute<std::string>(graph, read, "regSymbol");
    const auto storage = symbol ? graph.findOperation(*symbol) : OperationId{};
    if (!storage || graph.opKind(storage) != OperationKind::kRegister ||
        stateLogicalType(graph, storage) != graph.valueLogicalType(value)) return {};
    return storage;
}

bool ownsWholeRegisterRead(const Graph& graph, const NamedReference& reference, OperationId read)
{
    const auto storage = wholeRegisterStorage(graph, reference.value, read);
    if (!storage) return false;
    const auto owners = graph.opSemanticIds(storage);
    return std::ranges::find(owners, reference.source) != owners.end();
}

OperationId registerReadToTransfer(const Graph& graph, SemanticId target, OperationId copy,
                                   const NamedReference& reference)
{
    if (reference.operation != copy || !identityView(graph, copy)) return {};
    const auto read = graph.valueDef(reference.value);
    if (!read || graph.opKind(read) != OperationKind::kRegisterReadPort ||
        !graph.opOperands(read).empty()) return {};
    const auto valueOwners = graph.valueSemanticIds(reference.value);
    const auto readOwners = graph.opSemanticIds(read);
    if (valueOwners.size() != 1 || valueOwners.front() != reference.source ||
        readOwners.size() != 1 || readOwners.front() != target) return {};
    const auto storage = wholeRegisterStorage(graph, reference.value, read);
    if (!storage) return {};
    const auto storageOwners = graph.opSemanticIds(storage);
    return storageOwners.size() == 1 && storageOwners.front() == reference.source ? read : OperationId{};
}

NamedReference sharedRegisterAliasSource(const Graph& graph, SemanticId target, OperationId copy)
{
    const auto& tree = *graph.semanticTree();
    if (graph.opKind(copy) != OperationKind::kAssign || !identityView(graph, copy) ||
        tree.operations(target).size() != 1 || !graph.semanticBoundaryUseIndicesForNode(target).empty())
        return {};
    const auto input = graph.opOperands(copy).front();
    const auto read = graph.valueDef(input);
    const auto owners = graph.valueSemanticIds(input);
    if (owners.size() < 2 || !read || graph.opKind(read) != OperationKind::kRegisterReadPort) return {};
    const auto symbol = grhsim::attribute<std::string>(graph, read, "regSymbol");
    const auto storage = symbol ? graph.findOperation(*symbol) : OperationId{};
    if (!storage || graph.opKind(storage) != OperationKind::kRegister) return {};
    const auto storageOwners = graph.opSemanticIds(storage);
    if (storageOwners.size() != 1) return {};
    const auto source = storageOwners.front();
    const NamedReference reference{source, input, copy};
    const auto readOwners = graph.opSemanticIds(read);
    if (source == target || std::ranges::find(owners, source) == owners.end() ||
        !ownsWholeRegisterRead(graph, reference, read) ||
        std::ranges::find(readOwners, source) == readOwners.end())
        return {};
    // A flattened port can share the register's SSA result before its
    // own alias retires. Every other name must explicitly refer to the state.
    for (const auto owner : owners) {
        if (owner == source) continue;
        if (registerReadReference(graph, owner, input, read).source != source) return {};
    }
    return reference;
}

struct NamedAlias {
    SemanticId node;
    NamedReference reference;
    ValueId anchor;
    SemanticId representative = 0;
    ValueId replacement;
    // The operation and base of the translated reference when a consumer
    // still traverses an indexed or retyped SSA expression.
    OperationId referenceOperation;
    bool directRead = false;
    bool resolvedSharedRegister = false;
    bool transferRead = false;
};

struct AliasCounts {
    std::size_t operations;
    std::size_t nodes;
};

AliasCounts analyze(Graph& graph, AliasMigrationTrace& trace)
{
    const auto* tree = graph.semanticTree();
    if (!tree) return {forwardAnonymousViews(graph), 0};

    std::vector<uint8_t> externalPorts(tree->nodeCapacity());
    const auto markPorts = [&](std::span<const int64_t> ports) {
        for (const auto port : ports) {
            if (port > 0 && static_cast<uint64_t>(port) < externalPorts.size())
                externalPorts[static_cast<std::size_t>(port)] = 1;
        }
    };
    if (const auto metadata = graph.metadata("firrtl.externalInstanceSemanticPortNodes")) {
        if (const auto* ports = std::get_if<std::vector<int64_t>>(&*metadata))
            markPorts(*ports);
    }
    for (const auto op : graph.operations()) {
        if (graph.opKind(op) != OperationKind::kBlackbox) continue;
        const auto ports = grhsim::attribute<std::vector<int64_t>>(graph, op, "semanticPortNodes");
        if (ports) markPorts(*ports);
    }

    std::vector<NamedAlias> aliases;
    std::vector<SemanticId> targets;
    std::unordered_map<SemanticId, int64_t> packedOffsets;
    for (std::size_t row = 1; row < tree->nodeCapacity(); ++row) {
        const auto node = static_cast<SemanticId>(row);
        if (!tree->contains(node) || externalPorts[node]) continue;
        const auto anchors = tree->anchors(node);
        if (anchors.size() != 1) continue;
        const auto ref = *anchors.begin();
        const ValueId anchor{ref.index, ref.generation, graph.id()};
        const auto root = graph.valueDef(anchor);
        if (!root) continue;
        const auto kind = graph.opKind(root);
        const bool registerRead = kind == OperationKind::kRegisterReadPort ||
                                  kind == OperationKind::kRegisterReadArrayPort;
        if (kind != OperationKind::kAssign && kind != OperationKind::kSliceArray &&
            kind != OperationKind::kSliceStatic && !registerRead) continue;
        if (kind == OperationKind::kAssign &&
            grhsim::attribute<bool>(graph, root, "firrtl.constantAssignment").value_or(false)) continue;
        auto reference = registerRead ? registerReadReference(graph, node, anchor, root) :
                                        rhsReference(graph, node, anchor);
        std::optional<int64_t> packedOffset;
        if (!reference.source && kind == OperationKind::kSliceStatic) {
            const auto packed = packedArrayReference(graph, node, anchor, root);
            reference = packed.reference;
            if (reference.source) packedOffset = packed.offset;
        }
        bool resolvedSharedRegister = false;
        if (!reference.source && kind == OperationKind::kAssign) {
            reference = sharedRegisterAliasSource(graph, node, root);
            resolvedSharedRegister = reference.source != 0;
        }
        if (!reference.source) continue;
        const bool indexedRegister = reference.operation &&
            graph.opKind(reference.operation) == OperationKind::kRegisterReadArrayPort;
        // The named state source keeps its read even when its consumer's
        // semantic cone also contains that operation.
        auto sourceRead = registerRead ? root : indexedRegister ? reference.operation :
                                                                 namedSourceRead(graph, reference);
        bool transferRead = false;
        if (!sourceRead && kind == OperationKind::kAssign) {
            sourceRead = registerReadToTransfer(graph, node, root, reference);
            transferRead = static_cast<bool>(sourceRead);
        }
        if (!isOrdinaryNode(graph, node, sourceRead)) continue;
        if (!graph.valueShape(anchor).empty()) {
            // An exact copy can use a combinational array that reads state.
            // The array's producer and its read operations stay at the source.
            const bool wholeCopy = !reference.indexed && graph.sameValueType(anchor, reference.value);
            const bool wholeRegister = wholeCopy && ownsWholeRegisterRead(graph, reference, sourceRead);
            if (!isWholeArrayAssignment(graph, node, anchor) || externalPorts[reference.source] ||
                (!wholeRegister && !isOrdinaryNode(graph, reference.source, {}, wholeCopy))) continue;
        }
        aliases.push_back({.node = node, .reference = reference, .anchor = anchor,
                           .directRead = registerRead || indexedRegister,
                           .resolvedSharedRegister = resolvedSharedRegister,
                           .transferRead = transferRead});
        targets.push_back(node);
        if (packedOffset) packedOffsets.emplace(node, *packedOffset);
    }

    const auto predecessors = singleSemanticRhsPredecessors(graph, targets);
    std::vector<uint32_t> aliasIndices(tree->nodeCapacity());
    for (std::size_t i = 0; i < aliases.size(); ++i) {
        const auto& alias = aliases[i];
        if (packedOffsets.contains(alias.node)) continue;
        if (predecessors[i] && (!(alias.directRead || alias.transferRead) ||
                                predecessors[i] == alias.reference.source))
            aliasIndices[alias.node] = static_cast<uint32_t>(i + 1);
    }

    for (std::size_t i = 0; i < aliases.size(); ++i) {
        const auto& alias = aliases[i];
        if (!alias.resolvedSharedRegister) continue;
        const auto owners = graph.valueSemanticIds(alias.reference.value);
        const auto source = alias.reference.source;
        if (aliasIndices[source] || !std::ranges::all_of(owners, [&](const auto owner) {
                if (owner == source) return true;
                const auto index = aliasIndices[owner];
                return index && aliases[index - 1].reference.source == source;
            })) continue;
        aliasIndices[alias.node] = static_cast<uint32_t>(i + 1);
    }

    for (std::size_t i = 0; i < aliases.size(); ++i) {
        const auto& alias = aliases[i];
        if (packedOffsets.contains(alias.node) && !aliasIndices[alias.reference.source])
            aliasIndices[alias.node] = static_cast<uint32_t>(i + 1);
    }

    // Resolve named substitutions before changing a consumer. Indexed reads and
    // retypes remain in GRH as typed expressions. An upstream substitution can
    // update the base of such an expression while its indices and type stay put.
    std::vector<uint8_t> marks(aliases.size());
    std::vector<uint32_t> chain;
    std::vector<SemanticId> retired;
    for (const auto node : targets) {
        auto cursor = aliasIndices[node];
        if (!cursor || marks[cursor - 1]) continue;
        chain.clear();
        while (cursor && !marks[cursor - 1]) {
            marks[cursor - 1] = 1;
            chain.push_back(cursor - 1);
            cursor = aliasIndices[aliases[cursor - 1].reference.source];
        }
        // No surviving reference exists for a semantic cycle.
        const bool cyclic = cursor && !aliases[cursor - 1].representative;
        for (auto entry = chain.rbegin(); entry != chain.rend(); ++entry) {
            auto& alias = aliases[*entry];
            if (cyclic) {
                aliasIndices[alias.node] = 0;
                continue;
            }
            const auto source = aliasIndices[alias.reference.source];
            const auto* previous = source ? &aliases[source - 1] : nullptr;
            alias.representative = previous ? previous->representative : alias.reference.source;
            auto replacement = alias.reference.value;
            if (previous && replacement == previous->anchor) replacement = previous->replacement;
            // Reuse the defining expression when direct value substitution
            // would discard any indices or alter the old reference's type.
            alias.replacement = alias.reference.indexed || !graph.sameValueType(alias.anchor, replacement)
                ? alias.anchor : replacement;
            const bool followsPrevious = previous && alias.reference.value == previous->anchor;
            if (alias.replacement == alias.anchor) {
                alias.referenceOperation = alias.reference.operation;
                if (followsPrevious && previous->referenceOperation)
                    alias.referenceOperation = previous->referenceOperation;
            } else if (followsPrevious) {
                alias.referenceOperation = previous->referenceOperation;
            }
            retired.push_back(alias.node);
        }
    }

    // SSA uses may be shared by different names. Rewire a value only when all
    // of its names retire and their typed replacement expression is the same.
    std::vector<ValueId> replacements;
    for (const auto node : retired) {
        const auto& alias = aliases[aliasIndices[node] - 1];
        if (const auto packed = packedOffsets.find(node); packed != packedOffsets.end()) {
            const auto slice = alias.reference.operation;
            graph.replaceOperand(slice, 0, alias.reference.value);
            graph.setAttr(slice, "sliceStart", packed->second);
            graph.setAttr(slice, "sliceEnd", packed->second + graph.valueWidth(alias.anchor) - 1);
        }
        if (alias.anchor == alias.replacement) continue;
        const auto owners = graph.valueSemanticIds(alias.anchor);
        if (!std::ranges::all_of(owners, [&](const auto owner) {
            return aliasIndices[owner] && aliases[aliasIndices[owner] - 1].replacement == alias.replacement;
        })) continue;
        if (alias.anchor.index >= replacements.size())
            replacements.resize(static_cast<std::size_t>(alias.anchor.index) + 1);
        replacements[alias.anchor.index] = alias.replacement;
    }

    for (const auto node : retired) {
        const auto& alias = aliases[aliasIndices[node] - 1];
        if (alias.transferRead) {
            // SplitStaticArray can leave the read operation with the copy and
            // its result with the storage. Move the operation to that owner.
            const auto read = graph.valueDef(alias.reference.value);
            graph.addOpSemanticIds(read, std::span(&alias.reference.source, 1));
        }
        trace.retire(node, std::span(&alias.representative, 1), alias.replacement, "named-rhs-reference");
        if (auto* observer = graph.semanticExchangeObserver())
            observer->nodeMerged(node, alias.representative);
        // Adding a replacement can invalidate the borrowed index span.
        const auto rows = graph.semanticBoundaryUseIndicesForSource(node);
        const slang::SmallVector<std::size_t, 8> outgoing(rows.begin(), rows.end());
        for (const auto row : outgoing) {
            const auto before = graph.semanticBoundaryUses()[row];
            if (aliasIndices[before.target] || before.target == alias.representative) continue;
            auto use = before;
            use.source = alias.representative;
            if (before.kind == "data" && before.value == alias.anchor) {
                const bool willForward = alias.anchor.index < replacements.size() && replacements[alias.anchor.index];
                const auto operation = alias.referenceOperation ? alias.referenceOperation :
                    willForward ? OperationId{} : alias.reference.operation;
                if (operation) {
                    use.user = operation;
                    if (graph.opKind(operation) == OperationKind::kRegisterReadArrayPort) {
                        use.operandIndex = std::numeric_limits<uint32_t>::max();
                        use.value = graph.opResults(operation).front();
                    } else {
                        use.operandIndex = 0;
                        use.value = graph.opOperands(operation).front();
                    }
                }
            }
            trace.boundaryUse(before, use);
            graph.addSemanticBoundaryUse(std::move(use));
        }
    }
    if (!retired.empty()) graph.replaceSemanticNodes(retired, {});

    std::size_t forwarded = 0;
    for (const auto node : retired) {
        const auto& alias = aliases[aliasIndices[node] - 1];
        if (alias.anchor.index >= replacements.size()) continue;
        auto& replacement = replacements[alias.anchor.index];
        if (!replacement) continue;
        forwardValue(graph, graph.valueDef(alias.anchor), alias.anchor, replacement);
        replacement = {};
        ++forwarded;
    }
    return {forwarded, retired.size()};
}

} // namespace

AliasAnalysisPass::AliasAnalysisPass(AliasAnalysisOptions options)
    : Pass("alias-analysis", "alias-analysis", "GSIM-compatible identity alias propagation on ordinary GRH"),
      options_(std::move(options))
{}

bool AliasAnalysisPass::supportsDialect(std::string_view dialect) const noexcept
{
    return dialect == "grh";
}

PassResult AliasAnalysisPass::run()
{
    PassResult result;
    try {
        Graph& graph = [&]() -> Graph& {
            if (options_.top.empty()) {
                if (design().topGraphs().size() != 1)
                    throw std::invalid_argument("Select exactly one top graph with -top");
                return *design().findGraph(design().topGraphs()[0]);
            }
            auto* selected = design().findGraph(options_.top);
            if (!selected) throw std::invalid_argument("Top graph does not exist: " + options_.top);
            return *selected;
        }();
        requireWholeGrh(graph);
        verifyWhole(graph);
        if (!options_.traceInputSha256.empty() &&
            (options_.traceInputSha256.size() != 64 ||
             options_.traceInputSha256.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos))
            throw std::invalid_argument("-trace-input-sha256 requires a 64-digit SHA256");
        AliasMigrationTrace migrationTrace(graph, options_.traceAliasMigrations, options_.traceInputSha256);
        SemanticNodeEvolution evolution(graph, {}, id(), {}, true);
        evolution.begin("retire-named-aliases");
        const auto counts = analyze(graph, migrationTrace);
        result.changed = counts.operations != 0 || counts.nodes != 0;
        verifyWhole(graph);
        evolution.finish();
        migrationTrace.finish(counts.nodes);
        const auto summary = "aliases=" + std::to_string(counts.operations) +
            " retired_nodes=" + std::to_string(counts.nodes) +
            " operations=" + std::to_string(graph.operations().size());
        info(summary);
        logInfo(summary);
    } catch (const std::exception& error) {
        this->error(error.what());
        result.failed = true;
    }
    return result;
}

} // namespace wolvrix::lib::transform
