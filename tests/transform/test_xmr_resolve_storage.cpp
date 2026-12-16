#include "core/wolvrix.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "ingest/node_attributes.hpp"
#include "transform/grhsim/grh-to-grhsim.hpp"
#include "transform/hier_flatten.hpp"
#include "transform/xmr_resolve.hpp"
#include "core/transform.hpp"

#include <algorithm>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

using namespace wolvrix::lib::transform;
using namespace wolvrix::lib::core;

namespace
{

int fail(const std::string &message)
{
    std::cerr << "[transform-xmr-resolve-storage] " << message << '\n';
    return 1;
}

std::optional<std::string> getAttrString(const wolvrix::lib::core::Operation &op,
                                         std::string_view key)
{
    auto attr = op.attr(key);
    if (!attr)
    {
        return std::nullopt;
    }
    if (const auto *value = std::get_if<std::string>(&*attr))
    {
        return *value;
    }
    return std::nullopt;
}

std::optional<std::vector<std::string>> getAttrStrings(const wolvrix::lib::core::Operation &op,
                                                       std::string_view key)
{
    auto attr = op.attr(key);
    if (!attr)
    {
        return std::nullopt;
    }
    if (const auto *value = std::get_if<std::vector<std::string>>(&*attr))
    {
        return *value;
    }
    return std::nullopt;
}

bool startsWith(const std::string &value, const std::string &prefix)
{
    return value.size() >= prefix.size() &&
           value.compare(0, prefix.size(), prefix) == 0;
}

bool hasPortOp(const wolvrix::lib::core::Graph &graph,
               wolvrix::lib::core::OperationKind kind,
               std::string_view attrKey,
               std::string_view attrValue)
{
    for (const auto opId : graph.operations())
    {
        const wolvrix::lib::core::Operation op = graph.getOperation(opId);
        if (op.kind() != kind)
        {
            continue;
        }
        auto attr = getAttrString(op, attrKey);
        if (attr && *attr == attrValue)
        {
            return true;
        }
    }
    return false;
}

bool hasRegisterReadOutput(const wolvrix::lib::core::Graph &graph)
{
    for (const auto &port : graph.outputPorts())
    {
        if (port.name.empty())
        {
            continue;
        }
        const std::string &name = port.name;
        if (!startsWith(name, "__xmr_r_"))
        {
            continue;
        }
        const wolvrix::lib::core::ValueId value = port.value;
        if (!value.valid())
        {
            continue;
        }
        const wolvrix::lib::core::OperationId defOpId = graph.getValue(value).definingOp();
        if (!defOpId.valid())
        {
            continue;
        }
        const wolvrix::lib::core::Operation defOp = graph.getOperation(defOpId);
        if (defOp.kind() != ::wolvrix::lib::dialect::grh::op::registerReadPort)
        {
            continue;
        }
        auto regSymbol = getAttrString(defOp, "regSymbol");
        if (regSymbol && *regSymbol == "reg_a")
        {
            return true;
        }
    }
    return false;
}

bool hasNoXmrOps(const wolvrix::lib::core::Graph &graph)
{
    for (const auto opId : graph.operations())
    {
        const wolvrix::lib::core::Operation op = graph.getOperation(opId);
        if (op.kind() == ::wolvrix::lib::dialect::grh::op::xmrRead ||
            op.kind() == ::wolvrix::lib::dialect::grh::op::xmrWrite)
        {
            return false;
        }
    }
    return true;
}

} // namespace

int main()
{
    wolvrix::lib::core::Design design;
    wolvrix::lib::core::Graph &leaf = design.createGraph("leaf");
    wolvrix::lib::core::Graph &top = design.createGraph("top");
    design.markAsTop("top");

    const auto regOp = leaf.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl,
                                            leaf.internSymbol("reg_a"));
    leaf.setAttr(regOp, "width", static_cast<int64_t>(8));
    leaf.setAttr(regOp, "isSigned", false);

    const auto latchOp = leaf.createOperation(::wolvrix::lib::dialect::grh::op::latch,
                                              leaf.internSymbol("lat_b"));
    leaf.setAttr(latchOp, "width", static_cast<int64_t>(4));
    leaf.setAttr(latchOp, "isSigned", false);

    const auto cond = top.createValue(top.internSymbol("cond"), 1, false);
    const auto data = top.createValue(top.internSymbol("data"), 8, false);
    const auto mask = top.createValue(top.internSymbol("mask"), 8, false);
    const auto clk = top.createValue(top.internSymbol("clk"), 1, false);
    const auto latchCond = top.createValue(top.internSymbol("latch_cond"), 1, false);
    const auto latchData = top.createValue(top.internSymbol("latch_data"), 4, false);
    const auto latchMask = top.createValue(top.internSymbol("latch_mask"), 4, false);
    top.bindInputPort("cond", cond);
    top.bindInputPort("data", data);
    top.bindInputPort("mask", mask);
    top.bindInputPort("clk", clk);
    top.bindInputPort("latch_cond", latchCond);
    top.bindInputPort("latch_data", latchData);
    top.bindInputPort("latch_mask", latchMask);

    wolvrix::lib::core::OperationId instOp =
        top.createOperation(::wolvrix::lib::dialect::grh::op::instance,
                            top.internSymbol("_op_test_xmr_inst"));
    top.setAttr(instOp, "moduleName", std::string("leaf"));
    top.setAttr(instOp, "instanceName", std::string("u_leaf"));
    top.setAttr(instOp, "inputPortName", std::vector<std::string>{});
    top.setAttr(instOp, "outputPortName", std::vector<std::string>{});
    top.setAttr(instOp, "inoutPortName", std::vector<std::string>{});

    const auto unusedInstance = top.createOperation(::wolvrix::lib::dialect::grh::op::instance,
                                                     top.internSymbol("_op_test_xmr_unused_inst"));
    top.setAttr(unusedInstance, "moduleName", std::string("leaf"));
    top.setAttr(unusedInstance, "instanceName", std::string("u_unused"));
    top.setAttr(unusedInstance, "inputPortName", std::vector<std::string>{});
    top.setAttr(unusedInstance, "outputPortName", std::vector<std::string>{});
    top.setAttr(unusedInstance, "inoutPortName", std::vector<std::string>{});

    const auto readValue = top.createValue(top.internSymbol("xmr_read"), 8, false);
    const auto xmrRead =
        top.createOperation(::wolvrix::lib::dialect::grh::op::xmrRead,
                            top.internSymbol("_op_test_xmr_read"));
    top.addResult(xmrRead, readValue);
    top.setAttr(xmrRead, "xmrPath", std::string("u_leaf.reg_a"));
    namespace node = wolvrix::lib::ingest::node;
    const auto nodeKey = node::key({"fixture", "Circuit", "top", {}, "xmr", {}});
    node::write(top, xmrRead, {{nodeKey}, {{nodeKey, 0}}, {nodeKey}});
    node::establishInventory(top);
    top.bindOutputPort("observed", readValue);

    const auto xmrWriteReg =
        top.createOperation(::wolvrix::lib::dialect::grh::op::xmrWrite,
                            top.internSymbol("_op_test_xmr_write_reg"));
    top.addOperand(xmrWriteReg, cond);
    top.addOperand(xmrWriteReg, data);
    top.addOperand(xmrWriteReg, mask);
    top.addOperand(xmrWriteReg, clk);
    top.setAttr(xmrWriteReg, "xmrPath", std::string("u_leaf.reg_a"));
    top.setAttr(xmrWriteReg, "eventEdge", std::vector<std::string>{"posedge"});

    const auto xmrWriteLatch =
        top.createOperation(::wolvrix::lib::dialect::grh::op::xmrWrite,
                            top.internSymbol("_op_test_xmr_write_latch"));
    top.addOperand(xmrWriteLatch, latchCond);
    top.addOperand(xmrWriteLatch, latchData);
    top.addOperand(xmrWriteLatch, latchMask);
    top.setAttr(xmrWriteLatch, "xmrPath", std::string("u_leaf.lat_b"));

    auto& leafTree = leaf.getOrCreateSemanticTree("fixture", "Circuit", "leaf");
    const auto regNode = leafTree.addNode(leafTree.root(), "reg_a");
    const auto latchNode = leafTree.addNode(leafTree.root(), "lat_b");
    leaf.setOpSemanticIds(regOp, std::span<const wolvrix::lib::core::SemanticId>(&regNode, 1));
    leaf.setOpSemanticIds(latchOp, std::span<const wolvrix::lib::core::SemanticId>(&latchNode, 1));
    auto& topTree = top.getOrCreateSemanticTree("fixture", "Circuit", "top");
    const auto readNode = topTree.addNode(topTree.root(), "read");
    const auto writeRegNode = topTree.addNode(topTree.root(), "write_reg");
    const auto writeLatchNode = topTree.addNode(topTree.root(), "write_latch");
    top.setOpSemanticIds(xmrRead, std::span<const wolvrix::lib::core::SemanticId>(&readNode, 1));
    top.setValueSemanticIds(readValue, std::span<const wolvrix::lib::core::SemanticId>(&readNode, 1));
    top.setOpSemanticIds(xmrWriteReg, std::span<const wolvrix::lib::core::SemanticId>(&writeRegNode, 1));
    top.setOpSemanticIds(xmrWriteLatch, std::span<const wolvrix::lib::core::SemanticId>(&writeLatchNode, 1));

    PassManager manager;
    manager.addPass(std::make_unique<XmrResolvePass>());
    PassDiagnostics diags;
    const PassManagerResult result = manager.run(design, diags);
    if (!result.success || diags.hasError())
    {
        return fail("XMR resolve pass failed");
    }
    const auto nodes = node::inspect(top);
    if (!nodes.errors.empty() || nodes.nodes.size() != 1 || nodes.nodes[0].roots.size() != 1 ||
        nodes.nodes[0].roots[0].value != top.outputPortValue("observed"))
        return fail("XMR resolution lost the source node output root");

    if (!hasNoXmrOps(top))
    {
        return fail("XMR ops were not fully resolved");
    }
    for (const auto* graph : {&top, &leaf}) {
        if (!graph->validateSemanticTree().empty()) return fail("XMR left invalid Node members/anchors");
        for (const auto operation : graph->operations())
            if (graph->opSemanticIds(operation).empty()) return fail("XMR created an unowned implementation op");
    }
    const auto readAnchors = top.semanticNodeAnchors(readNode);
    if (readAnchors.size() != 1 || readAnchors.front() != top.outputPortValue("observed"))
        return fail("XMR read Node did not retain its actual relocated boundary anchor");
    bool sharedPadding = false;
    for (const auto operation : top.operations())
        if (top.opKind(operation) == ::wolvrix::lib::dialect::grh::op::constant &&
            top.opSemanticIds(operation).size() > 1) sharedPadding = true;
    if (!sharedPadding) return fail("cached input padding is not shared by all actual consuming port Nodes");
    for (const std::string_view state : {"reg_a", "lat_b"}) {
        bool found = false;
        for (const auto id : leafTree.nodeIds()) {
            if (leafTree.name(id) != std::string(state) + "$NEXT") continue;
            const auto members = leaf.semanticNodeOperations(id);
            found = members.size() == 1 && leaf.getOperation(members.front()).attr("writerOrder").has_value();
        }
        if (!found) return fail("XMR storage writer is not a complete member of a separate next-state Node");
    }
    if (!hasRegisterReadOutput(leaf))
    {
        return fail("Register XMR read port not created");
    }
    if (!hasPortOp(leaf, ::wolvrix::lib::dialect::grh::op::registerWriteMaskPort, "regSymbol", "reg_a"))
    {
        return fail("Register XMR write port not created");
    }
    if (!hasPortOp(leaf, ::wolvrix::lib::dialect::grh::op::latchWritePort, "latchSymbol", "lat_b"))
    {
        return fail("Latch XMR write port not created");
    }

    const wolvrix::lib::core::Operation inst = top.getOperation(instOp);
    const auto inputNames = getAttrStrings(inst, "inputPortName");
    const auto outputNames = getAttrStrings(inst, "outputPortName");
    if (!inputNames || !outputNames)
    {
        return fail("Instance missing port name attributes");
    }
    if (inputNames->size() != 7)
    {
        return fail("Unexpected input port count after XMR resolve");
    }
    for (const auto &name : *inputNames)
    {
        if (!startsWith(name, "__xmr_w_"))
        {
            return fail("Unexpected XMR write port name prefix");
        }
    }
    if (outputNames->size() != 1 || !startsWith((*outputNames)[0], "__xmr_r_"))
    {
        return fail("Unexpected XMR read output port names");
    }
    for (const auto operation : {instOp, unusedInstance}) {
        const auto names = getAttrStrings(top.getOperation(operation), "semanticPortNames");
        const auto nodes = top.getOperation(operation).attr("semanticPortNodes");
        if (!names || !nodes || names->size() != 8 || std::get<std::vector<int64_t>>(*nodes).size() != 8)
            return fail("XMR generated ports were not published through explicit formal Node bindings");
    }

    PassManager flatten;
    flatten.addPass(std::make_unique<HierFlattenPass>());
    if (!flatten.run(design, diags).success || diags.hasError())
        return fail("Could not flatten the resolved XMR storage fixture");
    const auto* flattened = design.findGraph("top");
    if (!flattened) return fail("Flattening lost the XMR fixture top");
    namespace grh = wolvrix::lib::dialect::grh;
    namespace grhsimDialect = wolvrix::lib::dialect::grhsim;
    std::vector<OperationId> resolvedWriters;
    for (const auto op : flattened->operations()) {
        if (flattened->opKind(op) == grh::op::registerWriteMaskPort)
            resolvedWriters.push_back(op);
    }
    if (resolvedWriters.empty()) return fail("Flattening lost the resolved register writers");

    PassManager convert;
    convert.addPass(std::make_unique<wolvrix::lib::transform::grhsim::GrhToGrhsimPass>());
    if (!convert.run(design, diags).success || diags.hasError())
        return fail("GRHSIM conversion failed after resolving the XMR writers");
    for (const auto op : resolvedWriters) {
        if (flattened->opKind(op) != grhsimDialect::op::registerWriteMaskPort)
            return fail("GRHSIM conversion changed the resolved writer identity or access kind");
        const auto operands = flattened->opOperands(op);
        if (operands.size() != 4 || !grhsimDialect::isFire(*flattened, operands.front()))
            return fail("GRHSIM XMR writer did not preserve the mask and expose its explicit fire");
    }

    return 0;
}
