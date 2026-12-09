#include "transform/reg_to_mem.hpp"

#include "constant_index.hpp"
#include "core/attributes.hpp"
#include "core/detail/repcut_pgo_provenance.hpp"
#include "core/detail/rewrite_provenance.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "input_validation.hpp"
#include "scalar-logic.hpp"
#include "transform/accumulate_sink.hpp"

#include <algorithm>
#include <bit>
#include <limits>
#include <map>
#include <optional>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace wolvrix::lib::transform {
namespace {

using namespace core;
namespace grh = dialect::grh;
namespace ops = grh::op;
constexpr std::string_view kPassId = "reg-to-mem";

struct Writer {
    OperationId operation;
    int64_t order;
};

struct State {
    LogicalType type;
    std::vector<OperationId> readers;
    std::vector<Writer> writers;
    std::optional<std::string> init;
    bool supported = true;
};

struct Lookup {
    OperationId operation;
    ValueId index;
};

struct Anchor {
    OperationId operation;
    std::vector<OperationId> rows; // low bits first
    LogicalType rowType;
    bool exact = false;
    bool indexed = false;
    std::vector<OperationId> views;
    std::vector<Lookup> directLookups;
};

using StateMap = std::unordered_map<OperationId, State, OperationIdHash>;
using OperationSet = std::unordered_set<OperationId, OperationIdHash>;
using StringSet = std::unordered_set<std::string>;

std::optional<std::string_view> stringAttr(const Graph& graph, OperationId id, std::string_view key)
{
    const auto attr = graph.opAttrRange(id).find(key);
    return attr ? attr->value().get<std::string>() : std::nullopt;
}

// XMR paths can address a declaration in any graph. Include the flattened
// spelling of generate scopes as well as the leaf spelling used by xmr-resolve.
StringSet xmrTargets(const Design& design)
{
    StringSet targets;
    for (const auto& [_, graph] : design.graphs()) {
        for (const auto id : graph->operations()) {
            const auto kind = graph->opKind(id);
            if (kind != ops::xmrRead && kind != ops::xmrWrite) continue;
            const auto path = stringAttr(*graph, id, "xmrPath");
            if (!path) continue;
            std::string suffix;
            auto remaining = *path;
            while (!remaining.empty()) {
                const auto split = remaining.rfind('.');
                auto segment = split == std::string_view::npos ? remaining : remaining.substr(split + 1);
                remaining = split == std::string_view::npos ? std::string_view{} : remaining.substr(0, split);
                if (segment.empty()) continue;
                if (suffix.empty()) targets.emplace(segment);
                std::string part(segment);
                if (const auto bracket = part.find('['); bracket != std::string::npos && part.back() == ']') {
                    part[bracket] = '$';
                    part.pop_back();
                }
                suffix = suffix.empty() ? std::move(part) : part + "$" + suffix;
                targets.emplace(suffix);
            }
        }
    }
    return targets;
}

bool protectedSymbol(const Graph& graph, SymbolId symbol, const StringSet& targets, bool keepDeclared)
{
    if (!symbol.valid()) return false;
    return (keepDeclared && graph.isDeclaredSymbol(symbol)) ||
           (!targets.empty() && targets.contains(std::string(graph.symbolText(symbol))));
}

bool uniqueRows(std::span<const OperationId> rows)
{
    OperationSet unique;
    return std::ranges::all_of(rows, [&](auto row) { return unique.insert(row).second; });
}

std::span<const OperationId> storageRows(std::span<const OperationId> packed, std::size_t minRows)
{
    if (uniqueRows(packed)) return packed;

    const auto repeat = std::find(packed.begin() + 1, packed.end(), packed.front());
    const auto period = static_cast<std::size_t>(repeat - packed.begin());
    if (repeat != packed.end() && period >= minRows && packed.size() % period == 0 &&
        uniqueRows(packed.first(period))) {
        const auto matches = [&](std::size_t offset) {
            return std::ranges::equal(packed.first(period), packed.subspan(offset, period));
        };
        bool repeated = true;
        for (std::size_t offset = period; offset < packed.size(); offset += period) {
            if (!matches(offset)) {
                repeated = false;
                break;
            }
        }
        if (repeated) return packed.first(period);
    }

    // Retain one copy of each repeated edge. The original packed view keeps
    // every occurrence, with the repeated reads redirected to their own row.
    while (packed.size() > minRows && packed[0] == packed[1]) packed = packed.subspan(1);
    while (packed.size() > minRows && packed.back() == packed[packed.size() - 2])
        packed = packed.first(packed.size() - 1);
    return uniqueRows(packed) ? packed : std::span<const OperationId>{};
}

ValueId scaledIndex(const Graph& graph, ValueId offset, int32_t rowWidth)
{
    if (rowWidth == 1) return offset;
    const auto producer = graph.valueDef(offset);
    if (!producer) return {};
    const auto operands = graph.opOperands(producer);
    if (operands.size() != 2) return {};
    const auto kind = graph.opKind(producer);
    if (kind == ops::mul) {
        for (std::size_t i = 0; i < operands.size(); ++i) {
            if (detail::constantIndex(graph, operands[i]) == static_cast<uint64_t>(rowWidth))
                return operands[1 - i];
        }
    }
    if (kind == ops::shl && std::has_single_bit(static_cast<uint32_t>(rowWidth)) &&
        detail::constantIndex(graph, operands[1]) ==
            static_cast<uint64_t>(std::countr_zero(static_cast<uint32_t>(rowWidth))))
        return operands[0];
    return {};
}

std::optional<uint64_t> maximumIndex(const Graph& graph, ValueId index)
{
    if (graph.valueType(index) != ValueType::Logic || !graph.valueShape(index).empty()) return {};
    if (const auto constant = detail::boundedConstantIndex(graph, index)) return constant;
    if (graph.valueSigned(index)) return {};
    return detail::indexMask(graph.valueWidth(index));
}

void findLookups(const Graph& graph, ValueId packed, Anchor& anchor, std::size_t packedRows)
{
    std::unordered_set<ValueId, ValueIdHash> seen{packed};
    std::vector<ValueId> pending{packed};
    while (!pending.empty()) {
        const auto base = pending.back();
        pending.pop_back();
        for (const auto user : graph.valueUsers(base)) {
            if (user.operandIndex != 0) continue;
            const auto results = graph.opResults(user.operation);
            if (results.size() != 1) continue;
            const auto result = results.front();
            const auto kind = graph.opKind(user.operation);
            if (kind == ops::assign && graph.valueWidth(base) == graph.valueWidth(result) &&
                graph.valueType(base) == graph.valueType(result) &&
                graph.valueDomain(base) == graph.valueDomain(result) && seen.insert(result).second) {
                anchor.views.push_back(user.operation);
                pending.push_back(result);
                continue;
            }
            if (kind != ops::sliceArray && kind != ops::sliceDynamic) continue;
            const auto layout = graph.valueShape(base);
            const auto operands = graph.opOperands(user.operation);
            if (operands.size() != 2 || graph.valueWidth(result) != anchor.rowType.width ||
                graph.valueType(result) != anchor.rowType.kind || graph.valueDomain(result) != anchor.rowType.domain ||
                !graph.valueShape(result).empty()) continue;
            const auto offset = operands[1];
            if (!offset || graph.valueType(offset) != ValueType::Logic) continue;
            auto index = offset;
            if (kind == ops::sliceArray) {
                if (layout.size() != 1 || layout.front() != static_cast<int64_t>(packedRows)) continue;
            } else {
                if (readAttribute<int64_t>(graph, user.operation, "sliceWidth") != anchor.rowType.width) continue;
                index = scaledIndex(graph, offset, anchor.rowType.width);
                if (!index) continue;
            }
            anchor.indexed = true;
            if (!anchor.exact || graph.valueSigned(index)) continue;
            const auto max = maximumIndex(graph, index);
            if (!max || *max >= packedRows) continue;
            const auto width = static_cast<uint64_t>(anchor.rowType.width);
            // Array state lookup and packed slicing can differ outside bounds.
            // The packed multiply or shift must also represent the full offset.
            if (kind == ops::sliceDynamic &&
                (*max > detail::indexMask(graph.valueWidth(offset)) / width ||
                 graph.valueSigned(offset) ||
                 (graph.valueDomain(offset) == LogicDomain::TwoState &&
                  graph.valueDomain(index) == LogicDomain::FourState))) continue;
            anchor.directLookups.push_back({user.operation, index});
        }
    }
}

std::optional<Anchor> findAnchor(const Graph& graph, OperationId id, std::size_t minRows)
{
    const auto kind = graph.opKind(id);
    if (kind != ops::concat && kind != ops::arrayCreate) return {};
    const auto inputs = graph.opOperands(id);
    const auto results = graph.opResults(id);
    if (inputs.size() < minRows || results.size() != 1) return {};

    std::vector<OperationId> packed;
    packed.reserve(inputs.size());
    std::optional<LogicalType> rowType;
    bool sharedRead = false;
    for (const ValueId input : inputs) {
        if (!input) return {};
        const auto reader = graph.valueDef(input);
        if (!reader || graph.opKind(reader) != ops::registerReadPort) return {};
        const auto target = stringAttr(graph, reader, "regSymbol");
        if (!target) return {};
        const auto decl = graph.findOperation(*target);
        if (!decl || graph.opKind(decl) != ops::registerDecl) return {};
        const auto type = graph.valueLogicalType(input);
        if (type.kind != ValueType::Logic || type.width <= 0 || !type.shape.empty() ||
            (rowType && *rowType != type)) return {};
        rowType = type;
        packed.push_back(decl);
        sharedRead |= graph.valueUsers(input).size() > 1;
    }

    const auto result = results.front();
    if (graph.valueType(result) != rowType->kind || graph.valueDomain(result) != rowType->domain ||
        inputs.size() > static_cast<std::size_t>(std::numeric_limits<int32_t>::max() / rowType->width) ||
        graph.valueWidth(result) != static_cast<int32_t>(inputs.size() * rowType->width)) return {};
    if (kind == ops::concat) std::ranges::reverse(packed);
    const auto rows = storageRows(packed, minRows);
    if (rows.empty()) return {};
    Anchor anchor{.operation = id, .rows = {rows.begin(), rows.end()}, .rowType = *rowType,
                  .exact = rows.size() == packed.size()};
    findLookups(graph, result, anchor, packed.size());
    const auto sharedView = graph.valueUsers(result).size() > 1;
    if (kind == ops::concat && anchor.exact && !anchor.indexed && !sharedRead && !sharedView)
        return {};
    return anchor;
}

bool declarationMetadataSupported(const Graph& graph, OperationId id)
{
    for (const auto attr : graph.opAttrRange(id)) {
        const auto key = attr.key();
        if (key == "width" || key == "isSigned" || key == "shape" || key == "valueType" ||
            key == "domain" || key == core::detail::kOriginModulesKey || key.starts_with("initSpec")) continue;
        // A storage declaration has no PGO work row. Rewritten readers and
        // writers keep their own identity attributes on their original ops.
        if (key == core::detail::repcut_pgo::kOperationIdentityAttr && attr.value().get<int64_t>()) continue;
        return false;
    }
    return true;
}

void collectStatePorts(const Graph& graph, StateMap& states)
{
    for (const auto id : graph.operations()) {
        const auto attr = graph.opAttrRange(id).find("regSymbol");
        const auto symbol = attr ? attr->value().get<std::string>() : std::nullopt;
        if (!symbol) continue;
        const auto iter = states.find(graph.findOperation(*symbol));
        if (iter == states.end()) continue;
        auto& state = iter->second;
        const auto kind = graph.opKind(id);
        if (kind == ops::registerReadPort) {
            state.readers.push_back(id);
        } else if (kind == ops::registerWritePort || kind == ops::registerWriteMaskPort ||
                   kind == ops::registerFillPort) {
            const auto order = readAttribute<int64_t>(graph, id, "writerOrder");
            const auto edge = graph.opAttrRange(id).find("eventEdge");
            const auto edges = edge ? edge->value().get<std::vector<std::string>>() : std::nullopt;
            const auto eventStart = grh::firstEventOperandIndex(graph, id);
            if (readAttribute<bool>(graph, id, kAccumulateAttr).value_or(false) ||
                !order || *order < 0 || !eventStart || !edges || edges->empty() ||
                *eventStart + edges->size() != graph.opOperands(id).size() ||
                !graph.opResults(id).empty()) {
                state.supported = false;
                continue;
            }
            state.writers.push_back({id, *order});
        } else {
            state.supported = false;
        }
    }
}

bool validateState(const Graph& graph, OperationId id, State& state, const StringSet& xmr, bool keepDeclared)
{
    if (!state.supported || protectedSymbol(graph, graph.operationSymbol(id), xmr, keepDeclared) ||
        !declarationMetadataSupported(graph, id)) return false;
    state.type = grh::stateLogicalType(graph, id);
    const auto& type = state.type;
    if (type.kind != ValueType::Logic || !type.shape.empty() || !graph.opOperands(id).empty() ||
        !graph.opResults(id).empty()) return false;
    for (const auto reader : state.readers) {
        const auto results = graph.opResults(reader);
        if (results.size() != 1 || !graph.opOperands(reader).empty()) return false;
        const auto result = graph.valueLogicalType(results.front());
        if (result.kind != type.kind || result.domain != type.domain || result.width != type.width ||
            !result.shape.empty()) return false;
    }
    std::ranges::sort(state.writers, {}, &Writer::order);
    if (std::ranges::adjacent_find(state.writers, std::ranges::equal_to{}, &Writer::order)
        != state.writers.end()) return false;
    for (const auto& writer : state.writers) {
        const auto operands = graph.opOperands(writer.operation);
        const auto eventStart = *grh::firstEventOperandIndex(graph, writer.operation);
        const auto oneBitLogic = [&](auto value) {
            return graph.valueType(value) == ValueType::Logic && graph.valueWidth(value) == 1;
        };
        const auto data = operands[1];
        if (!oneBitLogic(operands.front()) || !std::ranges::all_of(operands.subspan(eventStart), oneBitLogic) ||
            graph.valueType(data) != type.kind || graph.valueWidth(data) != type.width) return false;
        if (graph.opKind(writer.operation) == ops::registerWriteMaskPort &&
            (graph.valueType(operands[2]) != ValueType::Logic || graph.valueWidth(operands[2]) != type.width))
            return false;
    }

    for (const auto& step : grh::explicitStateInitSpec(graph, id)) {
        if (step.kind != grh::InitKind::Constant || step.start.value_or(0) != 0) return false;
        if (step.count != 0) state.init = step.value;
    }
    return true;
}

ValueId rowIndex(Graph& graph, std::size_t row, std::size_t count)
{
    const auto width = static_cast<int32_t>(std::bit_width(count - 1));
    const auto value = graph.createTemporaryValue(width, false, ValueType::Logic, {}, LogicDomain::TwoState);
    const auto op = graph.createTemporaryOperation(ops::constant);
    graph.addResult(op, value);
    graph.setAttr(op, "constValue", std::to_string(width) + "'d" + std::to_string(row));
    return value;
}

void eraseUnusedValueOp(Graph& graph, OperationId id, const StringSet& xmr, bool keepDeclared)
{
    const auto results = graph.opResults(id);
    if (results.size() != 1) return;
    const auto value = results.front();
    if (!graph.valueUsers(value).empty() || graph.valueIsOutput(value) || graph.valueIsInput(value) ||
        graph.valueIsInout(value) ||
        protectedSymbol(graph, graph.valueSymbol(value), xmr, keepDeclared) ||
        protectedSymbol(graph, graph.operationSymbol(id), xmr, keepDeclared)) return;
    if (graph.eraseOp(id)) graph.eraseValue(value);
}

void rewriteGroup(Graph& graph, const Anchor& layout, std::span<const Anchor* const> matching,
                  const StateMap& states, const StringSet& xmr, bool keepDeclared, SymbolId memorySymbol)
{
    auto type = layout.rowType;
    type.shape.push_back(static_cast<int64_t>(layout.rows.size()));
    type.width *= static_cast<int32_t>(layout.rows.size());
    const std::string name(graph.symbolText(memorySymbol));
    const auto memory = graph.createOperation(ops::registerDecl, memorySymbol);
    graph.setOpSrcLoc(memory, core::detail::makeTransformSrcLoc(kPassId));
    grh::setStateLogicalType(graph, memory, type);

    grh::InitSpec init;
    std::vector<std::string> origins;
    for (std::size_t row = 0; row < layout.rows.size(); ++row) {
        const auto old = layout.rows[row];
        if (const auto values = core::detail::getOriginModules(graph, old))
            core::detail::appendOriginModules(origins, *values);
        if (const auto& value = states.at(old).init) {
            if (!init.empty() && init.back().value == *value &&
                *init.back().start + *init.back().count == static_cast<int64_t>(row)) {
                ++*init.back().count;
            } else {
                init.push_back({.kind = grh::InitKind::Fill, .value = *value,
                                .start = static_cast<int64_t>(row), .count = 1});
            }
        }
    }
    if (!origins.empty()) graph.setAttr(memory, core::detail::kOriginModulesKey, std::move(origins));
    if (!init.empty()) grh::setStateInitSpec(graph, memory, init);

    int64_t order = 0;
    std::vector<OperationId> indices;
    indices.reserve(layout.rows.size());
    for (std::size_t row = 0; row < layout.rows.size(); ++row) {
        const auto& state = states.at(layout.rows[row]);
        const auto index = rowIndex(graph, row, layout.rows.size());
        indices.push_back(graph.valueDef(index));
        for (const auto reader : state.readers) {
            graph.setOpKind(reader, ops::registerReadArrayPort);
            graph.setAttr(reader, "regSymbol", name);
            graph.addOperand(reader, index);
        }
        for (const auto& writer : state.writers) {
            const auto id = writer.operation;
            const auto kind = graph.opKind(id) == ops::registerWriteMaskPort
                ? ops::registerWriteArrayMaskPort : ops::registerWriteArrayPort;
            graph.insertOperand(id, 1, index);
            graph.setOpKind(id, kind);
            graph.setAttr(id, "regSymbol", name);
            graph.setAttr(id, "writerOrder", order++);
            for (const auto key : {"firrtl.clockOperand", "firrtl.asyncResetOperand"}) {
                if (const auto slot = readAttribute<int64_t>(graph, id, key); slot && *slot >= 1)
                    graph.setAttr(id, key, *slot + 1);
            }
        }
        if (!graph.eraseOp(layout.rows[row]))
            throw std::logic_error("could not remove a validated scalar register");
    }

    for (const auto* anchor : matching) {
        if (!anchor->exact || anchor->rows != layout.rows) continue;
        for (const auto& lookup : anchor->directLookups) {
            const auto offset = graph.opOperands(lookup.operation)[1];
            graph.replaceOperands(lookup.operation, std::span{&lookup.index, 1});
            graph.setOpKind(lookup.operation, ops::registerReadArrayPort);
            graph.eraseAttr(lookup.operation, "sliceWidth");
            graph.setAttr(lookup.operation, "regSymbol", name);
            if (offset != lookup.index) eraseUnusedValueOp(graph, graph.valueDef(offset), xmr, keepDeclared);
        }
        for (auto it = anchor->views.rbegin(); it != anchor->views.rend(); ++it)
            eraseUnusedValueOp(graph, *it, xmr, keepDeclared);
        graph.replaceOperands(anchor->operation, {});
        graph.setOpKind(anchor->operation, ops::registerReadPort);
        graph.setAttr(anchor->operation, "regSymbol", name);
        eraseUnusedValueOp(graph, anchor->operation, xmr, keepDeclared);
    }
    for (const auto row : layout.rows) {
        for (const auto reader : states.at(row).readers)
            eraseUnusedValueOp(graph, reader, xmr, keepDeclared);
    }
    for (const auto index : indices) eraseUnusedValueOp(graph, index, xmr, keepDeclared);
}

RegToMemGraphReport processGraph(Graph& graph, const RegToMemOptions& options, const StringSet& xmr,
                                bool keepDeclared)
{
    RegToMemGraphReport report{.graph = graph.symbol()};
    std::vector<Anchor> anchors;
    for (const auto id : graph.operations()) {
        if (auto anchor = findAnchor(graph, id, options.minElementCount)) {
            report.arrayAnchors += graph.opKind(id) == ops::arrayCreate;
            report.concatAnchors += graph.opKind(id) == ops::concat;
            report.indexedAnchors += anchor->indexed;
            report.repeatedOrPaddedAnchors += !anchor->exact;
            anchors.push_back(std::move(*anchor));
        }
    }
    if (anchors.empty()) return report;

    // Prefer the largest family, then a layout that can drop the most packed
    // reads. Operation order breaks ties and makes overlapping choices stable.
    std::ranges::stable_sort(anchors, [](const Anchor& a, const Anchor& b) {
        if (a.rows.size() != b.rows.size()) return a.rows.size() > b.rows.size();
        if (a.directLookups.size() != b.directLookups.size()) return a.directLookups.size() > b.directLookups.size();
        return a.exact && !b.exact;
    });
    using Key = std::vector<uint32_t>;
    std::vector<std::vector<const Anchor*>> groups;
    std::map<Key, std::size_t> groupIndices;
    StateMap states;
    for (const auto& anchor : anchors) {
        Key key;
        key.reserve(anchor.rows.size());
        for (const auto row : anchor.rows) {
            key.push_back(row.index);
            states.try_emplace(row);
        }
        std::ranges::sort(key);
        const auto [it, added] = groupIndices.try_emplace(std::move(key), groups.size());
        if (added) groups.emplace_back();
        groups[it->second].push_back(&anchor);
    }
    collectStatePorts(graph, states);
    for (auto& [id, state] : states)
        state.supported = validateState(graph, id, state, xmr, keepDeclared);

    OperationSet claimed;
    std::vector<std::size_t> selected;
    for (std::size_t i = 0; i < groups.size(); ++i) {
        const auto& group = groups[i];
        const auto& anchor = *group.front();
        if (std::ranges::any_of(anchor.rows, [&](auto row) {
                const auto& state = states.at(row);
                return !state.supported || state.type != anchor.rowType;
            })) {
            ++report.unsupportedGroups;
            continue;
        }
        if (std::ranges::any_of(anchor.rows, [&](auto row) { return claimed.contains(row); })) {
            ++report.overlappingGroups;
            continue;
        }
        claimed.insert(anchor.rows.begin(), anchor.rows.end());
        ++report.selectedGroups;
        report.selectedRows += anchor.rows.size();
        for (const auto* alias : group) {
            if (alias->rows == anchor.rows) report.indexedLookups += alias->directLookups.size();
        }
        if (report.examples.size() < 16) {
            report.examples.push_back({std::string(graph.symbolText(graph.operationSymbol(anchor.rows.front()))),
                                       std::string(graph.symbolText(graph.operationSymbol(anchor.rows.back()))),
                                       anchor.rows.size(), anchor.rowType.width});
        }
        selected.push_back(i);
    }
    if (!options.analyzeOnly && !selected.empty()) {
        // A graph port can have a name that is absent from its symbol table.
        StringSet portNames;
        for (const auto& port : graph.inputPorts()) portNames.insert(port.name);
        for (const auto& port : graph.outputPorts()) portNames.insert(port.name);
        for (const auto& port : graph.inoutPorts()) portNames.insert(port.name);
        for (const auto i : selected) {
            auto symbol = graph.makeInternalOpSym();
            while (portNames.contains(std::string(graph.symbolText(symbol)))) symbol = graph.makeInternalOpSym();
            rewriteGroup(graph, *groups[i].front(), groups[i], states, xmr, keepDeclared, symbol);
        }
    }
    return report;
}

} // namespace

RegToMemPass::RegToMemPass(RegToMemOptions options)
    : Pass(std::string(kPassId), std::string(kPassId),
           "Recover shaped state from structurally grouped scalar register reads",
           detail::validateRtlInputWithoutSemanticPartitions),
      options_(std::move(options))
{
}

core::PassResult RegToMemPass::run()
{
    if (options_.minElementCount < 2) {
        error("minElementCount must be at least two");
        return {.failed = true};
    }
    const auto targets = xmrTargets(design());
    std::vector<RegToMemGraphReport> reports;
    bool changed = false;
    for (auto* graph : graphs()) {
        auto report = processGraph(*graph, options_, targets, keepDeclaredSymbols());
        changed |= !options_.analyzeOnly && report.selectedGroups != 0;
        logInfo(report.graph + " array anchors=" + std::to_string(report.arrayAnchors) +
                " concat anchors=" + std::to_string(report.concatAnchors) +
                " groups=" + std::to_string(report.selectedGroups) +
                " scalar rows=" + std::to_string(report.selectedRows) +
                " direct lookups=" + std::to_string(report.indexedLookups));
        if (!options_.reportSessionKey.empty()) reports.push_back(std::move(report));
    }
    if (!options_.reportSessionKey.empty()) setSessionValue(options_.reportSessionKey, std::move(reports));
    return {.changed = changed};
}

} // namespace wolvrix::lib::transform
