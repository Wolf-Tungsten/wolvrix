#include "core/wolvrix.hpp"
#include "core/detail/rewrite_provenance.hpp"
#include "dialect/grh/ops.hpp"
#include "transform/redundant_elim.hpp"
#include "transform/simplify.hpp"
#include "transform/verify.hpp"
#include "transform/const_fold.hpp"
#include "core/transform.hpp"
#include "ingest/node_attributes.hpp"
#include "slang/numeric/SVInt.h"

#include <algorithm>
#include <array>
#include <initializer_list>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

using namespace wolvrix::lib::transform;
using namespace wolvrix::lib::core;

namespace
{

    int fail(const std::string &message)
    {
        std::cerr << "[redundant-elim-tests] " << message << '\n';
        return 1;
    }

    namespace op = wolvrix::lib::dialect::grh::op;

    struct SlicePiece
    {
        std::size_t source;
        int32_t low;
        int32_t high;
    };

    slang::SVInt readConcatTestValue(const Graph &graph, ValueId value,
                                     const std::array<slang::SVInt, 2> &inputs)
    {
        const OperationId def = graph.valueDef(value);
        slang::SVInt result;
        if (graph.valueIsInput(value))
        {
            result = inputs[graph.inputPortValue("x") == value ? 0 : 1];
        }
        else if (graph.opKind(def) == op::sliceStatic)
        {
            const auto slice = graph.getOperation(def);
            const auto low = static_cast<int32_t>(std::get<int64_t>(*slice.attr("sliceStart")));
            const auto high = static_cast<int32_t>(std::get<int64_t>(*slice.attr("sliceEnd")));
            result = readConcatTestValue(graph, slice.operands()[0], inputs).slice(high, low);
        }
        else if (graph.opKind(def) == op::concat)
        {
            std::vector<slang::SVInt> operands;
            for (const auto operand : graph.opOperands(def))
                operands.push_back(readConcatTestValue(graph, operand, inputs));
            result = slang::SVInt::concat(operands);
        }
        else
        {
            throw std::runtime_error("unexpected operation in concat slice regression");
        }
        result = result.resize(graph.valueWidth(value));
        result.setSigned(graph.valueSigned(value));
        return result;
    }

    void checkConcatSlices(const std::string &name, int32_t width,
                           std::initializer_list<SlicePiece> pieces, std::size_t expectedOperands,
                           bool signedSource, bool shapedSource = false,
                           LogicDomain domain = LogicDomain::FourState)
    {
        Design design;
        auto &graph = design.createGraph("concat_slices");
        const std::array<int64_t, 1> shape{2};
        const auto sourceShape = shapedSource ? std::span<const int64_t>{shape} : std::span<const int64_t>{};
        const std::array sources{
            graph.createValue(graph.internSymbol("x"), width, signedSource, ValueType::Logic, sourceShape, domain),
            graph.createValue(graph.internSymbol("y"), width, signedSource, ValueType::Logic, sourceShape, domain)};
        graph.bindInputPort("x", sources[0]);
        graph.bindInputPort("y", sources[1]);
        const auto concat = graph.createOperation(op::concat);
        int32_t resultWidth = 0;
        ValueId tap{};
        for (const auto &piece : pieces)
        {
            const auto pieceWidth = piece.high - piece.low + 1;
            const auto value = !tap.valid()
                ? graph.createValue(graph.internSymbol("tap"), pieceWidth, false, ValueType::Logic, {}, domain)
                : graph.createTemporaryValue(pieceWidth, false, ValueType::Logic, {}, domain);
            const auto slice = graph.createOperation(op::sliceStatic);
            graph.addOperand(slice, sources[piece.source]);
            graph.addResult(slice, value);
            graph.setAttr(slice, "sliceStart", int64_t{piece.low});
            graph.setAttr(slice, "sliceEnd", int64_t{piece.high});
            graph.addOperand(concat, value);
            if (!tap.valid())
                tap = value;
            resultWidth += pieceWidth;
        }
        graph.addDeclaredSymbol(graph.valueSymbol(tap));
        graph.bindOutputPort("tap", tap);
        const auto joinedName = graph.internSymbol("joined");
        const auto joined = graph.createValue(joinedName, resultWidth, false, ValueType::Logic, {}, domain);
        graph.addDeclaredSymbol(joinedName);
        graph.addResult(concat, joined);
        graph.bindOutputPort("joined", joined);

        const auto literal = [=](std::string_view pattern)
        {
            std::string text = std::to_string(width) + "'b";
            for (int32_t bit = 0; bit < width; ++bit)
                text += pattern[bit % pattern.size()];
            return slang::SVInt::fromString(text);
        };
        const std::array inputs{
            std::array{literal("1100101"), literal("0110100")},
            std::array{literal(domain == LogicDomain::TwoState ? "01110" : "01zx0"),
                       literal(domain == LogicDomain::TwoState ? "10001" : "z10x1")}};
        std::array<std::array<slang::SVInt, 2>, 2> expected;
        for (std::size_t i = 0; i < inputs.size(); ++i)
            expected[i] = {readConcatTestValue(graph, joined, inputs[i]),
                           readConcatTestValue(graph, tap, inputs[i])};

        PassManager redundant;
        redundant.options().keepDeclaredSymbols = true;
        redundant.addPass(std::make_unique<RedundantElimPass>());
        PassDiagnostics diagnostics;
        if (!redundant.run(design, diagnostics).success || diagnostics.hasError() ||
            graph.opOperands(concat).size() != expectedOperands)
            throw std::runtime_error(name + ": wrong number of operands after coalescing");
        if (expectedOperands == 1)
        {
            const auto merged = graph.opOperands(concat)[0];
            if (graph.valueDomain(merged) != domain || !graph.valueShape(merged).empty() ||
                (resultWidth == width && merged != sources[0]) ||
                (resultWidth != width && graph.opKind(graph.valueDef(merged)) != op::sliceStatic))
                throw std::runtime_error(name + ": wrong merged value");
        }

        PassManager simplify;
        simplify.options().keepDeclaredSymbols = true;
        simplify.addPass(std::make_unique<SimplifyPass>());
        simplify.addPass(std::make_unique<GrhVerifyPass>());
        if (!simplify.run(design, diagnostics).success || diagnostics.hasError() ||
            simplify.run(design, diagnostics).changed)
            throw std::runtime_error(name + ": simplify or verification failed to reach a fixed point");
        if (graph.outputPortValue("joined") != joined || graph.outputPortValue("tap") != tap ||
            graph.valueSigned(joined) || !graph.isDeclaredSymbol(joinedName))
            throw std::runtime_error(name + ": observable values changed");
        for (std::size_t i = 0; i < inputs.size(); ++i)
        {
            if (!exactlyEqual(readConcatTestValue(graph, joined, inputs[i]), expected[i][0]) ||
                !exactlyEqual(readConcatTestValue(graph, tap, inputs[i]), expected[i][1]))
                throw std::runtime_error(name + ": output bit pattern changed");
        }
    }

} // namespace

int main()
{
    try
    {
        for (const bool isSigned : {false, true})
        {
            checkConcatSlices("wide whole", 129, {{0, 97, 128}, {0, 65, 96}, {0, 33, 64}, {0, 0, 32}}, 1, isSigned);
            checkConcatSlices("partial", 66, {{0, 40, 64}, {0, 20, 39}, {0, 9, 19}}, 1, isSigned);
            checkConcatSlices("two sources", 32, {{0, 8, 15}, {0, 0, 7}, {1, 16, 31}, {1, 0, 15}}, 2, isSigned);
            checkConcatSlices("gap", 32, {{0, 24, 31}, {0, 8, 15}, {0, 0, 7}}, 2, isSigned);
            checkConcatSlices("reversed", 32, {{0, 0, 7}, {0, 8, 15}, {0, 16, 23}}, 3, isSigned);
            checkConcatSlices("overlap", 32, {{0, 8, 15}, {0, 0, 9}}, 2, isSigned);
            checkConcatSlices("repeated", 32, {{0, 0, 7}, {0, 0, 7}}, 2, isSigned);
            checkConcatSlices("different sources", 32, {{0, 8, 15}, {1, 0, 7}}, 2, isSigned);
        }
        checkConcatSlices("shaped source", 32, {{0, 16, 31}, {0, 0, 15}}, 2, false, true);
        checkConcatSlices("two-state partial", 32, {{0, 16, 23}, {0, 8, 15}}, 1, false, false,
                          LogicDomain::TwoState);
    }
    catch (const std::exception &error)
    {
        return fail(error.what());
    }

    wolvrix::lib::core::Design design;
    wolvrix::lib::core::Graph &graph = design.createGraph("g");

    const wolvrix::lib::core::SymbolId resetSym = graph.internSymbol("reset");
    wolvrix::lib::core::ValueId reset = graph.createValue(resetSym, 1, false);
    graph.bindInputPort("reset", reset);

    wolvrix::lib::core::ValueId notReset = graph.createValue(graph.internSymbol("not_reset"), 1, false);
    wolvrix::lib::core::OperationId notOp =
        graph.createOperation(::wolvrix::lib::dialect::grh::op::logicNot,
                              graph.internSymbol("not_op"));
    graph.addOperand(notOp, reset);
    graph.addResult(notOp, notReset);

    wolvrix::lib::core::ValueId guard = graph.createValue(graph.internSymbol("guard"), 1, false);
    wolvrix::lib::core::OperationId orOp =
        graph.createOperation(::wolvrix::lib::dialect::grh::op::logicOr,
                              graph.internSymbol("or_op"));
    graph.addOperand(orOp, reset);
    graph.addOperand(orOp, notReset);
    graph.addResult(orOp, guard);

    const std::string outName = "out";
    graph.bindOutputPort(outName, guard);

    PassManager manager;
    manager.addPass(std::make_unique<RedundantElimPass>());

    PassDiagnostics diags;
    PassManagerResult res{};
    try
    {
        res = manager.run(design, diags);
    }
    catch (const std::exception &ex)
    {
        return fail(std::string("Exception during run: ") + ex.what());
    }
    if (!res.success || diags.hasError())
    {
        return fail("Expected redundant elimination to succeed");
    }
    if (!res.changed)
    {
        return fail("Expected redundant elimination to report changes");
    }

    if (graph.findOperation("or_op").valid())
    {
        return fail("or_op should be removed");
    }

    wolvrix::lib::core::ValueId outValueId = wolvrix::lib::core::ValueId::invalid();
    for (const auto &port : graph.outputPorts())
    {
        if (port.name == outName)
        {
            outValueId = port.value;
            break;
        }
    }
    if (!outValueId.valid())
    {
        return fail("Output port not found");
    }

    wolvrix::lib::core::Value outValue = graph.getValue(outValueId);
    wolvrix::lib::core::OperationId defOpId = outValue.definingOp();
    if (!defOpId.valid())
    {
        return fail("Output should be driven by a constant");
    }
    wolvrix::lib::core::Operation defOp = graph.getOperation(defOpId);
    if (defOp.kind() != ::wolvrix::lib::dialect::grh::op::constant)
    {
        return fail("Output should be driven by grh.constant");
    }
    auto constAttr = defOp.attr("constValue");
    if (!constAttr)
    {
        return fail("Constant is missing constValue attribute");
    }
    const auto *literal = std::get_if<std::string>(&*constAttr);
    if (!literal || *literal != "1'b1")
    {
        return fail("Expected constValue to be 1'b1");
    }

    {
        wolvrix::lib::core::Design fillDesign;
        wolvrix::lib::core::Graph &fillGraph = fillDesign.createGraph("fill");

        wolvrix::lib::core::OperationId mem =
            fillGraph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl,
                                      fillGraph.internSymbol("mem"));
        fillGraph.setAttr(mem, "width", static_cast<int64_t>(32));
        fillGraph.setAttr(mem, "isSigned", false);
        fillGraph.setAttr(mem, "shape", std::vector<int64_t>{4});

        wolvrix::lib::core::ValueId cond = fillGraph.createValue(fillGraph.internSymbol("cond"), 1, false);
        wolvrix::lib::core::ValueId data = fillGraph.createValue(fillGraph.internSymbol("data"), 8, false);
        wolvrix::lib::core::ValueId clk = fillGraph.createValue(fillGraph.internSymbol("clk"), 1, false);
        fillGraph.bindInputPort("cond", cond);
        fillGraph.bindInputPort("data", data);
        fillGraph.bindInputPort("clk", clk);

        wolvrix::lib::core::OperationId fill =
            fillGraph.createOperation(::wolvrix::lib::dialect::grh::op::registerFillPort,
                                      fillGraph.internSymbol("fill"));
        fillGraph.addOperand(fill, cond);
        fillGraph.addOperand(fill, data);
        fillGraph.addOperand(fill, clk);
        fillGraph.setAttr(fill, "regSymbol", std::string("mem"));
        fillGraph.setAttr(fill, "eventEdge", std::vector<std::string>{"posedge"});

        PassManager fillManager;
        fillManager.addPass(std::make_unique<RedundantElimPass>());

        PassDiagnostics fillDiags;
        PassManagerResult fillRes{};
        try
        {
            fillRes = fillManager.run(fillDesign, fillDiags);
        }
        catch (const std::exception &ex)
        {
            return fail(std::string("Exception during fill run: ") + ex.what());
        }
        if (!fillRes.success || fillDiags.hasError())
        {
            return fail("Expected redundant elimination fill run to succeed");
        }
        if (!fillGraph.findOperation("fill").valid())
        {
            return fail("grh.registerFillPort must not be removed as redundant");
        }
    }

    {
        wolvrix::lib::core::Design declaredDesign;
        wolvrix::lib::core::Graph &declaredGraph = declaredDesign.createGraph("declared");

        const wolvrix::lib::core::SymbolId declResetSym = declaredGraph.internSymbol("reset");
        wolvrix::lib::core::ValueId declReset = declaredGraph.createValue(declResetSym, 1, false);
        declaredGraph.bindInputPort("reset", declReset);

        wolvrix::lib::core::ValueId declNotReset =
            declaredGraph.createValue(declaredGraph.internSymbol("not_reset"), 1, false);
        wolvrix::lib::core::OperationId declNotOp =
            declaredGraph.createOperation(::wolvrix::lib::dialect::grh::op::logicNot,
                                          declaredGraph.internSymbol("not_op"));
        declaredGraph.addOperand(declNotOp, declReset);
        declaredGraph.addResult(declNotOp, declNotReset);

        const wolvrix::lib::core::SymbolId declGuardSym = declaredGraph.internSymbol("guard");
        wolvrix::lib::core::ValueId declGuard = declaredGraph.createValue(declGuardSym, 1, false);
        declaredGraph.addDeclaredSymbol(declGuardSym);
        wolvrix::lib::core::OperationId declOrOp =
            declaredGraph.createOperation(::wolvrix::lib::dialect::grh::op::logicOr,
                                          declaredGraph.internSymbol("or_op"));
        declaredGraph.addOperand(declOrOp, declReset);
        declaredGraph.addOperand(declOrOp, declNotReset);
        declaredGraph.addResult(declOrOp, declGuard);

        PassManager declaredManager;
        declaredManager.addPass(std::make_unique<RedundantElimPass>());

        PassDiagnostics declaredDiags;
        PassManagerResult declaredRes{};
        try
        {
            declaredRes = declaredManager.run(declaredDesign, declaredDiags);
        }
        catch (const std::exception &ex)
        {
            return fail(std::string("Exception during declared run: ") + ex.what());
        }
        if (!declaredRes.success || declaredDiags.hasError())
        {
            return fail("Expected redundant elimination declared run to succeed");
        }
        if (!declaredGraph.findOperation("or_op").valid())
        {
            return fail("declared guard grh.logicOr must not be folded away");
        }
        const wolvrix::lib::core::ValueId guardAfter = declaredGraph.findValue("guard");
        if (!guardAfter.valid())
        {
            return fail("declared guard value must survive");
        }
        if (declaredGraph.getValue(guardAfter).definingOp() != declOrOp)
        {
            return fail("declared guard must stay driven by or_op");
        }
        const std::vector<std::string> issues = declaredGraph.validateDeclaredSymbols();
        if (!issues.empty())
        {
            return fail(std::string("declared symbols inconsistent after run: ") + issues.front());
        }
    }

    {
        wolvrix::lib::core::Design shapeDesign;
        auto &shapeGraph = shapeDesign.createGraph("shape_cse");
        const auto source = shapeGraph.createValue(shapeGraph.internSymbol("source"), 1, false);
        shapeGraph.bindInputPort("source", source);
        const auto flat = shapeGraph.createValue(shapeGraph.internSymbol("flat"), 1, false);
        const auto flatNot = shapeGraph.createOperation(::wolvrix::lib::dialect::grh::op::bitNot,
                                                        shapeGraph.makeInternalOpSym());
        shapeGraph.addOperand(flatNot, source);
        shapeGraph.addResult(flatNot, flat);
        const std::array<int64_t, 1> one{1};
        const auto shaped = shapeGraph.createValue(shapeGraph.internSymbol("shaped"), 1, false,
                                                    wolvrix::lib::core::ValueType::Logic, one);
        const auto shapedNot = shapeGraph.createOperation(::wolvrix::lib::dialect::grh::op::bitNot,
                                                          shapeGraph.makeInternalOpSym());
        shapeGraph.addOperand(shapedNot, source);
        shapeGraph.addResult(shapedNot, shaped);
        const auto mem = shapeGraph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl,
                                                    shapeGraph.internSymbol("mem"));
        shapeGraph.setAttr(mem, "width", int64_t{2});
        shapeGraph.setAttr(mem, "isSigned", false);
        shapeGraph.setAttr(mem, "shape", std::vector<int64_t>{2});
        const auto readValue = shapeGraph.createValue(shapeGraph.internSymbol("read"), 1, false);
        const auto read = shapeGraph.createOperation(::wolvrix::lib::dialect::grh::op::registerReadArrayPort,
                                                     shapeGraph.makeInternalOpSym());
        shapeGraph.addOperand(read, flat);
        shapeGraph.addResult(read, readValue);
        shapeGraph.setAttr(read, "regSymbol", std::string("mem"));
        shapeGraph.bindOutputPort("read", readValue);
        const auto sliceValue = shapeGraph.createValue(shapeGraph.internSymbol("slice"), 1, false);
        const auto slice = shapeGraph.createOperation(::wolvrix::lib::dialect::grh::op::sliceArray,
                                                      shapeGraph.makeInternalOpSym());
        shapeGraph.addOperand(slice, shaped);
        shapeGraph.addOperand(slice, source);
        shapeGraph.addResult(slice, sliceValue);
        shapeGraph.bindOutputPort("slice", sliceValue);

        PassManager shapeManager;
        shapeManager.addPass(std::make_unique<RedundantElimPass>());
        PassDiagnostics shapeDiagnostics;
        const PassManagerResult shapeResult = shapeManager.run(shapeDesign, shapeDiagnostics);
        if (!shapeResult.success || shapeDiagnostics.hasError() ||
            !shapeGraph.valueShape(flat).empty() || shapeGraph.valueShape(shaped).size() != 1 ||
            shapeGraph.opOperands(read)[0] != flat || shapeGraph.opOperands(slice)[0] != shaped)
            return fail("CSE merged flat index and shaped array values");
    }

    // Regression (CASE_009): a grh.assign across a shape boundary is an aggregate
    // pack/unpack, not a pure rename. Inlining it would backfill the aggregate
    // shape onto the flat destination via replaceResult, corrupting an output
    // port's declared type.
    {
        wolvrix::lib::core::Design portDesign;
        auto &portGraph = portDesign.createGraph("assign_shape_port");
        const auto reg = portGraph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl,
                                                   portGraph.internSymbol("pri"));
        portGraph.setAttr(reg, "width", int64_t{4});
        portGraph.setAttr(reg, "isSigned", false);
        portGraph.setAttr(reg, "shape", std::vector<int64_t>{2});
        const std::array<int64_t, 1> aggShape{2};
        const auto agg = portGraph.createValue(portGraph.internSymbol("_val_agg"), 4, false,
                                               wolvrix::lib::core::ValueType::Logic, aggShape);
        const auto read = portGraph.createOperation(::wolvrix::lib::dialect::grh::op::registerReadPort,
                                                    portGraph.makeInternalOpSym());
        portGraph.setAttr(read, "regSymbol", std::string("pri"));
        portGraph.addResult(read, agg);
        const auto flatOut = portGraph.createValue(portGraph.internSymbol("flat_out"), 4, false);
        const auto pack = portGraph.createOperation(::wolvrix::lib::dialect::grh::op::assign,
                                                    portGraph.internSymbol("pack"));
        portGraph.addOperand(pack, agg);
        portGraph.addResult(pack, flatOut);
        portGraph.bindOutputPort("flat_out", flatOut);

        PassManager portManager;
        portManager.addPass(std::make_unique<RedundantElimPass>());
        PassDiagnostics portDiagnostics;
        const PassManagerResult portResult = portManager.run(portDesign, portDiagnostics);
        if (!portResult.success || portDiagnostics.hasError())
            return fail("assign pack run failed");
        if (!portGraph.findOperation("pack").valid())
            return fail("aggregate pack assign into output port must not be inlined");
        if (!portGraph.valueShape(flatOut).empty())
            return fail("output port value must stay flat");
        const wolvrix::lib::core::ValueId portValue = portGraph.outputPorts().front().value;
        if (portValue != flatOut)
            return fail("output port must stay bound to the flat assign result");
    }

    {
        wolvrix::lib::core::Design tempDesign;
        auto &tempGraph = tempDesign.createGraph("assign_shape_temp");
        const auto reg = tempGraph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl,
                                                   tempGraph.internSymbol("pri"));
        tempGraph.setAttr(reg, "width", int64_t{4});
        tempGraph.setAttr(reg, "isSigned", false);
        tempGraph.setAttr(reg, "shape", std::vector<int64_t>{2});
        const std::array<int64_t, 1> aggShape{2};
        const auto agg = tempGraph.createValue(tempGraph.internSymbol("_val_agg"), 4, false,
                                               wolvrix::lib::core::ValueType::Logic, aggShape);
        const auto read = tempGraph.createOperation(::wolvrix::lib::dialect::grh::op::registerReadPort,
                                                    tempGraph.makeInternalOpSym());
        tempGraph.setAttr(read, "regSymbol", std::string("pri"));
        tempGraph.addResult(read, agg);
        const auto flatW = tempGraph.createValue(tempGraph.internSymbol("flat_w"), 4, false);
        const auto pack = tempGraph.createOperation(::wolvrix::lib::dialect::grh::op::assign,
                                                    tempGraph.internSymbol("pack"));
        tempGraph.addOperand(pack, agg);
        tempGraph.addResult(pack, flatW);
        tempGraph.bindOutputPort("flat_w_user", flatW);

        PassManager tempManager;
        tempManager.addPass(std::make_unique<RedundantElimPass>());
        PassDiagnostics tempDiagnostics;
        const PassManagerResult tempResult = tempManager.run(tempDesign, tempDiagnostics);
        if (!tempResult.success || tempDiagnostics.hasError())
            return fail("temp assign pack run failed");
        if (!tempGraph.findOperation("pack").valid())
            return fail("aggregate pack assign into flat temp must not be inlined");
        if (!tempGraph.valueShape(flatW).empty())
            return fail("flat temp value must stay flat");
        if (tempGraph.getValue(flatW).definingOp() != pack)
            return fail("flat temp must stay driven by the pack assign");
    }

    // Output renaming may be the first mutation of a frozen graph. Both an
    // orphan name collision and a direct rename must keep the remaining ports
    // valid after the frozen view is released.
    for (const bool orphanCollision : {false, true}) {
        using namespace wolvrix::lib::core;
        Design renameDesign;
        Graph& renameGraph = renameDesign.createGraph("frozen_constant_output_names");
        const std::array<std::string, 2> names{
            "first_constant_output_with_a_long_name", "second_constant_output_with_a_long_name"};
        const std::array<std::string, 2> literals{"8'h5a", "8'hc3"};
        for (std::size_t index = 0; index < names.size(); ++index) {
            const ValueId value = renameGraph.createValue(
                renameGraph.internSymbol("temporary_constant_" + std::to_string(index)), 8, false);
            const OperationId constant = renameGraph.createOperation(::wolvrix::lib::dialect::grh::op::constant,
                renameGraph.internSymbol("literal_op_" + std::to_string(index)));
            renameGraph.addResult(constant, value);
            renameGraph.setAttr(constant, "constValue", literals[index]);
            renameGraph.bindOutputPort(names[index], value);
        }
        if (orphanCollision)
            renameGraph.createValue(renameGraph.internSymbol(names.front()), 8, false);
        renameGraph.freeze();

        PassManager renameManager;
        renameManager.addPass(std::make_unique<RedundantElimPass>());
        PassDiagnostics renameDiagnostics;
        const auto renameResult = renameManager.run(renameDesign, renameDiagnostics);
        if (!renameResult.success || renameDiagnostics.hasError() || !renameResult.changed)
            return fail("frozen constant output rename failed");
        if (renameGraph.outputPorts().size() != names.size())
            return fail("frozen constant output rename changed the port count");
        for (std::size_t index = 0; index < names.size(); ++index) {
            const ValueId output = renameGraph.outputPortValue(names[index]);
            if (!output.valid() || renameGraph.findValue(names[index]) != output ||
                !renameGraph.valueIsOutput(output))
                return fail("frozen constant output rename lost a port binding or symbol");
            const OperationId definition = renameGraph.valueDef(output);
            const auto literal = renameGraph.getOperation(definition).attr("constValue");
            if (renameGraph.opKind(definition) != ::wolvrix::lib::dialect::grh::op::constant || !literal ||
                !std::holds_alternative<std::string>(*literal) ||
                std::get<std::string>(*literal) != literals[index])
                return fail("frozen constant output rename changed a driver");
        }
    }

    // A shared constant feeding output assigns must keep both output drivers
    // and their source origins when the assigns are replaced with constants.
    {
        using namespace wolvrix::lib::core;
        Design constantDesign;
        Graph& constantGraph = constantDesign.createGraph("constant_output_assign");
        const ValueId literal = constantGraph.createValue(constantGraph.internSymbol("literal"), 8, false);
        const OperationId constant = constantGraph.createOperation(::wolvrix::lib::dialect::grh::op::constant,
            constantGraph.internSymbol("literal_op"));
        constantGraph.addResult(constant, literal);
        constantGraph.setAttr(constant, "constValue", std::string("8'h5a"));
        constantGraph.setAttr(constant, "originModules", std::vector<std::string>{"constant_source"});
        namespace node = wolvrix::lib::ingest::node;
        const auto nodeKey = [&](const std::string& name) {
            return node::key({"source", "Circuit", "constant_output_assign", {}, name, {}});
        };
        node::write(constantGraph, constant, {{nodeKey("literal")}, {{nodeKey("literal"), 0}}, {}});
        for (const std::string name : {"first", "second"}) {
            const ValueId output = constantGraph.createValue(constantGraph.internSymbol(name), 8, false);
            const OperationId assign = constantGraph.createOperation(::wolvrix::lib::dialect::grh::op::assign,
                constantGraph.internSymbol(name + "_assign"));
            constantGraph.addOperand(assign, literal);
            constantGraph.addResult(assign, output);
            constantGraph.setAttr(assign, "originModules", std::vector<std::string>{name});
            node::write(constantGraph, assign, {{nodeKey(name)}, {{nodeKey(name), 0}}, {}});
            constantGraph.bindOutputPort(name, output);
        }
        node::establishInventory(constantGraph);
        PassManager constantManager;
        constantManager.addPass(std::make_unique<RedundantElimPass>());
        PassDiagnostics constantDiagnostics;
        PassManagerResult constantResult;
        try {
            constantResult = constantManager.run(constantDesign, constantDiagnostics);
        } catch (const std::exception& error) {
            return fail(std::string("constant output assign rewrite threw: ") + error.what());
        }
        if (!constantResult.success || constantDiagnostics.hasError())
            return fail("constant output assign rewrite failed");
        for (const auto& port : constantGraph.outputPorts()) {
            const OperationId definition = constantGraph.valueDef(port.value);
            if (constantGraph.opKind(definition) != ::wolvrix::lib::dialect::grh::op::constant)
                return fail("constant output assign was not folded into a constant driver");
            if ((port.name == "second") != (definition == constant))
                return fail("shared constant should clone for first output and reparent for final user");
            const auto origins = ::wolvrix::lib::core::detail::getOriginModules(constantGraph, definition);
            if (!origins || std::find(origins->begin(), origins->end(), port.name) == origins->end() ||
                std::find(origins->begin(), origins->end(), "constant_source") == origins->end())
                return fail("constant output assign lost source origins");
            const auto attributes = node::read(constantGraph, definition);
            if (std::find(attributes.members.begin(), attributes.members.end(), nodeKey(port.name)) == attributes.members.end() ||
                std::find(attributes.members.begin(), attributes.members.end(), nodeKey("literal")) == attributes.members.end())
                return fail("constant output assign lost node associations");
        }
        if (!node::inspect(constantGraph).errors.empty())
            return fail("constant output assign produced invalid node associations");
    }

    // Short literals are first interpreted in the source value's type. Moving
    // them directly to a result with different signedness changes extension.
    for (const bool sourceSigned : {false, true}) {
        for (const int outputs : {1, 2}) {
            using namespace wolvrix::lib::core;
            Design signedDesign;
            Graph& signedGraph = signedDesign.createGraph("constant_output_cast");
            const ValueId literal = signedGraph.createValue(signedGraph.internSymbol("literal"), 8, sourceSigned);
            const OperationId constant = signedGraph.createOperation(::wolvrix::lib::dialect::grh::op::constant,
                signedGraph.internSymbol("literal_op"));
            signedGraph.addResult(constant, literal);
            signedGraph.setAttr(constant, "constValue", std::string("1'b1"));
            for (int index = 0; index < outputs; ++index) {
                const std::string name = "out" + std::to_string(index);
                const ValueId output = signedGraph.createValue(signedGraph.internSymbol(name), 8, !sourceSigned);
                const OperationId assign = signedGraph.createOperation(::wolvrix::lib::dialect::grh::op::assign,
                    signedGraph.internSymbol(name + "_assign"));
                signedGraph.addOperand(assign, literal);
                signedGraph.addResult(assign, output);
                signedGraph.bindOutputPort(name, output);
            }
            PassManager signedManager;
            signedManager.addPass(std::make_unique<RedundantElimPass>());
            signedManager.addPass(std::make_unique<ConstantFoldPass>());
            PassDiagnostics signedDiagnostics;
            if (!signedManager.run(signedDesign, signedDiagnostics).success || signedDiagnostics.hasError())
                return fail("constant output cast rewrite failed");
            for (const auto& port : signedGraph.outputPorts()) {
                const auto definition = signedGraph.getOperation(signedGraph.valueDef(port.value));
                const auto text = definition.attr("constValue");
                if (definition.kind() != ::wolvrix::lib::dialect::grh::op::constant || !text || !std::holds_alternative<std::string>(*text))
                    return fail("constant output cast did not evaluate to a constant");
                auto bits = slang::SVInt::fromString(std::get<std::string>(*text));
                bits.setSigned(signedGraph.valueSigned(port.value));
                bits = bits.resize(8);
                bits.setSigned(false);
                if (bits.as<uint64_t>() != std::optional<uint64_t>(sourceSigned ? 255 : 1))
                    return fail("constant output rewrite changed short-literal sign extension");
            }
        }
    }

    return 0;
}
