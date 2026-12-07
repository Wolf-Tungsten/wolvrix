#include "transform/grhsim-simplify/simplify.hpp"

#include "core/attributes.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "slang/numeric/SVInt.h"

#include <stdexcept>
#include <unordered_map>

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

bool protectedState(const Graph& graph, const State& state)
{
    const auto named = [&](OperationId operation) {
        return graph.isDeclaredSymbol(graph.operationSymbol(operation));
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

std::size_t transitionHash(const Graph& graph, const State& state, const Candidate& candidate)
{
    auto hash = std::hash<std::string>{}(candidate.initial);
    hash = mixHash(hash, candidate.type.isSigned);
    hash = mixHash(hash, static_cast<std::size_t>(candidate.type.domain));
    for (const auto writer : state.writers) {
        hash = mixHash(hash, static_cast<std::size_t>(graph.opKind(writer)));
        for (const auto operand : graph.opOperands(writer)) hash = mixHash(hash, operand.index);
    }
    return hash;
}

bool sameTransition(const Graph& graph, const State& first, const State& second)
{
    return std::ranges::equal(first.writers, second.writers, [&](OperationId left, OperationId right) {
        return graph.opKind(left) == graph.opKind(right) &&
               std::ranges::equal(graph.opOperands(left), graph.opOperands(right));
    });
}

void eraseState(Graph& graph, const State& state)
{
    for (const auto writer : state.writers)
        if (!graph.eraseOpUnchecked(writer)) throw std::runtime_error("Cannot erase redundant state writer");
    if (!graph.eraseOpUnchecked(state.declaration)) throw std::runtime_error("Cannot erase redundant state");
}
} // namespace

bool optimizeStateDeclarations(Graph& graph, std::size_t threads, const StateOptions& options,
                               bool preserveRounds, StateStats& stats)
{
    if (!options.invariant && !options.unread && !options.duplicate) return false;
    auto states = collectStates(graph, threads);
    std::vector<Candidate> candidates(states.size());
    parallelFor(states.size(), threads, [&](std::size_t i) {
        auto& state = states[i];
        const auto& view = std::as_const(graph);
        if (protectedState(view, state)) return;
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
        candidate.hash = transitionHash(view, state, candidate);
    });

    // Compare signatures against earlier retained declarations and commit in
    // graph order. The hash is only an index for the exact transition check.
    std::unordered_multimap<std::size_t, std::size_t> representatives;
    bool changed = false;
    for (std::size_t i = 0; i < states.size(); ++i) {
        const auto& state = states[i];
        const auto& candidate = candidates[i];
        if (candidate.unread) {
            eraseState(graph, state);
            ++stats.unread;
        } else if (candidate.invariant) {
            for (const auto reader : state.readers) {
                graph.eraseAttr(reader, "regSymbol");
                graph.setOpKind(reader, grh::op::constant);
                graph.setAttr(reader, "constValue", candidate.initial);
            }
            eraseState(graph, state);
            ++stats.invariant;
        } else if (candidate.duplicate) {
            const auto [begin, end] = representatives.equal_range(candidate.hash);
            const auto match = std::find_if(begin, end, [&](const auto& entry) {
                const auto other = entry.second;
                return candidate.type == candidates[other].type && candidate.initial == candidates[other].initial &&
                       sameTransition(graph, state, states[other]);
            });
            if (match == end) {
                representatives.emplace(candidate.hash, i);
                continue;
            }
            const auto name = graph.operationDisplayName(states[match->second].declaration);
            for (const auto reader : state.readers) graph.setAttr(reader, "regSymbol", name);
            eraseState(graph, state);
            ++stats.duplicate;
        } else continue;
        changed = true;
    }
    return changed;
}
} // namespace wolvrix::lib::transform::simplify
