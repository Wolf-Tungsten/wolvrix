#include "core/wolvrix.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "core/transform.hpp"
#include "transform/memory_init_check.hpp"
#include "transform/memory_read_retime.hpp"
#include "ingest/node_attributes.hpp"

#include "slang/numeric/SVInt.h"

#include <iostream>
#include <string>
#include <vector>

using namespace wolvrix::lib::core;
using namespace wolvrix::lib::transform;

namespace
{
    int fail(const std::string &message)
    {
        std::cerr << "[transform-memory-read-retime] " << message << '\n';
        return 1;
    }

    ValueId makeConst(Graph &graph,
                      const std::string &valueName,
                      const std::string &opName,
                      int32_t width,
                      bool isSigned,
                      const std::string &literal)
    {
        const SymbolId valueSym = graph.internSymbol(valueName);
        const SymbolId opSym = graph.internSymbol(opName);
        const ValueId value = graph.createValue(valueSym, width, isSigned);
        const OperationId op = graph.createOperation(::wolvrix::lib::dialect::grh::op::constant, opSym);
        graph.addResult(op, value);
        graph.setAttr(op, "constValue", literal);
        return value;
    }

    std::size_t countOps(const Graph &graph, OperationKind kind)
    {
        std::size_t count = 0;
        for (const OperationId opId : graph.operations())
        {
            if (graph.getOperation(opId).kind() == kind)
            {
                ++count;
            }
        }
        return count;
    }

    // Scalar (non-array) registers only; the array register playing the
    // retired kMemory role carries a shape attr and is not counted.
    std::size_t countScalarRegisters(const Graph &graph)
    {
        std::size_t count = 0;
        for (const OperationId opId : graph.operations())
        {
            const Operation op = graph.getOperation(opId);
            if (op.kind() == ::wolvrix::lib::dialect::grh::op::registerDecl && !op.attr("shape").has_value())
            {
                ++count;
            }
        }
        return count;
    }

    Graph &buildBaseReadPath(Design &design,
                             bool withMemoryWrite,
                             bool secondMemoryWrite,
                             bool withAddrInit = true)
    {
        Graph &graph = design.createGraph(withMemoryWrite ? "simple_ram" : "simple_rom");
        ::wolvrix::lib::dialect::grh::WriterOrder writerOrder;

        ValueId clk = graph.createValue(1, false);
        graph.bindInputPort("clk", clk);
        ValueId en = graph.createValue(1, false);
        graph.bindInputPort("en", en);
        ValueId addrD = graph.createValue(2, false);
        graph.bindInputPort("addr_d", addrD);

        const ValueId memMask = makeConst(graph, "mem_mask", "mem_mask_op", 8, false, "8'hff");

        const SymbolId memSym = graph.internSymbol("mem0");
        const OperationId mem = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl, memSym);
        ::wolvrix::lib::dialect::grh::setStateLogicalType(graph, mem, {ValueType::Logic, 32, false, LogicDomain::FourState, {4}});
        ::wolvrix::lib::dialect::grh::setStateInitSpec(graph, mem, {
            {::wolvrix::lib::dialect::grh::InitKind::Fill, "8'h11"},
            {::wolvrix::lib::dialect::grh::InitKind::Fill, "8'h34", {}, {}, 1, 1},
            {::wolvrix::lib::dialect::grh::InitKind::Fill, "8'hff", {}, {}, 1, 0},
        });

        const SymbolId regSym = graph.internSymbol("addr_q");
        const OperationId reg = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl, regSym);
        ::wolvrix::lib::dialect::grh::setStateLogicalType(graph, reg, {ValueType::Logic, 2, false});
        if (withAddrInit)
        {
            ::wolvrix::lib::dialect::grh::setStateInitSpec(graph, reg, {{::wolvrix::lib::dialect::grh::InitKind::Constant, "2'd1"}});
        }

        const OperationId regWrite = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerWritePort,
                                                           graph.internSymbol("addr_q_write"));
        graph.setAttr(regWrite, "regSymbol", std::string("addr_q"));
        writerOrder.assign(graph, regWrite, "addr_q");
        graph.setAttr(regWrite, "eventEdge", std::vector<std::string>{"posedge"});
        graph.addOperand(regWrite, en);
        graph.addOperand(regWrite, addrD);
        graph.addOperand(regWrite, clk);

        const OperationId regRead = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerReadPort,
                                                          graph.internSymbol("addr_q_read"));
        graph.setAttr(regRead, "regSymbol", std::string("addr_q"));
        ValueId addrQ = graph.createValue(graph.internSymbol("addr_q_val"), 2, false);
        graph.addResult(regRead, addrQ);

        const OperationId memRead = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerReadArrayPort,
                                                          graph.internSymbol("mem0_read"));
        graph.setAttr(memRead, "regSymbol", std::string("mem0"));
        graph.addOperand(memRead, addrQ);
        ValueId data = graph.createValue(graph.internSymbol("data"), 8, false);
        graph.addResult(memRead, data);
        graph.bindOutputPort("data", data);

        if (withMemoryWrite)
        {
            ValueId wen = graph.createValue(1, false);
            graph.bindInputPort("wen", wen);
            ValueId waddr = graph.createValue(2, false);
            graph.bindInputPort("waddr", waddr);
            ValueId wdata = graph.createValue(8, false);
            graph.bindInputPort("wdata", wdata);

            const OperationId memWrite = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort,
                                                               graph.internSymbol("mem0_write"));
            graph.setAttr(memWrite, "regSymbol", std::string("mem0"));
            writerOrder.assign(graph, memWrite, "mem0");
            graph.setAttr(memWrite, "eventEdge", std::vector<std::string>{"posedge"});
            graph.addOperand(memWrite, wen);
            graph.addOperand(memWrite, waddr);
            graph.addOperand(memWrite, wdata);
            graph.addOperand(memWrite, memMask);
            graph.addOperand(memWrite, clk);

            if (secondMemoryWrite)
            {
                ValueId wen2 = graph.createValue(1, false);
                graph.bindInputPort("wen2", wen2);
                ValueId waddr2 = graph.createValue(2, false);
                graph.bindInputPort("waddr2", waddr2);
                ValueId wdata2 = graph.createValue(8, false);
                graph.bindInputPort("wdata2", wdata2);

                const OperationId memWrite2 = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort,
                                                                    graph.internSymbol("mem0_write_2"));
                graph.setAttr(memWrite2, "regSymbol", std::string("mem0"));
                writerOrder.assign(graph, memWrite2, "mem0");
                graph.setAttr(memWrite2, "eventEdge", std::vector<std::string>{"posedge"});
                graph.addOperand(memWrite2, wen2);
                graph.addOperand(memWrite2, waddr2);
                graph.addOperand(memWrite2, wdata2);
                graph.addOperand(memWrite2, memMask);
                graph.addOperand(memWrite2, clk);
            }
        }

        return graph;
    }
} // namespace

int main()
{
    // A tagged read replaced by retiming must keep its root on the new
    // output view, for both ROM and RAM paths.
    for (const bool ram : {false, true})
    for (const bool frozen : {false, true})
    {
        Design design;
        Graph &graph = buildBaseReadPath(design, ram, false);
        namespace node = wolvrix::lib::ingest::node;
        const auto identity = node::key({"fixture", "Circuit", graph.symbol(), {}, "read", {}});
        const auto oldResult = graph.outputPortValue("data");
        node::write(graph, graph.valueDef(oldResult), {{identity}, {{identity, 0}}, {identity}});
        node::establishInventory(graph);
        if (frozen) graph.freeze();
        PassManager manager; manager.addPass(std::make_unique<MemoryReadRetimePass>());
        PassDiagnostics diagnostics;
        const auto result = manager.run(design, diagnostics);
        const auto inspection = node::inspect(graph);
        if (!result.success || !result.changed || !inspection.errors.empty() || inspection.nodes.size() != 1 ||
            inspection.nodes[0].roots.size() != 1 || inspection.nodes[0].roots[0].value != graph.outputPortValue("data"))
            return fail("retiming lost the source node result mapping");
    }
    {
        Design design;
        Graph &graph = buildBaseReadPath(design, false, false);

        PassManager manager;
        manager.addPass(std::make_unique<MemoryInitCheckPass>());
        manager.addPass(std::make_unique<MemoryReadRetimePass>());
        PassDiagnostics diags;
        PassManagerResult result = manager.run(design, diags);

        if (!result.success || diags.hasError())
        {
            return fail("ROM case should succeed");
        }
        if (!result.changed)
        {
            return fail("ROM case should change graph");
        }
        if (graph.findOperation("addr_q").valid())
        {
            return fail("ROM case should remove original address register");
        }
        if (countScalarRegisters(graph) != 1)
        {
            return fail("ROM case should leave exactly one scalar register");
        }
        const auto dataRegister = graph.findOperation("mem0$retime_data");
        const auto init = ::wolvrix::lib::dialect::grh::explicitStateInitSpec(graph, dataRegister);
        if (init.size() != 1 || init.front().kind != ::wolvrix::lib::dialect::grh::InitKind::Constant ||
            slang::SVInt::fromString(init.front().value).as<unsigned>() != 0x34)
        {
            return fail("ROM case should initialize the data register with the selected memory row");
        }
        const ValueId out = graph.outputPortValue("data");
        if (!out.valid())
        {
            return fail("ROM case output port missing");
        }
        const OperationId outDef = graph.getValue(out).definingOp();
        if (!outDef.valid() || graph.getOperation(outDef).kind() != ::wolvrix::lib::dialect::grh::op::registerReadPort)
        {
            return fail("ROM case output should come from register read port");
        }
    }

    {
        Design design;
        Graph &graph = buildBaseReadPath(design, false, false, false);

        PassManager manager;
        manager.addPass(std::make_unique<MemoryReadRetimePass>());
        PassDiagnostics diags;
        PassManagerResult result = manager.run(design, diags);

        if (!result.success || diags.hasError())
        {
            return fail("ROM case without address init should still succeed");
        }
        if (!result.changed)
        {
            return fail("ROM case without address init should still change graph");
        }
        if (graph.findOperation("addr_q").valid())
        {
            return fail("ROM case without address init should still remove original address register");
        }
        if (!::wolvrix::lib::dialect::grh::explicitStateInitSpec(graph, graph.findOperation("mem0$retime_data")).empty())
        {
            return fail("ROM case without address init should leave the data register uninitialized");
        }
    }

    {
        Design design;
        Graph &graph = buildBaseReadPath(design, false, false);
        const auto memory = graph.findOperation("mem0");
        graph.eraseAttr(memory, "initSpecValues");

        PassManager manager;
        manager.addPass(std::make_unique<MemoryInitCheckPass>());
        PassDiagnostics diagnostics;
        if (manager.run(design, diagnostics).success || !diagnostics.hasError())
        {
            return fail("memory init check should reject an incomplete InitSpec");
        }
    }

    {
        Design design;
        Graph &graph = buildBaseReadPath(design, true, false);

        PassManager manager;
        manager.addPass(std::make_unique<MemoryReadRetimePass>());
        PassDiagnostics diags;
        PassManagerResult result = manager.run(design, diags);

        if (!result.success || diags.hasError())
        {
            return fail("simple RAM case should succeed");
        }
        if (!result.changed)
        {
            return fail("simple RAM case should change graph");
        }
        if (!graph.findOperation("addr_q").valid())
        {
            return fail("simple RAM case should keep original address register as shadow state");
        }
        if (countScalarRegisters(graph) != 2)
        {
            return fail("simple RAM case should contain address and data registers");
        }
        if (countOps(graph, ::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort) != 1)
        {
            return fail("simple RAM case should preserve the original memory write port");
        }
        if (countOps(graph, ::wolvrix::lib::dialect::grh::op::logicAnd) == 0 || countOps(graph, ::wolvrix::lib::dialect::grh::op::logicOr) == 0)
        {
            return fail("simple RAM case should build write-hit refresh logic");
        }
        const ValueId out = graph.outputPortValue("data");
        const OperationId outDef = graph.getValue(out).definingOp();
        if (!outDef.valid() || graph.getOperation(outDef).kind() != ::wolvrix::lib::dialect::grh::op::registerReadPort)
        {
            return fail("simple RAM case output should come from register read port");
        }
    }

    {
        Design design;
        Graph &graph = buildBaseReadPath(design, true, true);

        PassManager manager;
        manager.addPass(std::make_unique<MemoryReadRetimePass>());
        PassDiagnostics diags;
        PassManagerResult result = manager.run(design, diags);

        if (!result.success || diags.hasError())
        {
            return fail("multi-write skip case should not fail");
        }
        if (result.changed)
        {
            return fail("multi-write memory should be skipped");
        }
        const ValueId out = graph.outputPortValue("data");
        const OperationId outDef = graph.getValue(out).definingOp();
        if (!outDef.valid() || graph.getOperation(outDef).kind() != ::wolvrix::lib::dialect::grh::op::registerReadArrayPort)
        {
            return fail("multi-write skip case should leave original memory read path intact");
        }
    }

    // The ROM retime erases the address register, so a declared address
    // register must block the rewrite instead of silently losing the anchor.
    {
        Design design;
        Graph &graph = buildBaseReadPath(design, false, false);
        const OperationId addrReg = graph.findOperation("addr_q");
        if (!addrReg.valid())
        {
            return fail("fixture is missing the address register");
        }
        graph.addDeclaredSymbol(graph.getOperation(addrReg).symbol());

        PassManager manager;
        manager.addPass(std::make_unique<MemoryReadRetimePass>());
        PassDiagnostics diags;
        PassManagerResult result = manager.run(design, diags);

        if (!result.success || diags.hasError())
        {
            return fail("declared ROM case should succeed");
        }
        if (result.changed)
        {
            return fail("declared address register must block the ROM retime");
        }
        if (!graph.findOperation("addr_q").valid())
        {
            return fail("declared address register was erased");
        }
        if (!graph.validateDeclaredSymbols().empty())
        {
            return fail("declared ROM case broke declared symbol resolution");
        }
    }

    // Control: with declaration retention off, the same graph retimes and the
    // erased register leaves the declared set (no dangling anchor).
    {
        Design design;
        Graph &graph = buildBaseReadPath(design, false, false);
        const OperationId addrReg = graph.findOperation("addr_q");
        if (!addrReg.valid())
        {
            return fail("control fixture is missing the address register");
        }
        graph.addDeclaredSymbol(graph.getOperation(addrReg).symbol());

        PassManager manager;
        manager.options().keepDeclaredSymbols = false;
        manager.addPass(std::make_unique<MemoryReadRetimePass>());
        PassDiagnostics diags;
        PassManagerResult result = manager.run(design, diags);

        if (!result.success || diags.hasError())
        {
            return fail("declared-off ROM control case should succeed");
        }
        if (!result.changed)
        {
            return fail("declared-off control case should retime");
        }
        if (graph.findOperation("addr_q").valid())
        {
            return fail("declared-off control case should erase the address register");
        }
        if (!graph.validateDeclaredSymbols().empty())
        {
            return fail("erasing the declared register left a dangling anchor");
        }
    }

    return 0;
}
