#ifndef WOLVRIX_FIRRTL_FOUR_STATE_FIXTURE_HPP
#define WOLVRIX_FIRRTL_FOUR_STATE_FIXTURE_HPP

#include "core/attributes.hpp"
#include "dialect/grh/comb_array_update.hpp"
#include "dialect/grh/ops.hpp"
#include "node_test_fixture.hpp"
#include "slang/numeric/SVInt.h"

#include <algorithm>
#include <unordered_map>

namespace firrtl_test {

// Evaluates the combinational cones of the array-write and async-reset fixtures.
// The writer trace supplies the current state for register reads.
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
        case grh::op::sliceStatic:
            result = operands.front().slice(
                core::readAttribute<int64_t>(graph_, operation, "sliceEnd").value(),
                core::readAttribute<int64_t>(graph_, operation, "sliceStart").value());
            break;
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
            result = registers.at(core::readAttribute<std::string>(graph_, operation, "regSymbol").value());
            break;
        default:
            throw std::runtime_error("unexpected four-state fixture operation: " + std::string(core::toString(kind)));
        }
        result = result.resize(width);
        result.setSigned(isSigned);
        return result;
    }

private:
    const wolvrix::lib::core::Graph& graph_;
};

} // namespace firrtl_test

#endif
