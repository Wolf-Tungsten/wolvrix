#include "rewrite.hpp"
#include "transform/grhsim/used-bits.hpp"

#include "transform/node_evolution.hpp"
#include "transform/verify.hpp"
#include "core/comb_array_update.hpp"
#include "core/semantic_exchange.hpp"
#include "../constant_index.hpp"

#include <deque>
#include <limits>

namespace wolvrix::lib::transform::grhsim::detail {
namespace {
using BitRegions = std::vector<std::pair<uint32_t, uint32_t>>;

// Changing a leaf stride currently materializes one slice per coordinate.
// Bound that expansion before propagating demand, so producers cannot first
// narrow and then require an over-budget reconstruction of their users.
constexpr int32_t maxMaterializedArrayCells = 65536;

void recordWidthNarrowing(Graph& graph, OperationId op, int32_t before, int32_t after,
                          ValueId result = {})
{
    if (!graph.semanticExchangeObserver()) return;
    const auto reason = "narrow_width:" + std::to_string(before) + "->" + std::to_string(after);
    recordOperationRewrite(graph, op, reason, result);
}

void replaceNarrowedOperand(Graph& graph, OperationId op, std::size_t slot, ValueId replacement)
{
    if (auto* observer = graph.semanticExchangeObserver();
        observer && !observer->diagnosticOperationRemovalOnly()) {
        const auto original = graph.opOperands(op)[slot];
        if (original != replacement)
            observer->operandRewritten(op, static_cast<uint32_t>(slot), original,
                                       static_cast<uint32_t>(slot), replacement, "resize_used_operand");
    }
    graph.replaceOperand(op, slot, replacement);
}

ValueId makeOperandOperation(Graph& graph, OperationId source, OperationKind kind,
                             const LogicalType& type, std::span<const ValueId> operands,
                             std::string_view transformName = "used-bits")
{
    const auto operation = graph.createOperation(kind);
    const auto result = graph.createValue(type);
    for (const auto input : operands) graph.addOperand(operation, input);
    graph.addResult(operation, result);
    if (const auto partition = attribute<Owner>(graph, source, kPartition))
        graph.setAttr(operation, kPartition, *partition);
    inheritOrigin(graph, operation, {source});
    graph.mergeOpSemanticIds(operation, source);
    ingest::node::copyMembers(graph, source, operation);
    // These values rebuild an operand, not the owning operation's result.
    // Copy membership without making every fragment a complete Node anchor.
    graph.setOpSrcLoc(operation, makeTransformSrcLoc(transformName));
    recordOperationRewrite(graph, operation, "insert_operand_helper", result);
    return result;
}

ValueId lowOperandBits(Graph& graph, OperationId source, ValueId input, int32_t width,
                       std::string_view transformName = "used-bits")
{
    if (graph.valueWidth(input) <= width) return input;
    auto type = graph.valueLogicalType(input);
    if (type.kind != ValueType::Logic || !type.shape.empty())
        throw std::invalid_argument("Cannot prefix-narrow an aggregate");
    type.width = width;
    const auto value = makeOperandOperation(graph, source, OperationKind::kSliceStatic,
                                            type, std::array{input}, transformName);
    graph.setAttr(graph.valueDef(value), "sliceStart", int64_t{0});
    graph.setAttr(graph.valueDef(value), "sliceEnd", int64_t{width - 1});
    return value;
}

void moveAssignmentSourceToSlice(Graph& graph, OperationId assignment, ValueId input, ValueId sliced)
{
    const auto slice = graph.valueDef(sliced);
    slang::SmallVector<SemanticId, 4> targets;
    for (const auto& use : graph.semanticBoundaryUsesForOperation(assignment)) {
        if (use.operandIndex == 0 && use.value == input && use.kind == "data" &&
            std::ranges::find(targets, use.target) == targets.end())
            targets.push_back(use.target);
    }
    for (const auto target : targets) {
        auto uses = graph.semanticBoundaryUsesForNode(target);
        for (auto& use : uses) {
            if (use.user != assignment || use.operandIndex != 0 || use.value != input || use.kind != "data")
                continue;
            use.user = slice;
        }
        graph.replaceSemanticBoundaryUsesForNode(target, uses);
    }
}

bool exceedsArrayMaterializationBudget(const LogicalType& type)
{
    return !type.shape.empty() && type.leafWidth() > 0 &&
        type.width / type.leafWidth() > maxMaterializedArrayCells;
}

BitRegions normalizeRegions(BitRegions regions)
{
    std::sort(regions.begin(), regions.end());
    BitRegions result;
    for (const auto [begin, end] : regions) {
        if (begin >= end) continue;
        if (!result.empty() && begin <= result.back().second)
            result.back().second = std::max(result.back().second, end);
        else result.emplace_back(begin, end);
    }
    return result;
}

BitRegions localRegions(const BitRegions& regions, uint32_t offset, uint32_t width)
{
    BitRegions result;
    for (const auto [begin, end] : regions) {
        const auto first = std::max(begin, offset), last = std::min(end, offset + width);
        if (first < last) result.emplace_back(first - offset, last - offset);
    }
    return result;
}

BitRegions subtractRegion(const BitRegions& regions, uint32_t offset, uint32_t width)
{
    BitRegions result;
    for (const auto [begin, end] : regions) {
        if (begin < offset) result.emplace_back(begin, std::min(end, offset));
        if (end > offset + width) result.emplace_back(std::max(begin, offset + width), end);
    }
    return result;
}

// A dynamic prefix index can select any suffix block. Union the observed
// offsets within those blocks without enumerating the array's dimensions.
BitRegions suffixRegions(const BitRegions& regions, uint32_t width)
{
    BitRegions result;
    if (!width) return result;
    for (const auto [begin, end] : regions) {
        if (end - begin >= width) return {{0, width}};
        const auto first = begin % width, length = end - begin;
        if (first + length <= width) result.emplace_back(first, first + length);
        else {
            result.emplace_back(first, width);
            result.emplace_back(0, first + length - width);
        }
    }
    return normalizeRegions(std::move(result));
}

struct StateUses {
    OperationId declaration;
    LogicalType type;
    InitSpec init;
    std::vector<OperationId> reads, writes;
    bool eligible = true;
    uint32_t used = 0;
};

bool stateReadKind(OperationKind kind)
{
    return kind == OperationKind::kRegisterReadPort || kind == OperationKind::kRegisterReadArrayPort ||
        kind == OperationKind::kLatchReadPort;
}

bool stateWriteKind(OperationKind kind)
{
    return kind == kWrite || kind == kWriteMask || kind == kWriteArray || kind == kWriteArrayMask ||
        kind == kFill || kind == kLatchWrite ||
        kind == OperationKind::kRegisterWritePort || kind == OperationKind::kRegisterWriteMaskPort ||
        kind == OperationKind::kRegisterWriteArrayPort || kind == OperationKind::kRegisterWriteArrayMaskPort ||
        kind == OperationKind::kRegisterFillPort;
}

// Return data/mask operands for both ordinary GRH writes and lowered GrhSIM
// writes.  The F22 passes run before conversion, so the ordinary port forms
// are the common case; retaining the lowered forms keeps the helper useful
// for standalone compatibility tests.
std::vector<std::size_t> stateWriteDataOperands(const Graph& graph, OperationId op)
{
    const auto kind = graph.opKind(op);
    if (kind == kWrite || kind == kWriteMask || kind == kWriteArray || kind == kWriteArrayMask ||
        kind == kFill || kind == kLatchWrite) {
        // Converted GrhSIM writers have [fire, updateCond, indices..., data,
        // mask?, events...].  The state data and mask are the only operands
        // whose width follows the used state prefix.
        const auto args = graph.opOperands(op);
        std::size_t eventCount = attribute<std::vector<std::string>>(graph, op, "eventEdge").value_or(std::vector<std::string>{}).size();
        const std::size_t eventStart = args.size() >= eventCount ? args.size() - eventCount : args.size();
        if (kind == kLatchWrite) return eventStart >= 3 ? std::vector<std::size_t>{eventStart - 2, eventStart - 1} : std::vector<std::size_t>{};
        if (kind == kWriteMask || kind == kWriteArrayMask)
            return eventStart >= 2 ? std::vector<std::size_t>{eventStart - 2, eventStart - 1} : std::vector<std::size_t>{};
        return eventStart >= 1 ? std::vector<std::size_t>{eventStart - 1} : std::vector<std::size_t>{};
    }
    const auto args = graph.opOperands(op);
    if (kind == OperationKind::kRegisterFillPort) return args.size() > 1 ? std::vector<std::size_t>{1} : std::vector<std::size_t>{};
    const auto eventStart = firstEventOperandIndex(graph, op);
    if (!eventStart) return {};
    if (kind == OperationKind::kRegisterWriteMaskPort || kind == OperationKind::kRegisterWriteArrayMaskPort ||
        kind == OperationKind::kLatchWritePort)
        return *eventStart >= 2 ? std::vector<std::size_t>{*eventStart - 2, *eventStart - 1} : std::vector<std::size_t>{};
    return *eventStart >= 1 ? std::vector<std::size_t>{*eventStart - 1} : std::vector<std::size_t>{};
}

struct StateTable {
    static constexpr uint32_t absent = std::numeric_limits<uint32_t>::max();
    std::vector<std::pair<OperationId, StateUses>> entries;
    // Invocation-local indices for the initial declarations and their ports.
    // New operations are never queried here; nothing survives a graph rewrite.
    std::vector<uint32_t> byOperation;

    auto begin() { return entries.begin(); }
    auto end() { return entries.end(); }
    StateUses& at(OperationId target) {
        const auto index = target.index < byOperation.size() ? byOperation[target.index] : absent;
        if (index == absent || entries[index].first != target)
            throw std::invalid_argument("State port target does not resolve");
        return entries[index].second;
    }
    StateUses& forPort(OperationId port) {
        const auto index = port.index < byOperation.size() ? byOperation[port.index] : absent;
        if (index == absent) throw std::invalid_argument("State port target does not resolve");
        return entries[index].second;
    }
};

StateTable stateUses(Scope& scope)
{
    auto& graph = scope.graph;
    StateTable states;
    if (!scope.partition.empty()) return states;
    uint32_t lastOperation = 0;
    for (const auto op : graph.operations()) {
        lastOperation = std::max(lastOperation, op.index);
        const auto kind = graph.opKind(op);
        if (kind != OperationKind::kRegister && kind != OperationKind::kLatch) continue;
        StateUses state{op, stateLogicalType(graph, op), stateInitSpec(graph, op)};
        // State demand is a low prefix of each logical leaf, in either logic
        // domain. Changing an array stride uses the same bounded per-cell
        // materialization as ordinary array values.
        state.eligible = scope.partition.empty() && state.type.kind == ValueType::Logic &&
            !exceedsArrayMaterializationBudget(state.type) &&
            // The reference treats memory readers as full-width sinks.
            // Only ordinary register arrays gain leaf narrowing here.
            (state.type.shape.empty() || !graph.opAttrRange(op).find("firrtl.memory"));
        // Scalar random initialization is width-parametric. Across array
        // cells a narrower random stream can consume different samples.
        for (const auto& step : state.init)
            state.eligible &= step.kind == InitKind::Constant ||
                (step.kind == InitKind::Random && state.type.shape.empty()) ||
                (step.kind == InitKind::Fill && !step.random);
        states.entries.emplace_back(op, std::move(state));
    }
    std::sort(states.entries.begin(), states.entries.end(), [](const auto& left, const auto& right) {
        return left.first.index < right.first.index;
    });
    states.byOperation.resize(static_cast<std::size_t>(lastOperation) + 1, StateTable::absent);
    for (uint32_t i = 0; i < states.entries.size(); ++i) states.byOperation[states.entries[i].first.index] = i;
    for (const auto op : graph.operations()) {
        const auto attrs = graph.opAttrRange(op);
        auto reference = attrs.find("regSymbol");
        std::string_view key = "regSymbol";
        if (!reference) { reference = attrs.find("latchSymbol"); key = "latchSymbol"; }
        if (!reference) continue;
        const auto symbol = reference->value().get<std::string>();
        if (!symbol) throw std::invalid_argument("Wrong attribute type: " + std::string(key));
        const auto target = graph.findOperation(*symbol);
        auto& state = states.at(target);
        states.byOperation[op.index] = states.byOperation[target.index];
        const auto kind = graph.opKind(op);
        state.eligible &= scope.contains(op);
        if (stateReadKind(kind)) state.reads.push_back(op);
        else if (stateWriteKind(kind)) state.writes.push_back(op);
        else state.eligible = false;
    }
    return states;
}

bool prefixValue(const Graph& graph, ValueId value) {
    return graph.valueType(value) == ValueType::Logic &&
        graph.valueShape(value).empty();
}

bool rebuildableArray(OperationKind kind)
{
    return kind == OperationKind::kConstant || kind == OperationKind::kAssign ||
        kind == OperationKind::kMux || kind == OperationKind::kArrayCreate ||
        kind == OperationKind::kCombArrayUpdate || kind == OperationKind::kSliceArray;
}

bool singletonArrayView(const Graph& graph, std::span<const ValueId> args,
                        std::span<const ValueId> results)
{
    if (args.size() != 1 || results.size() != 1 || !prefixValue(graph, results[0])) return false;
    const auto shape = graph.valueShape(args[0]);
    return graph.valueType(args[0]) == ValueType::Logic && !shape.empty() &&
        std::ranges::all_of(shape, [](int64_t size) { return size == 1; });
}

bool rebuildable(const Graph& graph, OperationKind kind, std::span<const ValueId> args,
                 std::span<const ValueId> results, bool twoStateSemantics)
{
    switch (kind) {
    case OperationKind::kConstant: case OperationKind::kSliceStatic: return true;
    case OperationKind::kAssign:
        return (args.size() == 1 && graph.valueShape(args[0]).empty()) ||
            singletonArrayView(graph, args, results);
    case OperationKind::kConcat:
        return std::all_of(args.begin(), args.end(), [&](auto value) { return graph.valueShape(value).empty(); });
    case OperationKind::kAdd: case OperationKind::kSub: case OperationKind::kMul: {
        // Simulation flattens X/Z to zero before arithmetic. A low result
        // prefix therefore depends only on the same operand prefixes.
        return results.size() == 1 && (twoStateSemantics ||
            (twoState(graph.valueLogicalType(results[0])) &&
             std::all_of(args.begin(), args.end(), [&](auto value) {
                 return twoState(graph.valueLogicalType(value));
             }))) &&
            std::all_of(args.begin(), args.end(), [&](auto value) {
                return prefixValue(graph, value);
            });
    }
    case OperationKind::kAnd: case OperationKind::kOr: case OperationKind::kXor: case OperationKind::kXnor:
    case OperationKind::kNot:
    case OperationKind::kShl: case OperationKind::kMux: case OperationKind::kReplicate:
        return std::all_of(args.begin(), args.end(), [&](auto value) { return prefixValue(graph, value); });
    default: return kind == kBitSelect || kind == kPrioritySelect;
    }
}

bool rebuildable(const Graph& graph, OperationId op, bool twoStateSemantics = false)
{
    const auto kind = graph.opKind(op);
    const auto args = graph.opOperands(op);
    const auto results = kind == OperationKind::kAdd || kind == OperationKind::kSub ||
        kind == OperationKind::kMul ? graph.opResults(op) : std::span<const ValueId>{};
    return rebuildable(graph, kind, args, results, twoStateSemantics);
}
}

bool mergeEquivalentStates(Scope& scope)
{
    if (!scope.partition.empty()) return false;
    auto& graph = scope.graph;
    auto states = stateUses(scope);
    std::unordered_map<std::string, OperationId> representatives;
    bool changed = false;
    for (auto& [target, state] : states) {
        if (!state.eligible || !state.type.shape.empty() || state.writes.size() != 1 || scope.anchored(state.writes[0])) continue;
        const auto writer = state.writes[0];
        std::ostringstream key;
        encode(key, state.type);
        for (const auto& step : state.init) encode(key, AttributeValue(step.value));
        key << static_cast<unsigned>(graph.opKind(writer)) << ';';
        for (const auto input : graph.opOperands(writer)) key << input.index << ',' << input.generation << ';';
        for (const auto entry : graph.opAttrRange(writer))
            if (entry.key() != "regSymbol" && entry.key() != "latchSymbol" && entry.key() != "writerOrder" &&
                entry.key() != kOriginModulesKey) { key << entry.key() << ':'; encode(key, entry.value()); }
        const auto [it, inserted] = representatives.emplace(key.str(), target);
        if (inserted) continue;
        const auto canonical = it->second;
        const auto name = std::string(graph.getOperation(canonical).symbolText());
        const auto reference = graph.opKind(target) == OperationKind::kLatch ? "latchSymbol" : "regSymbol";
        // Include the declaration kind in the equivalence check (register vs latch).
        if (graph.opKind(canonical) != graph.opKind(target)) continue;
        for (const auto read : state.reads) graph.setAttr(read, reference, name);
        mergeOrigins(graph, canonical, {target});
        const auto canonicalWriter = states.at(canonical).writes[0];
        mergeOrigins(graph, canonicalWriter, {writer});
        graph.eraseOp(writer);
        if (scope.anchored(target)) {
            const auto read = graph.createOperation(graph.opKind(target) == OperationKind::kLatch
                ? OperationKind::kLatchReadPort : OperationKind::kRegisterReadPort);
            const auto value = graph.createValue(state.type);
            graph.addResult(read, value); graph.setAttr(read, reference, name);
            inheritOrigin(graph, read, {target, canonical});
            replaceStateWithView(graph, target, value, 0);
        } else graph.eraseOp(target);
        changed = true;
    }
    return changed;
}

bool simplifyUsedBits(Scope& scope)
{
    auto& graph = scope.graph;
    std::vector<OperationId> buffer;
    const auto operations = scope.operationRange(buffer);
    if (!scope.partition.empty() && std::all_of(operations.begin(), operations.end(), [&](auto op) {
        return std::all_of(graph.opResults(op).begin(), graph.opResults(op).end(), [&](auto value) {
            return scope.exported(value) || scope.anchored(op);
        });
    })) return false; // All result bits are observable outside this leaf.
    struct ValueDemand {
        int32_t width = 0;
        uint32_t bits = 0;
        bool prefix = false;
        bool remembered = false;
    };
    // A whole-graph round touches virtually every value repeatedly. Its
    // indices remain local to this invocation; leaf scopes use a sparse table
    // so a one-op partition never allocates a whole-graph workspace.
    const bool dense = scope.partition.empty();
    uint32_t lastValue = 0, lastOperation = 0;
    if (dense) for (const auto op : operations) {
        lastOperation = std::max(lastOperation, op.index);
        for (const auto value : graph.opOperands(op)) lastValue = std::max(lastValue, value.index);
        for (const auto value : graph.opResults(op)) lastValue = std::max(lastValue, value.index);
    }
    std::vector<ValueDemand> denseOriginal(dense ? static_cast<std::size_t>(lastValue) + 1 : 0);
    std::unordered_map<ValueId, ValueDemand, ValueIdHash> sparseOriginal;
    // Scalar logic keeps the compact prefix table. Only aggregate values
    // needing disjoint cells allocate interval storage.
    std::unordered_map<ValueId, BitRegions, ValueIdHash> aggregateRegions;
    if (!dense) sparseOriginal.reserve(operations.size());
    const auto demand = [&](ValueId value) -> ValueDemand& {
        return dense ? denseOriginal.at(value.index) : sparseOriginal.at(value);
    };
    const auto remember = [&](ValueId value) {
        auto& entry = dense ? denseOriginal.at(value.index) : sparseOriginal[value];
        if (!entry.remembered) {
            const auto type = graph.valueLogicalType(value);
            entry.width = type.width;
            entry.prefix = type.kind == ValueType::Logic && type.shape.empty();
            entry.remembered = true;
        }
    };
    for (const auto op : operations) {
        for (const auto value : graph.opOperands(op)) remember(value);
        for (const auto value : graph.opResults(op)) remember(value);
    }
    // Array source projections are coordinate geometry, not arbitrary packed
    // bit ranges. A scalarized multi-cell endpoint cannot be prefix-narrowed
    // until a real coordinate projection can describe the retained cells.
    std::unordered_set<ValueId, ValueIdHash> fixedBindingWidths;
    for (const auto& binding : graph.semanticBindings()) {
        if (!binding.value) continue;
        const auto represented = binding.sourceBitWidth < 0 ? binding.sourceWidth : binding.sourceBitWidth;
        if (!prefixValue(graph, binding.value)) {
            if (represented != graph.valueLogicalType(binding.value).leafWidth())
                fixedBindingWidths.insert(binding.value);
            continue;
        }
        bool multipleCells = false;
        for (std::size_t axis = 0; axis < binding.shape.size(); ++axis)
            if (binding.shape[axis] > 1 &&
                (binding.projection.empty() || binding.projection[axis] < 0)) multipleCells = true;
        if (multipleCells || represented != graph.valueWidth(binding.value)) fixedBindingWidths.insert(binding.value);
    }
    auto states = stateUses(scope);
    for (auto& [target, state] : states) {
        if (scope.anchored(target)) state.eligible = false;
        const auto leaf = state.type.leafWidth();
        for (const auto read : state.reads)
            for (const auto result : graph.opResults(read)) {
                if (fixedBindingWidths.contains(result)) state.eligible = false;
                const auto type = graph.valueLogicalType(result);
                // Alternate tilings do not expose the declaration's leaf
                // coordinates. Keep their packed bitmap unchanged.
                if (!type.shape.empty() && type.leafWidth() != leaf) state.eligible = false;
                if (!state.type.shape.empty()) for (const auto& binding : graph.semanticBindingsForValue(result)) {
                    const auto represented = binding.sourceBitWidth < 0 ? binding.sourceWidth : binding.sourceBitWidth;
                    if (represented != leaf) state.eligible = false;
                }
            }
        for (const auto writer : state.writes) for (const auto index : stateWriteDataOperands(graph, writer)) {
            const auto value = graph.opOperands(writer)[index];
            const auto type = graph.valueLogicalType(value);
            if (!type.shape.empty() && type.leafWidth() != leaf) state.eligible = false;
        }
    }
    if (dense) for (const auto& binding : graph.semanticBindings()) {
        if (binding.operation && !binding.value && binding.role == SemanticBindingRole::MemoryStorage &&
            (graph.opKind(binding.operation) == OperationKind::kRegister || graph.opKind(binding.operation) == OperationKind::kLatch) &&
            binding.operation.index < states.byOperation.size() &&
            states.byOperation[binding.operation.index] != StateTable::absent) {
            auto& state = states.at(binding.operation);
            const auto represented = binding.sourceBitWidth < 0 ? binding.sourceWidth : binding.sourceBitWidth;
            if (represented != state.type.leafWidth()) state.eligible = false;
        }
        if (!binding.operation || !binding.value || !stateWriteKind(graph.opKind(binding.operation))) continue;
        auto& state = states.forPort(binding.operation);
        if (state.type.shape.empty()) continue;
        const auto operands = graph.opOperands(binding.operation);
        const auto dataOperands = stateWriteDataOperands(graph, binding.operation);
        if (std::none_of(dataOperands.begin(), dataOperands.end(), [&](std::size_t index) {
            return operands[index] == binding.value;
        })) continue;
        const auto leaf = state.type.leafWidth();
        const auto represented = binding.sourceBitWidth < 0 ? binding.sourceWidth : binding.sourceBitWidth;
        const bool singleLeaf = binding.shape.empty() ||
            (binding.projection.size() == binding.shape.size() &&
             std::all_of(binding.projection.begin(), binding.projection.end(), [](int64_t cell) { return cell >= 0; }));
        if (represented != leaf || (graph.valueWidth(binding.value) > leaf && singleLeaf)) state.eligible = false;
    }
    std::deque<OperationId> queue;
    std::unordered_set<OperationId, OperationIdHash> queued;
    if (!dense) queued.reserve(operations.size());
    std::vector<uint8_t> denseQueued(dense ? static_cast<std::size_t>(lastOperation) + 1 : 0);
    const auto enqueue = [&](OperationId op) {
        if (!op) return;
        if (dense) {
            if (!denseQueued.at(op.index)) { denseQueued[op.index] = 1; queue.push_back(op); }
        } else if (queued.insert(op).second) queue.push_back(op);
    };
    const auto raiseRegion = [&](ValueId value, const BitRegions& requested) {
        auto& valueDemand = demand(value);
        if (valueDemand.prefix) {
            uint32_t bits = 0;
            for (const auto [begin, end] : requested) {
                const auto limit = std::min<uint32_t>(end, valueDemand.width);
                if (begin < limit) bits = std::max(bits, limit);
            }
            if (bits <= valueDemand.bits) return;
            valueDemand.bits = bits;
        } else {
            BitRegions regions;
            for (const auto [begin, end] : requested) {
                const auto limit = std::min<uint32_t>(end, valueDemand.width);
                if (begin < limit) regions.emplace_back(begin, limit);
            }
            if (regions.empty()) return;
            auto& previous = aggregateRegions[value];
            regions.insert(regions.end(), previous.begin(), previous.end());
            regions = normalizeRegions(std::move(regions));
            if (regions == previous) return;
            previous = std::move(regions);
            valueDemand.bits = previous.back().second;
        }
        if (const auto producer = graph.valueDef(value); scope.contains(producer)) enqueue(producer);
    };
    const auto raise = [&](ValueId value, uint32_t bits) {
        // Legacy callers asking for an aggregate prefix require its whole
        // value. Cell-aware operations use raiseRegion explicitly.
        auto& valueDemand = demand(value);
        if (!valueDemand.prefix) {
            raiseRegion(value, {{0, static_cast<uint32_t>(valueDemand.width)}});
            return;
        }
        bits = std::min<uint32_t>(bits, valueDemand.width);
        if (bits <= valueDemand.bits) return;
        valueDemand.bits = bits;
        if (const auto producer = graph.valueDef(value); scope.contains(producer)) enqueue(producer);
    };
    const auto full = [&](ValueId value) { raise(value, demand(value).width); };
    const auto regionsFor = [&](ValueId value) -> BitRegions {
        const auto& entry = demand(value);
        if (entry.prefix) return entry.bits ? BitRegions{{0, entry.bits}} : BitRegions{};
        const auto found = aggregateRegions.find(value);
        return found == aggregateRegions.end() ? BitRegions{} : found->second;
    };
    for (const auto op : operations) {
        if (!scope.contains(op)) continue;
        const auto effect = operationEffect(graph, op);
        if (effect != OpEffect::Pure && effect != OpEffect::ReadState && effect != OpEffect::Declaration) enqueue(op);
        const auto operands = graph.opOperands(op);
        const bool retainedArrayRead = graph.opKind(op) == OperationKind::kSliceArray && !operands.empty() &&
            exceedsArrayMaterializationBudget(graph.valueLogicalType(operands.front()));
        for (const auto value : graph.opResults(op))
            if (scope.exported(value) || scope.anchored(op) || retainedArrayRead ||
                exceedsArrayMaterializationBudget(graph.valueLogicalType(value))) full(value);
    }
    while (!queue.empty()) {
        const auto op = queue.front(); queue.pop_front();
        if (dense) denseQueued[op.index] = 0; else queued.erase(op);
        const auto args = graph.opOperands(op), results = graph.opResults(op);
        const auto kind = graph.opKind(op);
        for (const auto result : results)
            if (fixedBindingWidths.contains(result) && demand(result).bits) full(result);
        uint32_t used = 0;
        for (const auto result : results) used = std::max(used, demand(result).bits);
        if (kind == OperationKind::kConstant) continue;
        if (stateReadKind(kind)) {
            // Array-read indices select storage rows; their high bits remain
            // observable even when the read result only needs a low prefix.
            for (const auto arg : args) full(arg);
            if (!scope.partition.empty()) continue;
            auto& state = states.forPort(op);
            used = 0;
            for (const auto result : results) {
                const auto regions = suffixRegions(regionsFor(result), state.type.leafWidth());
                if (!regions.empty()) used = std::max(used, regions.back().second);
            }
            if (used > state.used) {
                state.used = used;
                for (const auto writer : state.writes) if (scope.contains(writer)) enqueue(writer);
            }
            continue;
        }
        if (stateWriteKind(kind)) {
            if (!scope.partition.empty()) { for (const auto arg : args) full(arg); continue; }
            auto& state = states.forPort(op);
            const auto leaf = state.type.leafWidth();
            const auto dataOperands = stateWriteDataOperands(graph, op);
            for (std::size_t i = 0; i < args.size(); ++i) {
                if (!state.eligible || std::find(dataOperands.begin(), dataOperands.end(), i) == dataOperands.end()) {
                    full(args[i]);
                    continue;
                }
                BitRegions regions;
                if (state.used) for (uint32_t cell = 0; cell < static_cast<uint32_t>(demand(args[i]).width / leaf); ++cell)
                    regions.emplace_back(cell * leaf, cell * leaf + state.used);
                raiseRegion(args[i], regions);
            }
            continue;
        }
        if (used == 0 && operationEffect(graph, op) == OpEffect::Pure) continue;
        const auto resultRegions = [&]() { return results.empty() ? BitRegions{} : regionsFor(results[0]); };
        if (kind == OperationKind::kCombArrayUpdate) {
            const CombArrayUpdateView updates(graph, op);
            const auto shape = graph.valueShape(updates.base());
            std::vector<CombArrayUpdateEntry> updateEntries;
            for (const auto entry : updates) updateEntries.push_back(entry);
            auto prior = resultRegions();
            for (auto it = updateEntries.rbegin(); it != updateEntries.rend(); ++it) {
                if (prior.empty()) break;
                const auto enabled = ::wolvrix::lib::transform::detail::constantIndexImpl(graph, it->enable, true, scope.twoStateSemantics);
                if (enabled && *enabled == 0) continue;
                bool known = true, outOfBounds = false;
                uint64_t linear = 0;
                for (std::size_t axis = 0; axis < it->indices.size(); ++axis) {
                    const auto index = ::wolvrix::lib::transform::detail::constantIndexImpl(graph, it->indices[axis], true, scope.twoStateSemantics);
                    outOfBounds |= index && *index >= static_cast<uint64_t>(shape[axis]);
                    known &= index.has_value();
                    if (known && !outOfBounds) linear = linear * shape[axis] + *index;
                }
                if (outOfBounds) continue;
                const auto width = static_cast<uint32_t>(graph.valueWidth(it->data));
                const auto local = known ? localRegions(prior, static_cast<uint32_t>(linear * width), width) :
                    suffixRegions(prior, width);
                if (local.empty()) continue;
                full(it->enable);
                for (const auto index : it->indices) full(index);
                raiseRegion(it->data, local);
                if (known && enabled && *enabled == 1)
                    prior = subtractRegion(prior, static_cast<uint32_t>(linear * width), width);
            }
            raiseRegion(updates.base(), prior);
            continue;
        }
        if (kind == OperationKind::kSliceArray) {
            for (std::size_t i = 1; i < args.size(); ++i) full(args[i]);
            const auto shape = graph.valueShape(args[0]);
            uint64_t linear = 0, count = 1;
            bool known = true, outOfBounds = false;
            for (std::size_t axis = 0; axis + 1 < args.size(); ++axis) {
                const auto index = ::wolvrix::lib::transform::detail::constantIndexImpl(graph, args[axis + 1], true, scope.twoStateSemantics);
                count *= static_cast<uint64_t>(shape[axis]);
                outOfBounds |= index && *index >= static_cast<uint64_t>(shape[axis]);
                known &= index.has_value();
                if (known && !outOfBounds) linear = linear * shape[axis] + *index;
            }
            // Dynamic/out-of-range read behavior is not rewritten. Its
            // potential data dependencies remain conservative.
            if (outOfBounds) { full(args[0]); continue; }
            BitRegions source;
            const auto width = static_cast<uint32_t>(graph.valueWidth(results[0]));
            if (known) {
                for (const auto [begin, end] : resultRegions())
                    source.emplace_back(begin + linear * width, end + linear * width);
            } else if (count <= 256) {
                for (uint64_t cell = 0; cell < count; ++cell)
                    for (const auto [begin, end] : resultRegions())
                        source.emplace_back(begin + cell * width, end + cell * width);
            } else { full(args[0]); continue; }
            raiseRegion(args[0], source);
            continue;
        }
        if (kind == OperationKind::kArrayCreate) {
            uint32_t offset = 0;
            for (const auto arg : args) {
                raiseRegion(arg, localRegions(resultRegions(), offset, demand(arg).width));
                offset += demand(arg).width;
            }
            continue;
        }
        if (kind == OperationKind::kAssign && singletonArrayView(graph, args, results)) {
            // A single leaf has the same bit layout on either side of the view.
            raiseRegion(args[0], resultRegions());
            continue;
        }
        if (!results.empty() && !demand(results[0]).prefix &&
            (kind == OperationKind::kAssign || kind == OperationKind::kMux)) {
            const std::size_t firstData = kind == OperationKind::kMux ? 1 : 0;
            if (firstData) full(args[0]);
            for (std::size_t i = firstData; i < args.size(); ++i) {
                raiseRegion(args[i], resultRegions());
                if (graph.valueSigned(args[i]) && demand(args[i]).width > 0 &&
                    !resultRegions().empty() && resultRegions().back().second >
                        static_cast<uint32_t>(demand(args[i]).width))
                    raiseRegion(args[i], {{static_cast<uint32_t>(demand(args[i]).width - 1),
                                          static_cast<uint32_t>(demand(args[i]).width)}});
            }
            continue;
        }
        if (kind == OperationKind::kSliceStatic && !demand(args[0]).prefix) {
            const auto offset = static_cast<uint32_t>(attribute<int64_t>(graph, op, "sliceStart").value());
            BitRegions source;
            for (const auto [begin, end] : resultRegions()) source.emplace_back(begin + offset, end + offset);
            raiseRegion(args[0], source);
            continue;
        }
        if (!rebuildable(graph, kind, args, results, scope.twoStateSemantics) ||
            (results.size() && !demand(results[0]).prefix)) {
            for (const auto arg : args) full(arg);
            continue;
        }
        if (kind == OperationKind::kSliceStatic) {
            raise(args[0], attribute<int64_t>(graph, op, "sliceStart").value() + used);
        } else if (kind == OperationKind::kConcat) {
            uint32_t offset = 0;
            for (std::size_t i = args.size(); i-- > 0;) {
                if (used > offset) raise(args[i], used - offset);
                offset += demand(args[i]).width;
            }
        } else if (kind == OperationKind::kMux || kind == kPrioritySelect) {
            const auto count = kind == OperationKind::kMux ? 1 : (args.size() - 1) / 2;
            for (std::size_t i = 0; i < args.size(); ++i) i < count ? full(args[i]) : raise(args[i], used);
        } else if (kind == OperationKind::kShl) {
            const auto shift = ::wolvrix::lib::transform::detail::constantIndexImpl(
                graph, args[1], true, scope.twoStateSemantics);
            const auto sourceBits = shift ? used - static_cast<uint32_t>(std::min<uint64_t>(*shift, used)) : used;
            raise(args[0], sourceBits);
            full(args[1]);
        } else for (const auto arg : args) raise(arg, used);
    }

    bool changed = false;
    std::unordered_map<ValueId, uint32_t, ValueIdHash> narrowedValues;
    std::unordered_map<OperationId, uint32_t, OperationIdHash> stateWidth;
    for (auto& [target, state] : states) {
        const auto leaf = state.type.leafWidth();
        if (!state.eligible || state.used >= static_cast<uint32_t>(leaf)) continue;
        if (state.used == 0) {
            // UsedBits only records demand. The caller's explicit DCE owns
            // removal of an entirely unused state/write cone.
            continue;
        } else {
            const auto cells = state.type.width / leaf;
            auto type = state.type; type.width = cells * state.used;
            for (auto& step : state.init) if (step.kind == InitKind::Constant || step.kind == InitKind::Fill) {
                const auto initialWidth = step.kind == InitKind::Fill ? leaf : state.type.width;
                slang::SVInt bits;
                if (step.value == "x" || step.value == "'x") bits = slang::SVInt::createFillX(initialWidth, type.isSigned);
                else if (step.value == "z" || step.value == "'z") bits = slang::SVInt::createFillZ(initialWidth, type.isSigned);
                else if (step.value == "'1") bits = ~slang::SVInt(initialWidth, 0, type.isSigned);
                else if (step.value == "'0") bits = slang::SVInt(initialWidth, 0, type.isSigned);
                else bits = slang::SVInt::fromString(step.value);
                if (scope.twoStateSemantics || twoState(type)) bits.flattenUnknowns();
                bits.setSigned(type.isSigned);
                if (step.kind == InitKind::Fill) bits = bits.resize(leaf).resize(state.used);
                else {
                    bits = bits.resize(state.type.width);
                    std::vector<slang::SVInt> parts;
                    parts.reserve(cells);
                    for (int32_t cell = cells; cell-- > 0;)
                        parts.push_back(bits.slice(cell * leaf + state.used - 1, cell * leaf));
                    bits = slang::SVInt::concat(parts); bits.setSigned(type.isSigned);
                }
                step.value = bits.toString(slang::LiteralBase::Binary, true, bits.getBitWidth());
            }
            recordWidthNarrowing(graph, target, state.type.width, type.width);
            setStateLogicalType(graph, target, type); setStateInitSpec(graph, target, state.init);
            stateWidth.emplace(target, state.used); changed = true;
        }
    }
    std::unordered_map<OperationId, uint32_t, OperationIdHash> narrow;
    std::unordered_set<OperationId, OperationIdHash> narrowArrays;
    for (const auto op : operations) {
        if (!scope.contains(op)) continue;
        const auto results = graph.opResults(op);
        if (results.size() != 1) continue;
        const auto result = results[0];
        const auto& original = demand(result);
        uint32_t width = demand(result).bits;
        const auto kind = graph.opKind(op);
        if (!original.prefix && !graph.valueShape(result).empty() && rebuildableArray(kind) &&
            operationEffect(graph, op) == OpEffect::Pure && !scope.exported(result) &&
            !scope.anchored(op) && !fixedBindingWidths.contains(result)) {
            auto type = graph.valueLogicalType(result);
            const auto leaf = type.leafWidth();
            const auto regions = suffixRegions(regionsFor(result), leaf);
            const auto retained = regions.empty() ? 0u : regions.back().second;
            if (retained && retained < static_cast<uint32_t>(leaf)) {
                // Keep every coordinate. The retained low bits of each leaf
                // must move to a new stride; a packed low slice is incorrect.
                type.width = original.width / leaf * retained;
                recordWidthNarrowing(graph, op, original.width, type.width, result);
                graph.setValueLogicalType(result, type);
                narrowArrays.insert(op);
                narrowedValues.emplace(result, retained);
                changed = true;
            }
            continue;
        }
        if (stateReadKind(kind)) {
            if (!dense) continue;
            const auto target = states.forPort(op).declaration;
            if (!stateWidth.contains(target)) continue;
            width = original.width / states.at(target).type.leafWidth() * stateWidth.at(target);
        } else {
            const auto args = graph.opOperands(op);
            if ((!rebuildable(graph, kind, args, results, scope.twoStateSemantics) && kind != OperationKind::kSliceArray) ||
                operationEffect(graph, op) != OpEffect::Pure) continue;
        }
        if (!width || width >= static_cast<uint32_t>(original.width) ||
            (!original.prefix && !stateReadKind(kind)) ||
            scope.exported(result) || scope.anchored(op) || fixedBindingWidths.contains(result)) continue;
        auto type = graph.valueLogicalType(result);
        type.width = width;
        recordWidthNarrowing(graph, op, original.width, type.width, result);
        graph.setValueLogicalType(result, type);
        narrow.emplace(op, width);
        narrowedValues.emplace(result, stateReadKind(kind) ? stateWidth.at(states.forPort(op).declaration) : width);
        changed = true;
    }
    // Without a narrowed value or state, every operand already has its
    // original width. DCE is intentionally a separate pass boundary.
    if (!changed) return false;
    for (const auto& [value, width] : narrowedValues) {
        auto bindings = graph.semanticBindingsForValue(value);
        for (auto& binding : bindings) binding.sourceBitWidth = static_cast<int32_t>(width);
        if (!bindings.empty()) graph.replaceSemanticBindingsForValue(value, bindings);
    }
    std::unordered_map<OperationId, std::vector<SemanticBinding>, OperationIdHash> declarationBindings;
    for (const auto& binding : graph.semanticBindings()) {
        const auto found = stateWidth.find(binding.operation);
        if (found == stateWidth.end()) continue;
        auto updated = binding;
        if (!updated.value && updated.role == SemanticBindingRole::MemoryStorage)
            updated.sourceBitWidth = static_cast<int32_t>(found->second);
        declarationBindings[binding.operation].push_back(std::move(updated));
    }
    for (const auto& [target, bindings] : declarationBindings)
        graph.replaceSemanticBindingsForOperation(target, bindings, true);
    std::unordered_set<OperationId, OperationIdHash> narrowedWriters;
    for (auto& [target, state] : states)
        if (stateWidth.contains(target))
            for (const auto writer : state.writes) narrowedWriters.insert(writer);
    std::unordered_map<OperationId, std::vector<SemanticBinding>, OperationIdHash> writerBindings;
    for (const auto& binding : graph.semanticBindings())
        if (binding.operation && narrowedWriters.contains(binding.operation))
            writerBindings[binding.operation].push_back(binding);
    const auto resizeCells = [&](OperationId op, ValueId input, LogicalType target, int32_t packedStride = 0) {
        const auto source = graph.valueLogicalType(input);
        if (source == target) return input;
        const auto leaf = target.leafWidth();
        const auto cells = target.width / leaf;
        const auto stride = packedStride ? packedStride : source.shape.empty() ? source.width : source.leafWidth();
        // A type-only view keeps the packed bitmap. In particular a large
        // unchanged array must not gain one slice per cell just because a
        // signedness or scalar/array view differs.
        if (source.width == target.width && stride == leaf)
            return makeOperandOperation(graph, op, OperationKind::kAssign, target,
                                 std::array{input}, "used-bits");
        auto scalar = source;
        scalar.shape.clear();
        scalar.isSigned = false;
        const auto constant = [&](int32_t width, bool signFill) {
            auto type = scalar; type.width = width;
            if (signFill && source.isSigned) {
                auto bitType = scalar; bitType.width = 1;
                const auto sign = makeOperandOperation(graph, op, OperationKind::kSliceStatic, bitType,
                                               std::array{input}, "used-bits");
                graph.setAttr(graph.valueDef(sign), "sliceStart", int64_t{source.width - 1});
                graph.setAttr(graph.valueDef(sign), "sliceEnd", int64_t{source.width - 1});
                if (width == 1) return sign;
                const auto fill = makeOperandOperation(graph, op, OperationKind::kReplicate, type,
                                               std::array{sign}, "used-bits");
                graph.setAttr(graph.valueDef(fill), "rep", int64_t{width});
                return fill;
            }
            const auto zero = makeOperandOperation(graph, op, OperationKind::kConstant, type, {}, "used-bits");
            graph.setAttr(graph.valueDef(zero), "constValue",
                slang::SVInt(width, 0, false).toString(slang::LiteralBase::Hex, true, width));
            return zero;
        };
        std::vector<ValueId> parts;
        parts.reserve(cells);
        for (int32_t cell = cells; cell-- > 0;) {
            const int64_t offset = static_cast<int64_t>(cell) * stride;
            const auto keep = static_cast<int32_t>(std::min<int64_t>(std::min(leaf, stride),
                std::max<int64_t>(0, static_cast<int64_t>(source.width) - offset)));
            ValueId part;
            if (keep) {
                if (!offset && keep == source.width && source.shape.empty()) part = input;
                else {
                    auto type = scalar; type.width = keep;
                    part = makeOperandOperation(graph, op, OperationKind::kSliceStatic, type,
                                         std::array{input}, "used-bits");
                    graph.setAttr(graph.valueDef(part), "sliceStart", offset);
                    graph.setAttr(graph.valueDef(part), "sliceEnd", offset + keep - 1);
                }
            }
            if (keep < leaf) {
                const auto high = constant(leaf - keep, source.shape.empty());
                if (!keep) part = high;
                else {
                    auto type = scalar; type.width = leaf;
                    part = makeOperandOperation(graph, op, OperationKind::kConcat, type,
                                         std::array{high, part}, "used-bits");
                }
            }
            parts.push_back(part);
        }
        // Concat bit order is high-first, while array coordinate zero is low.
        auto packed = target; packed.shape.clear(); packed.isSigned = false;
        const auto value = parts.size() == 1 ? parts.front() :
            makeOperandOperation(graph, op, OperationKind::kConcat, packed, parts, "used-bits");
        return graph.valueLogicalType(value) == target ? value :
            makeOperandOperation(graph, op, OperationKind::kAssign, target, std::array{value}, "used-bits");
    };
    // Helpers can relocate graph storage. Keep an owned snapshot, reusing its
    // allocation across the original operations.
    std::vector<ValueId> args;
    for (const auto op : operations) {
        if (!scope.contains(op)) continue;
        const auto kind = graph.opKind(op);
        const auto operands = graph.opOperands(op);
        args.assign(operands.begin(), operands.end());
        const auto results = graph.opResults(op);
        if (kind == OperationKind::kCombArrayUpdate) {
            const auto type = graph.valueLogicalType(results[0]);
            const CombArrayUpdateView updates(graph, op);
            std::vector<CombArrayUpdateEntry> entries;
            for (const auto entry : updates) entries.push_back(entry);
            replaceNarrowedOperand(graph, op, 0, resizeCells(op, args[0], type));
            std::size_t slot = 1;
            for (const auto& entry : entries) {
                auto suffix = type;
                for (std::size_t axis = 0; axis < entry.indices.size(); ++axis) suffix.width /= suffix.shape[axis];
                suffix.shape.erase(suffix.shape.begin(), suffix.shape.begin() + entry.indices.size());
                const auto dataSlot = slot + entry.indices.size() + 1;
                replaceNarrowedOperand(graph, op, dataSlot, resizeCells(op, args[dataSlot], suffix));
                slot = dataSlot + 1;
            }
            continue;
        }
        if (kind == OperationKind::kArrayCreate) {
            auto element = graph.valueLogicalType(results[0]);
            element.width /= element.shape.front(); element.shape.erase(element.shape.begin());
            for (std::size_t i = 0; i < args.size(); ++i)
                replaceNarrowedOperand(graph, op, i, resizeCells(op, args[i], element));
            continue;
        }
        if (kind == OperationKind::kSliceArray && results.size() == 1) {
            auto source = graph.valueLogicalType(args[0]);
            source.width = source.width / source.leafWidth() * graph.valueLogicalType(results[0]).leafWidth();
            replaceNarrowedOperand(graph, op, 0, resizeCells(op, args[0], source));
            continue;
        }
        if (results.size() == 1 && !graph.valueShape(results[0]).empty() &&
            (kind == OperationKind::kAssign || kind == OperationKind::kMux)) {
            const auto type = graph.valueLogicalType(results[0]);
            const auto first = kind == OperationKind::kMux ? 1u : 0u;
            for (std::size_t i = first; i < args.size(); ++i) {
                if (graph.valueWidth(args[i]) == demand(args[i]).width &&
                    type.width == demand(results[0]).width) continue;
                const auto cells = type.width / type.leafWidth();
                const auto resultStride = demand(results[0]).width / cells;
                const auto inputType = graph.valueLogicalType(args[i]);
                auto input = args[i];
                if (!inputType.shape.empty() && resultStride !=
                    demand(args[i]).width / (inputType.width / inputType.leafWidth())) {
                    // A view can repartition the packed bitmap into different
                    // cells. Restore its source layout before selecting the
                    // result cells; their narrowed strides are unrelated.
                    auto original = inputType;
                    original.width = demand(args[i]).width;
                    input = resizeCells(op, input, original);
                    auto packed = original;
                    packed.shape.clear();
                    input = makeOperandOperation(graph, op, OperationKind::kAssign, packed,
                                          std::array{input}, "used-bits");
                }
                const auto stride = graph.valueShape(input).empty() ? resultStride : 0;
                replaceNarrowedOperand(graph, op, i, resizeCells(op, input, type, stride));
            }
            continue;
        }
        if (narrowArrays.contains(op) && kind == OperationKind::kConstant) {
            const auto result = results[0];
            const auto type = graph.valueLogicalType(result);
            auto bits = slang::SVInt::fromString(attribute<std::string>(graph, op, "constValue").value());
            if (scope.twoStateSemantics || twoState(type)) bits.flattenUnknowns();
            bits.setSigned(type.isSigned); bits = bits.resize(demand(result).width);
            const auto cells = type.width / type.leafWidth(), stride = demand(result).width / cells;
            std::vector<slang::SVInt> parts;
            parts.reserve(cells);
            for (int32_t cell = cells; cell-- > 0;)
                parts.push_back(bits.slice(cell * stride + type.leafWidth() - 1, cell * stride));
            bits = slang::SVInt::concat(parts); bits.setSigned(type.isSigned);
            graph.setAttr(op, "constValue", bits.toString(slang::LiteralBase::Binary, true, type.width));
            continue;
        }
        if (stateWriteKind(kind) && dense) {
            const auto& state = states.forPort(op);
            const auto found = stateWidth.find(state.declaration);
            if (found != stateWidth.end()) {
                for (const auto index : stateWriteDataOperands(graph, op))
                    if (index < args.size()) {
                        ValueId replacement;
                        if (state.type.shape.empty()) replacement = lowOperandBits(graph, op, args[index], found->second, "used-bits");
                        else {
                            auto target = graph.valueLogicalType(args[index]);
                            target.shape = state.type.shape;
                            auto suffixWidth = state.type.width;
                            while (suffixWidth > demand(args[index]).width && !target.shape.empty()) {
                                suffixWidth /= target.shape.front();
                                target.shape.erase(target.shape.begin());
                            }
                            const auto leaf = state.type.leafWidth();
                            target.width = demand(args[index]).width / leaf * found->second;
                            // A flat operand still contains the old packed
                            // leaf stride, even if its demanded prefix shrank.
                            replacement = resizeCells(op, args[index], target,
                                graph.valueShape(args[index]).empty() ? leaf : 0);
                        }
                        replaceNarrowedOperand(graph, op, index, replacement);
                        if (replacement != args[index]) {
                            // The binding describes this writer's sampled RHS,
                            // not every other user of the old data value.
                            auto& bindings = writerBindings[op];
                            bool rebound = false;
                            for (auto& binding : bindings)
                                if (binding.role == SemanticBindingRole::RegisterNext && binding.value == args[index]) {
                                    binding.value = replacement;
                                    binding.sourceBitWidth = static_cast<int32_t>(found->second);
                                    rebound = true;
                                }
                            if (rebound) graph.replaceSemanticBindingsForOperation(op, bindings, true);
                        }
                    }
                continue;
            }
        }
        if (kind == OperationKind::kAssign && singletonArrayView(graph, args, results)) {
            const auto width = graph.valueWidth(results[0]);
            if (graph.valueWidth(args[0]) != width) {
                auto type = graph.valueLogicalType(args[0]);
                type.width = width;
                const auto resized = resizeCells(op, args[0], type);
                moveAssignmentSourceToSlice(graph, op, args[0], resized);
                replaceNarrowedOperand(graph, op, 0, resized);
            }
            continue;
        }
        // A packed/non-array consumer still addresses the original layout.
        // Recreate only its discarded high bits; observed bits never change.
        for (std::size_t i = 0; i < args.size(); ++i) {
            if (graph.valueShape(args[i]).empty() || graph.valueWidth(args[i]) == demand(args[i]).width) continue;
            auto original = graph.valueLogicalType(args[i]); original.width = demand(args[i]).width;
            replaceNarrowedOperand(graph, op, i, resizeCells(op, args[i], original));
        }
        if (stateWriteKind(kind)) continue;
        if (graph.opResults(op).size() != 1) continue;
        const auto width = graph.valueWidth(graph.opResults(op)[0]);
        if (!rebuildable(graph, op, scope.twoStateSemantics)) continue;
        if (kind == OperationKind::kConstant) {
            if (narrow.contains(op)) {
                auto bits = slang::SVInt::fromString(attribute<std::string>(graph, op, "constValue").value());
                if (scope.twoStateSemantics || twoState(graph.valueLogicalType(graph.opResults(op)[0]))) bits.flattenUnknowns();
                bits.setSigned(graph.valueSigned(graph.opResults(op)[0])); bits = bits.resize(width);
                graph.setAttr(op, "constValue", bits.toString(slang::LiteralBase::Binary, true, bits.getBitWidth()));
            }
        } else if (kind == OperationKind::kSliceStatic) {
            const auto start = attribute<int64_t>(graph, op, "sliceStart").value();
            const auto result = graph.opResults(op)[0];
            const auto source = args[0];
            if (narrow.contains(op)) graph.setAttr(op, "sliceEnd", start + width - 1);
            if (start == 0 && width > 0 && width < demand(source).width &&
                attribute<int64_t>(graph, op, "sliceEnd") == width - 1 && prefixValue(graph, result) &&
                prefixValue(graph, source) && graph.valueWidth(source) == width &&
                graph.valueDomain(source) == graph.valueDomain(result)) {
                // Preserve the result anchor and its named source at operand zero.
                recordOperationRewrite(graph, op, "narrowed_slice_to_assign", result);
                rewrite(graph, op, OperationKind::kAssign, args);
                graph.setAttr(op, kNarrowedSliceReference, true);
            }
        } else if (kind == OperationKind::kConcat) {
            int32_t remaining = width;
            std::vector<ValueId> parts;
            for (std::size_t i = args.size(); i-- > 0 && remaining > 0;) {
                const auto keep = std::min(remaining, demand(args[i]).width);
                parts.push_back(lowOperandBits(graph, op, args[i], keep, "used-bits")); remaining -= keep;
            }
            std::reverse(parts.begin(), parts.end());
            if (narrow.contains(op) && parts.size() == 1 && parts.front() == args.back() &&
                graph.sameValueType(parts.front(), graph.opResults(op)[0])) {
                // Erase the discarded high operands so the surviving named use
                // moves with its operand to slot zero.
                constexpr std::string_view reason = "narrowed_concat_to_assign";
                recordOperationRewrite(graph, op, reason, graph.opResults(op).front());
                recordOperandSelection(graph, op, args.size() - 1, reason);
                for (std::size_t i = args.size() - 1; i > 0; --i)
                    graph.eraseOperand(op, i - 1);
                rewrite(graph, op, OperationKind::kAssign, parts);
                changed = true;
            } else if (parts != args) {
                recordOperandReplacement(graph, op, parts, "narrowed_concat_operands");
                replaceOperands(graph, op, parts);
                changed = true;
            }
        } else if (kind == OperationKind::kReplicate && narrow.contains(op)) {
            const auto stride = demand(args[0]).width;
            if (width <= stride) {
                const std::array replacement{lowOperandBits(graph, op, args[0], width, "used-bits")};
                constexpr std::string_view reason = "narrowed_replicate_to_assign";
                recordOperationRewrite(graph, op, reason, graph.opResults(op).front());
                recordOperandReplacement(graph, op, replacement, reason);
                rewrite(graph, op, OperationKind::kAssign, replacement);
            }
            else if (width % stride == 0) graph.setAttr(op, "rep", static_cast<int64_t>(width / stride));
            else {
                auto type = graph.valueLogicalType(graph.opResults(op)[0]); type.width = width - width % stride;
                const auto low = makeOperandOperation(graph, op, OperationKind::kReplicate, type,
                                               std::array{args[0]}, "used-bits");
                graph.setAttr(graph.valueDef(low), "rep", static_cast<int64_t>(width / stride));
                const auto high = lowOperandBits(graph, op, args[0], width % stride, "used-bits");
                const std::array replacement{high, low};
                constexpr std::string_view reason = "narrowed_replicate_to_concat";
                recordOperationRewrite(graph, op, reason, graph.opResults(op).front());
                recordOperandReplacement(graph, op, replacement, reason);
                rewrite(graph, op, OperationKind::kConcat, replacement);
            }
        } else if (kind == OperationKind::kShl) {
            // Keep the operand wide enough for the retained bits to survive
            // the shift after its producer drops unused high bits.
            const auto source = args[0];
            auto type = graph.valueLogicalType(source);
            type.width = std::min<int32_t>(width, demand(source).width);
            if (graph.valueWidth(source) < type.width) {
                replaceNarrowedOperand(graph, op, 0, resizeCells(op, source, type));
            } else if (narrow.contains(op)) {
                const auto low = lowOperandBits(graph, op, source, width, "used-bits");
                if (low != source) replaceNarrowedOperand(graph, op, 0, low);
            }
        } else if (narrow.contains(op)) {
            const auto count = kind == OperationKind::kMux ? 1 : kind == kPrioritySelect ? (args.size() - 1) / 2 : 0;
            for (std::size_t i = count; i < args.size(); ++i) {
                const auto low = lowOperandBits(graph, op, args[i], width, "used-bits");
                if (low == args[i]) continue;
                // Keep the named reference behind the real truncation, where RHS
                // analysis sees the slice before it reaches the original source.
                if (kind == OperationKind::kAssign) moveAssignmentSourceToSlice(graph, op, args[i], low);
                replaceNarrowedOperand(graph, op, i, low);
            }
        }
    }
    return changed;
}

} // namespace wolvrix::lib::transform::grhsim::detail

namespace wolvrix::lib::transform::grhsim {
namespace {
using namespace grh;

void requireGrhWhole(Graph& graph)
{
    if (graph.metadata(kStage))
        throw std::invalid_argument("used-bits requires an unpartitioned GRH graph before grh-to-grhsim");
    for (const auto op : graph.operations())
        if (attribute<std::vector<std::string>>(graph, op, kPartition))
            throw std::invalid_argument("used-bits requires an unpartitioned GRH graph");
}

Graph& selectGrhGraph(Design& design, std::string_view top)
{
    if (top.empty()) {
        if (design.topGraphs().size() != 1) throw std::invalid_argument("Select exactly one top graph with -top");
        top = design.topGraphs()[0];
    }
    auto* graph = design.findGraph(top);
    if (!graph) throw std::invalid_argument("Top graph does not exist: " + std::string(top));
    return *graph;
}

void verifyWhole(Graph& graph)
{
    if (const auto problem = verifyGraph(graph); !problem.empty()) throw std::invalid_argument(problem);
    for (const auto op : graph.operations())
        if (const auto problem = verifyOpDescriptor(graph, op); !problem.empty())
            throw std::invalid_argument(problem);
    if (const auto problems = graph.validateSemanticTree(); !problems.empty())
        throw std::invalid_argument(problems.front());
    if (const auto problems = graph.validateSemanticBindings(); !problems.empty())
        throw std::invalid_argument(problems.front());
}

} // namespace

UsedBitsPass::UsedBitsPass(UsedBitsOptions options)
    : Pass("used-bits", "used-bits", "GSIM-compatible backward used-bit analysis"),
      options_(std::move(options))
{}

bool UsedBitsPass::supportsDialect(std::string_view dialect) const noexcept
{
    return detail::supports(dialect);
}

PassResult UsedBitsPass::run()
{
    PassResult result;
    try {
        auto& graph = selectGrhGraph(design(), options_.top);
        requireGrhWhole(graph);
        verifyWhole(graph);
        SemanticNodeEvolution evolution(graph, {}, id(), {}, true);
        evolution.begin("used-bit-narrowing");
        const auto beforeOperations = graph.operations().size();
        const auto beforeValues = graph.values().size();
        std::size_t beforeWidth = 0;
        for (const auto value : graph.values()) beforeWidth += static_cast<std::size_t>(std::max(0, graph.valueWidth(value)));

        // See ExprOptPass: an empty anchor set is the F22 default.  The
        // operation/value roots used by GSIM are represented by ports,
        // state/effect operations and exported values in Scope itself.
        const std::unordered_set<uint32_t> noAnchors;
        const auto* anchors = keepDeclaredSymbols() ? nullptr : &noAnchors;
        detail::Scope scope(graph, {}, std::nullopt, anchors, nullptr, true);
        scope.twoStateSemantics = options_.twoState;
        const bool narrowed = detail::simplifyUsedBits(scope);
        std::size_t afterWidth = 0;
        for (const auto value : graph.values()) afterWidth += static_cast<std::size_t>(std::max(0, graph.valueWidth(value)));
        result.changed = narrowed || beforeOperations != graph.operations().size() ||
            beforeValues != graph.values().size() || beforeWidth != afterWidth;
        verifyWhole(graph);
        evolution.finish();
        const auto summary = "narrowed=" + std::to_string(narrowed ? 1 : 0) +
            " operations=" + std::to_string(beforeOperations) + "->" + std::to_string(graph.operations().size()) +
            " values=" + std::to_string(beforeValues) + "->" + std::to_string(graph.values().size()) +
            " width-sum=" + std::to_string(beforeWidth) + "->" + std::to_string(afterWidth) +
            " semantic-pruned=0";
        info(summary);
        logInfo(summary);
    } catch (const std::exception& error) {
        this->error(error.what());
        result.failed = true;
    }
    return result;
}

} // namespace wolvrix::lib::transform::grhsim
