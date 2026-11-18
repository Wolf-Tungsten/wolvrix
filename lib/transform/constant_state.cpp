#include "constant_state.hpp"

#include "core/comb_array_update.hpp"
#include "core/op_descriptor.hpp"
#include "core/state.hpp"
#include "logic_eval.hpp"
#include "transform/grhsim/ops.hpp"

#include <algorithm>
#include <limits>
#include <optional>
#include <stdexcept>
#include <unordered_map>
#include <vector>

namespace wolvrix::lib::transform::detail {
namespace {
using namespace grh;
using slang::SVInt;
using Bits = std::optional<SVInt>;

bool isRead(OperationKind kind)
{
    return kind == OperationKind::kRegisterReadPort || kind == OperationKind::kRegisterReadArrayPort ||
        kind == OperationKind::kLatchReadPort;
}

bool isWriter(OperationKind kind)
{
    return isRegisterWritePortKind(kind) || kind == OperationKind::kLatchWritePort;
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
    Bits initial;
    std::vector<OperationId> reads, writers;
    bool candidate = false;
};

Bits initialBits(const Graph& graph, OperationId declaration, const LogicalType& type, bool twoState)
{
    if (type.kind != ValueType::Logic) return {};
    // Start unknown, rather than inventing zero for an uncovered InitSpec row.
    // Even in two-state mode every row must have a supported initializer.
    SVInt bits = SVInt::createFillX(type.width, type.isSigned);
    const int64_t rows = type.width / type.leafWidth();
    std::vector<std::pair<int64_t, int64_t>> covered;
    for (const auto& step : stateInitSpec(graph, declaration)) {
        if (step.kind == InitKind::Random || step.kind == InitKind::Readmem || step.random) return {};
        if (step.kind == InitKind::Constant) {
            bits = literal(step.value, type.width, type.isSigned, twoState);
            covered.emplace_back(0, rows);
        } else if (step.kind == InitKind::Fill) {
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
            if (kind != OperationKind::kRegister && kind != OperationKind::kLatch) continue;
            State state{op, stateLogicalType(graph_, op), {}, {}, {}, false};
            state.initial = initialBits(graph_, op, state.type,
                twoState_ || state.type.domain == LogicDomain::TwoState);
            state.candidate = state.initial.has_value();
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

    std::vector<StateConstantRead> run()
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
            for (const auto writer : state.writers) if (!preserves(state, writer)) {
                state.candidate = false;
                invalidate(state, queue, pending);
                break;
            }
        }
        std::vector<StateConstantRead> result;
        for (const auto& state : states_) {
            if (!state.candidate) continue;
            for (const auto read : state.reads) {
                const auto results = graph_.opResults(read);
                if (results.size() != 1) continue;
                if (const auto bits = value(results.front())) result.push_back({read, *bits});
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
        if (!bits) {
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
        return normalize(std::move(*bits), graph_.valueWidth(id), graph_.valueSigned(id),
            twoState_ || graph_.valueDomain(id) == LogicDomain::TwoState);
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
            const bool pureFunction = kind == OperationKind::kSystemFunction &&
                grhsim::systemFunctionEffect(graph_, op) == "pure";
            if (!isRead(kind) && operationEffect(graph_, op) != OpEffect::Pure && !pureFunction) {
                cache_[current.index] = Unknown;
                continue;
            }
            if (!ready && kind != OperationKind::kConstant) {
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
                    indexWidth >= 63 || (uint64_t{1} << indexWidth) > static_cast<uint64_t>(state.type.shape[axis]);
            }
        }
        if (!dynamic) return state.initial->slice(offset + width - 1, offset);
        // Dynamic reads are constant only when every selected suffix is the
        // same, including the specified zero result for an invalid address.
        const auto first = state.initial->slice(width - 1, 0);
        if (mayBeOutOfBounds && !static_cast<bool>(first == 0)) return {};
        for (int64_t low = width; low < state.type.width; low += width)
            if (!exactlyEqual(first, state.initial->slice(low + width - 1, low))) return {};
        return first;
    }

    Bits evaluate(ValueId result, OperationId op)
    {
        const auto kind = graph_.opKind(op);
        const auto args = graph_.opOperands(op);
        if (kind == OperationKind::kConstant) {
            const auto text = grhsim::attribute<std::string>(graph_, op, "constValue");
            return text ? Bits(literal(*text, graph_.valueWidth(result), graph_.valueSigned(result),
                twoState_ || graph_.valueDomain(result) == LogicDomain::TwoState)) : Bits{};
        }
        if (isRead(kind)) return read(result, op);
        if (kind == OperationKind::kMux && args.size() == 3) {
            const auto commonWidth = std::max(graph_.valueWidth(args[1]), graph_.valueWidth(args[2]));
            const bool bothSigned = graph_.valueSigned(args[1]) && graph_.valueSigned(args[2]);
            const auto arm = [&](std::size_t index) -> Bits {
                const auto* bits = known(args[index]);
                if (!bits) return {};
                // Match SVInt::conditional: size the arms to their common
                // width before applying the result's own type conversion.
                if (bits->getBitWidth() < static_cast<uint32_t>(commonWidth))
                    return bits->extend(commonWidth, bothSigned);
                return *bits;
            };
            const auto* condition = known(args[0]);
            if (condition && !condition->hasUnknown())
                return arm(static_cast<bool>(*condition == 0) ? 2 : 1);
            const auto yes = arm(1);
            const auto no = arm(2);
            if (yes && no && exactlyEqual(*yes, *no)) return yes;
        }
        std::vector<SVInt> operands;
        operands.reserve(args.size());
        for (const auto arg : args) {
            const auto* bits = known(arg);
            if (!bits) return {};
            operands.push_back(*bits);
        }
        if ((kind == OperationKind::kDiv || kind == OperationKind::kMod) && operands.size() == 2 &&
            !operands[1].hasUnknown() && static_cast<bool>(operands[1] == 0)) return {};
        if (kind == OperationKind::kCombArrayUpdate) return evaluateCombArrayUpdate(graph_, op, operands);
        return evaluateLogicOperation(graph_, op, operands, kind);
    }

    bool preserves(const State& state, OperationId writer)
    {
        const auto kind = graph_.opKind(writer);
        const auto args = graph_.opOperands(writer);
        const auto eventStart = firstEventOperandIndex(graph_, writer);
        if (!eventStart || *eventStart > args.size() || args.empty()) return false;
        const auto enabled = value(args.front());
        if (enabled && !static_cast<bool>(enabled->reductionOr())) return true;
        const bool masked = kind == OperationKind::kRegisterWriteMaskPort ||
            kind == OperationKind::kRegisterWriteArrayMaskPort || kind == OperationKind::kLatchWritePort;
        const bool indexed = kind == OperationKind::kRegisterWriteArrayPort ||
            kind == OperationKind::kRegisterWriteArrayMaskPort;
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
            *mask = normalize(std::move(*mask), width, false, twoState_);
            if (!static_cast<bool>(mask->reductionOr())) return true;
        }
        auto data = value(args[dataIndex]);
        if (!data) return false;
        if (kind == OperationKind::kRegisterFillPort && data->getBitWidth() == static_cast<uint32_t>(state.type.leafWidth()))
            *data = data->replicate(SVInt(static_cast<uint64_t>(state.type.width / state.type.leafWidth())));
        *data = normalize(std::move(*data), width, state.type.isSigned,
            twoState_ || state.type.domain == LogicDomain::TwoState);
        const auto regionMatches = [&](int64_t low) {
            const auto original = state.initial->slice(low + width - 1, low);
            if (!masked || !mask) return exactlyEqual(original, *data);
            for (int32_t bit = 0; bit < width; ++bit)
                if (static_cast<bool>((*mask)[bit]) && !exactlyEqual(original[bit], (*data)[bit])) return false;
            return true;
        };
        if (!dynamic) return regionMatches(offset);
        // A dynamic target might select any suffix. Requiring every suffix to
        // preserve its old value is conservative for mixed static/dynamic axes.
        for (int64_t low = 0; low < state.type.width; low += width) if (!regionMatches(low)) return false;
        return true;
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

std::vector<StateConstantRead> findConstantStateReads(const Graph& graph, bool twoState)
{
    return Proof(graph, twoState).run();
}

} // namespace wolvrix::lib::transform::detail
