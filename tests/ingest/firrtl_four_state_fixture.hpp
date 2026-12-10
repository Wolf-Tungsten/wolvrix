#ifndef WOLVRIX_FIRRTL_FOUR_STATE_FIXTURE_HPP
#define WOLVRIX_FIRRTL_FOUR_STATE_FIXTURE_HPP

#include "core/attributes.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/comb_array_update.hpp"
#include "dialect/grh/ops.hpp"
#include "node_test_fixture.hpp"
#include "slang/numeric/SVInt.h"

#include <algorithm>
#include <optional>
#include <unordered_map>

namespace firrtl_test {

// Evaluates the FIRRTL array and state fixtures with known controls and rising edges.
class FourStateFixture {
public:
    using Inputs = std::unordered_map<wolvrix::lib::core::ValueId, unsigned,
                                      wolvrix::lib::core::ValueIdHash>;
    using Registers = std::unordered_map<std::string, slang::SVInt>;

    explicit FourStateFixture(const wolvrix::lib::core::Graph& graph) : graph_(graph) {}

    slang::SVInt evaluate(wolvrix::lib::core::ValueId value, const Inputs& inputs,
                          const Registers& registers = {}) const {
        namespace core = wolvrix::lib::core;
        namespace grh = wolvrix::lib::dialect::grh;
        node_test::require(bool(value), "four-state fixture has a missing value");
        const auto width = graph_.valueWidth(value);
        const auto isSigned = graph_.valueSigned(value);
        if (const auto input = inputs.find(value); input != inputs.end()) {
            return slang::SVInt(width, input->second, isSigned);
        }

        const auto operation = graph_.valueDef(value);
        node_test::require(bool(operation), "four-state fixture has an unbound input");
        const auto kind = graph_.opKind(operation);
        std::vector<slang::SVInt> operands;
        for (const auto operand : graph_.opOperands(operation)) {
            operands.push_back(evaluate(operand, inputs, registers));
        }
        slang::SVInt result;
        switch (kind) {
        case grh::op::constant:
            result = slang::SVInt::fromString(core::readAttribute<std::string>(
                graph_, operation, "constValue").value());
            break;
        case grh::op::assign:
            result = operands.front();
            break;
        case grh::op::bitAnd:
            result = operands[0] & operands[1];
            break;
        case grh::op::bitNot:
            result = ~operands.front();
            break;
        case grh::op::caseEq:
            result = slang::SVInt(exactlyEqual(operands[0], operands[1]));
            break;
        case grh::op::lt:
            result = slang::SVInt(operands[0] < operands[1]);
            break;
        case grh::op::mux:
            result = slang::SVInt::conditional(operands[0], operands[1], operands[2]);
            break;
        case grh::op::reduceOr:
            result = slang::SVInt(operands.front().reductionOr());
            break;
        case grh::op::replicate:
            result = operands.front().replicate(slang::SVInt(
                core::readAttribute<int64_t>(graph_, operation, "rep").value()));
            break;
        case grh::op::sliceStatic:
            result = operands.front().slice(
                core::readAttribute<int64_t>(graph_, operation, "sliceEnd").value(),
                core::readAttribute<int64_t>(graph_, operation, "sliceStart").value());
            break;
        case grh::op::sliceArray: {
            const auto type = graph_.valueLogicalType(graph_.opOperands(operation).front());
            node_test::require(operands.size() == 2 && width == type.leafWidth(),
                               "four-state fixture expects a single array leaf slice");
            const auto low = rowOffset(type, operands[1]);
            node_test::require(low.has_value(), "four-state fixture expects an in-range array slice");
            result = operands.front().slice(*low + width - 1, *low);
            break;
        }
        case grh::op::arrayCreate:
            std::ranges::reverse(operands);
            [[fallthrough]];
        case grh::op::concat:
            result = slang::SVInt::concat(operands);
            break;
        case grh::op::combArrayUpdate:
            result = grh::evaluateCombArrayUpdate(graph_, operation, operands);
            break;
        case grh::op::registerReadPort:
            result = registers.at(registerSymbol(operation));
            break;
        case grh::op::registerReadArrayPort: {
            const auto symbol = registerSymbol(operation);
            const auto type = grh::stateLogicalType(graph_, graph_.findOperation(symbol));
            node_test::require(operands.size() == 1 && width == type.leafWidth(),
                               "four-state fixture expects a single array leaf read");
            const auto low = rowOffset(type, operands.front());
            result = low ? registers.at(symbol).slice(*low + width - 1, *low)
                         : slang::SVInt(width, 0, isSigned);
            break;
        }
        default:
            throw std::runtime_error("unexpected four-state fixture operation: " + std::string(core::toString(kind)));
        }
        result = result.resize(width);
        result.setSigned(isSigned);
        return result;
    }

    Registers initialRegisters() const {
        namespace grh = wolvrix::lib::dialect::grh;
        Registers registers;
        for (const auto operation : graph_.operations()) {
            if (graph_.opKind(operation) != grh::op::registerDecl) continue;
            const auto type = grh::stateLogicalType(graph_, operation);
            const auto init = grh::stateInitSpec(graph_, operation);
            node_test::require(init.size() == 1 && init.front().kind == grh::InitKind::Constant,
                               "four-state fixture expects a packed constant register initializer");
            auto bits = slang::SVInt::fromString(init.front().value);
            node_test::require(bits.getBitWidth() == static_cast<unsigned>(type.width),
                               "four-state fixture initializer has the wrong width");
            bits.setSigned(type.isSigned);
            registers.emplace(graph_.getOperation(operation).symbolText(), std::move(bits));
        }
        return registers;
    }

    void step(const Inputs& previous, const Inputs& current, Registers& registers) const {
        namespace core = wolvrix::lib::core;
        namespace grh = wolvrix::lib::dialect::grh;
        std::vector<core::OperationId> writers;
        for (const auto operation : graph_.operations()) {
            if (grh::isRegisterWritePortKind(graph_.opKind(operation))) writers.push_back(operation);
        }
        std::ranges::sort(writers, {}, [&](const auto writer) {
            return core::readAttribute<int64_t>(graph_, writer, "writerOrder").value();
        });
        const auto control = [&](core::ValueId value, const Inputs& inputs) {
            const auto bits = evaluate(value, inputs, registers);
            node_test::require(bits.getBitWidth() == 1 && !bits.hasUnknown(),
                               "four-state fixture expects a known bit control");
            return static_cast<bool>(bits[0]);
        };

        auto next = registers;
        for (const auto writer : writers) {
            const auto kind = graph_.opKind(writer);
            const bool masked = kind == grh::op::registerWriteArrayMaskPort;
            const bool indexed = masked || kind == grh::op::registerWriteArrayPort;
            node_test::require(indexed || kind == grh::op::registerWritePort,
                               "unsupported four-state fixture writer");
            const std::size_t dataIndex = indexed ? 2 : 1;
            const auto operands = graph_.opOperands(writer);
            const auto edges = core::readAttribute<std::vector<std::string>>(graph_, writer, "eventEdge").value();
            const auto eventStart = grh::firstEventOperandIndex(graph_, writer);
            node_test::require(eventStart == dataIndex + (masked ? 2 : 1) && !edges.empty() &&
                               operands.size() == *eventStart + edges.size(),
                               "four-state fixture has a malformed writer");
            bool triggered = false;
            for (std::size_t event = 0; event < edges.size(); ++event) {
                node_test::require(edges[event] == "posedge", "four-state fixture expects rising edges");
                const auto signal = operands[*eventStart + event];
                triggered |= !control(signal, previous) && control(signal, current);
            }
            if (!triggered || !control(operands[0], current)) continue;

            const auto symbol = registerSymbol(writer);
            auto& packed = next.at(symbol);
            const auto type = grh::stateLogicalType(graph_, graph_.findOperation(symbol));
            const auto width = indexed ? type.leafWidth() : type.width;
            const auto offset = indexed ? rowOffset(type, evaluate(operands[1], current, registers))
                                        : std::optional<int32_t>{0};
            if (!offset) continue;
            const auto low = *offset;
            auto payload = evaluate(operands[dataIndex], current, registers);
            node_test::require(payload.getBitWidth() == static_cast<unsigned>(width),
                               "four-state fixture writer payload has the wrong width");
            if (masked) {
                const auto mask = evaluate(operands[dataIndex + 1], current, registers);
                node_test::require(mask.getBitWidth() == payload.getBitWidth() && !mask.hasUnknown(),
                                   "four-state fixture expects a known mask of payload width");
                std::vector<slang::SVInt> bits;
                for (int32_t bit = width - 1; bit >= 0; --bit) {
                    bits.push_back(static_cast<bool>(mask[bit]) ? payload.slice(bit, bit)
                                                                : packed.slice(low + bit, low + bit));
                }
                payload = slang::SVInt::concat(bits);
            }
            std::vector<slang::SVInt> parts;
            const auto end = low + width;
            if (end < type.width) parts.push_back(packed.slice(type.width - 1, end));
            parts.push_back(std::move(payload));
            if (low > 0) parts.push_back(packed.slice(low - 1, 0));
            packed = slang::SVInt::concat(parts);
            packed.setSigned(type.isSigned);
        }
        registers = std::move(next);
    }

private:
    std::string registerSymbol(wolvrix::lib::core::OperationId operation) const {
        return wolvrix::lib::core::readAttribute<std::string>(graph_, operation, "regSymbol").value();
    }

    static std::optional<int32_t> rowOffset(const wolvrix::lib::core::LogicalType& type,
                                            const slang::SVInt& address) {
        const auto index = address.as<uint64_t>();
        node_test::require(type.shape.size() == 1 && index, "four-state fixture expects a known rank-one index");
        if (*index >= static_cast<uint64_t>(type.shape.front())) return std::nullopt;
        return static_cast<int32_t>(*index) * type.leafWidth();
    }

    const wolvrix::lib::core::Graph& graph_;
};

} // namespace firrtl_test

#endif
