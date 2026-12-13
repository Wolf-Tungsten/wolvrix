#include "transform/grhsim-simplify/simplify.hpp"

#include "../constant_index.hpp"
#include "core/attributes.hpp"
#include "core/detail/firrtl_provenance.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "slang/numeric/SVInt.h"

#include <limits>
#include <map>
#include <numeric>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

namespace wolvrix::lib::transform::simplify {
namespace {
using namespace core;
namespace grh = dialect::grh;
namespace sim = dialect::grhsim;

struct State {
    OperationId declaration;
    std::vector<OperationId> readers;
    std::vector<OperationId> writers;
};

struct Reference {
    OperationId operation;
    OperationId target;
    bool read;
};

std::vector<State> collectStates(const Graph& graph, std::size_t threads)
{
    std::vector<State> states;
    std::vector<Reference> references;
    for (const auto operation : graph.operations()) {
        const auto kind = graph.opKind(operation);
        if (kind == grh::op::registerDecl || kind == grh::op::latch)
            states.push_back({operation, {}, {}});
        else if (sim::isWriter(kind))
            references.push_back({operation, {}, false});
        else if (grh::isRegisterReadPortKind(kind) || kind == grh::op::latchReadPort)
            references.push_back({operation, {}, true});
    }
    std::unordered_map<OperationId, std::size_t, OperationIdHash> indices;
    indices.reserve(states.size());
    for (std::size_t i = 0; i < states.size(); ++i)
        indices.emplace(states[i].declaration, i);

    parallelFor(references.size(), threads, [&](std::size_t i) {
        auto& reference = references[i];
        const auto kind = graph.opKind(reference.operation);
        const bool latch = kind == grh::op::latchReadPort || kind == sim::op::latchWritePort;
        const auto attribute = graph.opAttrRange(reference.operation).find(latch ? "latchSymbol" : "regSymbol");
        if (attribute) reference.target = graph.findOperation(attribute->value().asString());
    });
    for (const auto& reference : references) {
        const auto entry = indices.find(reference.target);
        if (entry == indices.end())
            throw std::runtime_error("State port has no declaration: " + graph.operationDisplayName(reference.operation));
        auto& state = states[entry->second];
        (reference.read ? state.readers : state.writers).push_back(reference.operation);
    }
    return states;
}

bool protectedState(const Graph& graph, const State& state, bool keepDeclared)
{
    const auto named = [&](OperationId operation) {
        return keepDeclared && graph.isDeclaredSymbol(graph.operationSymbol(operation));
    };
    if (named(state.declaration) || std::ranges::any_of(state.writers, named)) return true;
    return std::ranges::any_of(state.readers, [&](OperationId reader) {
        const auto result = graph.opResults(reader).front();
        return named(reader) || std::ranges::any_of(graph.valueUsers(result), [&](const ValueUser& user) {
            return graph.opKind(user.operation) == fixedPoint;
        });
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

struct Candidate {
    bool unread = false;
    bool invariant = false;
    bool duplicate = false;
    std::string initial;
    LogicalType type;
    std::size_t hash = 0;
};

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

void eraseState(Graph& graph, const State& state, std::vector<ValueId>& pending)
{
    for (const auto writer : state.writers) {
        const auto operands = graph.opOperands(writer);
        pending.insert(pending.end(), operands.begin(), operands.end());
        if (!graph.eraseOpUnchecked(writer)) throw std::runtime_error("Cannot erase redundant state writer");
    }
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

bool copyableAggregateValue(const Graph& graph, ValueId value, std::size_t leaves,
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
    if (kind == grh::op::constant) return shape.empty() && constantBits(graph, value).has_value();
    if (kind == grh::op::assign && operands.size() == 1) {
        const auto source = operands.front();
        if (graph.valueShape(source).empty()) {
            const auto sourceDef = graph.valueDef(source);
            if (sourceDef && (graph.opKind(sourceDef) == grh::op::combArrayUpdate ||
                              graph.opKind(sourceDef) == grh::op::sliceArray))
                return false;
            return copyableAggregateValue(graph, source, leaves, leafWidth, domain, depth + 1, true);
        }
        return copyableAggregateValue(graph, source, leaves, leafWidth, domain, depth + 1);
    }
    if (kind == grh::op::arrayCreate && !shape.empty()) {
        if (operands.size() != static_cast<std::size_t>(shape.front())) return false;
        const auto childShape = shape.subspan(1);
        const auto childLeaves = shapeElements(childShape);
        if (!childLeaves || operands.empty()) return false;
        return std::ranges::all_of(operands, [&](ValueId child) {
            return std::ranges::equal(graph.valueShape(child), childShape) &&
                   copyableAggregateValue(graph, child, *childLeaves, leafWidth, domain, depth + 1);
        });
    }
    if (kind == grh::op::mux && operands.size() == 3) {
        return graph.valueShape(operands[0]).empty() &&
               copyableAggregateValue(graph, operands[1], leaves, leafWidth, domain, depth + 1) &&
               copyableAggregateValue(graph, operands[2], leaves, leafWidth, domain, depth + 1);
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

class StaticAggregate {
public:
    StaticAggregate(Graph& graph, int32_t leafWidth, LogicDomain domain, OperationId origin)
        : graph_(graph), leafWidth_(leafWidth), domain_(domain), origin_(origin)
    {
    }

    bool accepts(ValueId value, std::size_t leaves) const
    {
        return copyableAggregateValue(graph_, value, leaves, leafWidth_, domain_, 0);
    }

    void setOrigin(OperationId origin) { origin_ = origin; }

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
        const auto full = constantBits(graph_, source);
        if (!full) throw std::logic_error("Static aggregate constant became nonconstant");
        const auto bits = full->slice(static_cast<int32_t>((leaf + 1) * leafWidth_ - 1),
                                      static_cast<int32_t>(leaf * leafWidth_));
        const auto literal = bits.toString(slang::LiteralBase::Hex, true, leafWidth_);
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
    OperationId origin_;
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

bool staticAggregateConsumers(const Graph& graph, ValueId root, bool keepDeclared)
{
    std::unordered_set<ValueId, ValueIdHash> visited;
    std::vector<ValueId> pending{root};
    while (!pending.empty()) {
        const auto value = pending.back();
        pending.pop_back();
        if (!visited.insert(value).second) continue;
        const bool aggregate = !graph.valueShape(value).empty();
        if (aggregate && (graph.valueIsOutput(value) || graph.valueIsInout(value) || graph.valueIsInput(value) ||
                          (keepDeclared && graph.isDeclaredSymbol(graph.valueSymbol(value)))))
            return false;
        if (!aggregate) continue;
        for (const auto& use : graph.valueUsers(value)) {
            const auto kind = graph.opKind(use.operation);
            const auto operands = graph.opOperands(use.operation);
            if (kind == grh::op::assign && operands.size() == 1 && operands.front() == value) {
                pending.push_back(graph.opResults(use.operation).front());
                continue;
            }
            if (kind == grh::op::sliceArray && !operands.empty() && operands.front() == value) {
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

bool removeDeadStateReadPorts(Graph& graph, bool keepDeclared)
{
    std::vector<ValueId> dead;
    for (const auto operation : graph.operations()) {
        const auto kind = graph.opKind(operation);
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

bool rewriteState(Graph& graph, const State& state, const LogicalType& type, std::size_t leaves,
                  int32_t leafWidth, const std::vector<std::string>& initial,
                  const std::vector<std::string>& names,
                  const std::vector<ReadRewrite>& readPlans,
                  const std::vector<WriteRewrite>& writePlans)
{
    const LogicalType scalarType{ValueType::Logic, leafWidth, type.isSigned, type.domain, {}};
    std::vector<OperationId> declarations;
    declarations.reserve(leaves);
    for (std::size_t leaf = 0; leaf < leaves; ++leaf) {
        const auto declaration = graph.createOperation(grh::op::registerDecl, graph.internSymbol(names[leaf]));
        copyOperationMetadata(graph, declaration, state.declaration);
        grh::setStateLogicalType(graph, declaration, scalarType);
        grh::setStateInitSpec(graph, declaration, {{grh::InitKind::Constant, initial[leaf]}});
        declarations.push_back(declaration);
    }

    StaticAggregate extract(graph, leafWidth, type.domain, {});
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
        } else {
            std::vector<ValueId> values;
            values.reserve(plan.leaves.size());
            for (const auto leaf : plan.leaves)
                values.push_back(createRead(graph, names[leaf], scalarType, operation, result));
            clearReadAttributes(graph, operation);
            assembleArray(graph, values, plan.resultShape, operation, result);
        }
    }

    for (const auto& plan : writePlans) {
        const auto original = plan.operation;
        extract.setOrigin(original);
        const auto operands = graph.opOperands(original);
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
            const auto dataLeaf = extract.extract(data, n);
            const auto maskLeaf = !masked ? ValueId{} : extract.extract(mask, n);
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
    if (!graph.eraseOpUnchecked(state.declaration)) throw std::runtime_error("Cannot erase original array declaration");
    return true;
}
} // namespace

bool splitStateArrays(Graph& graph, const StateOptions& options, StateStats& stats)
{
    if (!options.splitArrays) return false;
    bool changed = removeDeadStateReadPorts(graph, options.keepDeclared);
    const auto states = collectStates(graph, 1);
    const auto external = externalPortValues(graph);
    for (const auto& state : states) {
        if (graph.opKind(state.declaration) != grh::op::registerDecl || protectedState(graph, state, options.keepDeclared)) continue;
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
        StaticAggregate aggregateProbe(graph, leafWidth, type.domain, {});
        const auto names = scalarStateNames(graph, state.declaration, *leaves);
        bool valid = true;
        std::vector<ReadRewrite> reads;
        reads.reserve(state.readers.size());
        for (const auto reader : state.readers) {
            const auto results = graph.opResults(reader);
            if (results.size() != 1 || external.contains(results.front()) ||
                graph.valueIsOutput(results.front()) || graph.valueIsInout(results.front()) ||
                graph.valueIsInput(results.front()) ||
                (options.keepDeclared && (graph.isDeclaredSymbol(graph.operationSymbol(reader)) ||
                                          graph.isDeclaredSymbol(graph.valueSymbol(results.front()))))) {
                valid = false;
                break;
            }
            const auto kind = graph.opKind(reader);
            if (kind == grh::op::registerReadPort) {
                if (!std::ranges::equal(graph.valueShape(results.front()), type.shape) ||
                    !staticAggregateConsumers(graph, results.front(), options.keepDeclared)) {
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
            if (!rewrite.resultShape.empty() && !staticAggregateConsumers(graph, results.front(), options.keepDeclared)) {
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
                if (!scalarLeaf && !aggregateProbe.accepts(value, count)) {
                    valid = false;
                    break;
                }
            }
            if (!valid) break;
            writes.push_back(std::move(rewrite));
        }
        if (!valid) continue;

        // All inputs and all consumers are validated before mutating the graph.
        rewriteState(graph, state, type, *leaves, leafWidth, *init, names, reads, writes);
        ++stats.splitArrays;
        stats.splitArrayLeaves += static_cast<int64_t>(*leaves);
        changed = true;
    }
    return changed;
}

bool optimizeStateDeclarations(Graph& graph, std::size_t threads, const StateOptions& options,
                               bool preserveRounds, StateStats& stats)
{
    if (!options.invariant && !options.unread && !options.duplicate) return false;
    auto states = collectStates(graph, threads);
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
        if (protectedState(view, state, options.keepDeclared)) return;
        const bool scalarRegister = view.opKind(state.declaration) == grh::op::registerDecl;
        auto& candidate = candidates[i];
        if (options.unread && state.readers.empty() && (!preserveRounds || state.writers.empty())) {
            const auto init = grh::explicitStateInitSpec(view, state.declaration);
            candidate.unread = std::ranges::none_of(init, [](const grh::InitStep& step) {
                return step.random || step.kind == grh::InitKind::Random || step.kind == grh::InitKind::Readmem;
            });
            if (candidate.unread) return;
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

    // Compare signatures against earlier retained declarations and commit in
    // graph order. The hash is only an index for the exact transition check.
    std::unordered_multimap<std::size_t, std::size_t> representatives;
    std::vector<ValueId> pending;
    bool changed = false;
    for (std::size_t i = 0; i < states.size(); ++i) {
        const auto& state = states[i];
        const auto& candidate = candidates[i];
        if (candidate.unread) {
            eraseState(graph, state, pending);
            ++stats.unread;
        } else if (candidate.invariant) {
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
