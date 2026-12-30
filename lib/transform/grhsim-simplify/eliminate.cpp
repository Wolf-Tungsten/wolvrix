#include "transform/grhsim-simplify/simplify.hpp"

#include "../constant_index.hpp"
#include "../logic_eval.hpp"
#include "../scalar-logic.hpp"
#include "local-rules.hpp"
#include "share-checkpoint.hpp"
#include "state-index.hpp"
#include "sweep-analysis.hpp"
#include "core/attributes.hpp"
#include "core/generation_options.hpp"
#include "core/detail/block_executor.hpp"
#include "core/detail/firrtl_provenance.hpp"
#include "core/op_definition.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "dialect/grhsim/packed_logic.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <initializer_list>
#include <iostream>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

namespace wolvrix::lib::transform::simplify {
namespace {
using namespace core;
namespace op = dialect::grh::op;
namespace sim = dialect::grhsim;

constexpr std::string_view activityMetadata = "f54.value-activities";

bool hasValueMetadata(const Graph& graph)
{
    return graph.findMetadata(valueSourcesMetadata) || graph.findMetadata(activityMetadata);
}

// Interned names survive value erasure. Keep a bit per symbol instead of
// allocating a string and a hash-table node for every eliminated value.
class RemovedValues {
public:
    void insert(const Graph& graph, ValueId value) {
        const auto symbol = graph.valueSymbol(value);
        if (symbol.valid()) {
            const auto word = symbol.value / 64;
            if (word >= symbols_.size()) symbols_.resize(word + 1);
            symbols_[word] |= uint64_t{1} << (symbol.value % 64);
        } else {
            // Imported source rows are interned, but hand-authored rows may
            // refer to an anonymous display name (including collision suffixes).
            if (!hasAnonymous_) hasAnonymous_ = hasUninternedRows(graph);
            if (*hasAnonymous_) anonymous_.insert(graph.valueDisplayName(value));
        }
    }

    bool empty() const { return symbols_.empty() && anonymous_.empty(); }

    bool contains(const Graph& graph, const std::string& name) const {
        const auto id = graph.lookupSymbol(name).value;
        return (id / 64 < symbols_.size() && (symbols_[id / 64] & (uint64_t{1} << (id % 64)))) ||
               (!anonymous_.empty() && anonymous_.contains(name));
    }

private:
    static bool hasUninternedRows(const Graph& graph) {
        for (const auto key : {valueSourcesMetadata, activityMetadata}) {
            const auto* value = graph.findMetadata(key);
            if (!value) continue;
            const auto& rows = std::get<std::vector<std::string>>(*value);
            if (rows.size() % 2 != 0)
                throw std::runtime_error("Invalid stage-one value metadata: " + std::string(key));
            for (std::size_t i = 0; i < rows.size(); i += 2)
                if (!graph.lookupSymbol(rows[i]).valid()) return true;
        }
        return false;
    }

    std::vector<uint64_t> symbols_;
    std::optional<bool> hasAnonymous_;
    std::unordered_set<std::string> anonymous_;
};

void pruneValueMetadata(Graph& graph, std::string_view key, const RemovedValues& removed)
{
    const auto* found = graph.findMetadata(key);
    if (!found) return;
    const auto& oldRows = std::get<std::vector<std::string>>(*found);
    if (oldRows.size() % 2 != 0)
        throw std::runtime_error("Invalid stage-one value metadata: " + std::string(key));
    std::vector<std::string> rows;
    std::size_t start = 0;
    for (std::size_t i = 0; i < oldRows.size(); i += 2) {
        if (!removed.contains(graph, oldRows[i])) continue;
        rows.insert(rows.end(), oldRows.begin() + start, oldRows.begin() + i);
        start = i + 2;
    }
    if (start) {
        rows.insert(rows.end(), oldRows.begin() + start, oldRows.end());
        graph.setMetadata(key, std::move(rows));
    }
}

void pruneValueMetadata(Graph& graph, const RemovedValues& removed)
{
    if (removed.empty()) return;
    pruneValueMetadata(graph, valueSourcesMetadata, removed);
    pruneValueMetadata(graph, activityMetadata, removed);
}

template <typename Id>
std::size_t idCapacity(std::span<const Id> ids)
{
    return ids.empty() ? 1 : static_cast<std::size_t>(ids.back().index) + 1;
}

bool binaryBit(const Graph& graph, ValueId value)
{
    return graph.valueType(value) == ValueType::Logic && graph.valueWidth(value) == 1 &&
           graph.valueDomain(value) == LogicDomain::TwoState && graph.valueShape(value).empty();
}

using Aliases = std::vector<ValueId>;

ValueId canonical(const Aliases& aliases, ValueId value)
{
    while (aliases[value.index]) value = aliases[value.index];
    return value;
}

ValueId canonicalDetectorSignal(const Graph& graph, ValueId signal, const Aliases* aliases)
{
    const auto resolve = [&](ValueId value) { return aliases ? canonical(*aliases, value) : value; };
    auto root = resolve(signal);
    const auto limit = graph.operations().size();
    for (std::size_t hops = 0; !graph.valueIsInput(root) && !graph.valueIsOutput(root) &&
                               !graph.valueIsInout(root) && binaryBit(graph, root); ++hops) {
        const auto producer = graph.valueDef(root);
        if (!producer || graph.opKind(producer) != op::assign) break;
        const auto args = graph.opOperands(producer);
        if (args.size() != 1 || !binaryBit(graph, args.front())) break;
        if (hops >= limit) throw std::runtime_error("Cyclic event signal copies");
        root = resolve(args.front());
    }
    return root;
}

// The verifier keys on (signal, edge) alone. A collision with a different
// history, or a pulse whose identity must survive, freezes the whole group.
struct DetectorGroup {
    ValueId root;
    std::tuple<std::string, bool, std::string, std::string> history;
    std::vector<OperationId> members;
    bool frozen = false;
};

using DetectorGroups = std::map<std::tuple<uint32_t, uint32_t, std::string>, DetectorGroup>;

DetectorGroups detectorGroups(const Graph& graph, bool keepDeclared, const Aliases* aliases = nullptr)
{
    DetectorGroups groups;
    const auto external = externalPortValues(graph);
    for (const auto detector : graph.operations()) {
        if (graph.opKind(detector) != sim::op::edgeDetect) continue;
        const auto root = canonicalDetectorSignal(graph, graph.opOperands(detector).front(), aliases);
        const auto pulse = graph.opResults(detector).front();
        const auto attr = [&](const char* key) { return readAttribute<std::string>(graph, detector, key).value(); };
        auto& group = groups[{root.index, root.generation, attr("edge")}];
        auto history = std::tuple{attr("prevInit"), readAttribute<bool>(graph, detector, "prevInitFallback").value_or(false),
                                  attr("sampleScope"), attr("historyUpdate")};
        if (group.members.empty()) {
            group.root = root;
            group.history = std::move(history);
        } else if (group.history != history) group.frozen = true;
        group.frozen |= (keepDeclared && graph.isDeclaredSymbol(graph.operationSymbol(detector))) ||
            (keepDeclared && graph.isDeclaredSymbol(graph.valueSymbol(pulse))) || graph.valueIsInput(pulse) ||
            graph.valueIsOutput(pulse) || graph.valueIsInout(pulse) || external.contains(pulse);
        group.members.push_back(detector);
    }
    return groups;
}

template <class Protect>
void protectDetectorConflicts(const Graph& graph, bool keepDeclared, Protect protect, const Aliases* aliases = nullptr)
{
    for (const auto& [key, group] : detectorGroups(graph, keepDeclared, aliases)) {
        if (!group.frozen) continue;
        for (const auto detector : group.members)
            protect(graph.opOperands(detector).front());
    }
}

using EventSources = std::unordered_map<OperationId, std::vector<std::string>, OperationIdHash>;

// A common clock can absorb thousands of annotations. Sort and publish the
// union once per surviving detector or OR prefix.
void collectEventSources(const Graph& graph, EventSources& sources, OperationId target, OperationId source)
{
    if (target == source) return;
    using Sources = std::vector<std::string>;
    if (auto extra = readAttribute<Sources>(graph, source, sourceAttr)) {
        auto [it, inserted] = sources.try_emplace(target);
        if (inserted) it->second = readAttribute<Sources>(graph, target, sourceAttr).value_or(Sources{});
        it->second.insert(it->second.end(), std::make_move_iterator(extra->begin()),
                          std::make_move_iterator(extra->end()));
    }
}

using Replacements = std::unordered_map<OperationId, OperationId, OperationIdHash>;

void rebuildEventGates(Graph& graph, const Replacements& replacements, std::vector<ValueId>& obsolete,
                       EventSources& sources)
{
    std::vector<OperationId> consumers;
    std::map<std::pair<uint32_t, uint32_t>, ValueId> joins;
    for (const auto operation : graph.operations()) {
        const auto kind = graph.opKind(operation);
        if ((sim::isWriter(kind) && kind != sim::op::latchWritePort) ||
            ((kind == sim::op::systemTask || kind == sim::op::dpicCall) &&
             readAttribute<bool>(graph, operation, "eventDriven").value_or(false))) {
            consumers.push_back(operation);
        }
    }
    const auto indexJoins = [&] {
        for (const auto operation : graph.operations()) {
            if (graph.opKind(operation) != op::bitOr) continue;
            const auto args = graph.opOperands(operation);
            const auto result = graph.opResults(operation).front();
            if (args.size() == 2 && binaryBit(graph, result) && !graph.valueSigned(result))
                joins.try_emplace(std::pair{args[0].index, args[1].index}, result);
        }
    };

    // Many writers share a fire gate. Rebuild each distinct tree only once.
    std::unordered_map<ValueId, ValueId, ValueIdHash> fires;
    const auto rebuild = [&](ValueId fire) {
        std::vector<ValueId> pending{fire};
        std::vector<OperationId> leaves;
        bool changed = false;
        while (!pending.empty()) {
            const auto producer = graph.valueDef(pending.back());
            pending.pop_back();
            if (producer && graph.opKind(producer) == sim::op::edgeDetect) {
                const auto found = replacements.find(producer);
                const auto detector = found == replacements.end() ? producer : found->second;
                changed |= detector != producer || (!leaves.empty() && leaves.back().index >= detector.index);
                leaves.push_back(detector);
            } else {
                if (!producer || graph.opKind(producer) != op::bitOr || graph.opOperands(producer).size() != 2)
                    return fire; // Leave malformed gates to the verifier.
                const auto args = graph.opOperands(producer);
                pending.push_back(args[1]);
                pending.push_back(args[0]);
            }
        }
        if (!changed) return fire;
        std::ranges::sort(leaves, {}, &OperationId::index);
        leaves.erase(std::ranges::unique(leaves).begin(), leaves.end());
        if (leaves.size() > 1 && joins.empty()) indexJoins();
        const auto origin = graph.valueDef(fire);
        auto lhs = graph.opResults(leaves.front()).front();
        for (std::size_t i = 1; i < leaves.size(); ++i) {
            const auto rhs = graph.opResults(leaves[i]).front();
            auto& join = joins[{lhs.index, rhs.index}];
            const bool synthetic = !join;
            if (synthetic) {
                const auto operation = graph.createTemporaryOperation(op::bitOr);
                const ValueId args[]{lhs, rhs};
                graph.replaceOperands(operation, args);
                join = graph.createTemporaryValue(graph.valueLogicalType(rhs));
                graph.addResult(operation, join);
            }
            const auto operation = graph.valueDef(join);
            collectEventSources(graph, sources, operation, origin);
            core::detail::mergeFirrtlProvenance(graph, operation, origin, synthetic);
            lhs = join;
        }
        if (graph.opKind(origin) == op::bitOr) obsolete.push_back(fire);
        return lhs;
    };
    for (const auto consumer : consumers) {
        const auto fire = graph.opOperands(consumer).front();
        auto& canonicalFire = fires[fire];
        if (!canonicalFire) canonicalFire = rebuild(fire);
        if (fire != canonicalFire) graph.replaceOperand(consumer, 0, canonicalFire);
    }
}

bool applyDetectorReplacements(Graph& graph, const Replacements& replacements,
                               std::vector<ValueId>& obsolete, EventSources& sources,
                               bool keepDeclared)
{
    rebuildEventGates(graph, replacements, obsolete, sources);
    if (obsolete.empty() && replacements.empty()) return false;
    for (auto& [target, names] : sources) {
        std::ranges::sort(names);
        names.erase(std::ranges::unique(names).begin(), names.end());
        graph.setAttr(target, sourceAttr, std::move(names));
    }

    const bool annotated = hasValueMetadata(graph);
    RemovedValues removed;
    const auto erase = [&](OperationId operation, ValueId value) {
        if (annotated) removed.insert(graph, value);
        if (!graph.eraseOpUnchecked(operation) || !graph.eraseValue(value))
            throw std::runtime_error("Cannot erase redundant event operation");
    };
    for (const auto& [duplicate, rep] : replacements) {
        const auto pulse = graph.opResults(duplicate).front();
        // replaceAllUses also merges FIRRTL provenance, including truncation counts.
        graph.replaceAllUses(pulse, graph.opResults(rep).front());
        erase(duplicate, pulse);
    }

    // Reclaim just the abandoned trees and clock copies, including shared
    // prefixes once their last dead user has been removed.
    const auto external = externalPortValues(graph);
    std::unordered_set<ValueId, ValueIdHash> erased;
    while (!obsolete.empty()) {
        const auto value = obsolete.back();
        obsolete.pop_back();
        if (erased.contains(value) || !graph.valueUsers(value).empty() ||
            graph.valueIsInput(value) || graph.valueIsOutput(value) || graph.valueIsInout(value) ||
            (keepDeclared && graph.isDeclaredSymbol(graph.valueSymbol(value))) || external.contains(value)) continue;
        const auto def = graph.valueDef(value);
        if (!def || (keepDeclared && graph.isDeclaredSymbol(graph.operationSymbol(def))) ||
            (graph.opKind(def) != op::assign && graph.opKind(def) != op::bitOr)) continue;
        const auto args = graph.opOperands(def);
        obsolete.insert(obsolete.end(), args.begin(), args.end());
        erased.insert(value);
        erase(def, value);
    }
    if (annotated) pruneValueMetadata(graph, removed);
    return true;
}

bool canonicalizeEdgeDetectors(Graph& graph, bool keepDeclared)
{
    Replacements replacements;
    EventSources sources;
    std::vector<ValueId> obsolete;
    for (const auto& [key, group] : detectorGroups(graph, keepDeclared)) {
        if (group.frozen) continue;
        const auto representative = std::ranges::min(group.members, {}, &OperationId::index);
        for (const auto detector : group.members) {
            const auto signal = graph.opOperands(detector).front();
            if (signal != group.root) obsolete.push_back(signal);
            if (detector != representative) {
                collectEventSources(graph, sources, representative, detector);
                replacements.emplace(detector, representative);
            } else if (signal != group.root) graph.replaceOperand(detector, 0, group.root);
        }
    }
    return applyDetectorReplacements(graph, replacements, obsolete, sources, keepDeclared);
}

std::vector<uint8_t> protectedValues(const Graph& graph, std::size_t threads, bool keepDeclared)
{
    const auto values = graph.values();
    std::vector<uint8_t> protectedValue(idCapacity(values));
    parallelFor(values.size(), threads, [&](std::size_t i) {
        const auto value = values[i];
        protectedValue[value.index] = graph.valueIsInput(value) || graph.valueIsOutput(value) ||
            graph.valueIsInout(value) ||
            (keepDeclared && (graph.isDeclaredSymbol(graph.valueSymbol(value)) ||
                (graph.valueDef(value) && graph.isDeclaredSymbol(graph.operationSymbol(graph.valueDef(value))))));
    });
    for (const auto value : externalPortValues(graph)) protectedValue[value.index] = true;
    for (const auto operation : graph.operations()) {
        if (graph.opKind(operation) == fixedPoint)
            for (const auto value : graph.opOperands(operation)) protectedValue[value.index] = true;
    }
    protectDetectorConflicts(graph, keepDeclared, [&](ValueId value) { protectedValue[value.index] = true; });
    return protectedValue;
}

// Planning traverses read-only graph snapshots. Deterministic frontier order
// follows the ordered operation list and each current use-list.
Levels topologicalLevels(const Graph& graph, std::size_t threads)
{
    const auto operations = graph.operations();
    struct Visit {
        const ValueUser* readers;
        uint32_t count;
        uint32_t pending;
    };
    constexpr auto many = std::numeric_limits<uint32_t>::max();
    auto visits = std::make_unique_for_overwrite<Visit[]>(idCapacity(operations));
    parallelFor(operations.size(), threads, [&](std::size_t index) {
        const auto operation = operations[index];
        const auto results = graph.opResults(operation);
        const auto users = results.size() == 1 ? graph.valueUsers(results.front()) : std::span<const ValueUser>{};
        const auto count = results.size() > 1 || users.size() >= many ? many : static_cast<uint32_t>(users.size());
        uint32_t pending = 0;
        for (const auto value : graph.opOperands(operation))
            pending += static_cast<bool>(graph.valueDef(value));
        visits[operation.index] = {users.data(), count, pending};
    });
    Levels levels;
    levels.operations.reserve(operations.size());
    for (const auto operation : operations)
        if (!visits[operation.index].pending) levels.operations.push_back(operation);
    std::size_t begin = 0;
    while (begin < levels.operations.size()) {
        const std::size_t end = levels.operations.size();
        levels.ends.push_back(end);
        const auto release = [&](std::span<const ValueUser> readers) {
            for (const auto& user : readers)
                if (--visits[user.operation.index].pending == 0)
                    levels.operations.push_back(user.operation);
        };
        for (std::size_t index = begin; index < end; ++index) {
            const auto operation = levels.operations[index];
            const auto& row = visits[operation.index];
            if (row.count != many) {
                release({row.readers, row.count});
            } else {
                for (const auto value : graph.opResults(operation))
                    release(graph.valueUsers(value));
            }
        }
        begin = end;
    }
    if (levels.operations.size() != operations.size())
        throw std::runtime_error("Stage-one optimization requires an acyclic outer graph");
    return levels;
}


ValueId compress(Aliases& aliases, ValueId value)
{
    const auto representative = canonical(aliases, value);
    while (aliases[value.index]) {
        const auto next = aliases[value.index];
        aliases[value.index] = representative;
        value = next;
    }
    return representative;
}

bool commitAliases(Graph& graph, Aliases& aliases, bool keepDeclared)
{
    if (std::ranges::none_of(aliases, [](ValueId value) { return bool(value); })) return false;
    // CSE can bring unrelated gated signals into the same identity group.
    // Check the proposed roots before redirecting their last distinct inputs.
    protectDetectorConflicts(graph, keepDeclared, [&](ValueId value) { aliases[value.index] = {}; }, &aliases);
    std::vector<std::pair<OperationId, ValueId>> deleted;
    for (const auto operation : graph.operations()) {
        const auto results = graph.opResults(operation);
        if (results.size() != 1 || !aliases[results.front().index]) continue;
        const auto result = results.front();
        compress(aliases, result);
        deleted.emplace_back(operation, result);
    }
    if (deleted.empty()) return false;
    // Redirect to final representatives before erasing any definition.
    for (const auto& [operation, result] : deleted) {
        (void)operation;
        graph.replaceAllUses(result, aliases[result.index]);
    }
    RemovedValues removed;
    const bool hasMetadata = hasValueMetadata(graph);
    for (const auto& [operation, result] : deleted) {
        if (hasMetadata) removed.insert(graph, result);
        if (!graph.eraseOpUnchecked(operation) || !graph.eraseValue(result))
            throw std::runtime_error("Cannot erase a redundant operation and its result");
    }
    if (hasMetadata)
        pruneValueMetadata(graph, removed);
    return true;
}

bool removeNamedCopies(Graph& graph, const std::vector<uint8_t>& protectedValue, std::size_t threads)
{
    const auto operations = graph.operations();
    std::vector<ValueId> sources(operations.size());
    parallelFor(operations.size(), threads, [&](std::size_t i) {
        const auto copy = operations[i];
        if (graph.opKind(copy) != op::assign || graph.isDeclaredSymbol(graph.operationSymbol(copy))) return;
        const auto result = graph.opResults(copy).front();
        const auto source = graph.opOperands(copy).front();
        if (!graph.isDeclaredSymbol(graph.valueSymbol(result)) || graph.valueIsInput(result) ||
            protectedValue[source.index] || !graph.sameValueType(source, result)) return;
        const auto producer = graph.valueDef(source);
        if (!producer || graph.opKind(producer) == op::assign || !canCseOperation(graph, producer) ||
            graph.opResults(producer).size() != 1) return;
        sources[i] = source;
    });

    RemovedValues removed;
    std::vector<uint8_t> relocated(protectedValue.size());
    bool changed = false;
    for (std::size_t i = 0; i < operations.size(); ++i) {
        const auto source = sources[i];
        if (!source || relocated[source.index]) continue;
        relocated[source.index] = true;
        const auto copy = operations[i];
        const auto result = graph.opResults(copy).front();
        const auto producer = graph.valueDef(source);
        // Retain the named value's identity and move its defining operation.
        // Only the first declared destination can take a producer's result.
        if (graph.valueSymbol(source).valid()) removed.insert(graph, source);
        core::detail::mergeFirrtlProvenance(graph, producer, copy);
        if (!graph.eraseOpUnchecked(copy)) throw std::runtime_error("Cannot remove a named copy");
        graph.replaceResult(producer, 0, result);
        graph.replaceAllUses(source, result);
        if (!graph.eraseValue(source)) throw std::runtime_error("Cannot remove a forwarded temporary");
        changed = true;
    }
    if (!removed.empty())
        pruneValueMetadata(graph, removed);
    return changed;
}

using Constant = slang::SVInt;
constexpr auto maxFoldWidth = 4096;

using detail::indexMask;
using detail::scalarIndex;

std::optional<Constant> literal(const Graph& graph, ValueId value)
{
    return detail::scalarLogicLiteral(graph, value, maxFoldWidth);
}

struct IndexBits {
    uint64_t possibleOnes;
    uint64_t knownOnes;
};

IndexBits indexBits(const Graph& graph, ValueId value, unsigned depth, unsigned& budget)
{
    const auto width = graph.valueWidth(value);
    const auto mask = indexMask(width);
    const IndexBits unknown{mask, 0};
    if (!depth || !budget || !scalarIndex(graph, value) || width > 64) return unknown;
    --budget;
    const auto def = graph.valueDef(value);
    if (!def) return unknown;
    const auto kind = graph.opKind(def);
    const auto args = graph.opOperands(def);
    const auto bits = [&](ValueId arg, bool signExtend = false) {
        auto fact = indexBits(graph, arg, depth - 1, budget);
        const auto argWidth = graph.valueWidth(arg);
        if (signExtend && argWidth > 0 && argWidth < width) {
            const auto sign = uint64_t{1} << (argWidth - 1);
            const auto high = mask & ~indexMask(argWidth);
            if (fact.possibleOnes & sign) fact.possibleOnes |= high;
            if (fact.knownOnes & sign) fact.knownOnes |= high;
        }
        return IndexBits{fact.possibleOnes & mask, fact.knownOnes & mask};
    };
    switch (kind) {
    case op::constant:
        if (auto constant = literal(graph, value); constant && !constant->hasUnknown()) {
            constant->setSigned(false);
            const auto raw = constant->as<uint64_t>().value();
            return {raw, raw};
        }
        return unknown;
    case op::assign:
        if (graph.valueWidth(args[0]) < width && graph.valueSigned(args[0]) != graph.valueSigned(value))
            return unknown;
        return bits(args[0], graph.valueSigned(args[0]));
    case op::concat: {
        IndexBits result{0, 0};
        int32_t remaining = width;
        for (const auto arg : args) {
            remaining -= graph.valueWidth(arg);
            if (remaining < 0 || remaining >= 64) return unknown;
            const auto part = bits(arg);
            result.possibleOnes |= part.possibleOnes << remaining;
            result.knownOnes |= part.knownOnes << remaining;
        }
        return remaining == 0 ? result : unknown;
    }
    case op::sliceStatic: {
        const auto low = readAttribute<int64_t>(graph, def, "sliceStart").value();
        if (graph.valueWidth(args[0]) > 64 || low < 0 || low >= 64) return unknown;
        const auto source = indexBits(graph, args[0], depth - 1, budget);
        return {(source.possibleOnes >> low) & mask, (source.knownOnes >> low) & mask};
    }
    case op::bitNot: {
        if (graph.valueWidth(args[0]) < width) return unknown;
        const auto source = bits(args[0]);
        return {mask & ~source.knownOnes, mask & ~source.possibleOnes};
    }
    case op::bitAnd: case op::bitOr: case op::bitXor: case op::bitXnor: {
        if (width > std::max(graph.valueWidth(args[0]), graph.valueWidth(args[1]))) return unknown;
        const bool sign = graph.valueSigned(args[0]) && graph.valueSigned(args[1]);
        const auto a = bits(args[0], sign);
        const auto b = bits(args[1], sign);
        if (kind == op::bitAnd) return {a.possibleOnes & b.possibleOnes, a.knownOnes & b.knownOnes};
        if (kind == op::bitOr) return {a.possibleOnes | b.possibleOnes, a.knownOnes | b.knownOnes};
        const auto possible = ((a.possibleOnes & ~b.knownOnes) | (b.possibleOnes & ~a.knownOnes)) & mask;
        const auto known = ((a.knownOnes & ~b.possibleOnes) | (b.knownOnes & ~a.possibleOnes)) & mask;
        return kind == op::bitXor ? IndexBits{possible, known} : IndexBits{mask & ~known, mask & ~possible};
    }
    case op::mux: {
        if (graph.valueWidth(args[1]) != width || graph.valueWidth(args[2]) != width) return unknown;
        const auto onTrue = bits(args[1]);
        const auto onFalse = bits(args[2]);
        return {onTrue.possibleOnes | onFalse.possibleOnes, onTrue.knownOnes & onFalse.knownOnes};
    }
    default: return unknown;
    }
}

struct ReadIndex {
    int64_t constant = -1;
    bool inBounds = false;
};

ReadIndex readIndex(const Graph& graph, ValueId value, int64_t extent, bool stateRead)
{
    if (!scalarIndex(graph, value) || extent <= 0) return {};
    const auto width = graph.valueWidth(value);
    const auto unsignedLimit = static_cast<uint64_t>(extent);
    // sliceArray uses unsigned bits. A state read also excludes negative indices.
    const bool signedIndex = stateRead && graph.valueSigned(value);
    const auto limit = signedIndex && width <= 64
        ? std::min(unsignedLimit, uint64_t{1} << (width - 1)) : unsignedLimit;
    if (const auto constant = detail::boundedConstantIndex(graph, value)) {
        if (*constant < limit) return {static_cast<int64_t>(*constant), true};
        return {};
    }
    if (width > 64) return {};
    if (!graph.valueSigned(value) && indexMask(width) < limit) return {-1, true};
    unsigned budget = 128;
    const auto bits = indexBits(graph, value, 16, budget);
    if (bits.possibleOnes >= limit) return {};
    return {bits.possibleOnes == bits.knownOnes ? static_cast<int64_t>(bits.knownOnes) : -1, true};
}

struct ReadAxes {
    std::span<const ValueId> indexes;
    std::span<const int64_t> arrayShape;
    std::vector<int64_t> stateShape;

    int64_t extent(std::size_t axis) const {
        return arrayShape.empty() ? stateShape[axis] : arrayShape[axis];
    }
};

ReadAxes readAxes(const Graph& graph, OperationId operation)
{
    const auto kind = graph.opKind(operation);
    if (kind == op::sliceArray) {
        const auto args = graph.opOperands(operation);
        return {args.subspan(1), graph.valueShape(args.front()), {}};
    }
    if (kind == op::registerReadArrayPort) {
        const auto state = dialect::grh::stateLogicalType(graph, graph.referencedOperation(operation, "regSymbol"));
        return {graph.opOperands(operation), {}, state.shape};
    }
    return {};
}

// One executor per sweep. Ordered commits still wait for every level, but
// deep graphs no longer create a fresh set of threads at every barrier.
class LevelWorkers {
public:
    explicit LevelWorkers(std::size_t threads) : threads_(threads) {}

    template<class Body>
    void run(std::size_t count, std::size_t levelSize, Body&& body) {
        if (threads_ <= 1 || levelSize < 1024) {
            for (std::size_t i = 0; i < count; ++i) body(i);
            return;
        }
        if (!pool_) pool_.emplace(threads_);
        const auto blocks = std::min(count, threads_ * 2);
        const auto* options = GenerationScope::current();
        try {
            for (std::size_t b = 0; b < blocks; ++b) {
                const auto begin = b * count / blocks;
                const auto end = (b + 1) * count / blocks;
                pool_->submit([&body, begin, end, options] {
                    const GenerationScope scope(options);
                    for (auto i = begin; i < end; ++i) body(i);
                });
            }
        } catch (...) {
            pool_->wait();
            throw;
        }
        pool_->wait();
    }

private:
    std::size_t threads_;
    std::optional<core::detail::BlockExecutor> pool_;
};

bool foldConstants(Graph& graph, std::size_t threads, bool keepDeclared, SweepAnalysis& analysis)
{
    auto& levels = analysis.levels;
    auto& protectedValue = analysis.protectedValues;
    if (levels.operations.empty()) levels = topologicalLevels(graph, threads);
    if (protectedValue.empty()) protectedValue = protectedValues(graph, threads, keepDeclared);
    const auto values = graph.values();
    const auto capacity = idCapacity(values);
    const bool sparse = values.size() < capacity / 2;
    std::unique_ptr<uint32_t[]> slots;
    if (sparse) {
        slots = std::make_unique<uint32_t[]>(capacity);
        parallelFor(values.size(), threads, [&](std::size_t index) {
            slots[values[index].index] = static_cast<uint32_t>(index + 1);
        });
    }
    std::vector<std::optional<Constant>> constants(sparse ? values.size() + 1 : capacity);
    const auto constant = [&](ValueId value) -> std::optional<Constant>& {
        return constants[sparse ? slots[value.index] : value.index];
    };
    const bool sharedLiterals = generationFlag("ingest-incremental-local");
    std::vector<uint8_t> folded(idCapacity(graph.operations()));
    LevelWorkers workers(threads);
    std::size_t begin = 0;
    for (const auto end : levels.ends) {
        workers.run(end - begin, end - begin, [&](std::size_t i) {
            const auto operation = levels.operations[begin + i];
            const auto results = graph.opResults(operation);
            if (results.size() != 1) return;
            const auto result = results.front();
            const auto kind = graph.opKind(operation);
            if (kind == op::constant) {
                constant(result) = literal(graph, result);
                return;
            }
            if (kind == fixedPoint || operationEffect(graph, operation) != OpEffect::Pure ||
                (keepDeclared && graph.isDeclaredSymbol(graph.operationSymbol(operation))) ||
                graph.valueType(result) != ValueType::Logic || !graph.valueShape(result).empty() ||
                graph.valueWidth(result) > maxFoldWidth || kind == op::sliceDynamic || kind == op::sliceStatic ||
                kind == op::caseEq || kind == op::caseNe || kind == op::wildcardEq || kind == op::wildcardNe)
                return;
            const auto operands = graph.opOperands(operation);
            if (operands.empty()) return;
            // A shared zero need not die. Dropping the other operand removes
            // a runtime dependency even if the producer has other consumers.
            if (const auto resultBit = unsignedZeroComparison(graph, operation)) {
                constant(result) = Constant(1, *resultBit, graph.valueSigned(result));
                folded[operation.index] = true;
                return;
            }
            bool profitable = false;
            for (const auto operand : operands) {
                if (!constant(operand)) return;
                const auto producer = graph.valueDef(operand);
                profitable |= !protectedValue[operand.index] && producer &&
                    (graph.valueUsers(operand).size() == 1 ||
                     (sharedLiterals && graph.opKind(producer) == op::constant && !constant(operand)->hasUnknown())) &&
                    !(keepDeclared && graph.isDeclaredSymbol(graph.operationSymbol(producer)));
            }
            // Normally one input must die. Module CSE can share that literal
            // before folding. Its users still lose their incoming edges.
            // A packed literal can also discharge downstream selectors and
            // plane conversions even when its zero mask is shared.
            if (!profitable && kind != sim::op::packedLogic) return;
            // Keep evaluation consistent with operand-sized GRH arithmetic
            // and the staged emitter's native expressions.
            if (kind == op::add || kind == op::sub || kind == op::mul || kind == op::div || kind == op::mod ||
                kind == op::bitAnd || kind == op::bitOr || kind == op::bitXor || kind == op::bitXnor) {
                if (graph.valueWidth(result) > std::max(graph.valueWidth(operands[0]), graph.valueWidth(operands[1])))
                    return;
            }
            if (kind == op::bitNot || kind == op::shl || kind == op::lShr || kind == op::aShr) {
                if (graph.valueWidth(result) > graph.valueWidth(operands[0])) return;
            }
            if (kind == op::mux && (graph.valueWidth(result) != graph.valueWidth(operands[1]) ||
                                   graph.valueWidth(result) != graph.valueWidth(operands[2]))) return;
            slang::SmallVector<Constant, 4> arguments;
            arguments.reserve(operands.size());
            for (const auto operand : operands) arguments.push_back(*constant(operand));
            std::optional<Constant> bits = detail::evaluateLogicOperation(graph, operation, arguments, kind);
            if (!bits) return;
            bits->setSigned(graph.valueSigned(result));
            *bits = bits->resize(graph.valueWidth(result));
            if (graph.valueDomain(result) == LogicDomain::TwoState) bits->flattenUnknowns();
            constant(result) = std::move(bits);
            folded[operation.index] = true;
        });
        begin = end;
    }
    bool changed = false;
    for (const auto operation : levels.operations) {
        if (!folded[operation.index]) continue;
        const auto result = graph.opResults(operation).front();
        const auto& bits = *constant(result);
        // An event gate or a detector can reference this value. Its symbol,
        // result ID and logical type remain intact.
        const auto base = bits.hasUnknown() ? slang::LiteralBase::Binary : slang::LiteralBase::Hex;
        auto text = bits.toString(base, true, bits.getBitWidth());
        std::vector<std::string> attrs;
        for (const auto attr : graph.opAttrRange(operation))
            if (attr.key() != sourceAttr && !core::detail::isFirrtlProvenanceKey(attr.key()))
                attrs.emplace_back(attr.key());
        for (const auto& attr : attrs) graph.eraseAttr(operation, attr);
        graph.replaceOperands(operation, {});
        graph.setOpKind(operation, op::constant);
        graph.setAttr(operation, "constValue", std::move(text));
        changed = true;
    }
    return changed;
}

std::size_t combine(std::size_t hash, std::size_t part)
{
    return hash ^ (part + 0x9e3779b97f4a7c15ULL + (hash << 6) + (hash >> 2));
}

template <typename Range>
std::size_t hashRange(const Range& range)
{
    std::size_t hash = 0;
    for (const auto item : range) hash = combine(hash, std::hash<std::decay_t<decltype(item)>>{}(item));
    return hash;
}

std::size_t hashAttribute(AttrValueView value)
{
    switch (value.kind()) {
    case AttrValueKind::Bool: return value.asBool();
    case AttrValueKind::Int: return std::hash<int64_t>{}(value.asInt());
    case AttrValueKind::Double: return std::hash<double>{}(value.asDouble());
    case AttrValueKind::String: return std::hash<std::string_view>{}(value.asString());
    case AttrValueKind::BoolList: return hashRange(value.asBoolList());
    case AttrValueKind::IntList: return hashRange(value.asIntList());
    case AttrValueKind::DoubleList: return hashRange(value.asDoubleList());
    case AttrValueKind::StringList: return hashRange(value.asStringList());
    }
    throw std::runtime_error("Unknown stage-one CSE attribute kind");
}

bool semanticAttribute(std::string_view key)
{
    return key != sourceAttr && key != regionAttr && !core::detail::isFirrtlProvenanceKey(key);
}

std::vector<uint8_t> collectFireTreeOps(const Graph& graph)
{
    std::vector<uint8_t> inFire(idCapacity(graph.operations()), 0);
    std::vector<ValueId> pending;
    for (const auto operation : graph.operations()) {
        const auto kind = graph.opKind(operation);
        const bool isCall = kind == sim::op::systemTask || kind == sim::op::dpicCall;
        if ((sim::isWriter(kind) && kind != sim::op::latchWritePort) || isCall) {
            const auto args = graph.opOperands(operation);
            if (!args.empty()) pending.push_back(args.front());
        }
    }
    std::unordered_set<ValueId, ValueIdHash> visited;
    while (!pending.empty()) {
        const auto v = pending.back();
        pending.pop_back();
        if (!visited.insert(v).second) continue;
        const auto def = graph.valueDef(v);
        if (!def || def.index >= inFire.size()) continue;
        const auto kind = graph.opKind(def);
        if (kind == sim::op::edgeDetect || kind == op::constant) {
            inFire[def.index] = 1;
        } else if (kind == op::bitOr) {
            inFire[def.index] = 1;
            for (const auto arg : graph.opOperands(def)) pending.push_back(arg);
        }
    }
    return inFire;
}

bool commutativeCseOp(const Graph& graph, OperationId operation, const std::vector<uint8_t>* fireOps)
{
    if (!fireOps) return false;
    if (operation.index < fireOps->size() && (*fireOps)[operation.index]) return false;
    const auto kind = graph.opKind(operation);
    if (kind != op::bitAnd && kind != op::bitOr && kind != op::bitXor && kind != op::bitXnor &&
        kind != op::eq && kind != op::ne)
        return false;
    const auto args = graph.opOperands(operation);
    const auto results = graph.opResults(operation);
    if (args.size() != 2 || results.size() != 1) return false;
    return scalarIndex(graph, results[0]) && scalarIndex(graph, args[0]) && scalarIndex(graph, args[1]);
}

std::size_t expressionHash(const Graph& graph, OperationId operation, const Aliases& aliases,
                           const std::vector<uint8_t>* fireOps = nullptr)
{
    std::size_t hash = static_cast<std::size_t>(graph.opKind(operation));
    const auto operands = graph.opOperands(operation);
    if (commutativeCseOp(graph, operation, fireOps)) {
        auto lhs = canonical(aliases, operands[0]).index;
        auto rhs = canonical(aliases, operands[1]).index;
        if (rhs < lhs) std::swap(lhs, rhs);
        hash = combine(hash, lhs);
        hash = combine(hash, rhs);
    } else {
        for (const auto operand : operands)
            hash = combine(hash, canonical(aliases, operand).index);
    }
    const auto result = graph.opResults(operation).front();
    hash = combine(hash, static_cast<std::size_t>(graph.valueType(result)));
    hash = combine(hash, graph.valueWidth(result));
    hash = combine(hash, graph.valueSigned(result));
    hash = combine(hash, static_cast<std::size_t>(graph.valueDomain(result)));
    hash = combine(hash, hashRange(graph.valueShape(result)));
    std::size_t attributes = 0;
    for (const auto attr : graph.opAttrRange(operation)) {
        if (semanticAttribute(attr.key()) || attr.key() == regionAttr)
            attributes ^= combine(std::hash<std::string_view>{}(attr.key()), hashAttribute(attr.value()));
    }
    return combine(hash, attributes);
}

bool equivalent(const Graph& graph, OperationId a, OperationId b, const Aliases& aliases,
                const std::vector<uint8_t>* fireOps = nullptr)
{
    if (graph.opKind(a) != graph.opKind(b) ||
        !graph.sameValueType(graph.opResults(a).front(), graph.opResults(b).front())) return false;
    const auto aOperands = graph.opOperands(a);
    const auto bOperands = graph.opOperands(b);
    if (aOperands.size() != bOperands.size()) return false;
    if (commutativeCseOp(graph, a, fireOps) && commutativeCseOp(graph, b, fireOps)) {
        auto a0 = canonical(aliases, aOperands[0]);
        auto a1 = canonical(aliases, aOperands[1]);
        auto b0 = canonical(aliases, bOperands[0]);
        auto b1 = canonical(aliases, bOperands[1]);
        if (!((a0 == b0 && a1 == b1) || (a0 == b1 && a1 == b0))) return false;
    } else {
        for (std::size_t i = 0; i < aOperands.size(); ++i)
            if (canonical(aliases, aOperands[i]) != canonical(aliases, bOperands[i])) return false;
    }
    const auto aAttrs = graph.opAttrRange(a);
    const auto bAttrs = graph.opAttrRange(b);
    std::size_t count = 0;
    for (const auto attr : aAttrs) {
        if (!semanticAttribute(attr.key()) && attr.key() != regionAttr) continue;
        const auto other = bAttrs.find(attr.key());
        if (!other || !(attr.value() == other->value())) return false;
        ++count;
    }
    for (const auto attr : bAttrs) {
        if (semanticAttribute(attr.key()) || attr.key() == regionAttr) {
            if (!count) return false;
            --count;
        }
    }
    return count == 0;
}

bool cseCandidate(const Graph& graph, OperationId operation, bool keepDeclared)
{
    const auto kind = graph.opKind(operation);
    return kind != fixedPoint && graph.opResults(operation).size() == 1 &&
           canCseOperation(graph, operation) &&
           !(keepDeclared && graph.isDeclaredSymbol(graph.operationSymbol(operation)));
}

bool zero(const std::optional<Constant>& bits)
{
    return bits && !bits->hasUnknown() && !static_cast<bool>(bits->reductionOr());
}

bool one(const std::optional<Constant>& bits)
{
    return bits && !bits->hasUnknown() && bits->as<uint64_t>() == 1;
}

bool allOnes(const std::optional<Constant>& bits)
{
    return bits && !bits->hasUnknown() && static_cast<bool>(bits->reductionAnd());
}

std::optional<OperationKind> booleanMuxKind(const Graph& graph, OperationId operation,
                                            const std::vector<uint8_t>& protectedValue)
{
    const auto args = graph.opOperands(operation);
    if (args.size() != 3 || graph.opResults(operation).size() != 1) return {};
    const auto result = graph.opResults(operation).front();
    if (result.index >= protectedValue.size() || protectedValue[result.index] ||
        !binaryBit(graph, result) || graph.valueSigned(result) ||
        !std::ranges::all_of(args, [&](ValueId input) { return graph.sameValueType(input, result); })) return {};
    for (const auto attribute : graph.opAttrRange(operation))
        if (semanticAttribute(attribute.key())) return {};
    const auto select = args[0];
    const bool conjunction = args[2] == select || zero(literal(graph, args[2]));
    if (!conjunction && args[1] != select && !allOnes(literal(graph, args[1]))) return {};
    return conjunction ? op::bitAnd : op::bitOr;
}

enum class AssemblyRewriteKind : uint8_t { ConcatSlice, ArrayElement, MuxSlice, FieldCompare, DeadAssembly };

bool assemblyKind(OperationKind kind)
{
    return kind == op::concat || kind == op::arrayCreate;
}

bool bitsView(const Graph& graph, OperationId operation)
{
    if (!operation || graph.opKind(operation) != op::assign) return false;
    const auto base = graph.opOperands(operation).front();
    const auto result = graph.opResults(operation).front();
    return graph.valueType(base) == ValueType::Logic && graph.valueType(result) == ValueType::Logic &&
           graph.valueDomain(base) == graph.valueDomain(result) &&
           graph.valueWidth(base) == graph.valueWidth(result);
}

struct AssemblyPiece {
    ValueId value;
    int64_t low;
    int32_t width;
};

// Offsets within an array increase with operand index, while concat operands
// go from most to least significant. Field positions are searched by offset.
struct AssemblyLayout {
    ValueId value;
    std::vector<AssemblyPiece> fields;
};

using AssemblyLayouts = std::unordered_map<ValueId, AssemblyLayout, ValueIdHash>;

AssemblyLayouts assemblyLayouts(const Graph& graph, std::size_t threads)
{
    const auto operations = graph.operations();
    constexpr std::size_t shardSize = 16384;
    std::vector<std::vector<AssemblyLayout>> shards((operations.size() + shardSize - 1) / shardSize);
    parallelFor(shards.size(), threads, [&](std::size_t shard) {
        const auto start = shard * shardSize;
        const auto end = std::min(start + shardSize, operations.size());
        for (std::size_t i = start; i < end; ++i) {
            const auto producer = operations[i];
            const auto kind = graph.opKind(producer);
            if (!assemblyKind(kind)) continue;
            const auto value = graph.opResults(producer).front();
            if (graph.valueType(value) != ValueType::Logic ||
                graph.valueDomain(value) != LogicDomain::TwoState) continue;
            const auto operands = graph.opOperands(producer);
            if (operands.empty()) continue;
            AssemblyLayout layout{value, {}};
            layout.fields.reserve(operands.size());
            int64_t offset = 0;
            for (std::size_t slot = 0; slot < operands.size(); ++slot) {
                const auto field = operands[kind == op::concat ? operands.size() - 1 - slot : slot];
                const auto width = graph.valueWidth(field);
                if (width <= 0 || graph.valueType(field) != ValueType::Logic ||
                    graph.valueDomain(field) != LogicDomain::TwoState) break;
                layout.fields.push_back({field, offset, width});
                offset += width;
            }
            if (layout.fields.size() == operands.size() && offset == graph.valueWidth(value))
                shards[shard].push_back(std::move(layout));
        }
    });
    AssemblyLayouts layouts;
    std::size_t count = 0;
    for (const auto& shard : shards) count += shard.size();
    layouts.reserve(count);
    for (auto& shard : shards)
        for (auto& layout : shard) layouts.emplace(layout.value, std::move(layout));
    return layouts;
}

ValueId throughViews(const Graph& graph, ValueId value)
{
    while (bitsView(graph, graph.valueDef(value)))
        value = graph.opOperands(graph.valueDef(value)).front();
    return value;
}

std::optional<AssemblyPiece> fieldSlice(const AssemblyLayout& layout, int64_t low, int32_t width)
{
    const auto next = std::ranges::upper_bound(layout.fields, low, {}, &AssemblyPiece::low);
    if (next == layout.fields.begin()) return {};
    const auto& field = *std::prev(next);
    const auto offset = low - field.low;
    if (offset + width > field.width) return {};
    return AssemblyPiece{field.value, offset, width};
}

std::optional<int64_t> extractionOffset(const Graph& graph, OperationId operation)
{
    const auto operands = graph.opOperands(operation);
    const auto result = graph.opResults(operation).front();
    const auto width = graph.valueWidth(result);
    const auto base = operands.front();
    if (graph.valueDomain(result) != LogicDomain::TwoState || graph.valueType(result) != ValueType::Logic) return {};
    if (graph.opKind(operation) == op::sliceStatic) {
        const auto low = readAttribute<int64_t>(graph, operation, "sliceStart");
        if (low && *low >= 0 && *low <= static_cast<int64_t>(graph.valueWidth(base)) - width &&
            readAttribute<int64_t>(graph, operation, "sliceEnd") == *low + width - 1) return low;
        return {};
    }
    const auto shape = graph.valueShape(base);
    if (operands.size() - 1 > shape.size()) return {};
    int64_t offset = 0;
    int64_t stride = graph.valueWidth(base);
    for (std::size_t axis = 0; axis + 1 < operands.size(); ++axis) {
        const auto bits = literal(graph, operands[axis + 1]);
        if (!bits || bits->hasUnknown()) return {};
        const auto index = bits->as<uint64_t>();
        if (!index || *index >= static_cast<uint64_t>(shape[axis])) return {};
        stride /= shape[axis];
        offset += static_cast<int64_t>(*index) * stride;
    }
    if (stride != width) return {};
    return offset;
}

struct AssemblyRewrite {
    AssemblyRewriteKind kind = AssemblyRewriteKind::ConcatSlice;
    AssemblyPiece piece{};
};

bool exclusivelyUsed(const Graph& graph, const std::vector<uint8_t>& protectedValue,
                     ValueId value, OperationId consumer)
{
    if (value.index >= protectedValue.size() || protectedValue[value.index]) return false;
    const auto producer = graph.valueDef(value);
    if (!producer) return false;
    const auto users = graph.valueUsers(value);
    return !users.empty() && std::ranges::all_of(users, [=](const auto& user) {
        return user.operation == consumer;
    });
}

struct ArrayMuxMember {
    OperationId operation;
    std::size_t onTrue = 0;
    std::size_t onFalse = 0;
};

struct ArrayMuxPlan {
    ValueId base;
    std::string state;
    OperationKind readKind{};
    std::vector<ValueId> indexes;
    std::vector<int64_t> shape;
    std::optional<std::size_t> varyingAxis;
    std::vector<ArrayMuxMember> members;
    std::size_t readCount = 0;
};

bool collectArrayMux(const Graph& graph, OperationId operation, ArrayMuxPlan& plan,
                     const std::vector<uint8_t>& protectedValue, unsigned depth)
{
    if (!depth || plan.members.size() >= 64) return false;
    const auto kind = graph.opKind(operation);
    const auto args = graph.opOperands(operation);
    if (kind == op::sliceArray || kind == op::registerReadArrayPort) {
        const auto direct = kind == op::registerReadArrayPort;
        const auto indexes = args.subspan(!direct);
        const auto state = direct ? readAttribute<std::string>(graph, operation, "regSymbol").value() : std::string{};
        const auto base = direct ? ValueId{} : args.front();
        if (plan.indexes.empty()) {
            plan.readKind = kind;
            plan.base = base;
            plan.state = state;
            plan.indexes.assign(indexes.begin(), indexes.end());
            const auto axes = readAxes(graph, operation);
            for (std::size_t axis = 0; axis < axes.indexes.size(); ++axis)
                plan.shape.push_back(axes.extent(axis));
        }
        if (plan.readKind != kind || plan.base != base || plan.state != state ||
            plan.indexes.size() != indexes.size()) return false;
        for (std::size_t axis = 0; axis < plan.indexes.size(); ++axis) {
            const auto original = plan.indexes[axis];
            const auto index = indexes[axis];
            if (original == index) continue;
            const auto first = readIndex(graph, original, plan.shape[axis], direct).constant;
            const auto next = readIndex(graph, index, plan.shape[axis], direct).constant;
            if (first < 0 || next < 0 || !graph.sameValueType(original, index) || graph.valueSigned(index))
                return false;
            if (first == next) continue;
            if (plan.varyingAxis && *plan.varyingAxis != axis) return false;
            plan.varyingAxis = axis;
        }
        plan.members.push_back({operation});
        ++plan.readCount;
        return true;
    }
    if (kind != op::mux || !scalarIndex(graph, args[0]) || graph.valueWidth(args[0]) != 1 ||
        graph.valueDomain(graph.opResults(operation).front()) != LogicDomain::TwoState) return false;
    const auto result = graph.opResults(operation).front();
    const auto onTrue = args[1];
    const auto onFalse = args[2];
    if (onTrue == onFalse || args[0] == onTrue || args[0] == onFalse ||
        !graph.sameValueType(onTrue, result) || !graph.sameValueType(onFalse, result) ||
        !exclusivelyUsed(graph, protectedValue, onTrue, operation) ||
        !exclusivelyUsed(graph, protectedValue, onFalse, operation)) return false;
    if (!collectArrayMux(graph, graph.valueDef(onTrue), plan, protectedValue, depth - 1)) return false;
    const auto left = plan.members.size() - 1;
    if (!collectArrayMux(graph, graph.valueDef(onFalse), plan, protectedValue, depth - 1)) return false;
    const auto right = plan.members.size() - 1;
    // Direct readers must precede their state's writers. Input and literal
    // conditions add no state dependency ahead of the new indexed reader.
    if (!plan.state.empty() && !graph.valueIsInput(args[0]) && !literal(graph, args[0])) return false;
    plan.members.push_back({operation, left, right});
    return true;
}

int64_t rewriteArrayMuxes(Graph& graph, const Levels& levels,
                          const std::vector<uint8_t>& protectedValue, std::size_t threads)
{
    const auto operations = graph.operations();
    std::vector<uint8_t> alive(idCapacity(operations));
    // New selector muxes are not members of the input levels. Existing muxes
    // may be erased by a later consumer in reverse topological order.
    parallelFor(operations.size(), threads, [&](std::size_t i) {
        const auto opId = operations[i];
        alive[opId.index] = graph.opKind(opId) == op::mux;
    });
    RemovedValues removedValues;
    const bool hasMetadata = hasValueMetadata(graph);
    int64_t matches = 0;
    for (auto it = levels.operations.rbegin(); it != levels.operations.rend(); ++it) {
        const auto operation = *it;
        if (operation.index >= alive.size() || !alive[operation.index])
            continue;
        const auto arms = graph.opOperands(operation);
        const auto possible = [&](ValueId value) {
            const auto producer = graph.valueDef(value);
            if (!producer) return false;
            const auto kind = graph.opKind(producer);
            return kind == op::mux || kind == op::sliceArray || kind == op::registerReadArrayPort;
        };
        if (arms.size() != 3 || !possible(arms[1]) || !possible(arms[2])) continue;
        ArrayMuxPlan plan;
        // Each old mux becomes an index mux. Only the leaf reads pay for the new read.
        if (!collectArrayMux(graph, operation, plan, protectedValue, 12) || !plan.varyingAxis ||
            plan.readCount < 1) continue;

        const auto axis = *plan.varyingAxis;
        const auto indexType = graph.valueLogicalType(plan.indexes[axis]);
        std::vector<ValueId> selected;
        selected.reserve(plan.members.size());
        for (const auto& member : plan.members) {
            if (graph.opKind(member.operation) == plan.readKind) {
                selected.push_back(graph.opOperands(member.operation)[axis + static_cast<bool>(plan.base)]);
                continue;
            }
            const auto condition = graph.opOperands(member.operation).front();
            const auto selector = graph.createTemporaryOperation(op::mux);
            const auto index = graph.createTemporaryValue(indexType);
            const ValueId args[]{condition, selected[member.onTrue], selected[member.onFalse]};
            graph.replaceOperands(selector, args);
            graph.addResult(selector, index);
            core::detail::mergeFirrtlProvenance(graph, selector, member.operation);
            selected.push_back(index);
        }
        plan.indexes[axis] = selected.back();
        if (plan.base) plan.indexes.insert(plan.indexes.begin(), plan.base);
        graph.setOpKind(operation, plan.readKind);
        if (!plan.state.empty()) graph.setAttr(operation, "regSymbol", plan.state);
        graph.replaceOperands(operation, plan.indexes);
        for (auto member = std::next(plan.members.rbegin()); member != plan.members.rend(); ++member) {
            core::detail::mergeFirrtlProvenance(graph, operation, member->operation);
            const auto value = graph.opResults(member->operation).front();
            alive[member->operation.index] = false;
            if (hasMetadata) removedValues.insert(graph, value);
            if (!graph.eraseOpUnchecked(member->operation) || !graph.eraseValue(value))
                throw std::runtime_error("Cannot erase a replaced array selection");
        }
        ++matches;
    }
    if (hasMetadata && !removedValues.empty())
        pruneValueMetadata(graph, removedValues);
    return matches;
}

// Read-only screening in contiguous chunks. Replay the plans in graph order.
template<class Row, class Inspect>
std::vector<Row> collectRows(const Graph& graph, std::size_t threads, Inspect inspect)
{
    const auto operations = graph.operations();
    constexpr std::size_t chunk = 16384;
    std::vector<std::vector<Row>> shards((operations.size() + chunk - 1) / chunk);
    parallelFor(shards.size(), threads, [&](std::size_t i) {
        const auto begin = i * chunk;
        for (const auto operation : operations.subspan(begin, std::min(chunk, operations.size() - begin)))
            inspect(operation, shards[i]);
    });
    std::size_t count = 0;
    for (const auto& shard : shards) count += shard.size();
    std::vector<Row> rows;
    rows.reserve(count);
    for (auto& shard : shards) std::ranges::move(shard, std::back_inserter(rows));
    return rows;
}

bool annotateReadAccesses(Graph& graph, std::size_t threads, int64_t muxes)
{
    const auto reads = collectRows<OperationId>(graph, threads, [&](OperationId operation, auto& rows) {
        const auto kind = graph.opKind(operation);
        if (kind == op::sliceArray || kind == op::registerReadArrayPort) rows.push_back(operation);
    });
    struct Facts {
        std::vector<int64_t> indexes;
        std::vector<int64_t> inBounds;
    };
    std::vector<Facts> facts(reads.size());
    parallelFor(reads.size(), threads, [&](std::size_t i) {
        const auto axes = readAxes(graph, reads[i]);
        const bool stateRead = graph.opKind(reads[i]) == op::registerReadArrayPort;
        auto& row = facts[i];
        for (std::size_t axis = 0; axis < axes.indexes.size(); ++axis) {
            const auto known = readIndex(graph, axes.indexes[axis], axes.extent(axis), stateRead);
            row.indexes.push_back(known.constant);
            row.inBounds.push_back(known.inBounds);
        }
    });
    bool changed = muxes != 0;
    int64_t constantReads = 0;
    int64_t provenReads = 0;
    for (std::size_t i = 0; i < reads.size(); ++i) {
        const auto operation = reads[i];
        auto& row = facts[i];
        const bool proved = std::ranges::find(row.inBounds, 1) != row.inBounds.end();
        bool rangeProof = false;
        bool constant = false;
        for (std::size_t axis = 0; axis < row.indexes.size(); ++axis) {
            constant |= row.indexes[axis] >= 0;
            rangeProof |= row.inBounds[axis] && row.indexes[axis] < 0;
        }
        constantReads += constant;
        provenReads += rangeProof;
        if (proved) {
            if (readAttribute<std::vector<int64_t>>(graph, operation, readConstantIndicesAttr) != row.indexes) {
                graph.setAttr(operation, readConstantIndicesAttr, std::move(row.indexes));
                changed = true;
            }
            if (readAttribute<std::vector<int64_t>>(graph, operation, readInBoundsAttr) != row.inBounds) {
                graph.setAttr(operation, readInBoundsAttr, std::move(row.inBounds));
                changed = true;
            }
        } else {
            changed |= graph.eraseAttr(operation, readConstantIndicesAttr);
            changed |= graph.eraseAttr(operation, readInBoundsAttr);
        }
    }
    const auto countKey = [](std::size_t index) { return "grhsim.simplify.read." + std::string(readRewriteNames[index]); };
    const auto totalMuxes = std::get<int64_t>(graph.metadata(countKey(2)).value_or(int64_t{0})) + muxes;
    const std::array counts{constantReads, provenReads, totalMuxes};
    for (std::size_t i = 0; i < counts.size(); ++i) {
        if (graph.metadata(countKey(i)).value_or(int64_t{0}) != AttributeValue(counts[i])) {
            graph.setMetadata(countKey(i), counts[i]);
            changed = true;
        }
    }
    return changed;
}

void setExtraction(Graph& graph, OperationId operation, AssemblyPiece piece)
{
    if (graph.opKind(operation) == op::sliceArray) {
        graph.eraseAttr(operation, readConstantIndicesAttr);
        graph.eraseAttr(operation, readInBoundsAttr);
    }
    graph.eraseAttr(operation, "sliceStart");
    graph.eraseAttr(operation, "sliceEnd");
    graph.replaceOperands(operation, std::span(&piece.value, 1));
    graph.setOpKind(operation, op::sliceStatic);
    graph.setAttr(operation, "sliceStart", piece.low);
    graph.setAttr(operation, "sliceEnd", piece.low + piece.width - 1);
}

void setCopy(Graph& graph, OperationId operation, ValueId value)
{
    if (graph.opKind(operation) == op::sliceArray) {
        graph.eraseAttr(operation, readConstantIndicesAttr);
        graph.eraseAttr(operation, readInBoundsAttr);
    }
    graph.eraseAttr(operation, "sliceStart");
    graph.eraseAttr(operation, "sliceEnd");
    graph.replaceOperands(operation, std::span(&value, 1));
    graph.setOpKind(operation, op::assign);
}

// These operations commute with reduction modulo 2^width. The shift distance
// is a control operand and must retain every bit, even for a one-bit result.
bool prefixCompatible(const Graph& graph, OperationId operation, int32_t width)
{
    const auto kind = graph.opKind(operation);
    const auto args = graph.opOperands(operation);
    switch (kind) {
    case op::assign:
        if (!bitsView(graph, operation)) return false;
        break;
    case op::concat:
        return std::ranges::all_of(args, [&](ValueId arg) { return detail::scalarIndex(graph, arg); });
    case op::add: case op::sub: case op::mul:
    case op::bitAnd: case op::bitOr: case op::bitXor: case op::bitXnor:
    case op::bitNot: case op::shl:
        if (args.size() != (kind == op::bitNot ? 1 : 2)) return false;
        break;
    default:
        return false;
    }
    for (const auto arg : kind == op::shl ? args.first(1) : args) {
        if (!detail::scalarIndex(graph, arg) || (graph.valueSigned(arg) && graph.valueWidth(arg) < width))
            return false;
    }
    return true;
}

bool narrowPrefixes(Graph& graph, const std::vector<uint8_t>& protectedValue, const Levels& levels,
                    std::size_t threads)
{
    // Peers only contribute a maximum to earlier levels. The level barrier
    // makes each result's complete demand visible before its producer runs.
    std::vector<std::atomic<int32_t>> required(idCapacity(graph.values()));
    std::vector<int32_t> widths(levels.operations.size());
    const auto propagate = [&](std::size_t index) {
        const auto operation = levels.operations[index];
        const auto kind = graph.opKind(operation);
        const auto args = graph.opOperands(operation);
        const auto results = graph.opResults(operation);
        const auto demand = [&](ValueId arg, int32_t width) {
            auto& need = required[arg.index];
            auto old = need.load(std::memory_order_relaxed);
            while (old < width && !need.compare_exchange_weak(old, width, std::memory_order_relaxed)) {}
        };
        if (kind == op::sliceStatic && args.size() == 1 && results.size() == 1) {
            const auto low = readAttribute<int64_t>(graph, operation, "sliceStart").value_or(-1);
            const auto size = graph.valueWidth(results.front());
            if (size > 0 && low >= 0 && low <= graph.valueWidth(args.front()) - size &&
                readAttribute<int64_t>(graph, operation, "sliceEnd") == low + size - 1) {
                demand(args.front(), static_cast<int32_t>(low + size));
                return;
            }
        }
        if (results.size() == 1) {
            const auto result = results.front();
            const auto width = required[result.index].load(std::memory_order_relaxed);
            if (width > 0 && width < graph.valueWidth(result) && !protectedValue[result.index] &&
                detail::scalarIndex(graph, result) && prefixCompatible(graph, operation, width)) {
                widths[index] = width;
                auto remaining = width;
                for (auto arg = args.rbegin(); arg != args.rend(); ++arg) {
                    demand(*arg, kind == op::shl && arg == args.rbegin() ? graph.valueWidth(*arg) : remaining);
                    if (kind == op::concat) remaining = std::max(0, remaining - graph.valueWidth(*arg));
                }
                return;
            }
        }
        for (const auto arg : args) demand(arg, std::numeric_limits<int32_t>::max());
    };
    LevelWorkers workers(threads);
    for (auto level = levels.ends.size(); level > 0; --level) {
        const auto end = levels.ends[level - 1];
        const auto begin = level == 1 ? 0 : levels.ends[level - 2];
        workers.run(end - begin, end - begin, [&](std::size_t i) { propagate(end - 1 - i); });
    }
    bool changed = false;
    // Rewrite producers first so that equal-width consumers reuse them.
    for (std::size_t index = 0; index < widths.size(); ++index) {
        const auto width = widths[index];
        if (!width) continue;
        const auto operation = levels.operations[index];
        const auto result = graph.opResults(operation).front();
        const auto args = graph.opOperands(operation);
        const auto kind = graph.opKind(operation);
        if (kind == op::assign || kind == op::concat) {
            // Keep the view's width consistent if a producer shrank. Only
            // dead high bits can move. The demanded suffix keeps its offsets.
            int32_t total = 0;
            for (const auto arg : args) total += graph.valueWidth(arg);
            if (total == graph.valueWidth(result)) continue;
            graph.setValueLogicalType(result, {ValueType::Logic, total, false, LogicDomain::TwoState, {}});
        } else {
            const LogicalType type{ValueType::Logic, width, false, LogicDomain::TwoState, {}};
            const auto count = args.size();
            std::array<ValueId, 2> inputs{};
            std::ranges::copy(args, inputs.begin());
            for (std::size_t i = 0; i < count; ++i) {
                if (i == 1 && graph.opKind(operation) == op::shl) break;
                const auto arg = inputs[i];
                if (graph.valueWidth(arg) <= width && !graph.valueSigned(arg)) continue;
                const auto slice = graph.createTemporaryOperation(op::sliceStatic);
                inputs[i] = graph.createTemporaryValue(type);
                graph.addOperand(slice, arg);
                graph.addResult(slice, inputs[i]);
                graph.setAttr(slice, "sliceStart", int64_t{0});
                graph.setAttr(slice, "sliceEnd", int64_t{width - 1});
                core::detail::mergeFirrtlProvenance(graph, slice, operation);
            }
            graph.replaceOperands(operation, std::span(inputs).first(count));
            graph.setValueLogicalType(result, type);
        }
        changed = true;
        for (const auto& user : graph.valueUsers(result)) {
            const auto slice = user.operation;
            if (graph.opKind(slice) == op::sliceStatic && graph.sameValueType(result, graph.opResults(slice).front())) {
                graph.eraseAttr(slice, "sliceStart");
                graph.eraseAttr(slice, "sliceEnd");
                graph.setOpKind(slice, op::assign);
            }
        }
    }
    return changed;
}

using RewriteCount = std::array<int64_t, 2>;
using RewriteCounts = std::array<RewriteCount, assemblyRewriteNames.size()>;

void addRewriteCounts(Graph& graph, const RewriteCounts& counts)
{
    for (std::size_t i = 0; i < counts.size(); ++i) {
        for (std::size_t j = 0; j < counts[i].size(); ++j) {
            if (!counts[i][j]) continue;
            const auto key = "grhsim.simplify.assembly." + std::string(assemblyRewriteNames[i]) +
                             (j == 0 ? ".matches" : ".removed-operations");
            const auto previous = std::get<int64_t>(graph.metadata(key).value_or(int64_t{0}));
            graph.setMetadata(key, previous + counts[i][j]);
        }
    }
}

bool rewriteAssemblies(Graph& graph, const std::vector<uint8_t>& protectedValue, std::size_t threads, bool keepDeclared)
{
    const auto layouts = assemblyLayouts(graph, threads);
    const auto operations = graph.operations();
    constexpr std::size_t shardSize = 16384;
    using PlannedRewrite = std::pair<OperationId, AssemblyRewrite>;
    std::vector<std::vector<PlannedRewrite>> plans((operations.size() + shardSize - 1) / shardSize);
    parallelFor(plans.size(), threads, [&](std::size_t shard) {
        const auto start = shard * shardSize;
        const auto end = std::min(start + shardSize, operations.size());
        for (std::size_t i = start; i < end; ++i) {
            const auto operation = operations[i];
            const auto kind = graph.opKind(operation);
            if (kind == op::eq || kind == op::ne || kind == op::caseEq || kind == op::caseNe ||
                kind == op::wildcardEq || kind == op::wildcardNe) {
                const auto operands = graph.opOperands(operation);
                if (layouts.contains(throughViews(graph, operands[0])) &&
                    layouts.contains(throughViews(graph, operands[1])))
                    plans[shard].push_back({operation, {AssemblyRewriteKind::FieldCompare, {}}});
                continue;
            }
            if (kind != op::sliceStatic && kind != op::sliceArray && kind != op::assign) continue;
            const auto base = graph.opOperands(operation).front();
            const auto result = graph.opResults(operation).front();
            const bool singleLeafAssign = kind == op::assign;
            if (singleLeafAssign) {
                const auto shape = graph.valueShape(base);
                if (shape.empty() || !graph.valueShape(result).empty() ||
                    !std::ranges::all_of(shape, [](int64_t extent) { return extent == 1; }) ||
                    !bitsView(graph, operation) || graph.valueDomain(base) != LogicDomain::TwoState ||
                    graph.valueDomain(result) != LogicDomain::TwoState) continue;
            }
            const auto source = throughViews(graph, base);
            const auto producer = graph.valueDef(source);
            const bool multiUserProjection = [&] {
                if (!singleLeafAssign || graph.valueIsOutput(base) || protectedValue[base.index] ||
                    (keepDeclared && graph.isDeclaredSymbol(graph.valueSymbol(base)))) return false;
                const auto users = graph.valueUsers(base);
                if (users.size() < 2) return false;
                if (producer && graph.opKind(producer) == op::mux) return false;
                const auto sourceIsScalar = graph.valueType(source) == ValueType::Logic &&
                    graph.valueDomain(source) == LogicDomain::TwoState && graph.valueShape(source).empty();
                const auto sourceLayout = layouts.find(source);
                if (!sourceIsScalar && sourceLayout == layouts.end()) return false;
                return std::ranges::all_of(users, [&](const auto& user) {
                    const auto userKind = graph.opKind(user.operation);
                    const auto userArgs = graph.opOperands(user.operation);
                    const auto userResults = graph.opResults(user.operation);
                    if (userArgs.empty() || userArgs.front() != base || userResults.size() != 1 ||
                        (keepDeclared && (graph.isDeclaredSymbol(graph.operationSymbol(user.operation)) ||
                                          graph.isDeclaredSymbol(graph.valueSymbol(userResults.front())))) ||
                        protectedValue[userResults.front().index]) return false;
                    const auto userResult = userResults.front();
                    if (graph.valueType(userResult) != ValueType::Logic ||
                        graph.valueDomain(userResult) != LogicDomain::TwoState ||
                        !graph.valueShape(userResult).empty()) return false;
                    const auto low = userKind == op::assign ? std::optional<int64_t>{0} :
                        (userKind == op::sliceArray ? extractionOffset(graph, user.operation) : std::nullopt);
                    if (!low || *low != 0) return false;
                    if (userKind == op::assign) {
                        const auto userShape = graph.valueShape(base);
                        if (!bitsView(graph, user.operation) ||
                            !std::ranges::all_of(userShape, [](int64_t extent) { return extent == 1; }) ||
                            graph.valueWidth(userResult) != graph.valueWidth(base)) return false;
                    } else if (userKind != op::sliceArray) {
                        return false;
                    }
                    if (sourceIsScalar)
                        return graph.valueWidth(userResult) == graph.valueWidth(source);
                    return fieldSlice(sourceLayout->second, *low, graph.valueWidth(userResult)).has_value();
                });
            }();
            if ((keepDeclared && graph.isDeclaredSymbol(graph.operationSymbol(operation))) ||
                graph.valueDomain(source) != LogicDomain::TwoState) continue;
            if (singleLeafAssign && !multiUserProjection &&
                (graph.valueUsers(base).size() > 1 || graph.valueIsOutput(base))) continue;
            const auto found = layouts.find(source);
            const bool mux = producer && graph.opKind(producer) == op::mux;
            if (singleLeafAssign && graph.valueUsers(base).size() > 1 && !multiUserProjection) continue;
            if (found == layouts.end() && !mux && base == source) continue;
            const auto low = singleLeafAssign ? std::optional<int64_t>{0} : extractionOffset(graph, operation);
            if (!low) continue;
            const auto width = graph.valueWidth(result);
            const auto piece = found == layouts.end() ? std::nullopt : fieldSlice(found->second, *low, width);
            if (!piece && source != base && graph.valueType(source) == ValueType::Logic &&
                graph.valueShape(source).empty() && graph.valueShape(result).empty() &&
                *low >= 0 && *low + width <= graph.valueWidth(source) && producer != operation) {
                // Keep a full mux view and shared scalar slices together. Exposing
                // a partial use here can split the next round's common producer.
                if ((!singleLeafAssign && mux && width == graph.valueWidth(source)) ||
                    (kind == op::sliceStatic && graph.valueUsers(base).size() > 1)) continue;
                // First let S-17 combine sibling reads of a shared view. Its
                // constant index facts also identify any remaining projections.
                if (kind == op::sliceArray && width < graph.valueWidth(source) &&
                    graph.valueUsers(base).size() > 1 && !graph.opAttrRange(operation).find(readConstantIndicesAttr))
                    continue;
                plans[shard].push_back({operation, {
                    kind != op::sliceStatic ? AssemblyRewriteKind::ArrayElement : AssemblyRewriteKind::ConcatSlice,
                    {source, *low, width}}});
            } else if (mux) {
                const bool scalarSlice = kind == op::sliceStatic && width < graph.valueWidth(source);
                const bool arrayLeaf = (kind == op::sliceArray || singleLeafAssign) &&
                    graph.valueShape(result).empty();
                if (base == source && (scalarSlice || arrayLeaf) &&
                    exclusivelyUsed(graph, protectedValue, source, operation))
                    plans[shard].push_back({operation, {AssemblyRewriteKind::MuxSlice, {source, *low, width}}});
            } else if (piece) {
                if (graph.valueDef(piece->value) == operation) continue;
                if (piece->width < graph.valueWidth(source) || piece->value != base)
                    plans[shard].push_back({operation, {
                        kind != op::sliceStatic || graph.opKind(producer) == op::arrayCreate
                            ? AssemblyRewriteKind::ArrayElement : AssemblyRewriteKind::ConcatSlice,
                        *piece}});
            }
        }
    });

    if (std::ranges::all_of(plans, [](const auto& shard) { return shard.empty(); })) return false;
    RewriteCounts counts{};
    Aliases aliases(idCapacity(graph.values()));
    auto note = [&](AssemblyRewriteKind kind, int64_t removed) {
        auto& count = counts[static_cast<std::size_t>(kind)];
        ++count[0];
        count[1] += removed;
    };
    std::vector<std::pair<OperationId, ValueId>> dead;
    auto eraseCandidate = [&](ValueId value) {
        if (const auto operation = graph.valueDef(value)) dead.emplace_back(operation, value);
    };
    const bool hasMetadata = hasValueMetadata(graph);
    RemovedValues removedValues;
    std::unordered_set<ValueId, ValueIdHash> erasedValues;
    auto erase = [&](OperationId operation, ValueId value) {
        if (hasMetadata) removedValues.insert(graph, value);
        erasedValues.insert(value);
        if (!graph.eraseOpUnchecked(operation) || !graph.eraseValue(value))
            throw std::runtime_error("Cannot erase a redundant assembly operation");
    };
    auto addOp = [&](OperationKind kind, const LogicalType& type,
                     std::span<const ValueId> operands, OperationId source) {
        const auto operation = graph.createTemporaryOperation(kind);
        const auto result = graph.createTemporaryValue(type);
        graph.replaceOperands(operation, operands);
        graph.addResult(operation, result);
        core::detail::mergeFirrtlProvenance(graph, operation, source);
        return result;
    };
    for (const auto& shard : plans) for (const auto& [operation, rewrite] : shard) {
        if (rewrite.kind == AssemblyRewriteKind::FieldCompare || rewrite.kind == AssemblyRewriteKind::MuxSlice)
            continue;
        const auto result = graph.opResults(operation).front();
        const auto base = graph.opOperands(operation).front();
        const auto indices = graph.opOperands(operation).subspan(1);
        for (const auto index : indices) eraseCandidate(index);
        eraseCandidate(base);
        const auto piece = rewrite.piece;
        if (piece.low == 0 && graph.valueWidth(piece.value) == piece.width) {
            if (!protectedValue[result.index] && graph.sameValueType(piece.value, result)) {
                aliases[result.index] = piece.value;
                note(rewrite.kind, 1);
                continue;
            }
            setCopy(graph, operation, piece.value);
        } else if (const auto bits = graph.opKind(operation) == op::sliceStatic
                                         ? literal(graph, piece.value) : std::nullopt) {
            const auto field = bits->slice(piece.low + piece.width - 1, piece.low);
            graph.replaceOperands(operation, {});
            graph.eraseAttr(operation, readConstantIndicesAttr);
            graph.eraseAttr(operation, readInBoundsAttr);
            graph.eraseAttr(operation, "sliceStart");
            graph.eraseAttr(operation, "sliceEnd");
            graph.setOpKind(operation, op::constant);
            graph.setAttr(operation, "constValue", field.toString(slang::LiteralBase::Hex, true, piece.width));
        } else {
            setExtraction(graph, operation, piece);
        }
        note(rewrite.kind, 0);
    }
    for (const auto& shard : plans) for (const auto& [operation, rewrite] : shard) {
        if (rewrite.kind != AssemblyRewriteKind::ConcatSlice && rewrite.kind != AssemblyRewriteKind::ArrayElement)
            continue;
        const auto result = graph.opResults(operation).front();
        if (aliases[result.index]) erasedValues.insert(result);
    }
    commitAliases(graph, aliases, keepDeclared);

    // Costed rewrites are checked on the committed graph. A deleted producer
    // funds at most one rewrite, even if several parallel plans saw it.
    for (const auto& shard : plans) for (const auto& [operation, rewrite] : shard) {
        if (rewrite.kind != AssemblyRewriteKind::MuxSlice && rewrite.kind != AssemblyRewriteKind::FieldCompare)
            continue;
        const auto result = graph.opResults(operation).front();
        if (rewrite.kind == AssemblyRewriteKind::MuxSlice) {
            const auto base = graph.opOperands(operation).front();
            const auto mux = graph.valueDef(base);
            if (!mux || graph.opKind(mux) != op::mux ||
                !exclusivelyUsed(graph, protectedValue, base, operation)) continue;
            const auto muxArgs = graph.opOperands(mux);
            const std::array inputs{muxArgs[0], muxArgs[1], muxArgs[2]};
            const auto type = graph.valueLogicalType(result);
            const auto width = graph.valueWidth(base);
            const auto low = rewrite.piece.low;
            const auto pieceWidth = rewrite.piece.width;
            std::array<AssemblyPiece, 2> pieces{{
                {inputs[1], low, pieceWidth}, {inputs[2], low, pieceWidth},
            }};
            if (graph.valueWidth(inputs[1]) != width || graph.valueWidth(inputs[2]) != width ||
                !std::ranges::equal(graph.valueShape(inputs[1]), graph.valueShape(base)) ||
                !std::ranges::equal(graph.valueShape(inputs[2]), graph.valueShape(base)) ||
                graph.valueType(inputs[1]) != ValueType::Logic || graph.valueType(inputs[2]) != ValueType::Logic ||
                graph.valueDomain(inputs[1]) != LogicDomain::TwoState ||
                graph.valueDomain(inputs[2]) != LogicDomain::TwoState ||
                !type.shape.empty()) continue;
            const bool array = !graph.valueShape(base).empty();
            const auto operationKind = graph.opKind(operation);
            if (array != (operationKind == op::sliceArray || operationKind == op::assign)) continue;
            std::array<std::optional<Constant>, 2> constants;
            for (std::size_t arm = 0; arm < pieces.size(); ++arm) {
                auto& piece = pieces[arm];
                const auto unwrapped = throughViews(graph, piece.value);
                const auto layout = layouts.find(unwrapped);
                if (layout != layouts.end()) {
                    if (auto field = fieldSlice(layout->second, low, pieceWidth)) {
                        field->value = canonical(aliases, field->value);
                        if (!erasedValues.contains(field->value) && graph.valueShape(field->value).empty()) {
                            piece = *field;
                            continue;
                        }
                    }
                }
                if (!array) continue;
                if (unwrapped != piece.value && graph.valueShape(unwrapped).empty()) {
                    piece.value = unwrapped;
                } else if (auto bits = detail::logicLiteral(graph, unwrapped, width)) {
                    constants[arm] = bits->slice(low + pieceWidth - 1, low);
                    piece.value = {}; // A new literal does not retain the original array.
                }
            }
            // Splitting only one arm exposes shared aggregate lanes as independent roots.
            const auto scalarArm = [&](std::size_t arm) {
                const auto value = pieces[arm].value;
                return constants[arm].has_value() || (value && graph.valueShape(value).empty() &&
                    graph.valueType(value) == ValueType::Logic && graph.valueDomain(value) == LogicDomain::TwoState);
            };
            if (array && (!scalarArm(0) || !scalarArm(1))) continue;
            const auto direct = [&](AssemblyPiece piece) {
                return piece.value && piece.low == 0 && graph.sameValueType(piece.value, result);
            };
            const int32_t added = !direct(pieces[0]) + !direct(pieces[1]);
            const bool removesYes = pieces[0].value != inputs[1] && pieces[1].value != inputs[1] &&
                inputs[1] != inputs[0] && exclusivelyUsed(graph, protectedValue, inputs[1], mux);
            const bool removesNo = inputs[2] != inputs[1] && pieces[0].value != inputs[2] &&
                pieces[1].value != inputs[2] && inputs[2] != inputs[0] &&
                exclusivelyUsed(graph, protectedValue, inputs[2], mux);
            // A prior rewrite may have removed either branch's old layout.
            // Read the current producer before creating any graph entities.
            const auto yes = graph.valueDef(inputs[1]);
            const auto no = graph.valueDef(inputs[2]);
            const int32_t removedCount = 1 + removesYes + removesNo;
            if (added > removedCount) continue;
            core::detail::mergeFirrtlProvenance(graph, operation, mux);
            if (removesYes) core::detail::mergeFirrtlProvenance(graph, operation, yes);
            if (removesNo) core::detail::mergeFirrtlProvenance(graph, operation, no);
            std::array args{inputs[0], pieces[0].value, pieces[1].value};
            for (std::size_t arm = 0; arm < pieces.size(); ++arm) {
                const auto& piece = pieces[arm];
                if (direct(piece)) continue;
                auto& value = args[arm + 1];
                if (constants[arm]) {
                    value = addOp(op::constant, type, {}, operation);
                    graph.setAttr(graph.valueDef(value), "constValue",
                                  constants[arm]->toString(slang::LiteralBase::Hex, true, pieceWidth));
                } else {
                    value = addOp(op::sliceStatic, type, std::span(&piece.value, 1), operation);
                    setExtraction(graph, graph.valueDef(value), piece);
                }
            }
            if (array) {
                for (const auto index : graph.opOperands(operation).subspan(1)) eraseCandidate(index);
                graph.eraseAttr(operation, readConstantIndicesAttr);
                graph.eraseAttr(operation, readInBoundsAttr);
            }
            graph.eraseAttr(operation, "sliceStart");
            graph.eraseAttr(operation, "sliceEnd");
            graph.replaceOperands(operation, args);
            graph.setOpKind(operation, op::mux);
            erase(mux, base);
            if (removesYes) erase(yes, inputs[1]);
            if (removesNo) erase(no, inputs[2]);
            note(rewrite.kind, removedCount - added);
        } else {
            const auto operands = graph.opOperands(operation);
            const std::array inputs{operands[0], operands[1]};
            if (inputs[0] == inputs[1] || !graph.sameValueType(inputs[0], inputs[1]) ||
                graph.valueDomain(result) != LogicDomain::TwoState || graph.valueWidth(result) != 1 ||
                (keepDeclared && graph.isDeclaredSymbol(graph.operationSymbol(operation)))) continue;
            const auto left = layouts.find(inputs[0]);
            const auto right = layouts.find(inputs[1]);
            if (left == layouts.end() || right == layouts.end()) continue;
            const auto& leftFields = left->second.fields;
            const auto& rightFields = right->second.fields;
            if (leftFields.size() != rightFields.size() || leftFields.size() < 2 ||
                !exclusivelyUsed(graph, protectedValue, inputs[0], operation) ||
                !exclusivelyUsed(graph, protectedValue, inputs[1], operation)) continue;
            const auto leftDef = graph.valueDef(inputs[0]);
            const auto rightDef = graph.valueDef(inputs[1]);
            if (graph.opKind(leftDef) != graph.opKind(rightDef) ||
                !std::ranges::equal(leftFields, rightFields, [&](const auto& a, const auto& b) {
                    const auto av = canonical(aliases, a.value);
                    const auto bv = canonical(aliases, b.value);
                    return !erasedValues.contains(av) && !erasedValues.contains(bv) &&
                           graph.sameValueType(av, bv) && graph.valueShape(av).empty();
                })) continue;
            const auto kind = graph.opKind(operation);
            const bool equality = kind == op::eq || kind == op::caseEq || kind == op::wildcardEq;
            std::vector<std::array<ValueId, 2>> pairs;
            for (std::size_t field = 0; field < leftFields.size(); ++field) {
                const auto a = canonical(aliases, leftFields[field].value);
                const auto b = canonical(aliases, rightFields[field].value);
                if (a != b) pairs.push_back({a, b});
            }
            const auto added = pairs.empty() ? int64_t{0} : static_cast<int64_t>(pairs.size()) * 2 - 2;
            constexpr int64_t removedCount = 2;
            if (added > removedCount) continue;
            core::detail::mergeFirrtlProvenance(graph, operation, leftDef);
            core::detail::mergeFirrtlProvenance(graph, operation, rightDef);
            const auto type = graph.valueLogicalType(result);
            if (pairs.empty()) {
                graph.replaceOperands(operation, {});
                graph.setOpKind(operation, op::constant);
                graph.setAttr(operation, "constValue", std::string(equality ? "1'h1" : "1'h0"));
            } else if (pairs.size() == 1) {
                graph.replaceOperands(operation, pairs.front());
            } else {
                const auto reduce = equality ? op::bitAnd : op::bitOr;
                auto merged = addOp(kind, type, pairs.front(), operation);
                for (std::size_t i = 1; i < pairs.size(); ++i) {
                    const auto comparison = addOp(kind, type, pairs[i], operation);
                    const std::array args{merged, comparison};
                    if (i + 1 == pairs.size()) {
                        graph.replaceOperands(operation, args);
                        graph.setOpKind(operation, reduce);
                    } else {
                        merged = addOp(reduce, type, args, operation);
                    }
                }
            }
            erase(leftDef, inputs[0]);
            erase(rightDef, inputs[1]);
            note(rewrite.kind, removedCount - added);
        }
    }
    while (!dead.empty()) {
        const auto [operation, value] = dead.back();
        dead.pop_back();
        // Other candidates can reference the same value, including one removed
        // by an earlier rewrite in this round.
        if (erasedValues.contains(value) || graph.valueDef(value) != operation ||
            value.index >= protectedValue.size() || protectedValue[value.index] || !graph.valueUsers(value).empty() ||
            (keepDeclared && graph.isDeclaredSymbol(graph.operationSymbol(operation)))) continue;
        const auto kind = graph.opKind(operation);
        if (!assemblyKind(kind) && !bitsView(graph, operation) && kind != op::constant) continue;
        for (const auto operand : graph.opOperands(operation)) eraseCandidate(operand);
        erase(operation, value);
        note(AssemblyRewriteKind::DeadAssembly, 1);
    }
    if (hasMetadata && !removedValues.empty())
        pruneValueMetadata(graph, removedValues);
    addRewriteCounts(graph, counts);
    return std::ranges::any_of(counts, [](const auto& count) { return count[0] != 0; });
}

ValueId cheaperOperand(const Graph& graph, OperationId operation, const Aliases& aliases)
{
    const auto kind = graph.opKind(operation);
    const auto args = graph.opOperands(operation);
    const auto result = graph.opResults(operation).front();
    const auto operand = [&](std::size_t i) { return canonical(aliases, args[i]); };
    if (kind == op::assign || (kind == op::concat && args.size() == 1)) return operand(0);
    if (kind == op::replicate && readAttribute<int64_t>(graph, operation, "rep") == 1) return operand(0);
    if (kind == op::mux) {
        if (operand(1) == operand(2)) return operand(1);
        if (const auto condition = literal(graph, operand(0)); condition && !condition->hasUnknown())
            return static_cast<bool>(condition->reductionOr()) ? operand(1) : operand(2);
    }
    if (kind == op::sliceStatic) {
        const auto low = readAttribute<int64_t>(graph, operation, "sliceStart").value();
        const auto source = operand(0);
        if (low == 0 && graph.valueWidth(result) == graph.valueWidth(source)) return source;
        const auto producer = graph.valueDef(source);
        if (producer && graph.opKind(producer) == op::concat && low >= 0) {
            const auto concat = graph.opOperands(producer);
            int64_t offset = 0;
            for (auto i = concat.rbegin(); i != concat.rend(); ++i) {
                if (offset == low && graph.valueWidth(*i) == graph.valueWidth(result)) return canonical(aliases, *i);
                offset += graph.valueWidth(*i);
                if (offset > low) break;
            }
        }
    }
    if (graph.valueDomain(result) != LogicDomain::TwoState || graph.valueType(result) != ValueType::Logic ||
        !graph.valueShape(result).empty()) return {};
    for (const auto arg : args)
        if (graph.valueDomain(arg) != LogicDomain::TwoState || graph.valueType(arg) != ValueType::Logic ||
            !graph.valueShape(arg).empty()) return {};
    if (kind == sim::op::packedLogic) {
        using Code = grhsim_packed::Op;
        const auto code = [&](OperationId id) {
            if (!id || graph.opKind(id) != sim::op::packedLogic) return Code::Count;
            return static_cast<Code>(readAttribute<int64_t>(graph, id, "packedOpcode").value());
        };
        const auto first = operand(0);
        const auto producer = graph.valueDef(first);
        switch (code(operation)) {
        case Code::SelectX:
            if (operand(1) == operand(2)) return operand(1);
            [[fallthrough]];
        case Code::Select:
            if (const auto select = detail::constantIndex(graph, first); select && (*select == 0 || *select == 3))
                return operand(*select ? 1 : 2);
            break;
        case Code::Mask:
            if (code(producer) == Code::Pack) return canonical(aliases, graph.opOperands(producer)[1]);
            break;
        case Code::Pack: {
            const auto mask = graph.valueDef(operand(1));
            if (code(mask) != Code::Mask || !producer || graph.opKind(producer) != op::sliceStatic ||
                readAttribute<int64_t>(graph, producer, "sliceStart") != 0) break;
            const auto word = canonical(aliases, graph.opOperands(mask)[0]);
            if (canonical(aliases, graph.opOperands(producer)[0]) == word) return word;
            break;
        }
        default: break;
        }
        return {};
    }
    if (args.size() == 1 && graph.valueWidth(args[0]) == 1 &&
        (kind == op::reduceAnd || kind == op::reduceOr || kind == op::reduceXor)) return operand(0);
    if (args.size() != 2) return {};
    const auto a = operand(0);
    const auto b = operand(1);
    if (kind == op::bitAnd || kind == op::bitOr || kind == op::logicAnd || kind == op::logicOr) {
        if (a == b && (kind == op::bitAnd || kind == op::bitOr || graph.valueWidth(a) == 1)) return a;
    }
    const auto useIdentity = [&](ValueId variable, ValueId other, bool left) -> ValueId {
        const auto constant = literal(graph, other);
        if (!constant) return {};
        if ((kind == op::bitOr || kind == op::bitXor || kind == op::add ||
            (left && (kind == op::sub || kind == op::shl || kind == op::lShr || kind == op::aShr))) && zero(constant))
            return variable;
        if (kind == op::mul && one(constant)) return variable;
        if (kind == op::bitAnd && allOnes(constant) && graph.valueWidth(other) >= graph.valueWidth(variable))
            return variable;
        if ((kind == op::mul || kind == op::bitAnd) && zero(constant)) return other;
        if (kind == op::bitOr && allOnes(constant) && graph.sameValueType(other, result)) return other;
        if (graph.valueWidth(variable) == 1 && ((kind == op::logicOr && zero(constant)) ||
            (kind == op::logicAnd && !constant->hasUnknown() && !zero(constant)))) return variable;
        return {};
    };
    if (const auto alias = useIdentity(a, b, true)) return alias;
    return useIdentity(b, a, false);
}
bool redirectIdentities(Graph& graph, const Levels& levels, const std::vector<uint8_t>& protectedValue,
                        std::size_t threads, bool keepDeclared)
{
    Aliases aliases(idCapacity(graph.values()));
    LevelWorkers workers(threads);
    std::size_t begin = 0;
    for (const auto end : levels.ends) {
        workers.run(end - begin, end - begin, [&](std::size_t i) {
            const auto operation = levels.operations[begin + i];
            const auto kind = graph.opKind(operation);
            if (kind == fixedPoint || operationEffect(graph, operation) != OpEffect::Pure ||
                graph.opResults(operation).size() != 1 || (keepDeclared && graph.isDeclaredSymbol(graph.operationSymbol(operation)))) return;
            const auto result = graph.opResults(operation).front();
            if (protectedValue[result.index]) return;
            const auto alias = cheaperOperand(graph, operation, aliases);
            if (alias && graph.sameValueType(alias, result)) aliases[result.index] = alias;
        });
        begin = end;
    }
    return commitAliases(graph, aliases, keepDeclared);
}

} // namespace

std::size_t shareModuleTemporaries(Graph& graph)
{
    if (graph.semanticTree() || !graph.inoutPorts().empty() || !graph.generateGroups().empty()) return 0;
    const auto operations = graph.operations();
    const auto count = operations.size();
    Aliases aliases(idCapacity(graph.values()));
    std::vector<uint32_t> heads(count), links(count);
    for (std::size_t index = 0; index < count; ++index) {
        const auto operation = operations[index];
        if (graph.operationSymbol(operation).valid() || !cseCandidate(graph, operation, false) ||
            operationEffect(graph, operation) != OpEffect::Pure) continue;
        const auto result = graph.opResults(operation).front();
        if (graph.valueSymbol(result).valid() || graph.valueIsInput(result) || graph.valueIsOutput(result)) continue;
        if (graph.opKind(operation) == op::constant) {
            if (graph.valueWidth(result) > 16) continue;
            const auto bits = literal(graph, result);
            if (!bits || bits->hasUnknown()) continue;
        }
        auto& head = heads[expressionHash(graph, operation, aliases) % count];
        for (auto link = head; link; link = links[link - 1]) {
            const auto candidate = operations[link - 1];
            if (equivalent(graph, operation, candidate, aliases)) {
                aliases[result.index] = graph.opResults(candidate).front();
                break;
            }
        }
        if (!aliases[result.index]) {
            links[index] = head;
            head = index + 1;
        }
    }
    if (!commitAliases(graph, aliases, true)) return 0;
    graph.compactForRewrite();
    return count - graph.operations().size();
}

bool simplifyCombinationalLeaf(Graph& graph)
{
    if (graph.semanticTree() || !graph.metadata("firrtl.version") ||
        !std::ranges::all_of(graph.operations(), [&](OperationId operation) {
            return graph.opKind(operation) != op::instance && operationEffect(graph, operation) == OpEffect::Pure;
        })) return false;
    bool changed = redirectIdentities(graph, topologicalLevels(graph, 1), protectedValues(graph, 1, false), 1, false);
    changed |= eliminateGraph(graph, 1, true, false);
    changed |= shareGraph(graph, 1, false);
    return changed;
}

void refreshReadAccesses(Graph& graph) {
    annotateReadAccesses(graph, 1, 0);
}

std::string verifyReadAccess(const Graph& graph, OperationId operation)
{
    const auto constants = graph.opAttrRange(operation).find(readConstantIndicesAttr);
    const auto inBounds = graph.opAttrRange(operation).find(readInBoundsAttr);
    if (!constants && !inBounds) return {};
    const auto axes = readAxes(graph, operation);
    if (!constants || !inBounds || axes.indexes.empty() ||
        constants->value().kind() != AttrValueKind::IntList ||
        inBounds->value().kind() != AttrValueKind::IntList)
        return "invalid array read proof attributes";
    const auto indexes = constants->value().asIntList();
    const auto proved = inBounds->value().asIntList();
    if (indexes.size() != axes.indexes.size() || proved.size() != axes.indexes.size())
        return "array read proof rank differs from its index rank";
    const bool stateRead = graph.opKind(operation) == op::registerReadArrayPort;
    for (std::size_t axis = 0; axis < indexes.size(); ++axis) {
        const auto expected = readIndex(graph, axes.indexes[axis], axes.extent(axis), stateRead);
        if (indexes[axis] < -1 || proved[axis] < 0 || proved[axis] > 1 ||
            (indexes[axis] >= 0 && (!proved[axis] || indexes[axis] != expected.constant)) ||
            (proved[axis] && !expected.inBounds))
            return "array read proof does not follow from its index";
    }
    return {};
}

std::unordered_set<ValueId, ValueIdHash> externalPortValues(const Graph& graph)
{
    std::unordered_set<ValueId, ValueIdHash> values;
    for (const auto key : {"firrtl.externalInstanceInputPorts", "firrtl.externalInstanceOutputPorts",
                           "firrtl.externalInstanceInoutPorts"}) {
        if (const auto metadata = graph.metadata(key)) {
            for (const auto& name : std::get<std::vector<std::string>>(*metadata)) {
                if (const auto value = graph.findValue(name))
                    values.insert(value);
            }
        }
    }
    return values;
}

bool reclaimStateOperands(Graph& graph, std::vector<ValueId> pending, bool keepDeclared)
{
    if (pending.empty()) return false;
    const auto external = externalPortValues(graph);
    const bool annotated = hasValueMetadata(graph);
    RemovedValues removed;
    std::unordered_set<ValueId, ValueIdHash> erased;
    std::vector<ValueId> results;
    while (!pending.empty()) {
        const auto value = pending.back();
        pending.pop_back();
        // A still-live operand may reappear after losing its last user.
        if (erased.contains(value) || !graph.valueUsers(value).empty()) continue;
        const auto producer = graph.valueDef(value);
        if (!producer || (keepDeclared && graph.isDeclaredSymbol(graph.operationSymbol(producer)))) continue;
        const auto kind = graph.opKind(producer);
        if (kind == fixedPoint || (!dialect::grh::isRegisterReadPortKind(kind) && kind != op::latchReadPort &&
                                   operationEffect(graph, producer) != OpEffect::Pure)) continue;
        const auto outputs = graph.opResults(producer);
        if (std::ranges::any_of(outputs, [&](ValueId result) {
                return !graph.valueUsers(result).empty() || graph.valueIsInput(result) ||
                       graph.valueIsOutput(result) || graph.valueIsInout(result) || external.contains(result) ||
                       (keepDeclared && graph.isDeclaredSymbol(graph.valueSymbol(result)));
            })) continue;
        results.assign(outputs.begin(), outputs.end());
        const auto inputs = graph.opOperands(producer);
        pending.insert(pending.end(), inputs.begin(), inputs.end());
        if (!graph.eraseOpUnchecked(producer)) throw std::runtime_error("Cannot erase dead state operand producer");
        for (const auto result : results) {
            if (annotated) removed.insert(graph, result);
            erased.insert(result);
            if (!graph.eraseValue(result)) throw std::runtime_error("Cannot erase dead state operand");
        }
    }
    pruneValueMetadata(graph, removed);
    return !erased.empty();
}

bool eliminateDeadCode(Graph& graph, std::size_t threads, bool requireDeadOperation, bool keepDeclared)
{
    const auto operations = graph.operations();
    const auto values = graph.values();
    std::vector<uint8_t> liveOps(idCapacity(operations));
    std::vector<uint8_t> liveValues(idCapacity(values));
    parallelFor(operations.size(), threads, [&](std::size_t i) {
        const auto operation = operations[i];
        const auto effect = operationEffect(graph, operation);
        liveOps[operation.index] = graph.opKind(operation) == fixedPoint ||
                     (effect != OpEffect::Pure && effect != OpEffect::ReadState) ||
                     (keepDeclared && graph.isDeclaredSymbol(graph.operationSymbol(operation)));
    });
    parallelFor(values.size(), threads, [&](std::size_t i) {
        const auto value = values[i];
        liveValues[value.index] = graph.valueIsInput(value) || graph.valueIsOutput(value) ||
                        graph.valueIsInout(value) || (keepDeclared && graph.isDeclaredSymbol(graph.valueSymbol(value)));
    });
    for (const auto value : externalPortValues(graph)) liveValues[value.index] = true;

    // Roots keep mark 1. A worker that claims a previously unseen producer
    // (0 -> 2) owns its traversal, including forward references and cycles.
    // Only the final live sets matter. Erasure below stays in graph order.
    for (const auto value : values)
        if (liveValues[value.index])
            if (const auto def = graph.valueDef(value)) liveOps[def.index] = true;
    constexpr std::size_t chunk = 8192;
    parallelFor((operations.size() + chunk - 1) / chunk, threads, [&](std::size_t block) {
        std::vector<OperationId> pending;
        const auto visit = [&](OperationId operation) {
            for (const auto operand : graph.opOperands(operation)) {
                std::atomic_ref live(liveValues[operand.index]);
                if (live.load(std::memory_order_relaxed)) continue;
                live.store(1, std::memory_order_relaxed);
                const auto def = graph.valueDef(operand);
                if (!def) continue;
                std::atomic_ref mark(liveOps[def.index]);
                uint8_t unseen = 0;
                if (mark.compare_exchange_strong(unseen, 2, std::memory_order_relaxed))
                    pending.push_back(def);
            }
            for (const auto result : graph.opResults(operation))
                std::atomic_ref(liveValues[result.index]).store(1, std::memory_order_relaxed);
        };
        const auto begin = block * chunk;
        for (auto i = std::min(operations.size(), begin + chunk); i > begin; --i) {
            const auto root = operations[i - 1];
            if (std::atomic_ref(liveOps[root.index]).load(std::memory_order_relaxed) != 1) continue;
            visit(root);
            while (!pending.empty()) {
                const auto operation = pending.back();
                pending.pop_back();
                visit(operation);
            }
        }
    });

    std::vector<OperationId> deadOps;
    for (const auto operation : operations) {
        if (!liveOps[operation.index]) deadOps.push_back(operation);
    }
    if (requireDeadOperation && deadOps.empty())
        return false;

    std::vector<ValueId> deadValues;
    for (const auto value : values) {
        if (!liveValues[value.index]) deadValues.push_back(value);
    }
    for (const auto operation : deadOps)
        if (!graph.eraseOpUnchecked(operation)) throw std::runtime_error("Cannot erase dead operation");
    RemovedValues removed;
    const bool hasMetadata = hasValueMetadata(graph);
    for (const auto value : deadValues) {
        if (hasMetadata) removed.insert(graph, value);
        if (!graph.eraseValue(value)) throw std::runtime_error("Cannot erase dead value");
    }
    if (hasMetadata)
        pruneValueMetadata(graph, removed);
    return !deadOps.empty() || !deadValues.empty();
}

bool eliminateGraph(Graph& graph, std::size_t threads, bool requireDeadOperation, bool keepDeclared)
{
    SweepAnalysis analysis(graph, keepDeclared);
    return eliminateGraph(graph, threads, requireDeadOperation, keepDeclared, analysis);
}

bool eliminateGraph(Graph& graph, std::size_t threads, bool requireDeadOperation, bool keepDeclared,
                    SweepAnalysis& analysis)
{
    bool changed = eliminateDeadCode(graph, threads, requireDeadOperation, keepDeclared);
    if (changed) analysis = SweepAnalysis(graph, keepDeclared);
    if (foldConstants(graph, threads, keepDeclared, analysis)) {
        eliminateDeadCode(graph, threads, requireDeadOperation, keepDeclared);
        changed = true;
    }
    return changed;
}

bool shareGraph(Graph& graph, std::size_t threads, bool keepDeclared)
{
    SweepAnalysis analysis(graph, keepDeclared);
    return shareGraph(graph, threads, keepDeclared, analysis);
}

bool shareGraph(Graph& graph, std::size_t threads, bool keepDeclared, SweepAnalysis& analysis)
{
    auto& levels = analysis.levels;
    if (levels.operations.empty()) levels = topologicalLevels(graph, threads);
    ShareCheckpoint checkpoint(graph, generationOption("share-incremental-dir"), threads);
    auto hints = checkpoint.restore(levels.operations);
    auto& protectedValue = analysis.protectedValues;
    if (protectedValue.empty()) protectedValue = protectedValues(graph, threads, keepDeclared);
    const auto fireOps = collectFireTreeOps(graph);
    Aliases aliases(idCapacity(graph.values()));
    struct Candidate { OperationId operation; std::size_t hash; };
    const std::size_t bucketCount = std::max<std::size_t>(1, 4 * threads);
    std::vector<std::vector<Candidate>> buckets(bucketCount);
    std::vector<Candidate> candidates;
    LevelWorkers workers(threads);
    std::size_t begin = 0;
    for (const auto end : levels.ends) {
        candidates.assign(end - begin, {});
        for (auto& bucket : buckets) bucket.reserve(candidates.size() / bucketCount);
        workers.run(candidates.size(), candidates.size(), [&](std::size_t i) {
            const auto operation = levels.operations[begin + i];
            const bool eligible = cseCandidate(graph, operation, keepDeclared);
            if (!hints.empty()) {
                const auto target = hints[begin + i];
                hints[begin + i] = 0;
                if (eligible && target >= begin && target < begin + i) {
                    const auto prior = levels.operations[target];
                    const auto result = graph.opResults(operation).front();
                    if (!protectedValue[result.index] && cseCandidate(graph, prior, keepDeclared) &&
                        equivalent(graph, operation, prior, aliases, &fireOps)) {
                        aliases[result.index] = graph.opResults(prior).front();
                        hints[begin + i] = 1;
                        return;
                    }
                }
            }
            if (eligible) candidates[i] = {operation, expressionHash(graph, operation, aliases, &fireOps)};
        });
        for (const auto& candidate : candidates)
            if (candidate.operation) buckets[candidate.hash % bucketCount].push_back(candidate);
        workers.run(bucketCount, candidates.size(), [&](std::size_t i) {
            auto& bucket = buckets[i];
            if (bucket.empty()) return;
            // At most one entry per one-based, 32-bit OperationId.
            std::vector<uint32_t> heads(bucket.size());
            std::vector<uint32_t> links(bucket.size());
            for (std::size_t index = 0; index < bucket.size(); ++index) {
                const auto [operation, hash] = bucket[index];
                const auto result = graph.opResults(operation).front();
                auto& head = heads[(hash / bucketCount) % bucket.size()];
                if (!protectedValue[result.index]) {
                    for (auto link = head; link; link = links[link - 1]) {
                        const auto& candidate = bucket[link - 1];
                        if (candidate.hash != hash || !equivalent(graph, operation, candidate.operation, aliases, &fireOps))
                            continue;
                        const auto representative = graph.opResults(candidate.operation).front();
                        if (!aliases[result.index] || representative.index < aliases[result.index].index)
                            aliases[result.index] = representative;
                    }
                }
                if (!aliases[result.index]) {
                    links[index] = head;
                    head = index + 1;
                }
            }
            bucket.clear();
        });
        begin = end;
    }
    checkpoint.save(aliases);
    if (!hints.empty())
        std::cerr << "grhsim: revalidated " << std::ranges::count(hints, 1u) << " flat CSE aliases\n";
    const bool shared = commitAliases(graph, aliases, keepDeclared);
    return canonicalizeEdgeDetectors(graph, keepDeclared) || shared;
}

namespace {

bool plainBitSlice(const Graph& graph, OperationId slice)
{
    if (!slice || graph.opKind(slice) != op::sliceStatic || graph.opOperands(slice).size() != 1 ||
        graph.opResults(slice).size() != 1) return false;
    for (const auto attr : graph.opAttrRange(slice))
        if (attr.key() != "sliceStart" && attr.key() != "sliceEnd" && semanticAttribute(attr.key())) return false;
    return true;
}

// Return the source of a complete, increasing sequence of scalar projections.
ValueId scalarWord(const Graph& graph, std::span<const ValueId> bits)
{
    ValueId word;
    int64_t index = 0;
    for (const auto bit : bits) {
        const auto slice = graph.valueDef(bit);
        if (!binaryBit(graph, bit) || graph.valueSigned(bit) || !plainBitSlice(graph, slice) ||
            extractionOffset(graph, slice) != index) return {};
        const auto source = graph.opOperands(slice).front();
        if (word && word != source) return {};
        word = source;
        ++index;
    }
    if (!word || !scalarLogic(graph, word) || graph.valueSigned(word) || graph.valueWidth(word) != index)
        return {};
    return word;
}

// A fill is one repeated bit or a full-width selection of all ones and zero.
ValueId shiftFill(const Graph& graph, std::span<const ValueId> pad)
{
    if (std::ranges::all_of(pad, [&](ValueId v) { return v == pad.front(); }))
        return pad.front();
    const auto packed = scalarWord(graph, pad);
    if (!packed) return {};
    const auto def = graph.valueDef(packed);
    if (!def || graph.opKind(def) != op::mux) return {};
    const auto args = graph.opOperands(def);
    if (args.size() != 3 || !binaryBit(graph, args[0]) || graph.valueSigned(args[0]) ||
        !graph.sameValueType(args[1], packed) || !graph.sameValueType(args[2], packed) ||
        !allOnes(literal(graph, args[1])) || !zero(literal(graph, args[2]))) return {};
    for (const auto attr : graph.opAttrRange(def))
        if (semanticAttribute(attr.key())) return {};
    return args[0];
}

struct ShiftNetwork {
    ValueId input;
    ValueId amount;
    ValueId fill;
    bool left = false;
};

// A private array of bit-sliced mux rows, of which only the last row is read.
// Each row selects the previous row or the same row shifted by one power of two.
std::optional<ShiftNetwork> shiftNetwork(const Graph& graph, OperationId read,
                                         const std::vector<uint8_t>& protectedValue)
{
    const auto operands = graph.opOperands(read);
    if (operands.size() != 2 || graph.opResults(read).size() != 1) return {};
    const auto result = graph.opResults(read).front();
    const auto width = graph.valueWidth(result);
    const auto array = operands[0];
    const auto shape = graph.valueShape(array);
    if (!scalarLogic(graph, result) || graph.valueSigned(result) || width < 4 || width > maxFoldWidth ||
        !scalarLogic(graph, operands[1]) || graph.valueSigned(operands[1]) ||
        shape.size() != 1 || shape[0] < 3 || shape[0] > 13 ||
        graph.valueType(array) != ValueType::Logic || graph.valueDomain(array) != LogicDomain::TwoState ||
        graph.valueSigned(array) || graph.valueWidth(array) != width * shape[0] ||
        !exclusivelyUsed(graph, protectedValue, array, read) || protectedValue[result.index] ||
        extractionOffset(graph, read) != width * (shape[0] - 1)) return {};
    const auto concat = graph.valueDef(array);
    if (graph.opKind(concat) != op::concat || graph.opOperands(concat).size() != std::size_t(width * shape[0]))
        return {};
    for (const auto attr : graph.opAttrRange(read))
        if (attr.key() != readConstantIndicesAttr && attr.key() != readInBoundsAttr && semanticAttribute(attr.key()))
            return {};
    for (const auto attr : graph.opAttrRange(concat))
        if (semanticAttribute(attr.key())) return {};

    const auto fields = graph.opOperands(concat);
    const std::vector<ValueId> bits(fields.rbegin(), fields.rend());
    ShiftNetwork plan;
    plan.input = scalarWord(graph, std::span(bits).first(width));
    if (!plan.input) return {};
    const int32_t stages = static_cast<int32_t>(shape[0]) - 1;
    std::unordered_set<OperationId, OperationIdHash> members{concat};
    unsigned used = 0;
    std::vector<ValueId> yes(width);
    for (int32_t row = 1; row <= stages; ++row) {
        const auto prev = std::span(bits).subspan((row - 1) * width, width);
        ValueId select;
        for (int32_t column = 0; column < width; ++column) {
            const auto v = bits[row * width + column];
            const auto def = graph.valueDef(v);
            if (!def || graph.opKind(def) != op::mux || !binaryBit(graph, v) || graph.valueSigned(v) ||
                protectedValue[v.index] || !members.insert(def).second) return {};
            for (const auto attr : graph.opAttrRange(def))
                if (semanticAttribute(attr.key())) return {};
            const auto args = graph.opOperands(def);
            if (args.size() != 3 || args[2] != prev[column] || !graph.sameValueType(v, args[1]) ||
                !graph.sameValueType(v, args[0]) || (select && select != args[0])) return {};
            select = args[0];
            yes[column] = args[1];
        }
        const auto slice = graph.valueDef(select);
        if (!plainBitSlice(graph, slice)) return {};
        const auto amount = graph.opOperands(slice).front();
        const auto bit = extractionOffset(graph, slice);
        if (!scalarLogic(graph, amount) || graph.valueSigned(amount) || graph.valueWidth(amount) != stages ||
            (plan.amount && plan.amount != amount) || !bit || *bit < 0 || *bit >= stages || (used & (1U << *bit)))
            return {};
        plan.amount = amount;
        const int32_t count = 1 << *bit;
        used |= count;
        if (count >= width) return {};
        const auto shifted = std::span(yes);
        const bool left = std::ranges::equal(shifted.subspan(count), prev.first(width - count));
        if ((!left && !std::ranges::equal(shifted.first(width - count), prev.subspan(count))) ||
            (row > 1 && left != plan.left)) return {};
        plan.left = left;
        const auto fill = shiftFill(graph, left ? shifted.first(count) : shifted.last(count));
        if (!fill || (plan.fill && fill != plan.fill)) return {};
        plan.fill = fill;
    }
    for (const auto v : std::span(bits).subspan(width))
        for (const auto& use : graph.valueUsers(v))
            if (!members.contains(use.operation)) return {};
    return plan;
}

bool packShiftNetworks(Graph& graph, const std::vector<uint8_t>& protectedValue, bool keepDeclared,
                       std::size_t threads)
{
    const auto plans = collectRows<std::pair<OperationId, ShiftNetwork>>(graph, threads,
        [&](OperationId read, auto& rows) {
            if (graph.opKind(read) != op::sliceArray) return;
            if (auto plan = shiftNetwork(graph, read, protectedValue)) rows.emplace_back(read, *plan);
        });
    std::vector<ValueId> dead;
    for (const auto& [read, plan] : plans) {
        const auto inputs = graph.opOperands(read);
        dead.insert(dead.end(), inputs.begin(), inputs.end());
        const auto concat = graph.valueDef(inputs.front());
        const auto type = graph.valueLogicalType(graph.opResults(read).front());
        core::detail::mergeFirrtlProvenance(graph, read, concat);
        if (core::detail::firrtlProvenanceEnabled()) {
            for (const auto v : graph.opOperands(concat))
                core::detail::mergeFirrtlProvenance(graph, read, graph.valueDef(v));
        }
        graph.eraseAttr(read, readConstantIndicesAttr);
        graph.eraseAttr(read, readInBoundsAttr);
        const auto kind = plan.left ? op::shl : op::lShr;
        if (zero(literal(graph, plan.fill))) {
            graph.replaceOperands(read, std::array{plan.input, plan.amount});
            graph.setOpKind(read, kind);
            continue;
        }
        // XOR by the repeated fill bit converts a zero-filled shift to a
        // constant-filled shift, including distances at least as large as W.
        const auto make = [&](OperationKind opKind, std::initializer_list<ValueId> args) {
            const auto op = graph.createTemporaryOperation(opKind);
            const auto value = graph.createTemporaryValue(type);
            graph.replaceOperands(op, {args.begin(), args.size()});
            graph.addResult(op, value);
            core::detail::mergeFirrtlProvenance(graph, op, read, true);
            return value;
        };
        const auto ones = make(op::constant, {});
        const auto zeros = make(op::constant, {});
        graph.setAttr(graph.valueDef(ones), "constValue", std::to_string(type.width) + "'b" + std::string(type.width, '1'));
        graph.setAttr(graph.valueDef(zeros), "constValue", std::to_string(type.width) + "'h0");
        const auto mask = make(op::mux, {plan.fill, ones, zeros});
        const auto shifted = make(kind, {make(op::bitXor, {plan.input, mask}), plan.amount});
        graph.replaceOperands(read, std::array{shifted, mask});
        graph.setOpKind(read, op::bitXor);
    }
    return reclaimStateOperands(graph, std::move(dead), keepDeclared);
}

// A postorder record represents the same point of every bit's reduction.
// Leaves mask a complete word. Interior nodes preserve the original OR tree.
struct MaskedWord {
    std::vector<ValueId> lanes;
    ValueId enable;
    ValueId data;
};

bool collectMaskedWords(const Graph& graph, const std::vector<uint8_t>& protectedValue,
                        ValueId result, std::span<const ValueId> lanes,
                        std::vector<MaskedWord>& plan, unsigned depth)
{
    if (!depth) return false;
    const auto first = graph.valueDef(lanes.front());
    if (!first) return false;
    const auto kind = graph.opKind(first);
    if (kind != op::bitOr && kind != op::bitAnd) return false;
    std::array<std::vector<ValueId>, 2> inputs;
    for (const auto lane : lanes) {
        const auto def = graph.valueDef(lane);
        if (!def || graph.opKind(def) != kind || graph.opResults(def).size() != 1 ||
            lane.index >= protectedValue.size() || protectedValue[lane.index] || graph.valueUsers(lane).size() != 1 ||
            !binaryBit(graph, lane) || graph.valueSigned(lane)) return false;
        for (const auto attr : graph.opAttrRange(def))
            if (semanticAttribute(attr.key())) return false;
        const auto args = graph.opOperands(def);
        if (args.size() != 2 || !graph.sameValueType(lane, args[0]) ||
            !graph.sameValueType(lane, args[1])) return false;
        for (std::size_t j = 0; j < 2; ++j) inputs[j].push_back(args[j]);
    }
    MaskedWord step{{lanes.begin(), lanes.end()}, {}, {}};
    if (kind == op::bitOr) {
        for (const auto& child : inputs)
            if (!collectMaskedWords(graph, protectedValue, result, child, plan, depth - 1)) return false;
    } else {
        const auto uniform = [](const auto& values) {
            return std::ranges::all_of(values, [&](ValueId v) { return v == values.front(); });
        };
        const std::size_t control = uniform(inputs[0]) ? 0 : 1;
        if (!uniform(inputs[control])) return false;
        step.enable = inputs[control].front();
        // GRH concat is MSB first, while scalarWord checks from bit zero.
        auto& bits = inputs[1 - control];
        std::ranges::reverse(bits);
        step.data = scalarWord(graph, bits);
        if (!step.data || !graph.sameValueType(step.data, result)) return false;
    }
    plan.push_back(std::move(step));
    return true;
}

struct BitPattern {
    ValueId source;
    uint64_t mask = 0;
    uint64_t expected = 0;
};

bool hasSemanticAttributes(const Graph& graph, OperationId operation)
{
    for (const auto attr : graph.opAttrRange(operation))
        if (semanticAttribute(attr.key())) return true;
    return false;
}

// A decoder often selects both positive and inverted bits of the same instruction.
// Follow the bit position through packed views without materializing each lane.
bool matchPatternBit(const Graph& graph, ValueId value, bool expected, std::vector<BitPattern>& terms)
{
    int64_t offset = 0;
    for (unsigned depth = 0; depth < 32; ++depth) {
        if (!detail::scalarIndex(graph, value) || offset >= graph.valueWidth(value)) return false;
        const auto def = graph.valueDef(value);
        if (def) {
            const auto kind = graph.opKind(def);
            const auto args = graph.opOperands(def);
            if (kind == op::sliceStatic) {
                if (!plainBitSlice(graph, def)) return false;
                const auto low = extractionOffset(graph, def);
                if (!low) return false;
                offset += *low;
                value = args.front();
                continue;
            }
            if (kind == op::concat && args.size() <= 64) {
                if (hasSemanticAttributes(graph, def)) return false;
                auto it = args.rbegin();
                for (; it != args.rend() && offset >= graph.valueWidth(*it); ++it)
                    offset -= graph.valueWidth(*it);
                if (it == args.rend()) return false;
                value = *it;
                continue;
            }
            if ((kind == op::bitNot || bitsView(graph, def)) &&
                graph.valueWidth(args.front()) == graph.valueWidth(value)) {
                if (hasSemanticAttributes(graph, def)) return false;
                expected ^= kind == op::bitNot;
                value = args.front();
                continue;
            }
        }
        if (graph.valueWidth(value) > 64) return false;
        auto term = std::ranges::find(terms, value, &BitPattern::source);
        if (term == terms.end()) {
            if (terms.size() == 4) return false;
            terms.push_back({value});
            term = std::prev(terms.end());
        }
        const auto bit = uint64_t{1} << offset;
        if ((term->mask & bit) && bool(term->expected & bit) != expected) return false;
        term->mask |= bit;
        if (expected) term->expected |= bit;
        return true;
    }
    return false;
}

bool packReductions(Graph& graph, bool keepDeclared, std::size_t threads)
{
    const auto reductions = collectRows<OperationId>(graph, threads, [&](OperationId operation, auto& rows) {
        const auto kind = graph.opKind(operation);
        if (kind == op::reduceAnd || kind == op::reduceNand || kind == op::reduceOr || kind == op::reduceNor)
            rows.push_back(operation);
    });
    std::vector<ValueId> dead;
    std::map<std::pair<int32_t, uint64_t>, ValueId> constants;
    std::vector<BitPattern> terms;
    for (const auto operation : reductions) {
        const auto packed = graph.opOperands(operation).front();
        const auto concat = graph.valueDef(packed);
        if (!concat || graph.opKind(concat) != op::concat || !detail::scalarIndex(graph, packed) ||
            graph.valueWidth(packed) < 4 || graph.valueWidth(packed) > 64 ||
            !binaryBit(graph, graph.opResults(operation).front()) ||
            hasSemanticAttributes(graph, operation) || hasSemanticAttributes(graph, concat) ||
            (keepDeclared && graph.isDeclaredSymbol(graph.operationSymbol(operation)))) continue;
        const auto lanes = graph.opOperands(concat);
        if (lanes.size() != static_cast<std::size_t>(graph.valueWidth(packed))) continue;
        const auto kind = graph.opKind(operation);
        const bool ones = kind == op::reduceAnd || kind == op::reduceNand;
        const bool equal = kind == op::reduceAnd || kind == op::reduceNor;
        terms.clear();
        if (!std::ranges::all_of(lanes, [&](ValueId lane) {
                return binaryBit(graph, lane) && matchPatternBit(graph, lane, ones, terms);
            }) || terms.size() * 2 > lanes.size()) continue;
        const auto resultType = graph.valueLogicalType(graph.opResults(operation).front());
        const auto make = [&](OperationKind k, LogicalType type, ValueId a, ValueId b, bool last) {
            const auto target = last ? operation : graph.createTemporaryOperation(k);
            if (last) graph.setOpKind(target, k);
            else {
                graph.addResult(target, graph.createTemporaryValue(type));
                core::detail::mergeFirrtlProvenance(graph, target, operation);
            }
            graph.replaceOperands(target, std::array{a, b});
            return graph.opResults(target).front();
        };
        core::detail::mergeFirrtlProvenance(graph, operation, concat);
        dead.push_back(packed);
        ValueId combined{};
        for (const auto& term : terms) {
            auto type = graph.valueLogicalType(term.source);
            type.isSigned = false;
            const auto literal = [&](uint64_t bits) {
                auto& value = constants[{type.width, bits}];
                if (!value) {
                    const auto opId = graph.createTemporaryOperation(op::constant);
                    value = graph.createTemporaryValue(type);
                    graph.addResult(opId, value);
                    graph.setAttr(opId, "constValue", std::to_string(type.width) + "'d" + std::to_string(bits));
                }
                return value;
            };
            const auto masked = term.mask == indexMask(type.width) ? term.source :
                make(op::bitAnd, type, term.source, literal(term.mask), false);
            const auto test = make(equal ? op::eq : op::ne, resultType, masked, literal(term.expected),
                                   terms.size() == 1);
            combined = !combined ? test : make(equal ? op::bitAnd : op::bitOr, resultType, combined, test,
                                                &term == &terms.back());
        }
    }
    if (dead.empty()) return false;
    reclaimStateOperands(graph, std::move(dead), keepDeclared);
    return true;
}

bool packMaskedWords(Graph& graph, const std::vector<uint8_t>& protectedValue, bool keepDeclared,
                     std::size_t threads)
{
    const auto concats = collectRows<OperationId>(graph, threads, [&](OperationId operation, auto& rows) {
        if (graph.opKind(operation) != op::concat || graph.opResults(operation).size() != 1) return;
        const auto result = graph.opResults(operation).front();
        const auto args = graph.opOperands(operation);
        if (args.size() < 4 || args.size() > 64 || graph.valueWidth(result) != int32_t(args.size()) ||
            !nativeScalar(graph, result) || graph.valueSigned(result) || protectedValue[result.index]) return;
        const auto first = graph.valueDef(args.front());
        if (first && graph.opKind(first) == op::bitOr) rows.push_back(operation);
    });
    std::vector<ValueId> dead;
    std::map<int32_t, ValueId> zeros;
    for (const auto operation : concats) {
        if (hasSemanticAttributes(graph, operation)) continue;
        const auto result = graph.opResults(operation).front();
        const auto args = graph.opOperands(operation);
        std::vector<MaskedWord> plan;
        if (!collectMaskedWords(graph, protectedValue, result, args, plan, 64)) continue;
        dead.insert(dead.end(), args.begin(), args.end());
        const auto type = graph.valueLogicalType(result);
        auto& zero = zeros[type.width];
        if (!zero) {
            const auto literal = graph.createTemporaryOperation(op::constant);
            zero = graph.createTemporaryValue(type);
            graph.addResult(literal, zero);
            graph.setAttr(literal, "constValue", std::to_string(type.width) + "'h0");
        }
        std::vector<ValueId> stack;
        for (const auto& step : plan) {
            const auto kind = step.enable ? op::mux : op::bitOr;
            const auto target = &step == &plan.back() ? operation : graph.createTemporaryOperation(kind);
            if (target == operation) graph.setOpKind(target, kind);
            else graph.addResult(target, graph.createTemporaryValue(type));
            if (step.enable) {
                graph.replaceOperands(target, std::array{step.enable, step.data, zero});
            } else {
                const auto rhs = stack.back();
                stack.pop_back();
                graph.replaceOperands(target, std::array{stack.back(), rhs});
                stack.pop_back();
            }
            for (const auto lane : step.lanes)
                core::detail::mergeFirrtlProvenance(graph, target, graph.valueDef(lane));
            stack.push_back(graph.opResults(target).front());
        }
    }
    return reclaimStateOperands(graph, std::move(dead), keepDeclared);
}

} // namespace

bool cheapenGraph(Graph& graph, std::size_t threads, bool keepDeclared)
{
    SweepAnalysis analysis(graph, keepDeclared);
    return cheapenGraph(graph, threads, keepDeclared, analysis);
}

bool cheapenGraph(Graph& graph, std::size_t threads, bool keepDeclared, SweepAnalysis& analysis)
{
    const bool reductions = packReductions(graph, keepDeclared, threads);
    auto& protectedValue = analysis.protectedValues;
    if (reductions || protectedValue.empty()) protectedValue = protectedValues(graph, threads, keepDeclared);
    const bool shifted = packShiftNetworks(graph, protectedValue, keepDeclared, threads);
    if (shifted) protectedValue = protectedValues(graph, threads, keepDeclared);
    const bool packed = packMaskedWords(graph, protectedValue, keepDeclared, threads);
    if (packed) protectedValue = protectedValues(graph, threads, keepDeclared);
    auto& levels = analysis.levels;
    if (reductions || shifted || packed || levels.operations.empty() || !analysis.matches(graph, keepDeclared))
        levels = topologicalLevels(graph, threads);
    const bool narrowed = narrowPrefixes(graph, protectedValue, levels, threads);
    if (narrowed) protectedValue = protectedValues(graph, threads, keepDeclared);
    const bool assembled = rewriteAssemblies(graph, protectedValue, threads, keepDeclared);
    // Preserve concat field boundaries until low-prefix users have been rewritten.
    bool extended = false;
    bool simplified = false;
    // The mux rule only inspects direct literals. The concat rule follows
    // assignments, so its zero test must see all preceding rewrites.
    const auto plans = collectRows<std::pair<OperationId, OperationKind>>(graph, threads,
        [&](OperationId operation, auto& rows) {
            const auto kind = graph.opKind(operation);
            if (kind != op::concat && kind != op::mux) return;
            if (keepDeclared && graph.isDeclaredSymbol(graph.operationSymbol(operation))) return;
            if (kind == op::mux) {
                if (auto replacement = booleanMuxKind(graph, operation, protectedValue))
                    rows.emplace_back(operation, *replacement);
                return;
            }
            const auto args = graph.opOperands(operation);
            const auto result = graph.opResults(operation).front();
            if (args.size() >= 2 && scalarLogic(graph, result) && !graph.valueSigned(result) &&
                scalarLogic(graph, args.back()) && !graph.valueSigned(args.back()))
                rows.emplace_back(operation, kind);
        });
    for (const auto& [operation, kind] : plans) {
        const auto args = graph.opOperands(operation);
        if (kind != op::concat) {
            const std::array inputs{args[0], args[kind == op::bitAnd ? 1 : 2]};
            graph.replaceOperands(operation, inputs);
            graph.setOpKind(operation, kind);
            simplified = true;
            continue;
        }
        if (std::ranges::all_of(args.first(args.size() - 1), [&](ValueId id) { return constantZero(graph, id); })) {
            setCopy(graph, operation, args.back());
            graph.setAttr(operation, "grhsim.zeroExtend", true);
            extended = true;
        }
    }
    if (assembled || extended) protectedValue = protectedValues(graph, threads, keepDeclared);
    if (narrowed || assembled || extended) levels = topologicalLevels(graph, threads);
    const bool aliased = redirectIdentities(graph, levels, protectedValue, threads, keepDeclared);
    const bool named = keepDeclared && removeNamedCopies(graph, protectedValue, threads);
    const auto muxes = rewriteArrayMuxes(graph, levels, protectedValue, threads);
    const bool reads = annotateReadAccesses(graph, threads, muxes);
    return canonicalizeEdgeDetectors(graph, keepDeclared) || reads || named || aliased || assembled || narrowed ||
           extended || simplified || packed || shifted || reductions;
}

namespace {
struct Writer {
    OperationId operation;
    OperationId target;
    int64_t order = 0;
    ValueId fire;
    ValueId enable;
    ValueId data;
    ValueId mask;
    std::size_t enableSlot = 0;
    std::size_t dataSlot = 0;
    bool scalar = false;
    bool declared = false;
};


bool complementary(const Graph& graph, ValueId lhs, ValueId rhs)
{
    if (!binaryBit(graph, lhs) || !binaryBit(graph, rhs)) return false;
    const auto negates = [&](ValueId inverted, ValueId direct) {
        const auto def = graph.valueDef(inverted);
        if (!def || (graph.opKind(def) != op::logicNot && graph.opKind(def) != op::bitNot)) return false;
        return graph.opOperands(def).front() == direct;
    };
    return negates(lhs, rhs) || negates(rhs, lhs);
}

bool currentState(const Graph& graph, const Writer& writer, ValueId value)
{
    const auto read = graph.valueDef(throughViews(graph, value));
    if (!read || graph.opKind(read) != op::registerReadPort) return false;
    const auto target = graph.opAttrRange(read).find("regSymbol");
    return target && target->value().asString() == graph.symbolText(graph.operationSymbol(writer.target));
}

bool compatibleMask(const Graph& graph, ValueId lhs, ValueId rhs)
{
    if (lhs == rhs) return !lhs || graph.valueDomain(lhs) == LogicDomain::TwoState ||
                           allOnes(literal(graph, lhs));
    return (!lhs || allOnes(literal(graph, lhs))) && (!rhs || allOnes(literal(graph, rhs)));
}

ValueId addWriteExpression(Graph& graph, OperationKind kind, const LogicalType& type,
                           std::initializer_list<ValueId> operands, OperationId source,
                           OperationId additionalSource)
{
    const auto operation = graph.createTemporaryOperation(kind);
    const auto result = graph.createTemporaryValue(type);
    graph.replaceOperands(operation, {operands.begin(), operands.size()});
    graph.addResult(operation, result);
    core::detail::mergeFirrtlProvenance(graph, operation, source, true);
    core::detail::mergeFirrtlProvenance(graph, operation, additionalSource);
    return result;
}

struct HoldRewrite {
    ValueId condition;
    ValueId data;
    bool invert = false;
    bool remove = false;
    bool nested = false;
};

// R-06a. Only a single, unmasked writer can unconditionally drop a
// round-start read on either arm. Bound the expanded tree even on shared DAGs.
bool nestedHold(const Graph& graph, const Writer& writer)
{
    if (writer.declared || !writer.scalar || writer.mask || !binaryBit(graph, writer.enable) ||
        graph.valueDomain(writer.data) != LogicDomain::TwoState)
        return false;
    const auto root = graph.valueDef(writer.data);
    if (!root || graph.opKind(root) != op::mux) return false;
    unsigned visited = 0;
    bool found = false;
    const auto inspect = [&](auto&& self, ValueId value) -> bool {
        const auto d = graph.valueDef(value);
        if (!d) return true;
        if (graph.opKind(d) == op::registerReadPort) found |= currentState(graph, writer, value);
        if (graph.opKind(d) != op::mux) return true;
        const auto a = graph.opOperands(d);
        return ++visited <= 64 && binaryBit(graph, a[0]) && graph.sameValueType(value, a[1]) &&
               graph.sameValueType(value, a[2]) && self(self, a[1]) && self(self, a[2]);
    };
    return inspect(inspect, writer.data) && found;
}

HoldRewrite extractHold(Graph& graph, const Writer& writer)
{
    // No data means hold. Data without a condition means always active.
    const auto gate = graph.valueLogicalType(writer.enable);
    const auto data = graph.valueLogicalType(writer.data);
    const auto split = [&](auto&& self, ValueId value) -> HoldRewrite {
        const auto d = graph.valueDef(value);
        if (!d || graph.opKind(d) != op::mux) {
            if (d && graph.opKind(d) == op::registerReadPort && currentState(graph, writer, value)) return {};
            return {{}, value};
        }
        const auto a = graph.opOperands(d);
        const auto select = a[0], left = a[1], right = a[2];
        const auto yes = self(self, left);
        const auto no = self(self, right);
        if (!yes.data && !no.data) return {};
        const auto control = [&](OperationKind k, std::initializer_list<ValueId> args) {
            return addWriteExpression(graph, k, gate, args, writer.operation, d);
        };
        if (!yes.data || !no.data) {
            const auto& update = yes.data ? yes : no;
            auto test = yes.data ? select : control(op::logicNot, {select});
            if (update.condition) test = control(op::bitAnd, {test, update.condition});
            return {test, update.data};
        }
        if (!yes.condition && !no.condition) return {{}, value};
        ValueId active;
        if (!yes.condition) active = control(op::bitOr, {select, no.condition});
        else if (!no.condition) active = control(op::bitOr, {control(op::logicNot, {select}), yes.condition});
        else active = control(op::mux, {select, yes.condition, no.condition});
        const auto payload = yes.data == no.data ? yes.data :
            addWriteExpression(graph, op::mux, data, {select, yes.data, no.data}, writer.operation, d);
        return {active, payload};
    };
    const auto result = split(split, writer.data);
    if (result.data) return result;
    const auto zeroValue = [&](const LogicalType& type) {
        const auto zero = addWriteExpression(graph, op::constant, type, {}, writer.operation,
                                             graph.valueDef(writer.data));
        graph.setAttr(graph.valueDef(zero), "constValue", std::to_string(type.width) + "'h0");
        return zero;
    };
    return {zeroValue(gate), zeroValue(data)};
}

bool removableMux(const Graph& graph, ValueId result, OperationId mux,
                  const std::unordered_set<ValueId, ValueIdHash>& external, bool keepDeclared)
{
    return !graph.valueIsInput(result) && !graph.valueIsOutput(result) && !graph.valueIsInout(result) &&
           !(keepDeclared && graph.isDeclaredSymbol(graph.valueSymbol(result))) &&
           !(keepDeclared && graph.isDeclaredSymbol(graph.operationSymbol(mux))) && !external.contains(result);
}

HoldRewrite planHold(const Graph& graph, const Writer& writer, bool keepOldValue,
                     const StateOptions& options,
                     const std::unordered_set<ValueId, ValueIdHash>& external)
{
    if (writer.declared) return {};
    if (options.identity && writer.scalar &&
        ((keepOldValue && currentState(graph, writer, writer.data)) ||
         (writer.mask && zero(literal(graph, writer.mask)))))
        return {{}, {}, false, true};
    if (!options.selfHold) return {};
    const auto mux = graph.valueDef(writer.data);
    if (!mux || graph.opKind(mux) != op::mux) return {};
    const auto select = graph.opOperands(mux);
    if (!binaryBit(graph, select[0])) return {};
    if (writer.enable == select[0] && graph.sameValueType(writer.data, select[1]))
        return {select[0], select[1]};
    if (!keepOldValue || !writer.scalar || !binaryBit(graph, writer.enable)) return {};
    const bool always = allOnes(literal(graph, writer.enable));
    const bool privateMux = graph.valueUsers(writer.data).size() == 1 &&
                            removableMux(graph, writer.data, mux, external, options.keepDeclared);
    if ((always || privateMux) &&
        graph.sameValueType(writer.data, select[1]) && currentState(graph, writer, select[2]))
        return {select[0], select[1]};
    if (always && privateMux &&
        graph.sameValueType(writer.data, select[2]) && currentState(graph, writer, select[1]))
        return {select[0], select[2], true};
    return {};
}

using WriterRange = std::pair<std::size_t, std::size_t>;

bool rewriteHolds(Graph& graph, std::size_t threads, std::span<Writer> writers,
                  std::span<const WriterRange> ranges, const StateOptions& options, StateStats& stats)
{
    const auto external = externalPortValues(graph);
    std::vector<HoldRewrite> rewrites(writers.size());
    parallelFor(ranges.size(), threads, [&](std::size_t i) {
        const auto [begin, end] = ranges[i];
        ValueId precedingEnable;
        std::size_t preceding = 0;
        for (std::size_t index = begin; index < end; ++index) {
            const auto& writer = writers[index];
            // A write of the round-start value can undo an earlier write.
            // Only peel it when the earlier writer cannot have fired.
            const bool keepOldValue = preceding == 0 ||
                (preceding == 1 && complementary(graph, precedingEnable, writer.enable));
            if (options.selfHold && end - begin == 1 && nestedHold(graph, writer))
                rewrites[index].nested = true;
            else
                rewrites[index] = planHold(graph, writer, keepOldValue, options, external);
            if (!rewrites[index].remove && (end - begin == 1 || !zero(literal(graph, writer.enable)))) {
                precedingEnable = writer.enable;
                ++preceding;
            }
        }
    });

    std::vector<ValueId> muxResults;
    bool changed = false;
    for (std::size_t i = 0; i < writers.size(); ++i) {
        auto& writer = writers[i];
        const auto rewrite = rewrites[i].nested ? extractHold(graph, writer) : rewrites[i];
        if (rewrite.remove) {
            if (!graph.eraseOpUnchecked(writer.operation))
                throw std::runtime_error("Cannot erase an identity write");
            writer.operation = {};
            ++stats.identity;
            changed = true;
            continue;
        }
        if (!rewrite.data) continue;
        const auto mux = graph.valueDef(writer.data);
        auto enable = rewrite.condition;
        if (rewrite.invert)
            enable = addWriteExpression(graph, op::logicNot, graph.valueLogicalType(enable), {enable},
                                        writer.operation, mux);
        if (enable != writer.enable && !allOnes(literal(graph, writer.enable)))
            enable = addWriteExpression(graph, op::bitAnd, graph.valueLogicalType(enable),
                                        {writer.enable, enable}, writer.operation, mux);
        core::detail::mergeFirrtlProvenance(graph, writer.operation, mux);
        graph.replaceOperand(writer.operation, writer.enableSlot, enable);
        graph.replaceOperand(writer.operation, writer.dataSlot, rewrite.data);
        muxResults.push_back(writer.data);
        writer.enable = enable;
        writer.data = rewrite.data;
        ++stats.selfHold;
        changed = true;
    }
    if (muxResults.empty()) return changed;
    std::ranges::sort(muxResults, {}, &ValueId::index);
    const auto duplicates = std::ranges::unique(muxResults);
    muxResults.erase(duplicates.begin(), duplicates.end());
    RemovedValues removed;
    for (const auto result : muxResults) {
        const auto mux = graph.valueDef(result);
        if (!graph.valueUsers(result).empty() || !removableMux(graph, result, mux, external, options.keepDeclared))
            continue;
        if (graph.valueSymbol(result).valid()) removed.insert(graph, result);
        if (!graph.eraseOpUnchecked(mux) || !graph.eraseValue(result))
            throw std::runtime_error("Cannot erase a guarded write's unused mux");
    }
    if (!removed.empty())
        pruneValueMetadata(graph, removed);
    return changed;
}

ValueId existingEnableUnion(const Graph& graph, ValueId lhs, ValueId rhs)
{
    auto users = graph.valueUsers(lhs);
    const auto rhsUsers = graph.valueUsers(rhs);
    if (rhsUsers.size() < users.size()) users = rhsUsers;
    ValueId result;
    for (const auto& user : users) {
        const auto operation = user.operation;
        if (graph.opKind(operation) != op::bitOr && graph.opKind(operation) != op::logicOr) continue;
        const auto operands = graph.opOperands(operation);
        if (!((operands[0] == lhs && operands[1] == rhs) ||
              (operands[0] == rhs && operands[1] == lhs))) continue;
        const auto output = graph.opResults(operation).front();
        if (binaryBit(graph, output) && (!result || output.index < result.index)) result = output;
    }
    return result;
}

bool coalesceWriters(Graph& graph, std::size_t threads, std::span<const Writer> writers,
                     std::span<const WriterRange> ranges, bool preserveRounds, StateStats& stats)
{
    std::vector<std::size_t> mergeEnds(writers.size());
    parallelFor(ranges.size(), threads, [&](std::size_t i) {
        const auto [begin, end] = ranges[i];
        if (end - begin < 2) return;
        for (std::size_t start = begin; start < end;) {
            const auto& first = writers[start];
            std::size_t finish = start + 1;
            if (first.operation && !first.declared && first.scalar && binaryBit(graph, first.enable) &&
                !graph.opAttrRange(first.target).find("grhsim.simplify.state.keep-guards")) {
                while (finish < end) {
                    const auto& next = writers[finish];
                    if (!next.operation || next.declared || !next.scalar || first.fire != next.fire ||
                        !binaryBit(graph, next.enable) || !graph.sameValueType(first.data, next.data) ||
                        !compatibleMask(graph, first.mask, next.mask))
                        break;
                    ++finish;
                }
            }
            if (finish > start + 1) mergeEnds[start] = finish;
            start = finish;
        }
    });
    ValueId always;
    bool lookedForTrue = false;
    const auto trueEnable = [&]() {
        if (lookedForTrue) return always;
        lookedForTrue = true;
        for (const auto& writer : writers) {
            if (writer.operation && binaryBit(graph, writer.enable) && allOnes(literal(graph, writer.enable)))
                return always = writer.enable;
        }
        for (const auto operation : graph.operations()) {
            if (graph.opKind(operation) != op::constant) continue;
            const auto value = graph.opResults(operation).front();
            if (binaryBit(graph, value) && allOnes(literal(graph, value))) return always = value;
        }
        return always;
    };

    const auto commit = [&](std::size_t begin, std::size_t end, ValueId enable, ValueId data) {
        const auto& survivor = writers[end - 1];
        std::vector<std::string> sources;
        for (std::size_t i = begin; i < end; ++i) {
            if (const auto names = readAttribute<std::vector<std::string>>(graph, writers[i].operation, sourceAttr))
                sources.insert(sources.end(), names->begin(), names->end());
        }
        graph.replaceOperand(survivor.operation, survivor.enableSlot, enable);
        graph.replaceOperand(survivor.operation, survivor.dataSlot, data);
        if (!sources.empty()) {
            std::ranges::sort(sources);
            const auto duplicates = std::ranges::unique(sources);
            sources.erase(duplicates.begin(), duplicates.end());
            graph.setAttr(survivor.operation, sourceAttr, std::move(sources));
        }
        for (std::size_t i = begin; i + 1 < end; ++i) {
            core::detail::mergeFirrtlProvenance(graph, survivor.operation, writers[i].operation);
            if (!graph.eraseOpUnchecked(writers[i].operation))
                throw std::runtime_error("Cannot erase a coalesced write");
            ++stats.coalesce;
        }
    };

    bool changed = false;
    for (std::size_t start = 0; start < mergeEnds.size(); ++start) {
        const auto limit = mergeEnds[start];
        for (std::size_t begin = start; begin + 1 < limit;) {
            auto enable = writers[begin].enable;
            auto data = writers[begin].data;
            std::size_t end = begin + 1;
            for (; end < limit; ++end) {
                const auto& writer = writers[end];
                const auto next = literal(graph, writer.enable);
                if (zero(next)) continue;
                const auto accumulated = literal(graph, enable);
                const bool exclusive = complementary(graph, enable, writer.enable);
                const bool distinct = data != writer.data;
                // A transient state change can give an effect or an edge detector another round.
                if (preserveRounds && distinct && !exclusive && !zero(accumulated)) break;
                if (enable == writer.enable || allOnes(next) || zero(accumulated)) {
                    enable = writer.enable;
                    data = writer.data;
                    continue;
                }
                ValueId combined = allOnes(accumulated) ? enable : ValueId{};
                if (exclusive) combined = trueEnable();
                if (!combined) combined = existingEnableUnion(graph, enable, writer.enable);
                // Each removed writer can introduce at most one operation.
                if (distinct && !combined) break;
                if (distinct)
                    data = addWriteExpression(graph, op::mux, graph.valueLogicalType(data),
                                              {writer.enable, writer.data, data},
                                              writer.operation, writers[end - 1].operation);
                if (exclusive && combined == always && always) ++stats.mutuallyExclusive;
                enable = combined ? combined :
                    addWriteExpression(graph, op::bitOr, graph.valueLogicalType(enable),
                                       {enable, writer.enable}, writer.operation, writers[end - 1].operation);
            }
            if (end > begin + 1) {
                commit(begin, end, enable, data);
                changed = true;
            }
            begin = end;
        }
    }
    return changed;
}

} // namespace

void canonicalizeTrace(const Graph& graph, std::span<const ValueId> order, std::vector<ValueId>& aliases)
{
    aliases.resize(idCapacity(graph.values()));
    std::vector<std::uint32_t> heads(order.size()), links(order.size());
    for (std::size_t index = 0; index < order.size(); ++index) {
        const auto value = order[index];
        if (!value || aliases[value.index]) continue;
        const auto operation = graph.valueDef(value);
        if (graph.opKind(operation) == op::assign) {
            const auto args = graph.opOperands(operation);
            if (args.size() == 1 && graph.sameValueType(value, args.front())) {
                aliases[value.index] = canonical(aliases, args.front());
                continue;
            }
        }
        if (!cseCandidate(graph, operation, false) || operationEffect(graph, operation) != OpEffect::Pure) continue;
        auto& head = heads[expressionHash(graph, operation, aliases) % heads.size()];
        for (auto link = head; link; link = links[link - 1]) {
            const auto candidate = order[link - 1];
            if (equivalent(graph, operation, graph.valueDef(candidate), aliases)) {
                aliases[value.index] = candidate;
                break;
            }
        }
        if (!aliases[value.index]) {
            links[index] = head;
            head = index + 1;
        }
    }
}

bool isAlwaysEnabled(const Graph& graph, ValueId enable)
{
    const auto bits = literal(graph, enable);
    return bits && !bits->hasUnknown() && !zero(bits);
}

namespace {

ValueId unwrapBitCopy(const Graph& graph, ValueId value)
{
    const auto limit = graph.operations().size();
    for (std::size_t hops = 0; value && binaryBit(graph, value) && hops < limit; ++hops) {
        const auto def = graph.valueDef(value);
        if (!def || graph.opKind(def) != op::assign) break;
        const auto args = graph.opOperands(def);
        if (args.size() != 1 || !binaryBit(graph, args.front())) break;
        value = args.front();
    }
    return value;
}

std::optional<bool> constantBit1(const Graph& graph, ValueId value)
{
    value = unwrapBitCopy(graph, value);
    if (!value || !binaryBit(graph, value)) return std::nullopt;
    const auto bits = literal(graph, value);
    if (!bits || bits->hasUnknown()) return std::nullopt;
    return !zero(bits);
}

ValueId matchNegatedBit(const Graph& graph, ValueId value)
{
    value = unwrapBitCopy(graph, value);
    if (!value || !binaryBit(graph, value)) return {};
    const auto def = graph.valueDef(value);
    if (!def) return {};
    const auto kind = graph.opKind(def);
    const auto args = graph.opOperands(def);
    if ((kind == op::bitNot || kind == op::logicNot) && args.size() == 1 && binaryBit(graph, args.front()))
        return canonicalDetectorSignal(graph, args.front(), nullptr);
    if ((kind == op::eq || kind == op::caseEq) && args.size() == 2) {
        if (constantBit1(graph, args[0]) == false && binaryBit(graph, args[1]))
            return canonicalDetectorSignal(graph, args[1], nullptr);
        if (constantBit1(graph, args[1]) == false && binaryBit(graph, args[0]))
            return canonicalDetectorSignal(graph, args[0], nullptr);
    }
    return {};
}

std::optional<Constant> evalUnderBitOne(
    const Graph& graph, ValueId value, ValueId oneVar,
    std::unordered_map<ValueId, std::optional<Constant>, ValueIdHash>& memo,
    std::unordered_set<ValueId, ValueIdHash>& visiting, unsigned depth = 0)
{
    if (!value || depth > 48 || graph.valueType(value) != ValueType::Logic || !graph.valueShape(value).empty())
        return std::nullopt;
    const auto width = graph.valueWidth(value);
    if (width <= 0 || width > maxFoldWidth) return std::nullopt;
    if (value == oneVar || (width == 1 && canonicalDetectorSignal(graph, value, nullptr) == oneVar))
        return Constant(1, 1u, graph.valueSigned(value));
    if (const auto found = memo.find(value); found != memo.end()) return found->second;
    if (auto c = literal(graph, value); c && !c->hasUnknown())
        return memo.emplace(value, c->resize(width)).first->second;
    if (!visiting.insert(value).second) return std::nullopt;

    std::optional<Constant> out;
    if (const auto def = graph.valueDef(value)) {
        const auto kind = graph.opKind(def);
        const auto args = graph.opOperands(def);
        const auto bw = static_cast<slang::bitwidth_t>(width);
        const auto rec = [&](ValueId child) {
            return evalUnderBitOne(graph, child, oneVar, memo, visiting, depth + 1);
        };
        if (kind == op::assign && args.size() == 1) {
            if (auto a = rec(args[0])) out = a->resize(bw);
        } else if (kind == op::bitNot && args.size() == 1) {
            if (auto a = rec(args[0])) out = (~(*a)).resize(bw);
        } else if (kind == op::logicNot && args.size() == 1 && width == 1) {
            if (auto a = rec(args[0])) out = Constant(1, (a->countOnes() == 0) ? 1u : 0u, false);
        } else if ((kind == op::bitAnd || kind == op::logicAnd) && args.size() == 2) {
            const auto lhs = rec(args[0]);
            if (lhs && lhs->countOnes() == 0) out = Constant(bw, 0u, false);
            else {
                const auto rhs = rec(args[1]);
                if (rhs && rhs->countOnes() == 0) out = Constant(bw, 0u, false);
                else if (lhs && rhs)
                    out = kind == op::logicAnd
                        ? Constant(bw, (lhs->countOnes() != 0 && rhs->countOnes() != 0) ? 1u : 0u, false)
                        : (lhs->resize(bw) & rhs->resize(bw)).resize(bw);
            }
        } else if ((kind == op::bitOr || kind == op::logicOr) && args.size() == 2) {
            const auto lhs = rec(args[0]);
            if (lhs && ((kind == op::logicOr && lhs->countOnes() != 0) ||
                        (kind == op::bitOr && lhs->resize(bw).countOnes() == bw))) {
                out = kind == op::logicOr ? Constant(bw, 1u, false) : lhs->resize(bw);
            } else {
                const auto rhs = rec(args[1]);
                if (rhs && ((kind == op::logicOr && rhs->countOnes() != 0) ||
                            (kind == op::bitOr && rhs->resize(bw).countOnes() == bw))) {
                    out = kind == op::logicOr ? Constant(bw, 1u, false) : rhs->resize(bw);
                } else if (lhs && rhs) {
                    out = kind == op::logicOr
                        ? Constant(bw, (lhs->countOnes() != 0 || rhs->countOnes() != 0) ? 1u : 0u, false)
                        : (lhs->resize(bw) | rhs->resize(bw)).resize(bw);
                }
            }
        } else if (kind == op::mux && args.size() == 3) {
            if (const auto sel = rec(args[0])) {
                if (auto branch = rec((sel->countOnes() != 0) ? args[1] : args[2])) out = branch->resize(bw);
            } else {
                const auto t = rec(args[1]), f = rec(args[2]);
                if (t && f) {
                    const auto tr = t->resize(bw);
                    if ((tr ^ f->resize(bw)).countOnes() == 0) out = tr;
                }
            }
        } else if (kind == op::reduceOr && args.size() == 1 && width == 1) {
            if (auto a = rec(args[0])) out = Constant(1, (a->countOnes() != 0) ? 1u : 0u, false);
        }
    }
    visiting.erase(value);
    memo.emplace(value, out);
    return out;
}

bool extractFireDetectors(const Graph& graph, ValueId fire, std::vector<OperationId>& leaves)
{
    std::vector<ValueId> pending{fire};
    std::unordered_set<ValueId, ValueIdHash> seen;
    while (!pending.empty()) {
        const auto cur = pending.back();
        pending.pop_back();
        if (!cur || !seen.insert(cur).second) return false;
        const auto prod = graph.valueDef(cur);
        if (!prod) return false;
        if (graph.opKind(prod) == sim::op::edgeDetect) {
            leaves.push_back(prod);
        } else if (graph.opKind(prod) == op::bitOr && graph.opOperands(prod).size() == 2) {
            const auto args = graph.opOperands(prod);
            pending.push_back(args[1]);
            pending.push_back(args[0]);
        } else {
            return false;
        }
    }
    return !leaves.empty();
}

} // namespace

bool foldClockGates(Graph& graph, const StateOptions& options, StateStats& stats)
{
    return foldClockGates(graph, options, stats, graph.operations());
}

bool foldClockGates(Graph& graph, const StateOptions& options, StateStats& stats,
                    std::span<const OperationId> operations)
{
    if (!options.unread) return false;

    struct LatchEntry {
        OperationId decl;
        std::vector<OperationId> readers;
        std::vector<OperationId> writers;
    };
    std::unordered_map<std::string, LatchEntry> latches;
    std::vector<std::string> latchOrder;
    slang::flat_hash_map<OperationId, slang::SmallVector<OperationId, 2>, OperationIdHash> regWrites;
    std::unordered_map<ValueId, OperationId, ValueIdHash> posedgeByRoot;

    for (const auto operation : operations) {
        const auto kind = graph.opKind(operation);
        if (kind == op::latch) {
            std::string sym(graph.symbolText(graph.operationSymbol(operation)));
            auto [it, added] = latches.try_emplace(sym);
            it->second.decl = operation;
            if (added) latchOrder.push_back(std::move(sym));
        } else if (kind == op::latchReadPort || kind == sim::op::latchWritePort) {
            if (const auto sym = readAttribute<std::string>(graph, operation, "latchSymbol")) {
                auto [it, added] = latches.try_emplace(*sym);
                if (added) latchOrder.push_back(*sym);
                (kind == op::latchReadPort ? it->second.readers : it->second.writers).push_back(operation);
            }
        } else if (sim::isWriter(kind)) {
            const auto target = sim::writerTarget(graph, operation);
            if (!target) continue;
            regWrites[target].push_back(operation);
        } else if (kind == sim::op::edgeDetect &&
                   readAttribute<std::string>(graph, operation, "edge") == "posedge") {
            const auto root = canonicalDetectorSignal(graph, graph.opOperands(operation).front(), nullptr);
            auto [it, added] = posedgeByRoot.try_emplace(root, operation);
            if (!added && operation.index < it->second.index) it->second = operation;
        }
    }
    if (latches.empty()) return false;

    // Multiple writes on one fire are equivalent to a priority mux. Only
    // the last enabled write matters. A final full constant reset dominates
    // all earlier data writes, even if their enables cannot be simplified.
    const auto resetDominates = [&](OperationId target, ValueId fire, ValueId reset) {
        OperationId last;
        int64_t priority = -1;
        for (const auto write : regWrites.at(target)) {
            if (graph.opOperands(write)[0] != fire) return false;
            const auto order = readAttribute<int64_t>(graph, write, "writerOrder");
            if (!order || *order < 0 || *order == priority) return false;
            if (*order > priority) {
                last = write;
                priority = *order;
            }
        }
        if (!last || graph.opKind(last) != sim::op::registerWritePort) return false;
        const auto args = graph.opOperands(last);
        std::unordered_map<ValueId, std::optional<Constant>, ValueIdHash> memo;
        std::unordered_set<ValueId, ValueIdHash> visiting;
        const auto enabled = evalUnderBitOne(graph, args[1], reset, memo, visiting);
        if (!enabled || !enabled->countOnes()) return false;
        // A full reset can also reinterpret a packed constant as an array.
        auto data = args[2];
        for (unsigned i = 0; i < 32; ++i) {
            const auto def = graph.valueDef(data);
            if (!def || graph.opKind(def) != op::assign) break;
            data = graph.opOperands(def).front();
        }
        return evalUnderBitOne(graph, data, reset, memo, visiting).has_value();
    };

    // Follow the clock input of an AND only when its other operand is
    // the matching low-transparent latch. Never infer a clock from data.
    const auto parentGate = [&](ValueId clock) -> std::pair<ValueId, ValueId> {
        const auto gate = graph.valueDef(clock);
        if (!gate || (graph.opKind(gate) != op::bitAnd && graph.opKind(gate) != op::logicAnd)) return {};
        const auto args = graph.opOperands(gate);
        for (unsigned side = 0; side < 2; ++side) {
            const auto pin = canonicalDetectorSignal(graph, args[side], nullptr);
            if (!binaryBit(graph, pin) || !binaryBit(graph, args[1 - side])) continue;
            auto read = graph.valueDef(unwrapBitCopy(graph, args[1 - side]));
            if (!read) continue;
            ValueId transparent;
            if (graph.opKind(read) == op::mux) {
                const auto mux = graph.opOperands(read);
                if (matchNegatedBit(graph, mux[0]) != pin) continue;
                transparent = unwrapBitCopy(graph, mux[1]);
                read = graph.valueDef(unwrapBitCopy(graph, mux[2]));
            }
            if (!read || graph.opKind(read) != op::latchReadPort) continue;
            const auto symbol = readAttribute<std::string>(graph, read, "latchSymbol");
            if (!symbol || !latches.contains(*symbol)) continue;
            const auto& parent = latches.at(*symbol);
            if (!parent.decl || parent.writers.size() != 1) continue;
            const auto type = dialect::grh::stateLogicalType(graph, parent.decl);
            if (type.kind != ValueType::Logic || type.domain != LogicDomain::TwoState ||
                !type.shape.empty() || type.width != 1) continue;
            const auto w = graph.opOperands(parent.writers.front());
            if (w.size() != 3 || matchNegatedBit(graph, w[0]) != pin || constantBit1(graph, w[2]) != true)
                continue;
            const auto data = unwrapBitCopy(graph, w[1]);
            if (data && binaryBit(graph, data) && (!transparent || transparent == data)) return {pin, data};
        }
        return {};
    };

    const auto external = externalPortValues(graph);
    const auto protectedOp = [&](OperationId id) {
        return options.keepDeclared && graph.isDeclaredSymbol(graph.operationSymbol(id));
    };
    const auto protectedVal = [&](ValueId id) {
        return !id || graph.valueIsInput(id) || graph.valueIsOutput(id) || graph.valueIsInout(id) ||
               external.contains(id) || (options.keepDeclared && graph.isDeclaredSymbol(graph.valueSymbol(id)));
    };
    const auto isEventConsumer = [&](OperationId id) {
        const auto k = graph.opKind(id);
        return (sim::isWriter(k) && k != sim::op::latchWritePort) ||
               ((k == sim::op::systemTask || k == sim::op::dpicCall) &&
                readAttribute<bool>(graph, id, "eventDriven").value_or(false));
    };

    Replacements replacements;
    EventSources sources;
    std::vector<ValueId> pending;
    std::unordered_set<OperationId, OperationIdHash> touchedConsumers;
    int64_t folded = 0;

    for (const auto& sym : latchOrder) {
        const auto& entry = latches.at(sym);
        if (!entry.decl || entry.writers.size() != 1 || entry.readers.empty()) continue;
        if (protectedOp(entry.decl) || protectedOp(entry.writers.front()) ||
            std::ranges::any_of(entry.readers, protectedOp)) continue;
        const auto ltype = dialect::grh::stateLogicalType(graph, entry.decl);
        if (ltype.kind != ValueType::Logic || ltype.domain != LogicDomain::TwoState ||
            !ltype.shape.empty() || ltype.width != 1) continue;

        const auto wOp = entry.writers.front();
        const auto wArgs = graph.opOperands(wOp);
        if (wArgs.size() != 3 || constantBit1(graph, wArgs[2]) != true) continue;
        const ValueId wEn = wArgs[0], wData = wArgs[1], wMask = wArgs[2];
        const auto ckVal = matchNegatedBit(graph, wEn);
        const auto dVal = unwrapBitCopy(graph, wData);
        if (!ckVal || !dVal || !binaryBit(graph, ckVal) || !binaryBit(graph, dVal)) continue;
        // Peel leaves first. After dead gate reclamation the parent becomes
        // eligible on the next state iteration, composing the two enables.
        std::vector<ValueId> enables{dVal};
        auto root = ckVal;
        while (root && !graph.valueIsInput(root) && enables.size() <= latches.size()) {
            const auto [parent, enable] = parentGate(root);
            root = parent;
            enables.push_back(enable);
        }
        if (!root || !graph.valueIsInput(root)) continue;
        const auto dConst = constantBit1(graph, dVal);

        // Match read ports -> transparent read / direct AND -> gated clock -> posedge detectors.
        std::unordered_set<OperationId, OperationIdHash> icgOps{entry.decl, wOp};
        std::vector<ValueId> latOutQueue, qQueue, deadReaderUses;
        bool patternOk = true;
        for (const auto rOp : entry.readers) {
            icgOps.insert(rOp);
            const auto rv = graph.opResults(rOp).front();
            if (protectedVal(rv)) { patternOk = false; break; }
            for (const auto& use : graph.valueUsers(rv)) {
                const auto uOp = use.operation;
                const auto uk = graph.opKind(uOp);
                const auto uArgs = graph.opOperands(uOp);
                if ((uk == op::bitAnd || uk == op::logicAnd) && uArgs.size() == 2) {
                    const auto other = unwrapBitCopy(graph, uArgs[1 - use.operandIndex]);
                    if (constantBit1(graph, other) == false) {
                        icgOps.insert(uOp);
                        deadReaderUses.push_back(graph.opResults(uOp).front());
                        continue;
                    }
                    if (canonicalDetectorSignal(graph, other, nullptr) == ckVal) {
                        icgOps.insert(uOp);
                        qQueue.push_back(graph.opResults(uOp).front());
                        continue;
                    }
                } else if (uk == op::mux && uArgs.size() == 3 && use.operandIndex == 2 &&
                           matchNegatedBit(graph, uArgs[0]) == ckVal &&
                           (unwrapBitCopy(graph, uArgs[1]) == dVal ||
                            (dConst && constantBit1(graph, uArgs[1]) == dConst))) {
                    icgOps.insert(uOp);
                    latOutQueue.push_back(graph.opResults(uOp).front());
                    continue;
                } else if ((uk == op::bitOr || uk == op::logicOr) && uArgs.size() == 2 &&
                           dConst == true && matchNegatedBit(graph, uArgs[1 - use.operandIndex]) == ckVal) {
                    icgOps.insert(uOp);
                    latOutQueue.push_back(graph.opResults(uOp).front());
                    continue;
                }
                patternOk = false;
                break;
            }
            if (!patternOk) break;
        }
        std::unordered_set<ValueId, ValueIdHash> seenLat;
        while (patternOk && !latOutQueue.empty()) {
            const auto lv = latOutQueue.back();
            latOutQueue.pop_back();
            if (!seenLat.insert(lv).second) continue;
            if (protectedVal(lv)) { patternOk = false; break; }
            for (const auto& use : graph.valueUsers(lv)) {
                const auto uOp = use.operation;
                if (icgOps.contains(uOp)) continue;
                const auto uk = graph.opKind(uOp);
                const auto uArgs = graph.opOperands(uOp);
                if (uk == op::assign && uArgs.size() == 1 && binaryBit(graph, graph.opResults(uOp).front())) {
                    icgOps.insert(uOp);
                    latOutQueue.push_back(graph.opResults(uOp).front());
                } else if ((uk == op::bitAnd || uk == op::logicAnd) && uArgs.size() == 2 &&
                           canonicalDetectorSignal(graph, uArgs[1 - use.operandIndex], nullptr) == ckVal &&
                           binaryBit(graph, graph.opResults(uOp).front())) {
                    icgOps.insert(uOp);
                    qQueue.push_back(graph.opResults(uOp).front());
                } else {
                    patternOk = false;
                    break;
                }
            }
        }
        if (!patternOk || qQueue.empty()) continue;

        std::unordered_set<ValueId, ValueIdHash> seenQ;
        std::unordered_set<OperationId, OperationIdHash> myDetectors;
        while (patternOk && !qQueue.empty()) {
            const auto qv = qQueue.back();
            qQueue.pop_back();
            if (!seenQ.insert(qv).second) continue;
            if (protectedVal(qv)) { patternOk = false; break; }
            for (const auto& use : graph.valueUsers(qv)) {
                const auto uOp = use.operation;
                if (icgOps.contains(uOp)) continue;
                const auto uk = graph.opKind(uOp);
                const auto uArgs = graph.opOperands(uOp);
                if (uk == op::assign && uArgs.size() == 1 && binaryBit(graph, graph.opResults(uOp).front())) {
                    icgOps.insert(uOp);
                    qQueue.push_back(graph.opResults(uOp).front());
                } else if (uk == sim::op::edgeDetect &&
                           readAttribute<std::string>(graph, uOp, "edge") == "posedge" &&
                           !protectedOp(uOp) && !protectedVal(graph.opResults(uOp).front())) {
                    myDetectors.insert(uOp);
                } else {
                    patternOk = false;
                    break;
                }
            }
        }
        if (!patternOk || myDetectors.empty()) continue;
        if (const auto dDef = graph.valueDef(dVal); dDef && icgOps.contains(dDef)) continue;

        // Verify dVal's backward cone contains only pure operations, constants, and posedge registers.
        {
            auto stack = std::move(enables);
            std::unordered_set<ValueId, ValueIdHash> seen;
            while (!stack.empty()) {
                const auto cur = stack.back();
                stack.pop_back();
                if (!cur || !seen.insert(cur).second) continue;
                if (cur == ckVal || graph.valueIsInput(cur) || graph.valueIsInout(cur) || external.contains(cur)) {
                    patternOk = false;
                    break;
                }
                const auto def = graph.valueDef(cur);
                if (!def) { patternOk = false; break; }
                if (icgOps.contains(def)) { patternOk = false; break; }
                const auto dk = graph.opKind(def);
                if (dk == op::constant) continue;
                if (dk == op::latchReadPort || dk == fixedPoint) { patternOk = false; break; }
                if (dk == op::registerReadPort || dk == op::registerReadArrayPort) {
                    const auto rSym = readAttribute<std::string>(graph, def, "regSymbol");
                    const auto rDecl = rSym ? graph.findOperation(*rSym) : OperationId{};
                    if (!rDecl) { patternOk = false; break; }
                    if (auto writers = regWrites.find(rDecl); writers != regWrites.end()) {
                        for (auto write : writers->second) {
                            const auto fire = graph.opOperands(write)[0];
                            std::vector<OperationId> leaves;
                            if (!extractFireDetectors(graph, fire, leaves)) { patternOk = false; break; }
                            bool synchronous = false;
                            for (const auto det : leaves) {
                                if (readAttribute<std::string>(graph, det, "edge") != "posedge") {
                                    patternOk = false;
                                    break;
                                }
                                const auto signal = canonicalDetectorSignal(graph, graph.opOperands(det)[0], nullptr);
                                auto pin = signal;
                                for (std::size_t i = 0; pin && pin != root && i < latches.size(); ++i) {
                                    const auto [parent, gateEnable] = parentGate(pin);
                                    if (gateEnable) stack.push_back(gateEnable);
                                    pin = parent;
                                }
                                if (pin == root) synchronous = true;
                                // Imported asynchronous reset is also valid on indexed state.
                                // Every writer still needs a synchronous edge in this clock tree.
                                else if (!readAttribute<bool>(graph, det, "initialAsyncReset").value_or(false) &&
                                         !resetDominates(rDecl, fire, signal)) {
                                    patternOk = false;
                                    break;
                                }
                            }
                            if (!synchronous || !patternOk) { patternOk = false; break; }
                        }
                    }
                    if (!patternOk) break;
                    if (dk == op::registerReadArrayPort) {
                        const auto ops = graph.opOperands(def);
                        stack.insert(stack.end(), ops.begin(), ops.end());
                    }
                    continue;
                }
                if (operationEffect(graph, def) != OpEffect::Pure) { patternOk = false; break; }
                const auto ops = graph.opOperands(def);
                stack.insert(stack.end(), ops.begin(), ops.end());
            }
        }
        if (!patternOk) continue;

        // Trace detector pulses through fire OR trees to leaf event consumers.
        std::vector<OperationId> consumers;
        std::unordered_set<OperationId, OperationIdHash> seenConsumers;
        {
            std::vector<ValueId> fq;
            std::unordered_set<ValueId, ValueIdHash> seenF;
            for (const auto det : myDetectors) {
                const auto pulse = graph.opResults(det).front();
                if (seenF.insert(pulse).second) fq.push_back(pulse);
            }
            while (patternOk && !fq.empty()) {
                const auto fv = fq.back();
                fq.pop_back();
                for (const auto& use : graph.valueUsers(fv)) {
                    const auto uOp = use.operation;
                    const auto uk = graph.opKind(uOp);
                    if (uk == op::bitOr && graph.opOperands(uOp).size() == 2 &&
                        binaryBit(graph, graph.opResults(uOp).front())) {
                        const auto res = graph.opResults(uOp).front();
                        if (protectedVal(res)) { patternOk = false; break; }
                        if (seenF.insert(res).second) fq.push_back(res);
                    } else if (use.operandIndex == 0 && isEventConsumer(uOp)) {
                        if (touchedConsumers.contains(uOp)) { patternOk = false; break; }
                        if (seenConsumers.insert(uOp).second) consumers.push_back(uOp);
                    } else {
                        patternOk = false;
                        break;
                    }
                }
            }
        }
        if (!patternOk || consumers.empty()) continue;

        // Plan per-consumer enable factor (handling async-reset multi-detector gates soundly).
        struct ConsumerRewrite {
            OperationId consumer;
            std::vector<ValueId> orResetSignals;
            bool skipEnableFactor = false;
        };
        std::vector<ConsumerRewrite> consumerRewrites;
        consumerRewrites.reserve(consumers.size());
        const auto existingCkDet = posedgeByRoot.contains(ckVal) ? posedgeByRoot.at(ckVal) : OperationId{};
        // A reset detector may fire on the first evaluation. A normal
        // gated clock has no such initialization event.
        const auto initialReset = [&](OperationId detector) {
            return readAttribute<bool>(graph, detector, "initialAsyncReset").value_or(false);
        };
        if ((existingCkDet && initialReset(existingCkDet)) || std::ranges::any_of(myDetectors, initialReset))
            continue;
        for (const auto consumer : consumers) {
            const auto cArgs = graph.opOperands(consumer);
            if (cArgs.size() < 2 || !binaryBit(graph, cArgs[1])) { patternOk = false; break; }
            std::vector<OperationId> leaves;
            if (!extractFireDetectors(graph, cArgs[0], leaves)) { patternOk = false; break; }
            ConsumerRewrite plan{consumer, {}, dConst == true};
            std::vector<ValueId> resets;
            for (const auto leaf : leaves) {
                if (myDetectors.contains(leaf)) continue;
                if (leaf == existingCkDet) { plan.skipEnableFactor = true; break; }
                if (readAttribute<std::string>(graph, leaf, "edge") != "posedge") { patternOk = false; break; }
                const auto rstRoot = canonicalDetectorSignal(graph, graph.opOperands(leaf).front(), nullptr);
                if (!rstRoot || !binaryBit(graph, rstRoot)) { patternOk = false; break; }
                resets.push_back(rstRoot);
            }
            if (!patternOk) break;
            if (!resets.empty() && !plan.skipEnableFactor) {
                bool allDisabledOnReset = true;
                for (const auto rst : resets) {
                    std::unordered_map<ValueId, std::optional<Constant>, ValueIdHash> memo;
                    std::unordered_set<ValueId, ValueIdHash> visiting;
                    const auto enAtRst = evalUnderBitOne(graph, cArgs[1], rst, memo, visiting);
                    if (!enAtRst || enAtRst->countOnes() != 0) { allDisabledOnReset = false; break; }
                }
                if (!allDisabledOnReset) {
                    if (!sim::isWriter(graph.opKind(consumer)) || cArgs.size() < 3) {
                        patternOk = false;
                        break;
                    }
                    const auto target = sim::writerTarget(graph, consumer);
                    if (!target || !std::ranges::all_of(resets, [&](ValueId reset) {
                            return resetDominates(target, cArgs[0], reset);
                        })) { patternOk = false; break; }
                    // A reset-only enable already implies the factor. Earlier
                    // writes do not need an override when the final write wins.
                    if (std::ranges::find(resets, canonicalDetectorSignal(graph, cArgs[1], nullptr)) != resets.end()) {
                        plan.skipEnableFactor = true;
                    } else {
                        const auto order = readAttribute<int64_t>(graph, consumer, "writerOrder");
                        if (std::ranges::none_of(regWrites.at(target), [&](OperationId write) {
                                return readAttribute<int64_t>(graph, write, "writerOrder") > order;
                            }))
                            plan.orResetSignals = std::move(resets);
                    }
                }
            }
            consumerRewrites.push_back(std::move(plan));
        }
        if (!patternOk) continue;

        auto u1Type = graph.valueLogicalType(ckVal);
        u1Type.isSigned = false;

        // Obtain or materialize the unique canonical posedge(ckVal) detector.
        OperationId ckDetector = existingCkDet;
        if (!ckDetector) {
            ckDetector = graph.createTemporaryOperation(sim::op::edgeDetect);
            const auto pulse = graph.createTemporaryValue(u1Type);
            graph.replaceOperands(ckDetector, std::span(&ckVal, 1));
            graph.addResult(ckDetector, pulse);
            graph.setAttr(ckDetector, "edge", std::string("posedge"));
            graph.setAttr(ckDetector, "prevInit", std::string("1'h0"));
            graph.setAttr(ckDetector, "sampleScope", std::string("event-round"));
            graph.setAttr(ckDetector, "historyUpdate", std::string("unconditional"));
            core::detail::mergeFirrtlProvenance(graph, ckDetector, wOp, true);
            posedgeByRoot.emplace(ckVal, ckDetector);
        }

        const auto asUnsignedBit = [&](ValueId v, OperationId origin) {
            if (!graph.valueSigned(v)) return v;
            return addWriteExpression(graph, op::assign, u1Type, {v}, origin, wOp);
        };
        const ValueId dUnsigned = asUnsignedBit(dVal, wOp);

        std::map<std::pair<uint32_t, uint32_t>, ValueId> products;
        for (const auto& plan : consumerRewrites) {
            touchedConsumers.insert(plan.consumer);
            if (plan.skipEnableFactor) continue;
            ValueId factor = dUnsigned;
            for (const auto rst : plan.orResetSignals)
                factor = addWriteExpression(graph, op::bitOr, u1Type, {factor, asUnsignedBit(rst, plan.consumer)},
                                            plan.consumer, wOp);
            const auto oldEn = graph.opOperands(plan.consumer)[1];
            const LogicalType enType = graph.valueLogicalType(oldEn);
            ValueId newEn;
            if (constantBit1(graph, oldEn) == true) {
                newEn = enType.isSigned ? addWriteExpression(graph, op::assign, enType, {factor}, plan.consumer, wOp)
                                        : factor;
            } else {
                const auto uEn = asUnsignedBit(oldEn, plan.consumer);
                auto& conj = products[{uEn.index, factor.index}];
                if (!conj) conj = addWriteExpression(graph, op::bitAnd, u1Type, {uEn, factor}, plan.consumer, wOp);
                newEn = enType.isSigned ? addWriteExpression(graph, op::assign, enType, {conj}, plan.consumer, wOp)
                                        : conj;
            }
            graph.replaceOperand(plan.consumer, 1, newEn);
        }

        for (const auto det : myDetectors) {
            if (det != ckDetector) {
                pending.push_back(graph.opOperands(det).front());
                collectEventSources(graph, sources, ckDetector, det);
                replacements.emplace(det, ckDetector);
            }
        }
        pending.insert(pending.end(), deadReaderUses.begin(), deadReaderUses.end());
        pending.push_back(wEn);
        pending.push_back(wData);
        pending.push_back(wMask);
        if (!graph.eraseOpUnchecked(wOp))
            throw std::runtime_error("Cannot erase folded clock-gate latch writer");
        for (const auto rOp : entry.readers) {
            graph.eraseAttr(rOp, "latchSymbol");
            graph.setOpKind(rOp, op::constant);
            graph.setAttr(rOp, "constValue", std::string("1'h0"));
            pending.push_back(graph.opResults(rOp).front());
        }
        if (!graph.eraseOpUnchecked(entry.decl))
            throw std::runtime_error("Cannot erase folded clock-gate latch declaration");
        ++folded;
    }

    if (!folded) return false;
    std::vector<ValueId> obsolete;
    applyDetectorReplacements(graph, replacements, obsolete, sources, options.keepDeclared);
    reclaimStateOperands(graph, std::move(pending), options.keepDeclared);
    stats.unread += folded;
    return true;
}

bool optimizeStateWrites(Graph& graph, std::size_t threads, const StateOptions& options,
                         bool preserveRounds, StateStats& stats)
{
    StateIndex index;
    return optimizeStateWrites(graph, threads, options, preserveRounds, stats, index.scan(graph, threads).writers);
}

bool optimizeStateWrites(Graph& graph, std::size_t threads, const StateOptions& options,
                         bool preserveRounds, StateStats& stats, std::span<const OperationId> operations)
{
    if (!options.selfHold && !options.identity && !options.coalesce) return false;
    if (operations.empty()) return false;
    std::vector<Writer> writers;
    writers.reserve(operations.size());
    for (const auto operation : operations) writers.push_back({operation});
    parallelFor(writers.size(), threads, [&](std::size_t i) {
        auto& writer = writers[i];
        const auto kind = graph.opKind(writer.operation);
        const auto operands = graph.opOperands(writer.operation);
        writer.target = sim::writerTarget(graph, writer.operation);
        writer.order = readAttribute<int64_t>(graph, writer.operation, "writerOrder").value();
        writer.enableSlot = kind == sim::op::latchWritePort ? 0 : 1;
        writer.fire = writer.enableSlot ? operands.front() : ValueId{};
        writer.enable = operands[writer.enableSlot];
        writer.dataSlot = sim::writerDataOperandIndex(kind, operands.size()).value();
        writer.data = operands[writer.dataSlot];
        if (writer.dataSlot + 1 < operands.size()) writer.mask = operands.back();
        writer.scalar = (kind == sim::op::registerWritePort || kind == sim::op::registerWriteMaskPort) &&
                        graph.valueType(writer.data) == ValueType::Logic && graph.valueShape(writer.data).empty();
        if (writer.scalar) {
            const auto shape = graph.opAttrRange(writer.target).find("shape");
            writer.scalar = !shape || shape->value().asIntList().empty();
        }
        writer.declared = options.keepDeclared && graph.isDeclaredSymbol(graph.operationSymbol(writer.operation));
    });
    std::ranges::sort(writers, [](const Writer& lhs, const Writer& rhs) {
        return std::tie(lhs.target.index, lhs.order) < std::tie(rhs.target.index, rhs.order);
    });
    std::vector<WriterRange> ranges;
    for (std::size_t begin = 0, end = 0; begin < writers.size(); begin = end) {
        end = begin + 1;
        while (end < writers.size() && writers[end].target == writers[begin].target) ++end;
        ranges.emplace_back(begin, end);
    }

    bool changed = (options.selfHold || options.identity) &&
                   rewriteHolds(graph, threads, writers, ranges, options, stats);
    if (options.coalesce)
        changed |= coalesceWriters(graph, threads, writers, ranges, preserveRounds, stats);
    return changed;
}
} // namespace wolvrix::lib::transform::simplify
