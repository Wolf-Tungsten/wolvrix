#ifndef WOLVRIX_TEST_GRHSIM_STATE_FIXTURE_HPP
#define WOLVRIX_TEST_GRHSIM_STATE_FIXTURE_HPP

#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"

namespace grhsim_test {
using namespace wolvrix::lib::core;
namespace grh = wolvrix::lib::dialect::grh;

struct StateFixture {
    inline static const LogicalType bit{ValueType::Logic, 1, false, LogicDomain::TwoState, {}};
    inline static const LogicalType byte{ValueType::Logic, 8, false, LogicDomain::TwoState, {}};

    explicit StateFixture(Design& design) : graph(design.createGraph("dut"))
    {
        design.markAsTop("dut");
    }

    OperationId op(OperationKind kind, std::string_view name, std::initializer_list<ValueId> inputs,
                   ValueId result = {})
    {
        const auto id = graph.createOperation(kind, graph.internSymbol(name));
        for (const auto input : inputs) graph.addOperand(id, input);
        if (result) graph.addResult(id, result);
        return id;
    }

    ValueId input(std::string_view name, const LogicalType& type = bit)
    {
        const auto id = graph.createValue(graph.internSymbol(name), type);
        graph.bindInputPort(name, id);
        return id;
    }

    ValueId literal(std::string_view name, const LogicalType& type, std::string bits)
    {
        const auto id = graph.createTemporaryValue(type);
        graph.setAttr(op(grh::op::constant, name, {}, id), "constValue", std::move(bits));
        return id;
    }

    OperationId reg(std::string_view name, std::string initial = "8'h00", const LogicalType& type = byte)
    {
        const auto id = op(grh::op::registerDecl, name, {});
        grh::setStateLogicalType(graph, id, type);
        grh::setStateInitSpec(graph, id, {{grh::InitKind::Constant, std::move(initial)}});
        return id;
    }

    ValueId read(std::string_view name, std::initializer_list<ValueId> indices = {}, bool output = true)
    {
        const auto id = graph.createTemporaryValue(byte);
        const auto kind = indices.size() ? grh::op::registerReadArrayPort : grh::op::registerReadPort;
        graph.setAttr(op(kind, std::string(name) + "_read", indices, id), "regSymbol", std::string(name));
        if (output) graph.bindOutputPort(name, id);
        return id;
    }

    void write(std::string_view name, std::string_view state, int64_t order,
               std::initializer_list<ValueId> operands, OperationKind kind = grh::op::registerWritePort)
    {
        const auto id = op(kind, name, operands);
        graph.setAttr(id, "regSymbol", std::string(state));
        graph.setAttr(id, "writerOrder", order);
        graph.setAttr(id, "eventEdge", std::vector<std::string>{"posedge"});
    }

    Graph& graph;
};

} // namespace grhsim_test
#endif
