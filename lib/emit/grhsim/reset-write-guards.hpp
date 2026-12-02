#ifndef WOLVRIX_EMIT_GRHSIM_RESET_WRITE_GUARDS_HPP
#define WOLVRIX_EMIT_GRHSIM_RESET_WRITE_GUARDS_HPP

#include "../../transform/constant_index.hpp"
#include "core/attributes.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <unordered_map>
#include <utility>

namespace wolvrix::lib::emit::grhsim_detail {

// Match enables that derive from an active-high reset and clear after the
// reset clears. The value returned by guard() is an equality key. The caller
// evaluates the writer's original enable where the writer is scheduled.
class ResetWriteGuards {
public:
    ResetWriteGuards(const core::Graph& graph, core::ValueId reset)
        : graph_(graph) {
        if (logicScalar(reset, 1) && !graph_.valueDef(reset) &&
            std::ranges::any_of(graph_.inputPorts(), [reset](const auto& port) { return port.value == reset; })) {
            reset_ = reset;
        }
    }

    core::ValueId guard(core::ValueId enable) {
        return reset_ ? classify(enable, 0) : core::ValueId{};
    }

private:
    struct Alias {
        core::ValueId value;
        bool inverted = false;
    };

    struct Writers {
        std::array<core::OperationId, 2> ops{};
        bool extra = false;
    };

    const core::Graph& graph_;
    core::ValueId reset_;
    std::unordered_map<core::ValueId, core::ValueId, core::ValueIdHash> values_;
    std::unordered_map<core::OperationId, bool, core::OperationIdHash> registers_;
    std::optional<std::unordered_map<core::OperationId, Writers, core::OperationIdHash>> writers_;

    bool logicScalar(core::ValueId value, int32_t width) const {
        return value && graph_.valueType(value) == core::ValueType::Logic &&
            graph_.valueShape(value).empty() && graph_.valueWidth(value) == width;
    }

    Alias peel(core::ValueId value, int32_t width) const {
        Alias alias{value};
        for (unsigned depth = 0; depth < 64 && logicScalar(alias.value, width); ++depth) {
            const auto def = graph_.valueDef(alias.value);
            if (!def) return alias;
            const auto kind = graph_.opKind(def);
            const bool invert = width == 1 &&
                (kind == dialect::grh::op::bitNot || kind == dialect::grh::op::logicNot);
            if (kind != dialect::grh::op::assign && !invert) return alias;
            const auto args = graph_.opOperands(def);
            if (args.size() != 1) return {};
            alias.value = args[0];
            alias.inverted ^= invert;
        }
        return {};
    }

    core::ValueId classify(core::ValueId enable, unsigned depth) {
        if (!enable || depth == 64) return {};
        if (const auto found = values_.find(enable); found != values_.end()) return found->second;
        const auto alias = peel(enable, 1);
        if (!alias.value || alias.inverted) return {};
        if (alias.value == reset_) return reset_;
        values_.emplace(enable, core::ValueId{});
        const auto state = registerBit(alias.value);
        const auto result = state && clearsWithReset(state, depth + 1) ? alias.value : core::ValueId{};
        values_.at(enable) = result;
        return result;
    }

    core::OperationId registerRead(core::ValueId value) const {
        const auto def = graph_.valueDef(value);
        if (!def || graph_.opKind(def) != dialect::grh::op::registerReadPort ||
            !graph_.opOperands(def).empty()) return {};
        const auto symbol = core::readAttribute<std::string>(graph_, def, "regSymbol");
        return symbol ? graph_.findOperation(*symbol) : core::OperationId{};
    }

    core::OperationId registerBit(core::ValueId value) const {
        const auto def = graph_.valueDef(value);
        if (!def) return {};
        if (graph_.opKind(def) != dialect::grh::op::sliceStatic) return registerRead(value);
        const auto args = graph_.opOperands(def);
        if (args.size() != 1) return {};
        const auto slice = peel(args[0], graph_.valueWidth(args[0]));
        return slice.value && !slice.inverted ? registerRead(slice.value) : core::OperationId{};
    }

    const Writers* stateWriters(core::OperationId state) {
        if (!writers_) {
            writers_.emplace();
            for (const auto op : graph_.operations()) {
                const auto kind = graph_.opKind(op);
                if (!dialect::grhsim::isWriter(kind) || kind == dialect::grhsim::op::latchWritePort)
                    continue;
                auto& writers = (*writers_)[dialect::grhsim::writerTarget(graph_, op)];
                if (!writers.ops[0]) writers.ops[0] = op;
                else if (!writers.ops[1]) writers.ops[1] = op;
                else writers.extra = true;
            }
        }
        const auto found = writers_->find(state);
        return found == writers_->end() ? nullptr : &found->second;
    }

    bool clearsWithReset(core::OperationId state, unsigned depth) {
        if (const auto found = registers_.find(state); found != registers_.end()) return found->second;
        registers_.emplace(state, false);
        const bool result = matchResetRegister(state, depth);
        registers_.at(state) = result;
        return result;
    }

    bool matchResetRegister(core::OperationId state, unsigned depth) {
        if (graph_.opKind(state) != dialect::grh::op::registerDecl) return false;
        const auto type = dialect::grh::stateLogicalType(graph_, state);
        if (type.kind != core::ValueType::Logic || !type.shape.empty() || type.width < 1 || type.width > 64)
            return false;
        const auto* writers = stateWriters(state);
        if (!writers || writers->extra) return false;
        const auto fullWriter = [&](core::OperationId op) {
            return graph_.opKind(op) == dialect::grhsim::op::registerWritePort &&
                graph_.opOperands(op).size() == 3 &&
                transform::detail::constantIndex(graph_, graph_.opOperands(op)[0]) == 1;
        };
        auto [first, second] = writers->ops;
        if (!fullWriter(first) || (second && !fullWriter(second))) return false;
        const auto init = dialect::grh::stateInitSpec(graph_, state);
        if (init.size() != 1 || init.front().kind != dialect::grh::InitKind::Constant) return false;
        const auto& initial = init.front().value;
        if (initial == "'1") return false;
        if (initial != "'0") {
            auto bits = slang::SVInt::fromString(initial);
            bits.setSigned(type.isSigned);
            bits = bits.resize(type.width);
            if (bits.hasUnknown() || bits != 0) return false;
        }
        if (!second) {
            // A one-bit register with an unconditional full write delays a
            // proved reset signal by a single clock.
            const auto args = graph_.opOperands(first);
            return type.width == 1 && transform::detail::constantIndex(graph_, args[1]) == 1 &&
                classify(args[2], depth);
        }
        const auto firstOrder = core::readAttribute<int64_t>(graph_, first, "writerOrder");
        const auto secondOrder = core::readAttribute<int64_t>(graph_, second, "writerOrder");
        if (!firstOrder || !secondOrder || *firstOrder == *secondOrder) return false;
        if (*firstOrder > *secondOrder) std::swap(first, second);
        const auto update = graph_.opOperands(first);
        const auto reset = graph_.opOperands(second);
        const auto asserted = peel(reset[1], 1);
        const auto deasserted = peel(update[1], 1);
        const auto ones = ~uint64_t{0} >> (64 - type.width);
        // A full reset loads ones. While reset is clear, the other writer
        // replaces the value with zero or shifts in zeros without feedback
        // from any other state.
        return asserted.value && !asserted.inverted && deasserted.value == asserted.value &&
            deasserted.inverted && logicScalar(reset[2], type.width) &&
            transform::detail::constantIndex(graph_, reset[2]) == ones &&
            shiftsInZero(update[2], state, type.width) && classify(asserted.value, depth);
    }

    bool shiftsInZero(core::ValueId value, core::OperationId state, int32_t width) const {
        const auto data = peel(value, width);
        if (!data.value || data.inverted) return false;
        if (transform::detail::constantIndex(graph_, data.value) == 0) return true;
        const auto def = graph_.valueDef(data.value);
        if (!def) return false;
        const auto args = graph_.opOperands(def);
        if (args.size() != 2) return false;
        const auto kind = graph_.opKind(def);
        if (kind == dialect::grh::op::shl) {
            const auto original = peel(args[0], width);
            return original.value && !original.inverted && registerRead(original.value) == state &&
                transform::detail::constantIndex(graph_, args[1]).value_or(0) > 0;
        }
        if (kind != dialect::grh::op::concat || !args[1]) return false;
        const auto zeros = graph_.valueWidth(args[1]);
        if (zeros <= 0 || zeros >= width || transform::detail::constantIndex(graph_, args[1]) != 0)
            return false;
        const auto part = peel(args[0], width - zeros);
        if (!part.value || part.inverted) return false;
        const auto slice = graph_.valueDef(part.value);
        if (!slice || graph_.opKind(slice) != dialect::grh::op::sliceStatic ||
            core::readAttribute<int64_t>(graph_, slice, "sliceStart") != 0 ||
            core::readAttribute<int64_t>(graph_, slice, "sliceEnd") != width - zeros - 1)
            return false;
        const auto sliceArgs = graph_.opOperands(slice);
        if (sliceArgs.size() != 1) return false;
        const auto original = peel(sliceArgs[0], width);
        return original.value && !original.inverted && registerRead(original.value) == state;
    }
};

} // namespace wolvrix::lib::emit::grhsim_detail

#endif
