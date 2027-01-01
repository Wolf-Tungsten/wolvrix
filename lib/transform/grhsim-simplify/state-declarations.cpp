#include "core/generation_options.hpp"
#include "transform/grhsim-simplify/simplify.hpp"

#include "../constant_index.hpp"
#include "../scalar-logic.hpp"
#include "local-rules.hpp"
#include "state-index.hpp"
#include "core/attributes.hpp"
#include "core/detail/firrtl_provenance.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/comb_array_update.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "slang/numeric/SVInt.h"

#include <algorithm>
#include <fstream>
#include <iomanip>
#include <limits>
#include <map>
#include <numeric>
#include <stdexcept>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

namespace wolvrix::lib::transform::simplify {
namespace {
using namespace core;
namespace grh = dialect::grh;
namespace sim = dialect::grhsim;

struct Reference {
    OperationId operation;
    OperationId target;
    bool read;
};
} // namespace

const StateIndex::Rows& StateIndex::scan(const Graph& graph, std::size_t threads)
{
    if (epoch == graph.mutationEpoch()) return rows;
    states.reset();
    const auto operations = graph.operations();
    constexpr std::size_t chunk = 8192;
    std::vector<Rows> shards((operations.size() + chunk - 1) / chunk);
    parallelFor(shards.size(), threads, [&](std::size_t i) {
        auto& shard = shards[i];
        const auto begin = i * chunk;
        for (const auto op : operations.subspan(begin, std::min(chunk, operations.size() - begin))) {
            const auto kind = graph.opKind(op);
            if (kind == fixedPoint) {
                shard.hasFixedPoints = true;
                continue;
            }
            if (kind == grh::op::registerDecl || kind == grh::op::latch) {
                ++shard.declarations;
                shard.hasLatch |= kind == grh::op::latch;
            } else if (sim::isWriter(kind)) {
                shard.writers.push_back(op);
            } else if (kind == sim::op::edgeDetect || kind == sim::op::systemTask ||
                       kind == sim::op::systemFunction || kind == sim::op::dpicCall) {
                shard.events.push_back(op);
                if (kind != sim::op::edgeDetect) continue;
            } else if (!grh::isRegisterReadPortKind(kind) && kind != grh::op::latchReadPort) {
                continue;
            }
            shard.operations.push_back(op);
        }
    });
    const auto join = [&](auto field) {
        auto& out = rows.*field;
        std::size_t count = 0;
        for (const auto& shard : shards) count += (shard.*field).size();
        out.clear();
        out.reserve(count);
        for (const auto& shard : shards)
            out.insert(out.end(), (shard.*field).begin(), (shard.*field).end());
    };
    join(&Rows::operations);
    join(&Rows::writers);
    join(&Rows::events);
    rows.declarations = 0;
    rows.hasLatch = false;
    rows.hasFixedPoints = false;
    for (const auto& shard : shards) {
        rows.declarations += shard.declarations;
        rows.hasLatch |= shard.hasLatch;
        rows.hasFixedPoints |= shard.hasFixedPoints;
    }
    epoch = graph.mutationEpoch();
    return rows;
}

const std::vector<State>& StateIndex::collectStates(const Graph& graph, std::size_t threads)
{
    const auto& input = scan(graph, threads);
    if (states) return *states;
    const std::span<const OperationId> operations = input.operations;
    struct Shard {
        std::vector<OperationId> declarations;
        std::vector<Reference> references;
    };
    constexpr std::size_t chunk = 4096;
    std::vector<Shard> shards((operations.size() + chunk - 1) / chunk);
    parallelFor(shards.size(), threads, [&](std::size_t i) {
        auto& shard = shards[i];
        const auto begin = i * chunk;
        for (const auto op : operations.subspan(begin, std::min(chunk, operations.size() - begin))) {
            const auto kind = graph.opKind(op);
            if (kind == grh::op::registerDecl || kind == grh::op::latch) {
                shard.declarations.push_back(op);
            } else if (kind != sim::op::edgeDetect) {
                const bool latch = kind == grh::op::latchReadPort || kind == sim::op::latchWritePort;
                const auto target = graph.referencedOperation(op, latch ? "latchSymbol" : "regSymbol");
                shard.references.push_back({op, target, !sim::isWriter(kind)});
            }
        }
    });
    std::vector<State> result;
    result.reserve(input.declarations);
    slang::flat_hash_map<uint32_t, std::size_t, std::hash<uint32_t>> indices;
    indices.reserve(input.declarations);
    for (const auto& shard : shards) {
        for (const auto op : shard.declarations) {
            indices.emplace(op.index, result.size());
            result.push_back({op, {}, {}, input.hasFixedPoints});
        }
    }
    for (const auto& shard : shards) {
        for (const auto& ref : shard.references) {
            const auto entry = indices.find(ref.target.index);
            if (entry == indices.end())
                throw std::runtime_error("State port has no declaration: " + graph.operationDisplayName(ref.operation));
            auto& state = result[entry->second];
            (ref.read ? state.readers : state.writers).push_back(ref.operation);
        }
    }
    return states.emplace(std::move(result));
}

std::vector<State> StateIndex::take(const Graph& graph, std::size_t threads)
{
    // The declaration pass sorts and erases writers in its private copy.
    collectStates(graph, threads);
    auto result = std::move(*states);
    states.reset();
    return result;
}

namespace {
bool observedState(const Graph& graph, const State& state, bool keepDeclared)
{
    const auto named = [&](OperationId operation) {
        return keepDeclared && graph.isDeclaredSymbol(graph.operationSymbol(operation));
    };
    if (!state.hasFixedPoints && !keepDeclared) return false;
    if (named(state.declaration) || std::ranges::any_of(state.writers, named)) return true;
    if (!state.hasFixedPoints) return std::ranges::any_of(state.readers, named);
    return std::ranges::any_of(state.readers, [&](OperationId reader) {
        const auto result = graph.opResults(reader).front();
        return named(reader) || std::ranges::any_of(graph.valueUsers(result), [&](const ValueUser& user) {
            return graph.opKind(user.operation) == fixedPoint;
        });
    });
}

bool protectedState(const Graph& graph, const State& state, bool keepDeclared)
{
    return graph.opAttrRange(state.declaration).find("grhsim.initialXMask") ||
           readAttribute<bool>(graph, state.declaration, "grhsim.initialXShadow").value_or(false) ||
           readAttribute<bool>(graph, state.declaration, "grhsim.initialXPacked").value_or(false) ||
           observedState(graph, state, keepDeclared);
}

bool removableUnread(const Graph& graph, const State& state, bool preserveRounds)
{
    if (!state.readers.empty() || (preserveRounds && !state.writers.empty())) return false;
    const auto init = grh::explicitStateInitSpec(graph, state.declaration);
    return std::ranges::none_of(init, [](const grh::InitStep& step) {
        return step.random || step.kind == grh::InitKind::Random || step.kind == grh::InitKind::Readmem;
    });
}

slang::SVInt literalBits(std::string_view text, int32_t width, bool isSigned, LogicDomain domain)
{
    slang::SVInt bits(width, 0, isSigned);
    if (text == "'1") bits = ~bits;
    else if (text == "x" || text == "X" || text == "'x" || text == "'X")
        bits = slang::SVInt::createFillX(width, isSigned);
    else if (text == "z" || text == "Z" || text == "?" || text == "'z" || text == "'Z")
        bits = slang::SVInt::createFillZ(width, isSigned);
    else if (text != "'0") {
        bits = slang::SVInt::fromString(text);
        bits.setSigned(isSigned);
        bits = bits.resize(width);
    }
    if (domain == LogicDomain::TwoState) bits.flattenUnknowns();
    return bits;
}

std::optional<slang::SVInt> constantBits(const Graph& graph, ValueId value)
{
    const auto producer = graph.valueDef(value);
    if (!producer || graph.opKind(producer) != grh::op::constant ||
        graph.valueType(value) != ValueType::Logic || !graph.valueShape(value).empty()) return {};
    const auto literal = graph.opAttrRange(producer).find("constValue");
    if (!literal) return {};
    return literalBits(literal->value().asString(), graph.valueWidth(value), graph.valueSigned(value),
                       graph.valueDomain(value));
}

bool preservesInitialValue(const Graph& graph, OperationId writer, const slang::SVInt& initial)
{
    const auto kind = graph.opKind(writer);
    if (kind != sim::op::registerWritePort && kind != sim::op::registerWriteMaskPort) return false;
    const auto operands = graph.opOperands(writer);
    const auto enable = constantBits(graph, operands[1]);
    if (enable && !enable->hasUnknown() && static_cast<bool>(*enable == slang::SVInt(1, 0, false))) return true;
    const auto data = constantBits(graph, operands[2]);
    if (data && exactlyEqual(*data, initial)) return true;
    if (kind != sim::op::registerWriteMaskPort) return false;
    const auto mask = constantBits(graph, operands.back());
    if (!mask || mask->hasUnknown()) return false;
    if (static_cast<bool>(*mask == slang::SVInt(mask->getBitWidth(), 0, false))) return true;
    // A known mask permits a bitwise proof for known data. Keep X/Z distinct
    // when comparing whole values.
    return data && !data->hasUnknown() && !initial.hasUnknown() &&
           exactlyEqual(*data & *mask, initial & *mask);
}

// An unread memory may still feed a requested waveform in the second graph.
// Recover a uniform zero only when the initialization and every possible write
// prove it, including disabled, masked and indexed writes.
bool discardedZero(const Graph& graph, const State& state)
{
    const auto type = grh::stateLogicalType(graph, state.declaration);
    if (type.kind != ValueType::Logic || type.domain != LogicDomain::TwoState ||
        type.width <= 0 || type.width > 65536) return false;
    const auto init = grh::explicitStateInitSpec(graph, state.declaration);
    if (init.size() != 1 || init.front().kind != grh::InitKind::Constant || init.front().random) return false;
    const auto bits = literalBits(init.front().value, type.width, type.isSigned, type.domain);
    if (bool(bits.reductionOr())) return false;
    return std::ranges::all_of(state.writers, [&](OperationId writer) {
        const auto operands = graph.opOperands(writer);
        const auto slot = sim::writerDataOperandIndex(graph.opKind(writer), operands.size());
        return slot && constantZero(graph, operands[*slot]);
    });
}

struct Candidate {
    bool unread = false;
    bool invariant = false;
    bool duplicate = false;
    std::string initial;
    LogicalType type;
    std::size_t hash = 0;
};

// Residual-X initialization reads and updates both cells. Only a complete,
// private pair can disappear. Its random stream is local to its declaration.
void markUnreadPairs(const Graph& graph, std::span<const State> states, const StateOptions& options,
                     bool preserveRounds, std::span<Candidate> candidates, StateStats& stats)
{
    if (!options.unread || !options.unreadPairs || graph.metadata("grhsim.randomizeInitialX") != AttributeValue(true))
        return;
    std::unordered_map<OperationId, std::size_t, OperationIdHash> owners;
    for (std::size_t i = 0; i < states.size(); ++i) {
        const auto name = graph.opAttrRange(states[i].declaration).find("grhsim.initialXMask");
        if (!name) continue;
        const auto shadow = graph.findOperation(name->value().asString());
        const auto [it, inserted] = owners.emplace(shadow, i);
        if (!inserted) it->second = states.size();
    }
    for (std::size_t i = 0; i < states.size(); ++i) {
        const auto& shadow = states[i];
        if (!shadow.readers.empty()) continue;
        if (readAttribute<bool>(graph, shadow.declaration, "grhsim.initialXPacked").value_or(false) &&
            !owners.contains(shadow.declaration) && !observedState(graph, shadow, options.keepDeclared) &&
            removableUnread(graph, shadow, preserveRounds)) {
            candidates[i].unread = true;
            continue;
        }
        const auto it = owners.find(shadow.declaration);
        if (it == owners.end() || it->second == states.size()) continue;
        const auto& data = states[it->second];
        if (!data.readers.empty() || owners.contains(data.declaration) ||
            !readAttribute<bool>(graph, shadow.declaration, "grhsim.initialXShadow").value_or(false) ||
            graph.opAttrRange(shadow.declaration).find("grhsim.initialXMask") ||
            graph.opKind(shadow.declaration) != graph.opKind(data.declaration) ||
            grh::stateLogicalType(graph, shadow.declaration) != grh::stateLogicalType(graph, data.declaration))
            continue;
        if (observedState(graph, data, options.keepDeclared) || observedState(graph, shadow, options.keepDeclared) ||
            !removableUnread(graph, data, preserveRounds) || !removableUnread(graph, shadow, preserveRounds)) continue;
        candidates[i].unread = candidates[it->second].unread = true;
        ++stats.unreadPairs;
    }
}

std::size_t mixHash(std::size_t hash, std::size_t argument)
{
    return hash ^ (argument + 0x9e3779b97f4a7c15ULL + (hash << 6) + (hash >> 2));
}

// Retargeting a duplicate preserves read result IDs. Compare identical scalar
// views of the same register as one operand on the next sweep.
using ReadAliases = std::unordered_map<ValueId, ValueId, ValueIdHash>;

ValueId transitionOperand(const ReadAliases& aliases, ValueId value)
{
    const auto found = aliases.find(value);
    return found == aliases.end() ? value : found->second;
}

std::size_t transitionHash(const Graph& graph, const State& state, const Candidate& candidate,
                           const ReadAliases& aliases)
{
    auto hash = std::hash<std::string>{}(candidate.initial);
    hash = mixHash(hash, candidate.type.isSigned);
    hash = mixHash(hash, static_cast<std::size_t>(candidate.type.domain));
    for (const auto writer : state.writers) {
        hash = mixHash(hash, static_cast<std::size_t>(graph.opKind(writer)));
        for (const auto operand : graph.opOperands(writer))
            hash = mixHash(hash, transitionOperand(aliases, operand).index);
    }
    return hash;
}

bool sameTransition(const Graph& graph, const State& first, const State& second, const ReadAliases& aliases)
{
    return std::ranges::equal(first.writers, second.writers, [&](OperationId left, OperationId right) {
        return graph.opKind(left) == graph.opKind(right) &&
               std::ranges::equal(graph.opOperands(left), graph.opOperands(right), [&](ValueId a, ValueId b) {
                   return a == b || transitionOperand(aliases, a) == transitionOperand(aliases, b);
               });
    });
}

void eraseWriter(Graph& graph, OperationId writer, std::vector<ValueId>& pending)
{
    const auto operands = graph.opOperands(writer);
    pending.insert(pending.end(), operands.begin(), operands.end());
    if (!graph.eraseOpUnchecked(writer)) throw std::runtime_error("Cannot erase redundant state writer");
}

void eraseState(Graph& graph, const State& state, std::vector<ValueId>& pending)
{
    for (const auto writer : state.writers) eraseWriter(graph, writer, pending);
    if (!graph.eraseOpUnchecked(state.declaration)) throw std::runtime_error("Cannot erase redundant state");
}

std::optional<std::size_t> shapeElements(std::span<const int64_t> shape)
{
    std::size_t count = 1;
    for (const auto dimension : shape) {
        if (dimension <= 0 || count > 16384 / static_cast<std::size_t>(dimension)) return {};
        count *= static_cast<std::size_t>(dimension);
    }
    return count;
}

std::optional<slang::SVInt> aggregateConstantBits(const Graph& graph, ValueId value)
{
    if (graph.valueShape(value).empty()) return {};
    return detail::logicLiteral(graph, value, graph.valueWidth(value));
}

using MuxSet = std::unordered_set<OperationId, OperationIdHash>;

bool copyableAggregateValue(const Graph& graph, OperationId declaration, MuxSet& muxes,
                            ValueId value, std::size_t leaves,
                            int32_t leafWidth, LogicDomain domain, unsigned depth,
                            bool packedSource = false)
{
    if (depth > 8 || graph.valueType(value) != ValueType::Logic || graph.valueDomain(value) != domain ||
        graph.valueWidth(value) != static_cast<int64_t>(leaves) * leafWidth)
        return false;
    const auto shape = graph.valueShape(value);
    if (!shape.empty() && (shapeElements(shape) != leaves || graph.valueWidth(value) / leafWidth != leaves))
        return false;
    const auto producer = graph.valueDef(value);
    if (!producer) return packedSource && shape.empty();
    const auto kind = graph.opKind(producer);
    const auto operands = graph.opOperands(producer);
    if (kind == grh::op::constant)
        return shape.empty() ? constantBits(graph, value).has_value() : aggregateConstantBits(graph, value).has_value();
    if (kind == grh::op::registerReadPort && !shape.empty()) {
        const auto symbol = graph.opAttrRange(producer).find("regSymbol");
        return symbol && graph.findOperation(symbol->value().asString()) == declaration &&
               std::ranges::equal(shape, grh::stateLogicalType(graph, declaration).shape);
    }
    if (kind == grh::op::assign && operands.size() == 1) {
        const auto source = operands.front();
        if (graph.valueShape(source).empty()) {
            const auto sourceDef = graph.valueDef(source);
            if (sourceDef && (graph.opKind(sourceDef) == grh::op::combArrayUpdate ||
                              graph.opKind(sourceDef) == grh::op::sliceArray))
                return false;
            return copyableAggregateValue(graph, declaration, muxes, source, leaves, leafWidth, domain, depth + 1, true);
        }
        return std::ranges::equal(graph.valueShape(source), shape) &&
               copyableAggregateValue(graph, declaration, muxes, source, leaves, leafWidth, domain, depth + 1);
    }
    if (kind == grh::op::arrayCreate && !shape.empty()) {
        if (operands.size() != static_cast<std::size_t>(shape.front())) return false;
        const auto childShape = shape.subspan(1);
        const auto childLeaves = shapeElements(childShape);
        if (!childLeaves || operands.empty()) return false;
        return std::ranges::all_of(operands, [&](ValueId child) {
            return std::ranges::equal(graph.valueShape(child), childShape) &&
                   copyableAggregateValue(graph, declaration, muxes, child, *childLeaves, leafWidth, domain, depth + 1);
        });
    }
    if (kind == grh::op::mux && operands.size() == 3) {
        if (!shape.empty() && muxes.insert(producer).second && muxes.size() > 4) return false;
        return graph.valueShape(operands[0]).empty() &&
               std::ranges::equal(graph.valueShape(operands[1]), shape) &&
               std::ranges::equal(graph.valueShape(operands[2]), shape) &&
               copyableAggregateValue(graph, declaration, muxes, operands[1], leaves, leafWidth, domain, depth + 1) &&
               copyableAggregateValue(graph, declaration, muxes, operands[2], leaves, leafWidth, domain, depth + 1);
    }
    return packedSource && shape.empty() && kind != grh::op::combArrayUpdate && kind != grh::op::sliceArray;
}

struct AggregateKey {
    ValueId value;
    std::size_t leaf = 0;
    bool operator==(const AggregateKey&) const = default;
};

struct AggregateKeyHash {
    std::size_t operator()(const AggregateKey& key) const noexcept
    {
        return ValueIdHash{}(key.value) * 1315423911u + key.leaf;
    }
};

ValueId createRead(Graph& graph, std::string_view stateName, const LogicalType& type, OperationId origin,
                   ValueId sourceValue);

class StaticAggregate {
public:
    StaticAggregate(Graph& graph, int32_t leafWidth, LogicDomain domain, std::span<const std::string> names)
        : graph_(graph), leafWidth_(leafWidth), domain_(domain), names_(names),
          reads_(names.size())
    {
    }

    void setOrigin(OperationId origin) { origin_ = origin; }

    ValueId extractSingleLeaf(ValueId value, bool isSigned)
    {
        const LogicalType type{ValueType::Logic, leafWidth_, isSigned, domain_, {}};
        const auto producer = graph_.valueDef(value);
        const auto kind = producer ? graph_.opKind(producer) : grh::op::assign;
        if (graph_.valueShape(value).empty()) {
            if (graph_.valueSigned(value) == isSigned) return value;
        } else if (producer) {
            const auto args = graph_.opOperands(producer);
            const bool privateUse = graph_.valueUsers(value).size() == 1 &&
                                    !graph_.valueIsOutput(value) && !graph_.valueIsInout(value);
            if (kind == grh::op::combArrayUpdate && privateUse) {
                const grh::CombArrayUpdateView updates(graph_, producer);
                // Snapshot the ordered writes before mutating the operand arena.
                std::vector<std::pair<ValueId, ValueId>> steps;
                steps.reserve(updates.size());
                for (const auto entry : updates) {
                    if (graph_.valueDomain(entry.enable) != domain_ || !graph_.valueShape(entry.data).empty() ||
                        graph_.valueSigned(entry.data) != isSigned ||
                        !std::ranges::all_of(entry.indices, [&](ValueId index) {
                            return detail::boundedSimulationConstantIndex(graph_, index) == 0;
                        })) {
                        steps.clear();
                        break;
                    }
                    steps.emplace_back(entry.enable, entry.data);
                }
                if (!steps.empty()) {
                    auto result = extractSingleLeaf(updates.base(), isSigned);
                    for (const auto& [enable, data] : steps) result = makeMux(enable, data, result);
                    return result;
                }
            }
            if (kind == grh::op::constant && aggregateConstantBits(graph_, value))
                return extractSingleLeaf(constantLeaf(value, 0), isSigned);
            if ((kind == grh::op::arrayCreate || kind == grh::op::assign) && args.size() == 1 &&
                graph_.valueType(args.front()) == ValueType::Logic && graph_.valueWidth(args.front()) == leafWidth_ &&
                graph_.valueDomain(args.front()) == domain_ && shapeElements(graph_.valueShape(args.front())) == 1)
                return extractSingleLeaf(args.front(), isSigned);
            if (kind == grh::op::mux && args.size() == 3 && privateUse) {
                const auto condition = args[0];
                const auto yes = args[1];
                const auto no = args[2];
                const auto trueLeaf = extractSingleLeaf(yes, isSigned);
                const auto falseLeaf = extractSingleLeaf(no, isSigned);
                return makeMux(condition, trueLeaf, falseLeaf);
            }
        }
        // Preserve arbitrary producers, including shared muxes and other states.
        const auto operation = graph_.createTemporaryOperation(grh::op::assign);
        const auto result = graph_.createTemporaryValue(type);
        graph_.addOperand(operation, value);
        graph_.addResult(operation, result);
        copyOrigin(operation, result, value);
        return result;
    }

    ValueId extract(ValueId value, std::size_t leaf)
    {
        const AggregateKey key{value, leaf};
        if (const auto found = extracted_.find(key); found != extracted_.end()) {
            const auto producer = graph_.valueDef(found->second);
            if (generated_.contains(producer)) mergeOrigin(producer);
            return found->second;
        }
        const auto result = extractImpl(value, leaf, 0);
        extracted_.emplace(key, result);
        return result;
    }

private:
    void mergeOrigin(OperationId operation)
    {
        if (!operation || !origin_) return;
        if (const auto source = graph_.opAttrRange(origin_).find(sourceAttr)) {
            const auto values = source->value().get<std::vector<std::string>>();
            if (values) {
                auto merged = readAttribute<std::vector<std::string>>(graph_, operation, sourceAttr).value_or(
                    std::vector<std::string>{});
                for (const auto value : *values)
                    if (std::ranges::find(merged, value) == merged.end()) merged.emplace_back(value);
                graph_.setAttr(operation, sourceAttr, std::move(merged));
            }
        }
        if (core::detail::firrtlProvenanceEnabled())
            core::detail::mergeFirrtlProvenance(graph_, operation, origin_, true);
    }

    void copyOrigin(OperationId operation, ValueId value, ValueId sourceValue = {})
    {
        generated_.insert(operation);
        if (origin_) {
            graph_.copyOpSrcLoc(operation, graph_, origin_);
            mergeOrigin(operation);
        }
        if (value && sourceValue) graph_.copyValueSrcLoc(value, graph_, sourceValue);
    }

    ValueId constantLeaf(ValueId source, std::size_t leaf)
    {
        const auto full = graph_.valueShape(source).empty() ? constantBits(graph_, source)
                                                           : aggregateConstantBits(graph_, source);
        if (!full) throw std::logic_error("Static aggregate constant became nonconstant");
        const auto bits = full->slice(static_cast<int32_t>((leaf + 1) * leafWidth_ - 1),
                                      static_cast<int32_t>(leaf * leafWidth_));
        const auto literal = bits.toString(bits.hasUnknown() ? slang::LiteralBase::Binary : slang::LiteralBase::Hex,
                                           true, leafWidth_);
        const auto cacheKey = std::to_string(leafWidth_) + ":" + std::to_string(graph_.valueSigned(source)) + ":" +
                              std::to_string(static_cast<int>(domain_)) + ":" + literal;
        if (const auto found = constants_.find(cacheKey); found != constants_.end()) return found->second;
        const LogicalType type{ValueType::Logic, leafWidth_, graph_.valueSigned(source), domain_, {}};
        const auto result = graph_.createTemporaryValue(type);
        const auto operation = graph_.createTemporaryOperation(grh::op::constant);
        graph_.addResult(operation, result);
        graph_.setAttr(operation, "constValue", literal);
        copyOrigin(operation, result, source);
        constants_.emplace(cacheKey, result);
        return result;
    }

    ValueId sliceLeaf(ValueId source, std::size_t leaf)
    {
        const AggregateKey key{source, leaf};
        if (const auto found = slices_.find(key); found != slices_.end()) return found->second;
        if (leafWidth_ == graph_.valueWidth(source)) return source;
        const LogicalType type{ValueType::Logic, leafWidth_, graph_.valueSigned(source), domain_, {}};
        const auto result = graph_.createTemporaryValue(type);
        const auto operation = graph_.createTemporaryOperation(grh::op::sliceStatic);
        graph_.addOperand(operation, source);
        graph_.addResult(operation, result);
        graph_.setAttr(operation, "sliceStart", static_cast<int64_t>(leaf * leafWidth_));
        graph_.setAttr(operation, "sliceEnd", static_cast<int64_t>((leaf + 1) * leafWidth_ - 1));
        copyOrigin(operation, result, source);
        slices_.emplace(key, result);
        return result;
    }

    ValueId makeMux(ValueId condition, ValueId yes, ValueId no)
    {
        if (yes == no) return yes;
        const auto type = graph_.valueLogicalType(yes);
        const auto result = graph_.createTemporaryValue(type);
        const auto operation = graph_.createTemporaryOperation(grh::op::mux);
        graph_.addOperand(operation, condition);
        graph_.addOperand(operation, yes);
        graph_.addOperand(operation, no);
        graph_.addResult(operation, result);
        copyOrigin(operation, result, yes);
        return result;
    }

    ValueId extractImpl(ValueId source, std::size_t leaf, unsigned depth)
    {
        if (depth > 8) throw std::logic_error("Static aggregate extraction exceeded its depth limit");
        const auto producer = graph_.valueDef(source);
        if (!producer) return sliceLeaf(source, leaf);
        const auto kind = graph_.opKind(producer);
        if (kind == grh::op::constant) return constantLeaf(source, leaf);
        // A scalar write already supplies its leaf. Its producer is outside the aggregate.
        if (graph_.valueShape(source).empty() && graph_.valueWidth(source) == leafWidth_) return source;
        if (kind == grh::op::registerReadPort && !graph_.valueShape(source).empty()) {
            // Only a whole read of this declaration can pass the aggregate probe.
            auto& read = reads_.at(leaf);
            if (!read) {
                const LogicalType type{ValueType::Logic, leafWidth_, graph_.valueSigned(source), domain_, {}};
                read = createRead(graph_, names_[leaf], type, producer, source);
            }
            return read;
        }
        const auto operands = graph_.opOperands(producer);
        if (kind == grh::op::arrayCreate) {
            const auto childShape = graph_.valueShape(source).subspan(1);
            const auto childLeaves = shapeElements(childShape).value();
            return extractImpl(operands[leaf / childLeaves], leaf % childLeaves, depth + 1);
        }
        if (kind == grh::op::assign) {
            const auto input = operands.front();
            if (graph_.valueShape(input).empty()) {
                const auto inputDef = graph_.valueDef(input);
                if (inputDef && graph_.opKind(inputDef) == grh::op::constant)
                    return extractImpl(input, leaf, depth + 1);
                return sliceLeaf(input, leaf);
            }
            return extractImpl(input, leaf, depth + 1);
        }
        if (kind == grh::op::mux) {
            const auto condition = operands[0];
            const auto yes = operands[1];
            const auto no = operands[2];
            return makeMux(condition, extractImpl(yes, leaf, depth + 1), extractImpl(no, leaf, depth + 1));
        }
        return sliceLeaf(source, leaf);
    }

    Graph& graph_;
    int32_t leafWidth_;
    LogicDomain domain_;
    std::span<const std::string> names_;
    std::vector<ValueId> reads_;
    OperationId origin_{};
    std::unordered_map<AggregateKey, ValueId, AggregateKeyHash> extracted_;
    std::unordered_map<AggregateKey, ValueId, AggregateKeyHash> slices_;
    std::unordered_map<std::string, ValueId> constants_;
    std::unordered_set<OperationId, OperationIdHash> generated_;
};

void copyOperationMetadata(Graph& graph, OperationId target, OperationId source)
{
    graph.copyOpSrcLoc(target, graph, source);
    if (const auto annotation = graph.opAttrRange(source).find(sourceAttr))
        graph.setAttrView(target, sourceAttr, annotation->value());
    if (core::detail::firrtlProvenanceEnabled())
        core::detail::mergeFirrtlProvenance(graph, target, source, true);
}

bool staticAggregateConsumers(const Graph& graph, ValueId root, bool keepDeclared,
                              const std::unordered_set<ValueId, ValueIdHash>& external,
                              const State* self = nullptr)
{
    std::unordered_set<ValueId, ValueIdHash> visited;
    std::vector<ValueId> pending{root};
    while (!pending.empty()) {
        const auto value = pending.back();
        pending.pop_back();
        if (!visited.insert(value).second) continue;
        const bool aggregate = !graph.valueShape(value).empty();
        if (aggregate && (external.contains(value) || graph.valueIsOutput(value) || graph.valueIsInout(value) || graph.valueIsInput(value) ||
                          (keepDeclared && graph.isDeclaredSymbol(graph.valueSymbol(value)))))
            return false;
        if (!aggregate) continue;
        const bool whole = self && std::ranges::equal(graph.valueShape(value), graph.valueShape(root));
        if (whole && value != root && graph.valueUsers(value).empty()) return false;
        for (const auto& use : graph.valueUsers(value)) {
            const auto kind = graph.opKind(use.operation);
            const auto operands = graph.opOperands(use.operation);
            if (whole && (kind == sim::op::registerWritePort || kind == sim::op::registerWriteMaskPort) &&
                (use.operandIndex == 2 || (kind == sim::op::registerWriteMaskPort && use.operandIndex == 3)) &&
                std::ranges::find(self->writers, use.operation) != self->writers.end())
                continue;
            if ((kind == grh::op::assign && operands.size() == 1) ||
                (whole && kind == grh::op::mux && operands.size() == 3 && use.operandIndex != 0)) {
                const auto result = graph.opResults(use.operation).front();
                if (!graph.sameValueType(result, value) ||
                    (keepDeclared && graph.isDeclaredSymbol(graph.operationSymbol(use.operation)))) return false;
                pending.push_back(result);
                continue;
            }
            if (kind == grh::op::sliceArray && !operands.empty() && operands.front() == value) {
                // Only a direct projection may escape a whole-state feedback chain.
                if (whole && value != root) return false;
                if (!std::ranges::all_of(operands.subspan(1), [&](ValueId index) {
                        return detail::boundedConstantIndex(graph, index).has_value();
                    }))
                    return false;
                pending.push_back(graph.opResults(use.operation).front());
                continue;
            }
            return false;
        }
    }
    return true;
}

struct ReadRewrite {
    OperationId operation;
    std::vector<std::size_t> leaves;
    std::vector<int64_t> resultShape;
    bool zero = false;
};

struct WriteRewrite {
    OperationId operation;
    std::vector<std::size_t> leaves;
    std::size_t dataOperand = 0;
    std::optional<std::size_t> maskOperand;
    bool drop = false;
};

bool removeDeadStateReadPorts(Graph& graph, bool keepDeclared, bool& hasArrays,
                              std::span<const OperationId> operations)
{
    std::vector<ValueId> dead;
    for (const auto operation : operations) {
        const auto kind = graph.opKind(operation);
        if (kind == grh::op::registerDecl && !hasArrays) {
            const auto shape = graph.opAttrRange(operation).find("shape");
            hasArrays = shape && !shape->value().asIntList().empty();
        }
        if (kind != grh::op::registerReadPort && kind != grh::op::registerReadArrayPort &&
            kind != grh::op::latchReadPort)
            continue;
        const auto results = graph.opResults(operation);
        if (results.size() != 1) continue;
        const auto value = results.front();
        if (graph.valueUsers(value).empty()) dead.push_back(value);
    }
    return reclaimStateOperands(graph, std::move(dead), keepDeclared);
}

std::vector<std::string> scalarStateNames(Graph& graph, OperationId declaration, std::size_t leaves)
{
    const auto base = std::string(graph.symbolText(graph.operationSymbol(declaration)));
    std::vector<std::string> names;
    names.reserve(leaves);
    for (std::size_t leaf = 0; leaf < leaves; ++leaf) {
        const auto stem = base + "$" + std::to_string(leaf);
        std::string name = stem;
        std::size_t suffix = 0;
        while (graph.findOperation(name) || graph.findValue(name)) name = stem + "$" + std::to_string(++suffix);
        names.push_back(std::move(name));
    }
    return names;
}

std::optional<std::vector<std::string>> scalarInitialValues(const Graph& graph, OperationId declaration,
                                                            const LogicalType& type, std::size_t leaves,
                                                            int32_t leafWidth)
{
    const auto init = grh::stateInitSpec(graph, declaration);
    if (init.size() != 1) return {};
    const auto& step = init.front();
    if (step.random || step.seed || step.start.value_or(0) != 0 ||
        step.count.value_or(static_cast<int64_t>(leaves)) != static_cast<int64_t>(leaves) ||
        (step.kind != grh::InitKind::Constant && step.kind != grh::InitKind::Fill))
        return {};
    try {
        std::vector<std::string> values;
        values.reserve(leaves);
        if (step.kind == grh::InitKind::Fill) {
            const auto bits = literalBits(step.value, leafWidth, type.isSigned, type.domain);
            const auto literal = bits.toString(slang::LiteralBase::Hex, true, leafWidth);
            values.assign(leaves, literal);
            return values;
        }
        const auto bits = literalBits(step.value, type.width, type.isSigned, type.domain);
        for (std::size_t leaf = 0; leaf < leaves; ++leaf) {
            const auto part = bits.slice(static_cast<int32_t>((leaf + 1) * leafWidth - 1),
                                         static_cast<int32_t>(leaf * leafWidth));
            values.push_back(part.toString(slang::LiteralBase::Hex, true, leafWidth));
        }
        return values;
    } catch (const std::exception&) {
        return {};
    }
}

ValueId createRead(Graph& graph, std::string_view stateName, const LogicalType& type, OperationId origin,
                   ValueId sourceValue)
{
    const auto result = graph.createTemporaryValue(type);
    const auto read = graph.createTemporaryOperation(grh::op::registerReadPort);
    graph.addResult(read, result);
    graph.setAttr(read, "regSymbol", std::string(stateName));
    copyOperationMetadata(graph, read, origin);
    graph.copyValueSrcLoc(result, graph, sourceValue);
    return result;
}

ValueId assembleArray(Graph& graph, std::span<const ValueId> leaves, std::span<const int64_t> shape,
                      OperationId root, ValueId rootResult)
{
    if (shape.empty() || shapeElements(shape) != leaves.size())
        throw std::logic_error("Array reconstruction shape does not match leaf count");
    std::vector<ValueId> level(leaves.begin(), leaves.end());
    for (std::size_t axis = shape.size(); axis-- > 0;) {
        const auto extent = static_cast<std::size_t>(shape[axis]);
        std::vector<ValueId> parents;
        parents.reserve(level.size() / extent);
        for (std::size_t begin = 0; begin < level.size(); begin += extent) {
            const auto row = std::span(level).subspan(begin, extent);
            if (axis == 0) {
                graph.setOpKind(root, grh::op::arrayCreate);
                graph.replaceOperands(root, row);
                parents.push_back(rootResult);
            } else {
                parents.push_back(grh::createArray(graph, row));
                copyOperationMetadata(graph, graph.valueDef(parents.back()), root);
                graph.copyValueSrcLoc(parents.back(), graph, rootResult);
            }
        }
        level = std::move(parents);
    }
    return level.front();
}

void clearReadAttributes(Graph& graph, OperationId operation)
{
    graph.eraseAttr(operation, "regSymbol");
    graph.eraseAttr(operation, readConstantIndicesAttr);
    graph.eraseAttr(operation, readInBoundsAttr);
}

void rewriteState(Graph& graph, const State& state, const LogicalType& type, std::size_t leaves,
                  int32_t leafWidth, const std::vector<std::string>& initial,
                  const std::vector<std::string>& names,
                  const std::vector<ReadRewrite>& readPlans,
                  const std::vector<WriteRewrite>& writePlans, std::vector<ValueId>& pending)
{
    const LogicalType scalarType{ValueType::Logic, leafWidth, type.isSigned, type.domain, {}};
    const bool single = leaves == 1 && type.domain == LogicDomain::TwoState;
    // Do not turn a shared enable/reset pair into an unconditional feedback cone.
    const bool keepGuards = single && state.writers.size() > 1 &&
        std::ranges::any_of(state.readers, [&](OperationId reader) {
            return graph.opKind(reader) == grh::op::registerReadPort;
        });
    for (std::size_t leaf = 0; leaf < leaves; ++leaf) {
        const auto declaration = graph.createOperation(grh::op::registerDecl, graph.internSymbol(names[leaf]));
        copyOperationMetadata(graph, declaration, state.declaration);
        if (keepGuards) graph.setAttr(declaration, "grhsim.simplify.state.keep-guards", true);
        grh::setStateLogicalType(graph, declaration, scalarType);
        grh::setStateInitSpec(graph, declaration, {{grh::InitKind::Constant, initial[leaf]}});
    }

    StaticAggregate extract(graph, leafWidth, type.domain, names);
    // Extract feedback while the original whole reads still name the declaration.
    for (const auto& plan : writePlans) {
        const auto original = plan.operation;
        extract.setOrigin(original);
        const auto operands = graph.opOperands(original);
        pending.push_back(operands[plan.dataOperand]);
        if (plan.maskOperand) pending.push_back(operands[*plan.maskOperand]);
        if (plan.drop) {
            if (!graph.eraseOpUnchecked(original)) throw std::runtime_error("Cannot erase out-of-range array write");
            continue;
        }
        const auto kind = graph.opKind(original);
        const bool masked = kind == sim::op::registerWriteMaskPort || kind == sim::op::registerWriteArrayMaskPort;
        const auto data = operands[plan.dataOperand];
        const auto mask = plan.maskOperand ? operands[*plan.maskOperand] : ValueId{};
        const auto fire = operands[0];
        const auto enable = operands[1];
        for (std::size_t n = 0; n < plan.leaves.size(); ++n) {
            const auto leaf = plan.leaves[n];
            const auto project = [&](ValueId value) {
                return single ? extract.extractSingleLeaf(value, type.isSigned) : extract.extract(value, n);
            };
            const auto dataLeaf = project(data);
            const auto maskLeaf = masked ? project(mask) : ValueId{};

            const auto writer = graph.createTemporaryOperation(masked ? sim::op::registerWriteMaskPort
                                                                       : sim::op::registerWritePort);
            graph.addOperand(writer, fire);
            graph.addOperand(writer, enable);
            graph.addOperand(writer, dataLeaf);
            if (masked) graph.addOperand(writer, maskLeaf);
            graph.setAttr(writer, "regSymbol", names[leaf]);
            graph.setAttr(writer, "writerOrder", readAttribute<int64_t>(graph, original, "writerOrder").value());
            copyOperationMetadata(graph, writer, original);
        }
        if (!graph.eraseOpUnchecked(original)) throw std::runtime_error("Cannot erase original array writer");
    }

    for (const auto& plan : readPlans) {
        const auto operation = plan.operation;
        const auto result = graph.opResults(operation).front();
        if (plan.zero) {
            graph.replaceOperands(operation, {});
            clearReadAttributes(graph, operation);
            graph.setOpKind(operation, grh::op::constant);
            graph.setAttr(operation, "constValue", std::to_string(graph.valueWidth(result)) + "'h0");
            continue;
        }
        if (plan.resultShape.empty()) {
            const auto leaf = plan.leaves.front();
            graph.replaceOperands(operation, {});
            graph.setOpKind(operation, grh::op::registerReadPort);
            graph.eraseAttr(operation, readConstantIndicesAttr);
            graph.eraseAttr(operation, readInBoundsAttr);
            graph.setAttr(operation, "regSymbol", names[leaf]);
        } else if (single) {
            // Keep the result identity for ports and any unsliced array users.
            std::vector<OperationId> projections;
            for (const auto& use : graph.valueUsers(result)) {
                if (use.operandIndex || graph.opKind(use.operation) != grh::op::sliceArray) continue;
                const auto indices = graph.opOperands(use.operation).subspan(1);
                if (indices.size() == plan.resultShape.size() &&
                    std::ranges::all_of(indices, [&](ValueId index) {
                        return detail::boundedSimulationConstantIndex(graph, index) == 0;
                    })) projections.push_back(use.operation);
            }
            for (const auto slice : projections) {
                graph.replaceOperands(slice, {});
                clearReadAttributes(graph, slice);
                graph.setOpKind(slice, grh::op::registerReadPort);
                graph.setAttr(slice, "regSymbol", names.front());
            }
            const auto scalar = createRead(graph, names.front(), scalarType, operation, result);
            graph.replaceOperands(operation, std::span(&scalar, 1));
            clearReadAttributes(graph, operation);
            graph.setOpKind(operation, grh::op::assign);
            pending.push_back(result);
        } else {
            const bool whole = graph.opKind(operation) == grh::op::registerReadPort;
            if (whole && std::ranges::none_of(graph.valueUsers(result), [&](const auto& use) {
                    return graph.opKind(use.operation) == grh::op::sliceArray;
                })) {
                // Only the old feedback cone still refers to this read.
                pending.push_back(result);
                continue;
            }
            std::vector<ValueId> values;
            values.reserve(plan.leaves.size());
            for (const auto leaf : plan.leaves)
                values.push_back(whole ? extract.extract(result, leaf)
                                       : createRead(graph, names[leaf], scalarType, operation, result));
            clearReadAttributes(graph, operation);
            assembleArray(graph, values, plan.resultShape, operation, result);
        }
    }
}
} // namespace

bool packNarrowStates(Graph& graph, std::size_t threads, bool keepDeclared, bool planes)
{
    StateIndex index;
    return packNarrowStates(graph, threads, keepDeclared, index, planes);
}

bool packNarrowStates(Graph& graph, std::size_t threads, bool keepDeclared, StateIndex& index, bool planes)
{
    if (planes && (graph.metadata("grhsim.bitplane.order") || core::generationOption("bindings") != nullptr))
        return false;
    std::vector<std::string> order;
    int64_t planeCount = 0, planeFields = 0;
    std::vector<ValueId> dead;
    const auto& states = index.collectStates(graph, threads);
    struct Field {
        const State* state;
        int32_t width;
        uint64_t initial;
        int64_t lane;
        ValueId lhs, rhs;
    };
    using Key = std::tuple<uint32_t, uint32_t, OperationKind, uint32_t, uint32_t>;
    std::map<Key, std::vector<Field>> groups;
    for (const auto& state : states) {
        if (planes) order.push_back(graph.operationDisplayName(state.declaration));
        if (state.writers.size() != 1 || state.readers.empty() ||
            graph.opKind(state.writers.front()) != sim::op::registerWritePort ||
            graph.opKind(state.declaration) != grh::op::registerDecl ||
            protectedState(graph, state, keepDeclared)) continue;
        const auto type = grh::stateLogicalType(graph, state.declaration);
        if (type.kind != ValueType::Logic || type.domain != LogicDomain::TwoState ||
            !type.shape.empty() || type.width < 1 || type.width > 8 || type.isSigned) continue;
        const auto args = graph.opOperands(state.writers.front());
        if (args.size() != 3 || graph.valueLogicalType(args[2]) != type ||
            std::ranges::any_of(state.readers, [&](auto op) {
                return graph.opKind(op) != grh::op::registerReadPort ||
                       graph.valueLogicalType(graph.opResults(op).front()) != type;
            })) continue;
        const auto clock = graph.valueDef(args[0]);
        if (!clock || graph.opKind(clock) != sim::op::edgeDetect) continue;
        const auto init = grh::stateInitSpec(graph, state.declaration);
        if (init.size() != 1 || init.front().kind != grh::InitKind::Constant ||
            init.front().random || init.front().seed || init.front().start.value_or(0) != 0) continue;
        const auto bits = literalBits(init.front().value, type.width, false, type.domain);
        Field field{&state, static_cast<int32_t>(type.width), bits.as<uint64_t>().value(), -1, {}, {}};
        OperationKind kind{};
        if (planes) {
            if (type.width != 1 || init.front().count.value_or(1) != 1) continue;
            const auto root = graph.valueDef(args[2]);
            if (!root) continue;
            kind = graph.opKind(root);
            const auto operands = graph.opOperands(root);
            auto slice = [&](ValueId bit, ValueId& src) -> int64_t {
                const auto op = graph.valueDef(bit);
                if (!op || graph.opKind(op) != grh::op::sliceStatic || graph.opOperands(op).size() != 1 ||
                    graph.valueLogicalType(bit) != type) return -1;
                src = graph.opOperands(op).front();
                const auto word = graph.valueLogicalType(src);
                const auto lane = readAttribute<int64_t>(graph, op, "sliceStart").value_or(-1);
                if (word.kind != ValueType::Logic || word.domain != LogicDomain::TwoState ||
                    word.isSigned || !word.shape.empty() || word.width < 8 ||
                    lane < 0 || lane >= word.width ||
                    readAttribute<int64_t>(graph, op, "sliceEnd").value_or(-1) != lane) return -1;
                return lane;
            };
            if (kind == grh::op::sliceStatic) {
                field.lane = slice(args[2], field.lhs);
                if (field.lane < 0) continue;
            } else if (kind == grh::op::bitNot && operands.size() == 1) {
                field.lane = slice(operands[0], field.lhs);
                if (field.lane < 0) continue;
            } else {
                if ((kind != grh::op::bitAnd && kind != grh::op::bitOr && kind != grh::op::bitXor) ||
                    operands.size() != 2) continue;
                field.lane = slice(operands[0], field.lhs);
                if (field.lane < 0 || slice(operands[1], field.rhs) != field.lane ||
                    !graph.sameValueType(field.lhs, field.rhs)) continue;
                if (field.lhs.index > field.rhs.index) std::swap(field.lhs, field.rhs);
            }
        }
        groups[{args[0].index, args[1].index, kind, field.lhs.index, field.rhs.index}].push_back(field);
    }
    bool changed = false;
    for (auto& [key, fields] : groups) {
        if (planes) {
            // For binary expressions require a complete mapping. A mismatched pair
            // must not silently leave a partially transposed binary bank.
            if (fields.front().rhs && fields.size() != std::size_t(graph.valueWidth(fields.front().lhs)))
                continue;
            std::ranges::sort(fields, {}, &Field::lane);
            if (std::ranges::adjacent_find(fields, {}, &Field::lane) != fields.end()) continue;
        }
        for (std::size_t first = 0, end; first < fields.size(); first = end) {
            int32_t width = 0;
            uint64_t initial = 0;
            for (end = first; end < fields.size() && width + fields[end].width <= 64; ++end) {
                if (planes && fields[end].lane != fields[first].lane + width) break;
                initial |= fields[end].initial << width;
                width += fields[end].width;
            }
            if (end - first < (planes ? 8u : 4u)) continue;
            const auto& base = *fields[first].state;
            const auto name = scalarStateNames(graph, base.declaration, 1).front();
            const LogicalType type{ValueType::Logic, width, false, LogicDomain::TwoState, {}};
            const auto decl = graph.createOperation(grh::op::registerDecl, graph.internSymbol(name));
            grh::setStateLogicalType(graph, decl, type);
            grh::setStateInitSpec(graph, decl, {{grh::InitKind::Constant, std::to_string(width) + "'d" +
                                                                        std::to_string(initial)}});
            copyOperationMetadata(graph, decl, base.declaration);
            const auto read = createRead(graph, name, type, base.readers.front(),
                                         graph.opResults(base.readers.front()).front());
            const auto original = base.writers.front();
            const auto makeWord = [&](OperationKind kind, ValueId lhs = {}, ValueId rhs = {}) {
                const auto op = graph.createTemporaryOperation(kind);
                if (lhs) graph.addOperand(op, lhs);
                if (rhs) graph.addOperand(op, rhs);
                const auto result = graph.createTemporaryValue(type);
                graph.addResult(op, result);
                copyOperationMetadata(graph, op, original);
                return result;
            };
            ValueId data;
            if (planes) {
                // A plane must use the same contiguous range of both sources.
                const auto project = [&](ValueId src) {
                    if (!src || graph.valueWidth(src) == width) return src;
                    const auto slice = makeWord(grh::op::sliceStatic, src);
                    graph.setAttr(graph.valueDef(slice), "sliceStart", fields[first].lane);
                    graph.setAttr(graph.valueDef(slice), "sliceEnd", fields[end - 1].lane);
                    return slice;
                };
                const auto lhs = project(fields[first].lhs);
                const auto kind = std::get<2>(key);
                data = kind == grh::op::sliceStatic ? lhs : makeWord(kind, lhs, project(fields[first].rhs));
                std::vector<std::string> names;
                for (auto i = first; i < end; ++i) {
                    names.push_back(graph.operationDisplayName(fields[i].state->declaration));
                    dead.push_back(graph.opOperands(fields[i].state->writers.front())[2]);
                }
                ++planeCount;
                planeFields += width;
                graph.setAttr(decl, "grhsim.bitplane.names", std::move(names));
            } else {
                data = makeWord(grh::op::concat);
                for (auto i = end; i-- > first;)
                    graph.addOperand(graph.valueDef(data), graph.opOperands(fields[i].state->writers.front())[2]);
            }
            const auto writer = graph.createTemporaryOperation(sim::op::registerWritePort);
            graph.addOperand(writer, graph.opOperands(original)[0]);
            graph.addOperand(writer, graph.opOperands(original)[1]);
            graph.addOperand(writer, data);
            graph.setAttr(writer, "regSymbol", name);
            graph.setAttr(writer, "writerOrder", readAttribute<int64_t>(graph, original, "writerOrder").value());
            copyOperationMetadata(graph, writer, original);
            int64_t offset = 0;
            for (auto i = first; i < end; ++i) {
                const auto& state = *fields[i].state;
                for (auto port : state.readers) {
                    graph.eraseAttr(port, "regSymbol");
                    graph.setOpKind(port, grh::op::sliceStatic);
                    graph.addOperand(port, read);
                    graph.setAttr(port, "sliceStart", offset);
                    graph.setAttr(port, "sliceEnd", offset + fields[i].width - 1);
                }
                offset += fields[i].width;
                if (!graph.eraseOpUnchecked(state.writers.front()) || !graph.eraseOpUnchecked(state.declaration))
                    throw std::runtime_error("Cannot remove packed register");
            }
            changed = true;
        }
    }
    if (planes && changed) {
        graph.setMetadata("grhsim.bitplane.order", std::move(order));
        graph.setMetadata("grhsim.bitplane.count", planeCount);
        graph.setMetadata("grhsim.bitplane.fields", planeFields);
        reclaimStateOperands(graph, std::move(dead), keepDeclared);
        refreshReadAccesses(graph);
    }
    return changed;
}

bool splitStateArrays(Graph& graph, const StateOptions& options, StateStats& stats, std::size_t threads)
{
    StateIndex index;
    return splitStateArrays(graph, options, stats, threads, index);
}

bool splitStateArrays(Graph& graph, const StateOptions& options, StateStats& stats, std::size_t threads,
                      StateIndex& index)
{
    if (!options.splitArrays) return false;
    std::ofstream bindings;
    if (const auto* path = core::generationOption("bindings")) {
        bindings.exceptions(std::ios::badbit | std::ios::failbit);
        bindings.open(path, std::ios::app);
    }
    bool hasArrays = false;
    bool changed = removeDeadStateReadPorts(graph, options.keepDeclared, hasArrays,
                                            index.scan(graph, threads).operations);
    if (!hasArrays) return changed;
    const auto& states = index.collectStates(graph, threads);
    const auto external = externalPortValues(graph);
    std::vector<OperationId> replaced;
    std::vector<ValueId> pending;
    for (const auto& state : states) {
        if (graph.opKind(state.declaration) != grh::op::registerDecl ||
            !graph.opAttrRange(state.declaration).find("shape") || protectedState(graph, state, options.keepDeclared))
            continue;
        const auto type = grh::stateLogicalType(graph, state.declaration);
        if (type.kind != ValueType::Logic || type.shape.empty()) continue;
        const auto leaves = shapeElements(type.shape);
        const auto leafWidth = type.leafWidth();
        constexpr std::size_t maxSplitLeaves = 64;
        if (!leaves || *leaves == 0 || *leaves > maxSplitLeaves || leafWidth <= 0 || leafWidth > 4096 ||
            static_cast<uint64_t>(*leaves) * static_cast<uint64_t>(leafWidth) != static_cast<uint64_t>(type.width))
            continue;
        const auto init = scalarInitialValues(graph, state.declaration, type, *leaves, leafWidth);
        if (!init) continue;
        const bool single = *leaves == 1 && type.domain == LogicDomain::TwoState;
        MuxSet muxes;
        const auto names = scalarStateNames(graph, state.declaration, *leaves);
        bool valid = true;
        std::vector<ReadRewrite> reads;
        reads.reserve(state.readers.size());
        for (const auto reader : state.readers) {
            const auto results = graph.opResults(reader);
            if (results.size() != 1 || (!single && (external.contains(results.front()) ||
                graph.valueIsOutput(results.front()))) || graph.valueIsInout(results.front()) ||
                graph.valueIsInput(results.front()) ||
                (options.keepDeclared && (graph.isDeclaredSymbol(graph.operationSymbol(reader)) ||
                                          graph.isDeclaredSymbol(graph.valueSymbol(results.front()))))) {
                valid = false;
                break;
            }
            const auto kind = graph.opKind(reader);
            if (kind == grh::op::registerReadPort) {
                if (!std::ranges::equal(graph.valueShape(results.front()), type.shape) ||
                    (!single && !staticAggregateConsumers(graph, results.front(), options.keepDeclared, external, &state))) {
                    valid = false;
                    break;
                }
                ReadRewrite rewrite{reader, {}, std::vector<int64_t>(type.shape.begin(), type.shape.end()), false};
                rewrite.leaves.resize(*leaves);
                std::iota(rewrite.leaves.begin(), rewrite.leaves.end(), 0);
                reads.push_back(std::move(rewrite));
                continue;
            }
            if (kind != grh::op::registerReadArrayPort) {
                valid = false;
                break;
            }
            const auto indices = graph.opOperands(reader);
            if (indices.empty() || indices.size() > type.shape.size()) {
                valid = false;
                break;
            }
            std::vector<std::size_t> coordinates;
            coordinates.reserve(indices.size());
            bool outOfBounds = false;
            for (std::size_t axis = 0; axis < indices.size(); ++axis) {
                const auto index = type.domain == LogicDomain::TwoState
                    ? detail::boundedSimulationConstantIndex(graph, indices[axis])
                    : detail::boundedConstantIndex(graph, indices[axis]);
                if (!index) {
                    valid = false;
                    break;
                }
                if (*index >= static_cast<uint64_t>(type.shape[axis])) outOfBounds = true;
                coordinates.push_back(static_cast<std::size_t>(*index));
            }
            if (!valid) break;
            ReadRewrite rewrite{reader, {}, {}, outOfBounds};
            if (outOfBounds) {
                if (single) { valid = false; break; }
                reads.push_back(std::move(rewrite));
                continue;
            }
            std::size_t base = 0;
            for (std::size_t axis = 0; axis < coordinates.size(); ++axis) {
                std::size_t stride = 1;
                for (std::size_t tail = axis + 1; tail < type.shape.size(); ++tail)
                    stride *= static_cast<std::size_t>(type.shape[tail]);
                base += coordinates[axis] * stride;
            }
            std::size_t count = 1;
            for (std::size_t axis = indices.size(); axis < type.shape.size(); ++axis) {
                count *= static_cast<std::size_t>(type.shape[axis]);
                rewrite.resultShape.push_back(type.shape[axis]);
            }
            if (!single && !rewrite.resultShape.empty() && !staticAggregateConsumers(graph, results.front(), options.keepDeclared, external)) {
                valid = false;
                break;
            }
            rewrite.leaves.resize(count);
            std::iota(rewrite.leaves.begin(), rewrite.leaves.end(), base);
            const auto resultType = graph.valueLogicalType(results.front());
            if (resultType.width != static_cast<int64_t>(count) * leafWidth ||
                !std::ranges::equal(resultType.shape, rewrite.resultShape)) {
                valid = false;
                break;
            }
            reads.push_back(std::move(rewrite));
        }
        if (!valid) continue;

        std::vector<WriteRewrite> writes;
        writes.reserve(state.writers.size());
        for (const auto writer : state.writers) {
            const auto kind = graph.opKind(writer);
            const auto operands = graph.opOperands(writer);
            const bool masked = kind == sim::op::registerWriteMaskPort || kind == sim::op::registerWriteArrayMaskPort;
            const bool indexed = kind == sim::op::registerWriteArrayPort || kind == sim::op::registerWriteArrayMaskPort;
            if (kind != sim::op::registerWritePort && kind != sim::op::registerWriteMaskPort && !indexed) {
                valid = false;
                break;
            }
            const auto dataOperand = dialect::grhsim::writerDataOperandIndex(kind, operands.size());
            if (!dataOperand || operands.size() < 3 || (masked && operands.size() < 4)) {
                valid = false;
                break;
            }
            const auto maskOperand = masked ? std::optional<std::size_t>{operands.size() - 1} : std::nullopt;
            WriteRewrite rewrite{writer, {}, *dataOperand, maskOperand, false};
            std::size_t base = 0;
            std::size_t count = *leaves;
            if (indexed) {
                const auto indexCount = *dataOperand - 2;
                if (indexCount == 0 || indexCount > type.shape.size()) { valid = false; break; }
                bool outOfBounds = false;
                std::vector<std::size_t> coordinates;
                for (std::size_t axis = 0; axis < indexCount; ++axis) {
                    const auto index = type.domain == LogicDomain::TwoState
                        ? detail::boundedSimulationConstantIndex(graph, operands[2 + axis])
                        : detail::boundedConstantIndex(graph, operands[2 + axis]);
                    if (!index) { valid = false; break; }
                    if (*index >= static_cast<uint64_t>(type.shape[axis])) outOfBounds = true;
                    coordinates.push_back(static_cast<std::size_t>(*index));
                }
                if (!valid) break;
                if (outOfBounds) {
                    if (single) { valid = false; break; }
                    rewrite.drop = true;
                    writes.push_back(std::move(rewrite));
                    continue;
                }
                base = 0;
                for (std::size_t axis = 0; axis < coordinates.size(); ++axis) {
                    std::size_t stride = 1;
                    for (std::size_t tail = axis + 1; tail < type.shape.size(); ++tail)
                        stride *= static_cast<std::size_t>(type.shape[tail]);
                    base += coordinates[axis] * stride;
                }
                count = 1;
                for (std::size_t axis = indexCount; axis < type.shape.size(); ++axis)
                    count *= static_cast<std::size_t>(type.shape[axis]);
            }
            rewrite.leaves.resize(count);
            std::iota(rewrite.leaves.begin(), rewrite.leaves.end(), base);
            const auto expectedWidth = static_cast<int64_t>(count) * leafWidth;
            for (const auto operandIndex : {rewrite.dataOperand, rewrite.maskOperand.value_or(rewrite.dataOperand)}) {
                const auto value = operands[operandIndex];
                if (graph.valueWidth(value) != expectedWidth || graph.valueDomain(value) != type.domain ||
                    graph.valueType(value) != ValueType::Logic) { valid = false; break; }
                const bool scalarLeaf = count == 1 && graph.valueShape(value).empty() &&
                                        graph.valueWidth(value) == leafWidth;
                const auto shape = graph.valueShape(value);
                const auto expected = std::span(type.shape).subspan(*dataOperand - 2);
                if (single && shapeElements(shape) == 1) continue;
                if ((!shape.empty() && !std::ranges::equal(shape, expected)) ||
                    (!scalarLeaf && !copyableAggregateValue(graph, state.declaration, muxes, value, count,
                                                             leafWidth, type.domain, 0))) {
                    valid = false;
                    break;
                }
            }
            if (!valid) break;
            writes.push_back(std::move(rewrite));
        }
        if (!valid) continue;

        // All inputs and all consumers are validated before mutating the graph.
        if (bindings.is_open()) {
            for (const auto& name : names)
                bindings << "lane " << std::quoted(graph.operationDisplayName(state.declaration))
                         << ' ' << std::quoted(name) << " \"\"\n";
        }
        rewriteState(graph, state, type, *leaves, leafWidth, *init, names, reads, writes, pending);
        replaced.push_back(state.declaration);
        ++stats.splitArrays;
        stats.splitArrayLeaves += static_cast<int64_t>(*leaves);
        changed = true;
    }
    // Reclaim only after processing the complete reader census. Shared producers
    // can lose their last use in a different state. No old read may outlive its symbol.
    reclaimStateOperands(graph, std::move(pending), options.keepDeclared);
    for (const auto declaration : replaced)
        if (!graph.eraseOpUnchecked(declaration)) throw std::runtime_error("Cannot erase original array declaration");
    return changed;
}

bool optimizeStateDeclarations(Graph& graph, std::size_t threads, const StateOptions& options,
                               bool preserveRounds, StateStats& stats)
{
    StateIndex index;
    return optimizeStateDeclarations(graph, threads, options, preserveRounds, stats, index);
}

bool optimizeStateDeclarations(Graph& graph, std::size_t threads, const StateOptions& options,
                               bool preserveRounds, StateStats& stats, StateIndex& index)
{
    if (!options.invariant && !options.unread && !options.duplicate) return false;
    auto states = index.take(graph, threads);
    std::vector<ValueId> pending;
    std::vector<uint8_t> protectedStates;
    if (options.invariant) {
        protectedStates.resize(states.size());
        parallelFor(states.size(), threads, [&](std::size_t i) {
            protectedStates[i] = protectedState(graph, states[i], options.keepDeclared);
        });
        for (std::size_t i = 0; i < states.size(); ++i) {
            if (protectedStates[i]) continue;
            auto& writers = states[i].writers;
            const auto end = std::remove_if(writers.begin(), writers.end(), [&](OperationId writer) {
                const auto enable = graph.opKind(writer) == sim::op::latchWritePort ? 0 : 1;
                if (!constantZero(graph, graph.opOperands(writer)[enable])) return false;
                eraseWriter(graph, writer, pending);
                return true;
            });
            writers.erase(end, writers.end());
        }
    }
    ReadAliases aliases;
    if (options.duplicate) {
        for (const auto& state : states) {
            if (state.readers.size() < 2) continue;
            ValueId first;
            for (const auto op : state.readers) {
                if (graph.opKind(op) != grh::op::registerReadPort) continue;
                const auto result = graph.opResults(op).front();
                if (!graph.valueShape(result).empty()) continue;
                if (!first) first = result;
                else if (graph.sameValueType(first, result)) aliases.emplace(result, first);
            }
        }
    }
    std::vector<Candidate> candidates(states.size());
    parallelFor(states.size(), threads, [&](std::size_t i) {
        auto& state = states[i];
        const auto& view = std::as_const(graph);
        // Removing unnamed disabled writers cannot change the protection of
        // another state or its fixed-point readers.
        if (options.invariant ? protectedStates[i] : protectedState(view, state, options.keepDeclared)) return;
        const bool scalarRegister = view.opKind(state.declaration) == grh::op::registerDecl;
        auto& candidate = candidates[i];
        if (options.unread && removableUnread(view, state, preserveRounds)) {
            candidate.unread = true;
            return;
        }
        if ((!options.invariant && !options.duplicate) || !scalarRegister) return;
        candidate.type = grh::stateLogicalType(view, state.declaration);
        const auto& type = candidate.type;
        if (type.kind != ValueType::Logic || !type.shape.empty() || type.width > 4096) return;
        if (std::ranges::any_of(state.readers, [&](OperationId reader) {
                return view.opKind(reader) != grh::op::registerReadPort ||
                       !view.valueShape(view.opResults(reader).front()).empty();
            })) return;

        const auto init = grh::stateInitSpec(view, state.declaration);
        if (init.size() != 1 || init.front().kind != grh::InitKind::Constant) return;
        const auto initial = literalBits(init.front().value, type.width, type.isSigned, type.domain);
        candidate.invariant = options.invariant && std::ranges::all_of(state.writers, [&](OperationId writer) {
            return preservesInitialValue(view, writer, initial);
        });
        candidate.duplicate = !candidate.invariant && options.duplicate && !state.writers.empty();
        if (!candidate.invariant && !candidate.duplicate) return;
        const auto base = initial.hasUnknown() ? slang::LiteralBase::Binary : slang::LiteralBase::Hex;
        candidate.initial = initial.toString(base, true, initial.getBitWidth());
        if (!candidate.duplicate) return;

        if (state.writers.size() > 1)
            std::ranges::sort(state.writers, {}, [&](OperationId writer) {
                return readAttribute<int64_t>(view, writer, "writerOrder").value();
            });
        candidate.hash = transitionHash(view, state, candidate, aliases);
    });

    markUnreadPairs(graph, states, options, preserveRounds, candidates, stats);
    // Compare signatures against earlier retained declarations and commit in
    // graph order. The hash is only an index for the exact transition check.
    std::unordered_multimap<std::size_t, std::size_t> representatives;
    std::ofstream bindings;
    if (const auto* path = core::generationOption("bindings")) {
        bindings.exceptions(std::ios::badbit | std::ios::failbit);
        bindings.open(path, std::ios::app);
    }
    bool changed = !pending.empty();
    for (std::size_t i = 0; i < states.size(); ++i) {
        const auto& state = states[i];
        const auto& candidate = candidates[i];
        if (candidate.unread) {
            if (bindings.is_open() && discardedZero(graph, state))
                bindings << "constant " << std::quoted(graph.operationDisplayName(state.declaration))
                         << " \"1'b0\" \"\"\n";
            eraseState(graph, state, pending);
            ++stats.unread;
        } else if (candidate.invariant) {
            if (bindings.is_open())
                bindings << "constant " << std::quoted(graph.operationDisplayName(state.declaration))
                         << ' ' << std::quoted(candidate.initial) << " \"\"\n";
            for (const auto reader : state.readers) {
                graph.eraseAttr(reader, "regSymbol");
                graph.setOpKind(reader, grh::op::constant);
                graph.setAttr(reader, "constValue", candidate.initial);
            }
            eraseState(graph, state, pending);
            ++stats.invariant;
        } else if (candidate.duplicate) {
            const auto [begin, end] = representatives.equal_range(candidate.hash);
            const auto match = std::find_if(begin, end, [&](const auto& entry) {
                const auto other = entry.second;
                return candidate.type == candidates[other].type && candidate.initial == candidates[other].initial &&
                       sameTransition(graph, state, states[other], aliases);
            });
            if (match == end) {
                representatives.emplace(candidate.hash, i);
                continue;
            }
            const auto name = graph.operationDisplayName(states[match->second].declaration);
            if (bindings.is_open())
                bindings << "alias " << std::quoted(graph.operationDisplayName(state.declaration))
                         << ' ' << std::quoted(name) << " \"\"\n";
            for (const auto reader : state.readers) graph.setAttr(reader, "regSymbol", name);
            eraseState(graph, state, pending);
            ++stats.duplicate;
        } else continue;
        changed = true;
    }
    reclaimStateOperands(graph, std::move(pending), options.keepDeclared);
    return changed;
}
} // namespace wolvrix::lib::transform::simplify
