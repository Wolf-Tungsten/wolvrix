#pragma once

#include "core/detail/serialization_ids.hpp"
#include "core/sample_replay.hpp"
#include "dialect/grh/comb_array_update.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"

#include <algorithm>
#include <bit>

namespace wolvrix::lib::core::sample_replay {

class SampleActivityPlan {
public:
    explicit SampleActivityPlan(const Graph& graph)
        : conditionMask_(graph.values().size()),
          truth_((conditionMask_.size() + 7) / 8),
          operationCount_(graph.operations().size()), need_((operationCount_ + 7) / 8) {
        const auto operations = graph.operations();
        const auto values = graph.values();
        const auto maxOperation = operations.empty() ? 0 : std::ranges::max(operations, {}, &OperationId::index).index;
        const auto maxValue = values.empty() ? 0 : std::ranges::max(values, {}, &ValueId::index).index;
        std::vector<uint32_t> operationIds(static_cast<std::size_t>(maxOperation) + 1);
        detail::forEachSerializedOperation(graph, [&](uint32_t serial, OperationId operation) {
            operationIds[operation.index] = serial;
        });

        std::vector<uint32_t> valueIds(static_cast<std::size_t>(maxValue) + 1);
        fanoutOffsets_.reserve(conditionMask_.size() + 1);
        fanoutOffsets_.push_back(0);
        detail::forEachSerializedValue(graph, [&](uint32_t serial, ValueId value) {
            valueIds[value.index] = serial;
            for (const auto& user : graph.valueUsers(value)) {
                fanout_.push_back(operationIds[user.operation.index] - 1);
            }
            fanoutOffsets_.push_back(fanout_.size());
        });
        findConditions(graph, valueIds);
    }

    std::size_t operationCount() const noexcept { return operationCount_; }
    std::span<const uint8_t> conditionMask() const noexcept { return conditionMask_; }
    std::size_t conditionCount() const noexcept { return conditionSlots_.size(); }
    uint64_t unavailableConditions() const noexcept { return unavailableConditions_; }

    std::span<const uint8_t> need(std::span<const uint8_t> changes) {
        std::ranges::fill(need_, 0);
        for (std::size_t byte = 0; byte < changes.size(); ++byte) {
            for (auto bits = changes[byte]; bits; bits &= static_cast<uint8_t>(bits - 1)) {
                const auto slot = byte * 8 + std::countr_zero(static_cast<unsigned>(bits));
                const auto end = fanoutOffsets_[slot + 1];
                for (auto use = fanoutOffsets_[slot]; use < end; ++use) {
                    setBit(need_, fanout_[use]);
                }
            }
        }
        return need_;
    }

    std::span<const uint8_t> truth(std::span<const std::optional<slang::SVInt>> values) {
        std::ranges::fill(truth_, 0);
        for (const auto slot : conditionSlots_) {
            if (const auto& value = values[slot]) {
                const auto nonzero = value->reductionOr();
                if (static_cast<bool>(nonzero)) {
                    setBit(truth_, slot);
                }
                unavailableConditions_ += nonzero.isUnknown();
            } else {
                ++unavailableConditions_;
            }
        }
        return truth_;
    }

private:
    static void setBit(std::span<uint8_t> bits, std::size_t slot) {
        bits[slot / 8] |= uint8_t{1} << (slot % 8);
    }

    void findConditions(const Graph& graph, std::span<const uint32_t> valueIds) {
        namespace grh = dialect::grh;
        namespace sim = dialect::grhsim;
        const auto mark = [&](ValueId value) {
            if (value) {
                conditionMask_[valueIds[value.index] - 1] = 1;
            }
        };
        std::vector<ValueId> gates;
        for (const auto operation : graph.operations()) {
            const auto args = graph.opOperands(operation);
            const auto kind = graph.opKind(operation);
            if (kind == grh::op::mux && !args.empty()) {
                mark(args[0]);
            } else if (kind == grh::op::combArrayUpdate) {
                const grh::CombArrayUpdateView updates(graph, operation);
                for (const auto& update : updates) {
                    mark(update.enable);
                }
            } else if (kind == sim::op::edgeDetect) {
                for (const auto pulse : graph.opResults(operation)) {
                    mark(pulse);
                }
            } else if (kind == sim::op::latchWritePort && args.size() == 3) {
                mark(args[0]);
                mark(args.back());
            } else if ((sim::isWriter(kind) || kind == sim::op::systemTask || kind == sim::op::dpicCall) &&
                       args.size() >= 2) {
                gates.push_back(args[0]);
                mark(args[1]);
                if (kind == sim::op::registerWriteMaskPort || kind == sim::op::registerWriteArrayMaskPort) {
                    mark(args.back());
                }
            }
        }

        // Canonical fire gates are edge-detector pulses, binary OR trees, or constant true.
        std::vector<uint8_t> visited(conditionMask_.size());
        while (!gates.empty()) {
            const auto gate = gates.back();
            gates.pop_back();
            if (!gate || visited[valueIds[gate.index] - 1]) {
                continue;
            }
            visited[valueIds[gate.index] - 1] = 1;
            mark(gate);
            const auto producer = graph.valueDef(gate);
            if (producer && graph.opKind(producer) == grh::op::bitOr) {
                const auto args = graph.opOperands(producer);
                if (args.size() == 2) {
                    gates.insert(gates.end(), args.begin(), args.end());
                }
            }
        }
        for (uint32_t slot = 0; slot < conditionMask_.size(); ++slot) {
            if (conditionMask_[slot]) {
                conditionSlots_.push_back(slot);
            }
        }
    }

    std::vector<std::size_t> fanoutOffsets_;
    std::vector<uint32_t> fanout_;
    std::vector<uint8_t> conditionMask_;
    std::vector<uint32_t> conditionSlots_;
    std::vector<uint8_t> truth_;
    std::size_t operationCount_;
    std::vector<uint8_t> need_;
    uint64_t unavailableConditions_ = 0;
};

} // namespace wolvrix::lib::core::sample_replay
