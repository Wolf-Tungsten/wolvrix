#include "transform/constant_analysis.hpp"

#include "constant_state.hpp"
#include "core/comb_array_update.hpp"
#include "core/op_descriptor.hpp"
#include "logic_eval.hpp"
#include "transform/grhsim/ops.hpp"
#include "grhsim/rewrite.hpp"
#include "transform/verify.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <queue>
#include <string>
#include <vector>

namespace wolvrix::lib::transform {
namespace {

using namespace grh;

void requireWholeGrh(Graph& graph)
{
    if (graph.metadata(grhsim::kStage))
        throw std::invalid_argument("constant-analysis requires an unpartitioned GRH graph before grh-to-grhsim");
    for (const auto op : graph.operations()) {
        if (grhsim::attribute<std::vector<std::string>>(graph, op, grhsim::kPartition))
            throw std::invalid_argument("constant-analysis requires an unpartitioned GRH graph");
    }
}

void verifyWhole(Graph& graph)
{
    if (const auto problem = graph.validateUseLists(); !problem.empty())
        throw std::invalid_argument(problem);
    if (const auto problem = grhsim::verifyGraph(graph); !problem.empty())
        throw std::invalid_argument(problem);
    for (const auto op : graph.operations())
        if (const auto problem = verifyOpDescriptor(graph, op); !problem.empty())
            throw std::invalid_argument(problem);
    if (const auto problems = graph.validateSemanticTree(); !problems.empty())
        throw std::invalid_argument(problems.front());
    if (const auto problems = graph.validateSemanticBindings(); !problems.empty())
        throw std::invalid_argument(problems.front());
}

bool isFoldable(OperationKind kind)
{
    switch (kind) {
    case OperationKind::kConstant:
    case OperationKind::kAdd: case OperationKind::kSub: case OperationKind::kMul:
    case OperationKind::kDiv: case OperationKind::kMod:
    case OperationKind::kEq: case OperationKind::kNe: case OperationKind::kCaseEq:
    case OperationKind::kCaseNe: case OperationKind::kWildcardEq: case OperationKind::kWildcardNe:
    case OperationKind::kLt: case OperationKind::kLe: case OperationKind::kGt: case OperationKind::kGe:
    case OperationKind::kAnd: case OperationKind::kOr: case OperationKind::kXor:
    case OperationKind::kXnor: case OperationKind::kNot:
    case OperationKind::kLogicAnd: case OperationKind::kLogicOr: case OperationKind::kLogicNot:
    case OperationKind::kReduceAnd: case OperationKind::kReduceOr: case OperationKind::kReduceXor:
    case OperationKind::kReduceNor: case OperationKind::kReduceNand: case OperationKind::kReduceXnor:
    case OperationKind::kShl: case OperationKind::kLShr: case OperationKind::kAShr:
    case OperationKind::kMux: case OperationKind::kAssign: case OperationKind::kConcat:
    case OperationKind::kArrayCreate: case OperationKind::kCombArrayUpdate: case OperationKind::kReplicate:
    case OperationKind::kSliceStatic: case OperationKind::kSliceDynamic: case OperationKind::kSliceArray:
        return true;
    default:
        return false;
    }
}

bool isPureSystemFunction(const Graph& graph, OperationId op)
{
    return graph.opKind(op) == OperationKind::kSystemFunction &&
        grhsim::systemFunctionEffect(graph, op) == "pure";
}

bool makeConstant(Graph& graph, OperationId op, slang::SVInt bits, bool twoState)
{
    const auto results = graph.opResults(op);
    if (results.size() != 1 || graph.valueType(results[0]) != ValueType::Logic) return false;
    const auto result = results[0];
    // This is still the same logical result. Its former inputs retain their
    // own owners and bindings until explicit DCE; they do not become owners
    // of the folded result. Removing operands also removes their source slots.
    bits.setSigned(graph.valueSigned(result));
    bits = bits.resize(graph.valueWidth(result));
    if (twoState || graph.valueDomain(result) == LogicDomain::TwoState) bits.flattenUnknowns();
    grhsim::detail::rewrite(graph, op, OperationKind::kConstant, {});
    graph.setAttr(op, "constValue", bits.toString(bits.hasUnknown() ? slang::LiteralBase::Binary :
        slang::LiteralBase::Hex, true, bits.getBitWidth()));
    return true;
}

std::vector<OperationId> topologicalOrder(const Graph& graph)
{
    const auto operations = graph.operations();
    uint32_t lastIndex = 0;
    for (const auto op : operations) lastIndex = std::max(lastIndex, op.index);
    std::vector<std::size_t> pendingInputs(static_cast<std::size_t>(lastIndex) + 1);
    std::vector<OperationId> order;
    order.reserve(operations.size());
    for (const auto op : operations) {
        auto& count = pendingInputs[op.index];
        // Count operand uses, not unique producers: valueUsers enumerates
        // exactly those uses, including repeated operands and distinct
        // results from the same producer, during the matching decrement.
        for (const auto arg : graph.opOperands(op))
            if (graph.valueDef(arg)) ++count;
        if (count == 0) order.push_back(op);
    }
    // The result also serves as the FIFO. A node reaches zero exactly once,
    // so no per-operation seen set or per-edge allocation is necessary.
    for (std::size_t cursor = 0; cursor < order.size(); ++cursor) {
        const auto op = order[cursor];
        for (const auto result : graph.opResults(op))
            for (const auto user : graph.valueUsers(result)) {
                auto& count = pendingInputs[user.operation.index];
                if (--count == 0) order.push_back(user.operation);
            }
    }
    if (order.size() != operations.size())
        throw std::invalid_argument("constant-analysis requires an acyclic expanded graph");
    return order;
}

// Facts describe exact bit intervals, including genuine X/Z bits in four-state
// mode. A missing interval means dynamic, never an invented X constant.
struct Region {
    int32_t offset;
    slang::SVInt bits;
    int32_t end() const { return offset + static_cast<int32_t>(bits.getBitWidth()); }
};
struct Fact {
    std::optional<slang::SVInt> whole;
    std::vector<Region> regions;
};
using Facts = std::vector<std::unique_ptr<Fact>>;

const Fact* fact(const Facts& facts, ValueId value)
{
    return value.index < facts.size() ? facts[value.index].get() : nullptr;
}

std::optional<slang::SVInt> project(const Fact* source, int32_t begin, int32_t width)
{
    if (!source || width <= 0 || begin < 0) return {};
    if (source->whole) {
        if (static_cast<uint64_t>(begin) + width > source->whole->getBitWidth()) return {};
        return source->whole->slice(begin + width - 1, begin);
    }
    std::vector<slang::SVInt> pieces;
    int32_t cursor = begin;
    for (const auto& region : source->regions) {
        if (region.end() <= cursor) continue;
        if (region.offset > cursor) return {};
        const auto end = std::min(begin + width, region.end());
        pieces.push_back(region.bits.slice(end - region.offset - 1, cursor - region.offset));
        cursor = end;
        if (cursor == begin + width) {
            std::reverse(pieces.begin(), pieces.end());
            return slang::SVInt::concat(pieces);
        }
    }
    return {};
}

void appendProjection(std::vector<Region>& result, const Fact* source, int32_t sourceBegin,
                      int32_t width, int32_t destination)
{
    if (!source || width <= 0) return;
    if (source->whole) {
        result.push_back({destination, source->whole->slice(sourceBegin + width - 1, sourceBegin)});
        return;
    }
    for (const auto& region : source->regions) {
        const auto begin = std::max(sourceBegin, region.offset);
        const auto end = std::min(sourceBegin + width, region.end());
        if (begin < end)
            result.push_back({destination + begin - sourceBegin,
                region.bits.slice(end - region.offset - 1, begin - region.offset)});
    }
}

Fact projected(const Fact* source, int32_t begin, int32_t width)
{
    Fact result;
    appendProjection(result.regions, source, begin, width, 0);
    return result;
}

void overwrite(Fact& target, int32_t begin, int32_t width, const Fact* source)
{
    std::vector<Region> kept;
    for (const auto& region : target.regions) {
        if (region.offset < begin) {
            const auto end = std::min(begin, region.end());
            if (region.offset < end)
                kept.push_back({region.offset, region.bits.slice(end - region.offset - 1, 0)});
        }
        if (region.end() > begin + width) {
            const auto start = std::max(region.offset, begin + width);
            kept.push_back({start, region.bits.slice(region.end() - region.offset - 1, start - region.offset)});
        }
    }
    appendProjection(kept, source, 0, width, begin);
    std::sort(kept.begin(), kept.end(), [](const auto& left, const auto& right) {
        return left.offset < right.offset;
    });
    target.regions = std::move(kept);
}

const slang::SVInt* whole(const Facts& facts, ValueId value)
{
    const auto* known = fact(facts, value);
    return known && known->whole ? &*known->whole : nullptr;
}

void finishFact(Fact& known, int32_t width)
{
    if (!known.whole) known.whole = project(&known, 0, width);
    if (known.whole) known.regions.clear();
}

std::optional<int32_t> arrayOffset(const Graph& graph, ValueId base,
                                  std::span<const ValueId> indices, const Facts& facts)
{
    const auto shape = graph.valueShape(base);
    if (indices.size() > shape.size()) return {};
    int64_t width = graph.valueWidth(base), offset = 0;
    for (std::size_t axis = 0; axis < indices.size(); ++axis) {
        const auto* bits = whole(facts, indices[axis]);
        if (!bits || bits->hasUnknown()) return {};
        const auto index = bits->as<uint64_t>();
        if (!index || *index >= static_cast<uint64_t>(shape[axis])) return {};
        width /= shape[axis];
        offset += static_cast<int64_t>(*index) * width;
    }
    return static_cast<int32_t>(offset);
}

Fact arrayUpdate(const Graph& graph, OperationId op, const Facts& facts)
{
    const CombArrayUpdateView updates(graph, op);
    const auto width = graph.valueWidth(updates.base());
    Fact result = projected(fact(facts, updates.base()), 0, width);
    const auto shape = graph.valueShape(updates.base());
    for (const auto update : updates) {
        const auto* enable = whole(facts, update.enable);
        if (enable && exactlyEqual(enable->reductionOr(), slang::logic_t(0))) continue;
        int32_t prefixOffset = 0, suffixWidth = width;
        bool allIndices = true, invalid = false;
        for (std::size_t axis = 0; axis < update.indices.size(); ++axis) {
            const auto* index = whole(facts, update.indices[axis]);
            const auto number = index && !index->hasUnknown() ? index->as<uint64_t>() : std::nullopt;
            if (number && *number >= static_cast<uint64_t>(shape[axis])) { invalid = true; break; }
            if (!number) { allIndices = false; break; }
            suffixWidth /= shape[axis];
            prefixOffset += static_cast<int32_t>(*number * suffixWidth);
        }
        if (invalid) continue;
        const bool active = enable && exactlyEqual(enable->reductionOr(), slang::logic_t(1));
        if (allIndices && active) {
            overwrite(result, prefixOffset, suffixWidth, fact(facts, update.data));
        } else if (allIndices) {
            // A possible write preserves an existing fact only when the
            // payload is exactly the same for the whole addressed suffix.
            const auto prior = project(&result, prefixOffset, suffixWidth);
            const auto payload = project(fact(facts, update.data), 0, suffixWidth);
            if (!prior || !payload || !exactlyEqual(*prior, *payload))
                overwrite(result, prefixOffset, suffixWidth, nullptr);
        } else {
            // The known index prefix bounds every possible write. Later
            // writes can establish new facts even after this invalidation.
            overwrite(result, prefixOffset, suffixWidth, nullptr);
        }
    }
    return result;
}

bool selectOperand(Graph& graph, OperationId op, std::size_t slot)
{
    const auto args = graph.opOperands(op);
    const auto count = args.size();
    const auto chosen = args[slot];
    if (graph.valueWidth(chosen) != graph.valueWidth(graph.opResults(op)[0]) ||
        graph.valueType(chosen) != ValueType::Logic ||
        graph.valueDomain(chosen) != graph.valueDomain(graph.opResults(op)[0])) return false;
    for (std::size_t index = count; index-- > 0;)
        if (index != slot) graph.eraseOperand(op, index);
    grhsim::detail::rewrite(graph, op, OperationKind::kAssign, std::array{chosen});
    return true;
}

std::optional<std::size_t> binaryIdentityOperand(const Graph& graph, OperationKind kind,
                                                 ValueId result, std::span<const ValueId> args,
                                                 const Facts& facts, bool twoState)
{
    if (kind != OperationKind::kAnd && kind != OperationKind::kOr && kind != OperationKind::kMux)
        return {};
    if (!twoState)
        for (const auto arg : args)
            if (graph.valueDomain(arg) != LogicDomain::TwoState) return {};

    if (kind == OperationKind::kMux) {
        if (args.size() != 3 || whole(facts, args[0]) || graph.valueWidth(result) != 1 ||
            graph.valueSigned(result) || !graph.valueShape(result).empty() ||
            !graph.sameValueType(result, args[0]) || !graph.sameValueType(result, args[1]) ||
            !graph.sameValueType(result, args[2])) return {};
        const auto* yes = whole(facts, args[1]);
        const auto* no = whole(facts, args[2]);
        if (yes && no && grhsim::detail::isOnes(*yes) && grhsim::detail::isZero(*no)) return 0;
        return {};
    }

    if (args.size() != 2) return {};
    const auto* left = whole(facts, args[0]);
    const auto* right = whole(facts, args[1]);
    if ((!left && !right) || (left && right) || !graph.sameValueType(result, args[0]) ||
        !graph.sameValueType(result, args[1])) return {};
    const auto& bits = left ? *left : *right;
    if (kind == OperationKind::kAnd ? grhsim::detail::isOnes(bits) : grhsim::detail::isZero(bits))
        return left ? 1 : 0;
    return {};
}

std::optional<slang::SVInt> partialScalar(const Graph& graph, OperationId op,
                                         const Facts& facts, bool twoState)
{
    const auto args = graph.opOperands(op);
    if (args.size() != 2) return {};
    const auto kind = graph.opKind(op);
    const auto width = graph.valueWidth(graph.opResults(op)[0]);
    const bool binary = twoState || (graph.valueDomain(args[0]) == LogicDomain::TwoState &&
                                     graph.valueDomain(args[1]) == LogicDomain::TwoState);
    for (std::size_t index = 0; index < 2; ++index) {
        const auto* bits = whole(facts, args[index]);
        if (!bits) continue;
        const bool zero = grhsim::detail::isZero(*bits);
        auto extended = *bits;
        const auto commonWidth = std::max(graph.valueWidth(args[0]), graph.valueWidth(args[1]));
        if (extended.getBitWidth() < static_cast<uint32_t>(commonWidth))
            extended = extended.extend(commonWidth, graph.valueSigned(args[0]) && graph.valueSigned(args[1]));
        if (width < commonWidth) extended = extended.trunc(width);
        const bool ones = !extended.hasUnknown() && exactlyEqual(extended.reductionAnd(), slang::logic_t(1));
        if ((kind == OperationKind::kAnd && zero) || (kind == OperationKind::kMul && zero && binary))
            return slang::SVInt(width, 0, false);
        if (kind == OperationKind::kOr && ones) return extended;
        if (kind == OperationKind::kLogicAnd && zero) return slang::SVInt(1, 0, false);
        if (kind == OperationKind::kLogicOr && exactlyEqual(bits->reductionOr(), slang::logic_t(1)))
            return slang::SVInt(1, 1, false);
    }
    // Unsigned x < 0 is a GSIM partial fact only under binary semantics.
    const auto* right = whole(facts, args[1]);
    if (binary && kind == OperationKind::kLt && !graph.valueSigned(args[0]) &&
        !graph.valueSigned(args[1]) && right && grhsim::detail::isZero(*right))
        return slang::SVInt(1, 0, false);
    if (binary && kind == OperationKind::kEq && !graph.valueSigned(args[0]) && !graph.valueSigned(args[1])) {
        for (std::size_t index = 0; index < 2; ++index)
            if (const auto* bits = whole(facts, args[index]); bits &&
                bits->getBitWidth() > static_cast<uint32_t>(graph.valueWidth(args[1 - index]))) {
                const auto high = bits->slice(bits->getBitWidth() - 1, graph.valueWidth(args[1 - index]));
                if (!high.hasUnknown() && exactlyEqual(high.reductionOr(), slang::logic_t(1)))
                    return slang::SVInt(1, 0, false);
            }
    }
    return {};
}

struct Counts { std::size_t folded = 0, selected = 0, state = 0; };

bool propagate(Graph& graph, OperationId op, bool twoState, Facts& facts, Counts& counts)
{
    auto kind = graph.opKind(op);
    const auto results = graph.opResults(op);
    if (results.size() != 1) return false;
    const auto result = results.front();
    if (graph.valueType(result) != ValueType::Logic) return false;
    const auto width = graph.valueWidth(result);
    if (width <= 0) return false;
    auto& previous = facts[result.index];
    Fact known;
    if (kind == OperationKind::kConstant) {
        if (previous) return false;
        known.whole = grhsim::detail::constantBits(graph, result);
        if (known.whole && twoState) known.whole->flattenUnknowns();
        if (known.whole) previous = std::make_unique<Fact>(std::move(known));
        return previous != nullptr;
    }
    const bool pureFunction = isPureSystemFunction(graph, op);
    if ((!isFoldable(kind) && !pureFunction) ||
        (operationEffect(graph, op) != OpEffect::Pure && !pureFunction)) return false;
    auto args = graph.opOperands(op);
    if (const auto slot = binaryIdentityOperand(graph, kind, result, args, facts, twoState);
        slot && selectOperand(graph, op, *slot)) {
        ++counts.selected;
        kind = OperationKind::kAssign;
        args = graph.opOperands(op);
    }
    if (kind == OperationKind::kMux && args.size() == 3) {
        const auto* selector = whole(facts, args[0]);
        std::optional<std::size_t> chosen;
        if (selector) {
            const auto truth = selector->reductionOr();
            if (!truth.isUnknown()) chosen = static_cast<bool>(truth) ? 1 : 2;
        }
        if (!chosen && args[1] == args[2]) chosen = 1;
        if (!chosen && !selector) {
            const auto* left = whole(facts, args[1]);
            const auto* right = whole(facts, args[2]);
            if (left && right && left->getBitWidth() == right->getBitWidth() && exactlyEqual(*left, *right))
                chosen = 1;
        }
        if (chosen) {
            if (const auto* selected = whole(facts, args[*chosen])) {
                known.whole = *selected;
                // Match conditional evaluation before result conversion:
                // first equalize arm widths with their common signedness,
                // then apply the result's own sign/width normalization.
                const auto armWidth = std::max(graph.valueWidth(args[1]), graph.valueWidth(args[2]));
                if (known.whole->getBitWidth() < static_cast<uint32_t>(armWidth))
                    *known.whole = known.whole->extend(armWidth,
                        graph.valueSigned(args[1]) && graph.valueSigned(args[2]));
                known.whole->setSigned(graph.valueSigned(result));
                *known.whole = known.whole->resize(width);
            } else if (selectOperand(graph, op, *chosen)) {
                ++counts.selected;
                kind = OperationKind::kAssign;
                args = graph.opOperands(op);
            }
        }
    }
    std::vector<slang::SVInt> operands;
    bool allConstant = true;
    operands.reserve(args.size());
    for (const auto arg : args) {
        if (const auto* bits = whole(facts, arg)) operands.push_back(*bits);
        else { allConstant = false; break; }
    }
    const bool validArrayRead = kind != OperationKind::kSliceArray ||
        (args.size() > 1 && arrayOffset(graph, args[0], args.subspan(1), facts).has_value());
    if (!known.whole && allConstant && validArrayRead && !((kind == OperationKind::kDiv || kind == OperationKind::kMod) &&
            operands.size() == 2 && grhsim::detail::isZero(operands[1]))) {
        if (kind == OperationKind::kCombArrayUpdate)
            known.whole = evaluateCombArrayUpdate(graph, op, operands);
        else known.whole = detail::evaluateLogicOperation(graph, op, operands, kind);
    }
    if (!known.whole) known.whole = partialScalar(graph, op, facts, twoState);
    if (!known.whole) {
        if (kind == OperationKind::kCombArrayUpdate) known = arrayUpdate(graph, op, facts);
        else if (kind == OperationKind::kAssign && args.size() == 1 && graph.valueWidth(args[0]) == width)
            known = projected(fact(facts, args[0]), 0, width);
        else if (kind == OperationKind::kSliceArray && args.size() > 1) {
            if (const auto offset = arrayOffset(graph, args[0], args.subspan(1), facts))
                known = projected(fact(facts, args[0]), *offset, width);
        } else if (kind == OperationKind::kSliceStatic && args.size() == 1) {
            const auto begin = grhsim::attribute<int64_t>(graph, op, "sliceStart");
            if (begin && *begin >= 0 && *begin + width <= graph.valueWidth(args[0]))
                known = projected(fact(facts, args[0]), static_cast<int32_t>(*begin), width);
        } else if (kind == OperationKind::kArrayCreate || kind == OperationKind::kConcat) {
            int32_t offset = 0;
            for (std::size_t index = 0; index < args.size(); ++index) {
                const auto arg = args[kind == OperationKind::kArrayCreate ? index : args.size() - index - 1];
                appendProjection(known.regions, fact(facts, arg), 0, graph.valueWidth(arg), offset);
                offset += graph.valueWidth(arg);
            }
        }
    }
    if (twoState || graph.valueDomain(result) == LogicDomain::TwoState)
        for (auto& region : known.regions) region.bits.flattenUnknowns();
    finishFact(known, width);
    if (known.whole) {
        known.whole->setSigned(graph.valueSigned(result));
        *known.whole = known.whole->resize(width);
        if (twoState || graph.valueDomain(result) == LogicDomain::TwoState) known.whole->flattenUnknowns();
        if (makeConstant(graph, op, *known.whole, twoState)) ++counts.folded;
    }
    const bool hadFact = previous != nullptr;
    if (known.whole || !known.regions.empty()) previous = std::make_unique<Fact>(std::move(known));
    else previous.reset();
    return hadFact || previous != nullptr;
}

Counts analyze(Graph& graph, bool twoState)
{
    Counts counts;
    const auto order = topologicalOrder(graph);
    uint32_t lastValue = 0;
    for (const auto value : graph.values()) lastValue = std::max(lastValue, value.index);
    Facts facts(static_cast<std::size_t>(lastValue) + 1);
    for (const auto op : order) propagate(graph, op, twoState, facts, counts);

    std::vector<std::size_t> rank;
    std::vector<bool> pending;
    std::priority_queue<std::size_t, std::vector<std::size_t>, std::greater<>> work;
    const auto enqueueUsers = [&](ValueId value) {
        for (const auto user : graph.valueUsers(value)) {
            const auto index = rank[user.operation.index];
            if (pending[index]) continue;
            pending[index] = true;
            work.push(index);
        }
    };
    while (true) {
        const auto states = detail::findConstantStateReads(graph, twoState);
        std::size_t changed = 0;
        for (const auto& state : states) {
            if (graph.opKind(state.operation) == OperationKind::kConstant) continue;
            if (!makeConstant(graph, state.operation, state.bits, twoState)) continue;
            const auto result = graph.opResults(state.operation).front();
            facts[result.index].reset();
            propagate(graph, state.operation, twoState, facts, counts);
            if (rank.empty()) {
                uint32_t lastOperation = 0;
                for (const auto op : order) lastOperation = std::max(lastOperation, op.index);
                rank.resize(static_cast<std::size_t>(lastOperation) + 1);
                for (std::size_t i = 0; i < order.size(); ++i) rank[order[i].index] = i;
                pending.resize(order.size());
            }
            enqueueUsers(result);
            ++changed;
            ++counts.state;
        }
        if (!changed) break;
        // Rewrites only remove operands, so the original topological order
        // still puts every affected producer before all of its consumers.
        while (!work.empty()) {
            const auto index = work.top();
            work.pop();
            pending[index] = false;
            const auto op = order[index];
            if (propagate(graph, op, twoState, facts, counts))
                enqueueUsers(graph.opResults(op).front());
        }
    }
    return counts;
}

} // namespace

ConstantAnalysisPass::ConstantAnalysisPass(ConstantAnalysisOptions options)
    : Pass("constant-analysis", "constant-analysis", "GSIM-compatible constant propagation on ordinary GRH"),
      options_(std::move(options))
{}

bool ConstantAnalysisPass::supportsDialect(std::string_view dialect) const noexcept
{
    return dialect == "grh";
}

PassResult ConstantAnalysisPass::run()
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
        const auto counts = analyze(graph, options_.twoState);
        result.changed = counts.folded != 0 || counts.selected != 0 || counts.state != 0;
        verifyWhole(graph);
        const auto summary = "folded=" + std::to_string(counts.folded) +
            " selected=" + std::to_string(counts.selected) + " state=" + std::to_string(counts.state) +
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
