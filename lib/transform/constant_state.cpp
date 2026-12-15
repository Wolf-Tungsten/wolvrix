#include "constant_state.hpp"
#include "dialect/grh/ops.hpp"

#include "dialect/grh/comb_array_update.hpp"
#include "core/op_definition.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/system_function.hpp"
#include "logic_eval.hpp"

#include <algorithm>
#include <limits>
#include <optional>
#include <stdexcept>
#include <unordered_map>
#include <vector>

namespace wolvrix::lib::transform::detail {
namespace {
using namespace core;
using slang::SVInt;
using Bits = std::optional<SVInt>;

bool isRead(OperationKind kind)
{
    return kind == ::wolvrix::lib::dialect::grh::op::registerReadPort || kind == ::wolvrix::lib::dialect::grh::op::registerReadArrayPort ||
        kind == ::wolvrix::lib::dialect::grh::op::latchReadPort;
}

bool isWriter(OperationKind kind)
{
    return ::wolvrix::lib::dialect::grh::isRegisterWritePortKind(kind) || kind == ::wolvrix::lib::dialect::grh::op::latchWritePort;
}

SVInt normalize(SVInt bits, int32_t width, bool sign, bool twoState)
{
    bits.setSigned(sign);
    bits = bits.resize(width);
    bits.setSigned(sign);
    if (twoState) bits.flattenUnknowns();
    return bits;
}

SVInt literal(const std::string& text, int32_t width, bool sign, bool twoState)
{
    SVInt bits;
    if (text == "x" || text == "'x") bits = SVInt::createFillX(width, sign);
    else if (text == "z" || text == "'z") bits = SVInt::createFillZ(width, sign);
    else if (text == "'1") bits = ~SVInt(width, 0, sign);
    else if (text == "'0") bits = SVInt(width, 0, sign);
    else bits = SVInt::fromString(text);
    return normalize(std::move(bits), width, sign, twoState);
}

struct State {
    OperationId declaration;
    LogicalType type;
    Bits invariant;
    std::vector<OperationId> reads, writers;
    bool candidate = false;
};

bool hasKnownBits(const SVInt& bits)
{
    return !bits.hasUnknown() || bits.countXs() + bits.countZs() < bits.getBitWidth();
}

void updatePartialInvariant(SVInt& invariant, uint32_t offset, const SVInt& region)
{
    // Both values have unknown bits. SVInt stores the value and unknown
    // words in consecutive planes. This merge only loses known bits, so
    // set()'s scan for an empty unknown plane cannot change the storage.
    auto* values = const_cast<uint64_t*>(invariant.getRawPtr());
    auto* unknowns = values + invariant.getNumWords() / 2;
    const auto* regionValues = region.getRawPtr();
    const auto* regionUnknowns = regionValues + region.getNumWords() / 2;
    uint32_t remaining = region.getBitWidth();
    for (uint32_t word = 0; remaining; ++word) {
        const uint32_t width = std::min(remaining, 64u);
        const uint32_t shift = offset % 64;
        const uint32_t index = offset / 64;
        const uint64_t mask = UINT64_MAX >> (64 - width);
        values[index] = (values[index] & ~(mask << shift)) | (regionValues[word] << shift);
        unknowns[index] = (unknowns[index] & ~(mask << shift)) | (regionUnknowns[word] << shift);
        if (width > 64 - shift) {
            const auto carry = 64 - shift;
            values[index + 1] = (values[index + 1] & ~(mask >> carry)) | (regionValues[word] >> carry);
            unknowns[index + 1] = (unknowns[index + 1] & ~(mask >> carry)) | (regionUnknowns[word] >> carry);
        }
        remaining -= width;
        offset += width;
    }
}

Bits initialBits(const Graph& graph, OperationId declaration, const LogicalType& type, bool twoState)
{
    // The proof tracks the entire state in one SVInt, including every array row.
    if (type.kind != ValueType::Logic || type.width > SVInt::MAX_BITS) return {};
    // Start unknown, rather than inventing zero for an uncovered InitSpec row.
    // Even in two-state mode every row must have a supported initializer.
    SVInt bits = SVInt::createFillX(type.width, type.isSigned);
    const int64_t rows = type.width / type.leafWidth();
    std::vector<std::pair<int64_t, int64_t>> covered;
    auto init = ::wolvrix::lib::dialect::grh::explicitStateInitSpec(graph, declaration);
    if (init.empty()) init = ::wolvrix::lib::dialect::grh::stateInitSpec(graph, declaration);
    for (const auto& step : init) {
        if (step.kind == ::wolvrix::lib::dialect::grh::InitKind::Random || step.kind == ::wolvrix::lib::dialect::grh::InitKind::Readmem || step.random) return {};
        if (step.kind == ::wolvrix::lib::dialect::grh::InitKind::Constant) {
            bits = literal(step.value, type.width, type.isSigned, twoState);
            covered.emplace_back(0, rows);
        } else if (step.kind == ::wolvrix::lib::dialect::grh::InitKind::Fill) {
            const auto begin = step.start.value_or(0), count = step.count.value_or(rows - begin);
            if (!count) continue;
            const auto cell = literal(step.value, type.leafWidth(), type.isSigned, twoState);
            // Assemble slices: SVInt::set can discard existing known bytes
            // when a replacement introduces unknown bits.
            const int64_t low = begin * type.leafWidth(), high = (begin + count) * type.leafWidth();
            std::vector<SVInt> pieces;
            if (high < type.width) pieces.push_back(bits.slice(type.width - 1, high));
            pieces.push_back(cell.replicate(SVInt(static_cast<uint64_t>(count))));
            if (low) pieces.push_back(bits.slice(low - 1, 0));
            bits = SVInt::concat(pieces);
            covered.emplace_back(begin, begin + count);
        } else return {};
    }
    std::sort(covered.begin(), covered.end());
    int64_t end = 0;
    for (const auto [first, last] : covered) {
        if (first > end) return {};
        end = std::max(end, last);
    }
    if (end != rows) return {};
    bits = normalize(std::move(bits), type.width, type.isSigned, twoState);
    // Four-state initial X/Z is not a known constant-state proof. Explicit
    // two-state execution has already applied its bitwise X/Z -> 0 policy.
    if (bits.hasUnknown()) return {};
    return bits;
}

class Proof {
public:
    Proof(const Graph& graph, bool twoState) : graph_(graph), twoState_(twoState)
    {
        for (const auto op : graph_.operations()) {
            const auto kind = graph_.opKind(op);
            if (kind != ::wolvrix::lib::dialect::grh::op::registerDecl && kind != ::wolvrix::lib::dialect::grh::op::latch) continue;
            State state{op, ::wolvrix::lib::dialect::grh::stateLogicalType(graph_, op), {}, {}, {}, false};
            state.invariant = initialBits(graph_, op, state.type,
                twoState_ || state.type.domain == LogicDomain::TwoState);
            state.candidate = state.invariant.has_value();
            byDeclaration_.emplace(op, states_.size());
            states_.push_back(std::move(state));
        }
        for (const auto op : graph_.operations()) {
            const auto attrs = graph_.opAttrRange(op);
            auto reference = attrs.find("regSymbol");
            if (!reference) reference = attrs.find("latchSymbol");
            if (!reference) continue;
            const auto symbol = reference->value().get<std::string>();
            if (!symbol) throw std::invalid_argument("State reference must be a string");
            const auto found = byDeclaration_.find(graph_.findOperation(*symbol));
            if (found == byDeclaration_.end()) throw std::invalid_argument("State port target does not resolve");
            byPort_.emplace(op, found->second);
            auto& state = states_[found->second];
            if (isRead(graph_.opKind(op))) state.reads.push_back(op);
            else if (isWriter(graph_.opKind(op))) state.writers.push_back(op);
            else state.candidate = false;
        }
    }

    std::vector<StateConstantRead> run(bool includePartial)
    {
        if (states_.empty()) return {};
        // All candidates are initialized to the proposed invariant. Remove
        // failed induction hypotheses, then recheck their dependent states.
        // A cycle of equal initialized feedback registers is a valid joint
        // invariant; a cycle with one changing writer is rejected transitively.
        std::vector<std::size_t> queue;
        std::vector<bool> pending(states_.size(), false);
        for (std::size_t i = 0; i < states_.size(); ++i) if (states_[i].candidate) {
            queue.push_back(i);
            pending[i] = true;
        }
        if (queue.empty()) return {};
        uint32_t lastValue = 0;
        for (const auto value : graph_.values()) lastValue = std::max(lastValue, value.index);
        cache_.resize(static_cast<std::size_t>(lastValue) + 1);
        for (std::size_t cursor = 0; cursor < queue.size(); ++cursor) {
            const auto index = queue[cursor];
            pending[index] = false;
            auto& state = states_[index];
            if (!state.candidate) continue;
            bool changed = false;
            for (const auto writer : state.writers) {
                if (!preserves(state, writer, changed)) {
                    state.candidate = false;
                    changed = true;
                    break;
                }
            }
            if (changed) invalidate(state, queue, pending);
        }
        std::vector<StateConstantRead> result;
        for (const auto& state : states_) {
            if (!state.candidate) continue;
            const bool fromFirrtlMemory = graph_.opAttrRange(state.declaration).find("firrtl.memory").has_value();
            for (const auto read : state.reads) {
                const auto results = graph_.opResults(read);
                if (results.size() != 1) continue;
                if (auto bits = value(results.front()); bits && (includePartial || !bits->hasUnknown()))
                    result.push_back({read, std::move(*bits), fromFirrtlMemory});
            }
        }
        return result;
    }

private:
    // Zero means the value has not been evaluated. Known values refer to a
    // separate payload pool so caching an unknown only costs one integer.
    static constexpr auto Unknown = std::numeric_limits<uint32_t>::max();

    void remember(ValueId id, Bits bits)
    {
        if (!bits || (twoState_ && !hasKnownBits(*bits))) {
            cache_[id.index] = Unknown;
            return;
        }
        if (freeBits_.empty()) {
            knownBits_.push_back(std::move(*bits));
            cache_[id.index] = static_cast<uint32_t>(knownBits_.size());
        } else {
            const auto slot = freeBits_.back();
            knownBits_[slot - 1] = std::move(*bits);
            cache_[id.index] = slot;
            freeBits_.pop_back();
        }
    }

    void invalidate(const State& state, std::vector<std::size_t>& queue, std::vector<bool>& pending)
    {
        std::vector<ValueId> values;
        for (const auto read : state.reads)
            for (const auto result : graph_.opResults(read)) values.push_back(result);
        for (std::size_t cursor = 0; cursor < values.size(); ++cursor) {
            const auto current = values[cursor];
            const auto slot = cache_[current.index];
            // Removing hypotheses cannot make an unknown value known. Only
            // facts actually used by a proof require downstream invalidation.
            if (!slot || slot == Unknown) continue;
            cache_[current.index] = 0;
            knownBits_[slot - 1] = SVInt{};
            freeBits_.push_back(slot);
            for (const auto user : graph_.valueUsers(current)) {
                const auto target = byPort_.find(user.operation);
                if (isWriter(graph_.opKind(user.operation)) && target != byPort_.end()) {
                    const auto index = target->second;
                    if (states_[index].candidate && !pending[index]) {
                        pending[index] = true;
                        queue.push_back(index);
                    }
                }
                for (const auto result : graph_.opResults(user.operation)) values.push_back(result);
            }
        }
    }

    Bits normalized(ValueId id, Bits bits) const
    {
        if (!bits || graph_.valueType(id) != ValueType::Logic) return {};
        // In two-state analysis an X in a transfer result represents a bit
        // that may vary. Only source literals undergo the X/Z projection.
        return normalize(std::move(*bits), graph_.valueWidth(id), graph_.valueSigned(id),
            !twoState_ && graph_.valueDomain(id) == LogicDomain::TwoState);
    }

    const SVInt* known(ValueId id) const
    {
        const auto slot = cache_[id.index];
        return slot && slot != Unknown ? &knownBits_[slot - 1] : nullptr;
    }

    Bits value(ValueId id)
    {
        // Evaluate only writer/index cones, with an explicit stack for deep
        // graphs. Invocation-local memoization shares high-fanout subgraphs.
        if (!cache_[id.index]) work_.emplace_back(id, false);
        while (!work_.empty()) {
            const auto [current, ready] = work_.back();
            work_.pop_back();
            if (cache_[current.index]) continue;
            const auto op = graph_.valueDef(current);
            if (!op || graph_.valueType(current) != ValueType::Logic || graph_.opResults(op).size() != 1) {
                cache_[current.index] = Unknown;
                continue;
            }
            const auto kind = graph_.opKind(op);
            const bool pureFunction = kind == ::wolvrix::lib::dialect::grh::op::systemFunction &&
                ::wolvrix::lib::dialect::grh::systemFunctionEffect(graph_, op) == "pure";
            if (!isRead(kind) && operationEffect(graph_, op) != OpEffect::Pure && !pureFunction) {
                cache_[current.index] = Unknown;
                continue;
            }
            if (!ready && kind != ::wolvrix::lib::dialect::grh::op::constant) {
                work_.emplace_back(current, true);
                for (const auto arg : graph_.opOperands(op))
                    if (!cache_[arg.index]) work_.emplace_back(arg, false);
                continue;
            }
            remember(current, normalized(current, evaluate(current, op)));
        }
        if (const auto* bits = known(id)) return *bits;
        return {};
    }

    Bits read(ValueId result, OperationId op)
    {
        const auto found = byPort_.find(op);
        if (found == byPort_.end()) return {};
        const auto& state = states_[found->second];
        if (!state.candidate) return {};
        const auto args = graph_.opOperands(op);
        int64_t offset = 0, width = state.type.width;
        bool dynamic = false, mayBeOutOfBounds = false;
        if (args.size() > state.type.shape.size()) return {};
        for (std::size_t axis = 0; axis < args.size(); ++axis) {
            width /= state.type.shape[axis];
            const auto* bits = known(args[axis]);
            if (bits && !bits->hasUnknown()) {
                const auto index = bits->as<uint64_t>();
                if (!index || *index >= static_cast<uint64_t>(state.type.shape[axis]))
                    return SVInt(graph_.valueWidth(result), 0, graph_.valueSigned(result));
                offset += *index * width;
            } else {
                dynamic = true;
                const auto indexWidth = graph_.valueWidth(args[axis]);
                // Dynamic FourState X/Z indices also take the zero-read path.
                mayBeOutOfBounds |= (!twoState_ && graph_.valueDomain(args[axis]) == LogicDomain::FourState) ||
                    graph_.valueSigned(args[axis]) || indexWidth >= 63 ||
                    (uint64_t{1} << indexWidth) > static_cast<uint64_t>(state.type.shape[axis]);
            }
        }
        if (!dynamic) return state.invariant->slice(offset + width - 1, offset);
        // Dynamic reads are constant only when every selected suffix is the
        // same, including the specified zero result for an invalid address.
        auto merged = state.invariant->slice(width - 1, 0);
        const auto intersect = [&](const SVInt& other) {
            if (exactlyEqual(merged, other)) return true;
            if (!twoState_) return false;
            merged = SVInt::conditional(SVInt::createFillX(1, false), merged, other);
            return hasKnownBits(merged);
        };
        if (mayBeOutOfBounds && !intersect(SVInt(width, 0, false))) return {};
        for (int64_t low = width; low < state.type.width; low += width)
            if (!intersect(state.invariant->slice(low + width - 1, low))) return {};
        return merged;
    }

    Bits evaluate(ValueId result, OperationId op)
    {
        const auto kind = graph_.opKind(op);
        const auto args = graph_.opOperands(op);
        if (kind == ::wolvrix::lib::dialect::grh::op::constant) {
            const auto text = readAttribute<std::string>(graph_, op, "constValue");
            return text ? Bits(literal(*text, graph_.valueWidth(result), graph_.valueSigned(result),
                twoState_ || graph_.valueDomain(result) == LogicDomain::TwoState)) : Bits{};
        }
        if (isRead(kind)) return read(result, op);
        if (kind == ::wolvrix::lib::dialect::grh::op::mux && args.size() == 3) {
            const auto commonWidth = std::max(graph_.valueWidth(args[1]), graph_.valueWidth(args[2]));
            const bool bothSigned = graph_.valueSigned(args[1]) && graph_.valueSigned(args[2]);
            const auto arm = [&](std::size_t index) -> Bits {
                const auto* bits = known(args[index]);
                if (!bits) {
                    if (!twoState_) return {};
                    const auto type = graph_.valueLogicalType(args[index]);
                    auto unknown = SVInt::createFillX(type.width, type.isSigned);
                    return type.width < commonWidth ? unknown.extend(commonWidth, bothSigned) : unknown;
                }
                // Match SVInt::conditional: size the arms to their common
                // width before applying the result's own type conversion.
                if (bits->getBitWidth() < static_cast<uint32_t>(commonWidth))
                    return bits->extend(commonWidth, bothSigned);
                return *bits;
            };
            const auto* condition = known(args[0]);
            if (condition) {
                const auto truth = condition->reductionOr();
                if (!truth.isUnknown()) return arm(static_cast<bool>(truth) ? 1 : 2);
            }
            const auto yes = arm(1);
            const auto no = arm(2);
            if (yes && no && exactlyEqual(*yes, *no)) return yes;
            if (twoState_ && yes && no)
                return SVInt::conditional(SVInt::createFillX(1, false), *yes, *no);
        }
        // These operations' four-state evaluator is conservative when X
        // denotes a varying binary bit rather than a literal HDL X.
        const bool acceptsPartial = twoState_ && (kind == ::wolvrix::lib::dialect::grh::op::assign ||
            kind == ::wolvrix::lib::dialect::grh::op::concat || kind == ::wolvrix::lib::dialect::grh::op::arrayCreate ||
            kind == ::wolvrix::lib::dialect::grh::op::sliceStatic || kind == ::wolvrix::lib::dialect::grh::op::sliceArray ||
            kind == ::wolvrix::lib::dialect::grh::op::replicate);
        if (acceptsPartial && std::ranges::none_of(args, [&](auto arg) { return known(arg); }))
            return {};
        if (twoState_ && kind == ::wolvrix::lib::dialect::grh::op::sliceArray && !args.empty()) {
            const auto shape = graph_.valueShape(args.front());
            if (args.size() <= 1 || args.size() - 1 > shape.size()) return {};
            for (std::size_t axis = 0; axis < args.size() - 1; ++axis) {
                const auto* bits = known(args[axis + 1]);
                const auto index = bits && !bits->hasUnknown() ? bits->as<uint64_t>() : std::nullopt;
                if (!index || *index >= static_cast<uint64_t>(shape[axis])) return {};
            }
        }
        std::vector<SVInt> operands;
        operands.reserve(args.size());
        for (std::size_t index = 0; index < args.size(); ++index) {
            const auto arg = args[index];
            const auto* bits = known(arg);
            const bool literalRequired = kind == ::wolvrix::lib::dialect::grh::op::sliceArray && index != 0;
            if (bits && (!twoState_ || !bits->hasUnknown() || (acceptsPartial && !literalRequired))) {
                operands.push_back(*bits);
            } else {
                if (!acceptsPartial || literalRequired || graph_.valueType(arg) != ValueType::Logic) return {};
                operands.push_back(SVInt::createFillX(graph_.valueWidth(arg), graph_.valueSigned(arg)));
            }
        }
        if ((kind == ::wolvrix::lib::dialect::grh::op::div || kind == ::wolvrix::lib::dialect::grh::op::mod) && operands.size() == 2 &&
            !operands[1].hasUnknown() && static_cast<bool>(operands[1] == 0)) return {};
        if (kind == ::wolvrix::lib::dialect::grh::op::combArrayUpdate) return ::wolvrix::lib::dialect::grh::evaluateCombArrayUpdate(graph_, op, operands);
        return evaluateLogicOperation(graph_, op, operands, kind);
    }

    bool preserves(State& state, OperationId writer, bool& changed)
    {
        const auto kind = graph_.opKind(writer);
        const auto args = graph_.opOperands(writer);
        const auto eventStart = ::wolvrix::lib::dialect::grh::firstEventOperandIndex(graph_, writer);
        if (!eventStart || *eventStart > args.size() || args.empty()) return false;
        const auto enabled = value(args.front());
        if (enabled && exactlyEqual(enabled->reductionOr(), slang::logic_t(0))) return true;
        const bool masked = kind == ::wolvrix::lib::dialect::grh::op::registerWriteMaskPort ||
            kind == ::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort || kind == ::wolvrix::lib::dialect::grh::op::latchWritePort;
        const bool indexed = kind == ::wolvrix::lib::dialect::grh::op::registerWriteArrayPort ||
            kind == ::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort;
        if (*eventStart < (masked ? 3u : 2u)) return false;
        const auto dataIndex = *eventStart - (masked ? 2 : 1);
        const auto rank = indexed ? dataIndex - 1 : 0;
        if (rank > state.type.shape.size()) return false;
        int64_t offset = 0, width = state.type.width;
        bool dynamic = false;
        for (std::size_t axis = 0; axis < rank; ++axis) {
            width /= state.type.shape[axis];
            const auto index = value(args[1 + axis]);
            if (index && !index->hasUnknown()) {
                const auto number = index->as<uint64_t>();
                if (!number || *number >= static_cast<uint64_t>(state.type.shape[axis])) return true;
                offset += *number * width;
            } else dynamic = true;
        }
        Bits mask = masked ? value(args[dataIndex + 1]) : Bits{};
        if (mask) {
            *mask = normalize(std::move(*mask), width, false, false);
            if (exactlyEqual(mask->reductionOr(), slang::logic_t(0))) return true;
        }
        auto data = value(args[dataIndex]);
        if (!data) {
            if (!twoState_ || !mask) return false;
            data = SVInt::createFillX(width, state.type.isSigned);
        }
        if (kind == ::wolvrix::lib::dialect::grh::op::registerFillPort && data->getBitWidth() == static_cast<uint32_t>(state.type.leafWidth()))
            *data = data->replicate(SVInt(static_cast<uint64_t>(state.type.width / state.type.leafWidth())));
        *data = normalize(std::move(*data), width, state.type.isSigned,
            !twoState_ && state.type.domain == LogicDomain::TwoState);
        const auto regionMatches = [&](int64_t low) {
            const auto original = state.invariant->slice(low + width - 1, low);
            if (twoState_) {
                // A zero mask bit leaves the old value in place. Any other
                // mask bit may write, so the payload must agree there.
                if (exactlyEqual(original, *data)) return true;
                auto payload = *data;
                if (mask) {
                    auto keep = ~*mask;
                    keep.flattenUnknowns();
                    payload = (payload & ~keep) | (original & keep);
                }
                auto surviving = SVInt::conditional(SVInt::createFillX(1, false), original, payload);
                if (!exactlyEqual(surviving, original)) {
                    if (state.invariant->hasUnknown()) {
                        updatePartialInvariant(*state.invariant, low, surviving);
                    } else {
                        // Assemble the first partial value because set()
                        // adding X to a known SVInt can corrupt other words.
                        std::vector<SVInt> pieces;
                        const auto high = low + width;
                        if (high < state.type.width)
                            pieces.push_back(state.invariant->slice(state.type.width - 1, high));
                        pieces.push_back(std::move(surviving));
                        if (low) pieces.push_back(state.invariant->slice(low - 1, 0));
                        *state.invariant = SVInt::concat(pieces);
                    }
                    changed = true;
                }
                return true;
            }
            if (!masked || !mask) return exactlyEqual(original, *data);
            for (int32_t bit = 0; bit < width; ++bit)
                if (static_cast<bool>((*mask)[bit]) && !exactlyEqual(original[bit], (*data)[bit])) return false;
            return true;
        };
        if (!dynamic) {
            if (!regionMatches(offset)) return false;
        } else {
            // A dynamic target may select any suffix. Checking them all
            // also covers mixed static and dynamic indexing.
            for (int64_t low = 0; low < state.type.width; low += width)
                if (!regionMatches(low)) return false;
        }
        return !twoState_ || hasKnownBits(*state.invariant);
    }

    const Graph& graph_;
    bool twoState_;
    std::vector<State> states_;
    std::unordered_map<OperationId, std::size_t, OperationIdHash> byDeclaration_, byPort_;
    std::vector<uint32_t> cache_, freeBits_;
    std::vector<SVInt> knownBits_;
    std::vector<std::pair<ValueId, bool>> work_;
};
} // namespace

std::vector<StateConstantRead> findConstantStateReads(const Graph& graph, bool twoState, bool includePartial)
{
    return Proof(graph, twoState).run(includePartial);
}

} // namespace wolvrix::lib::transform::detail
