// SemanticTree attribution through flattening and origin attributes through
// CSE and constant pooling.
#include "core/wolvrix.hpp"
#include "core/detail/rewrite_provenance.hpp"
#include "dialect/grh/ops.hpp"
#include "core/transform.hpp"
#include "transform/const_fold.hpp"
#include "transform/hier_flatten.hpp"
#include "transform/redundant_elim.hpp"

#include <algorithm>
#include <array>
#include <iostream>
#include <optional>
#include <string>
#include <vector>

using namespace wolvrix::lib::transform;
using namespace wolvrix::lib::core;

namespace
{

int fail(const std::string &message)
{
    std::cerr << "[transform-origin-attribution] " << message << '\n';
    return 1;
}

std::vector<std::string> originsOf(const wolvrix::lib::core::Graph &graph,
                                   wolvrix::lib::core::OperationId op)
{
    return ::wolvrix::lib::core::detail::getOriginModules(graph, op).value_or(std::vector<std::string>{});
}

bool hasOrigin(const std::vector<std::string> &origins, std::string_view module)
{
    return std::find(origins.begin(), origins.end(), module) != origins.end();
}

std::string joinOrigins(const std::vector<std::string> &origins)
{
    std::string out;
    for (const std::string &origin : origins)
    {
        if (!out.empty())
        {
            out.push_back(',');
        }
        out.append(origin);
    }
    return out;
}

void addLeafLogic(wolvrix::lib::core::Graph &child, wolvrix::lib::core::ValueId in,
                  wolvrix::lib::core::ValueId out)
{
    // Constants are pooled/deduped by const-fold; distinct literals force
    // separate constant ops so the constant-op count stays predictable.
    const auto constOne = child.createOperation(::wolvrix::lib::dialect::grh::op::constant,
                                                child.makeInternalOpSym());
    const auto constOneVal = child.createValue(child.makeInternalValSym(), 8, false);
    child.addResult(constOne, constOneVal);
    child.setAttr(constOne, "constValue", std::string("8'd1"));

    const auto add = child.createOperation(::wolvrix::lib::dialect::grh::op::add,
                                           child.makeInternalOpSym());
    child.addOperand(add, in);
    child.addOperand(add, constOneVal);
    const auto sum = child.createValue(child.makeInternalValSym(), 8, false);
    child.addResult(add, sum);

    const auto assign = child.createOperation(::wolvrix::lib::dialect::grh::op::assign,
                                              child.makeInternalOpSym());
    child.addOperand(assign, sum);
    child.addResult(assign, out);

    auto& tree = child.getOrCreateSemanticTree("fixture", "top", child.symbol());
    const auto outputNode = tree.addNode(tree.root(), "out");
    child.setOpSemanticIds(constOne, std::array{outputNode});
    child.setOpSemanticIds(add, std::array{outputNode});
    child.setOpSemanticIds(assign, std::array{outputNode});
    child.setValueSemanticIds(out, std::array{outputNode});
}

// child: in -> add(+1) -> out; top: glue invert into two child instances.
void buildTwoInstanceDesign(wolvrix::lib::core::Design &design)
{
    wolvrix::lib::core::Graph &child = design.createGraph("child");
    wolvrix::lib::core::Graph &top = design.createGraph("top");
    design.markAsTop("top");

    const auto childIn = child.createValue(child.internSymbol("in"), 8, false);
    const auto childOut = child.createValue(child.internSymbol("out"), 8, false);
    child.bindInputPort("in", childIn);
    child.bindOutputPort("out", childOut);
    addLeafLogic(child, childIn, childOut);

    const auto topIn = top.createValue(top.internSymbol("tin"), 8, false);
    const auto topOut1 = top.createValue(top.internSymbol("tout1"), 8, false);
    const auto topOut2 = top.createValue(top.internSymbol("tout2"), 8, false);
    const auto inv = top.createValue(top.makeInternalValSym(), 8, false);
    const auto link1 = top.createValue(top.makeInternalValSym(), 8, false);
    const auto link2 = top.createValue(top.makeInternalValSym(), 8, false);
    top.bindInputPort("tin", topIn);
    top.bindOutputPort("tout1", topOut1);
    top.bindOutputPort("tout2", topOut2);

    const auto invOp = top.createOperation(::wolvrix::lib::dialect::grh::op::bitNot,
                                           top.makeInternalOpSym());
    top.addOperand(invOp, topIn);
    top.addResult(invOp, inv);

    const auto instA = top.createOperation(::wolvrix::lib::dialect::grh::op::instance,
                                           top.internSymbol("_op_a"));
    top.addOperand(instA, inv);
    top.addResult(instA, link1);
    top.setAttr(instA, "moduleName", std::string("child"));
    top.setAttr(instA, "instanceName", std::string("u_a"));

    const auto instB = top.createOperation(::wolvrix::lib::dialect::grh::op::instance,
                                           top.internSymbol("_op_b"));
    top.addOperand(instB, inv);
    top.addResult(instB, link2);
    top.setAttr(instB, "moduleName", std::string("child"));
    top.setAttr(instB, "instanceName", std::string("u_b"));

    const auto drive1 = top.createOperation(::wolvrix::lib::dialect::grh::op::assign,
                                            top.makeInternalOpSym());
    top.addOperand(drive1, link1);
    top.addResult(drive1, topOut1);
    const auto drive2 = top.createOperation(::wolvrix::lib::dialect::grh::op::assign,
                                            top.makeInternalOpSym());
    top.addOperand(drive2, link2);
    top.addResult(drive2, topOut2);

    auto& tree = top.getOrCreateSemanticTree("fixture", "top", top.symbol());
    const auto glue = tree.addNode(tree.root(), "glue");
    top.setOpSemanticIds(invOp, std::array{glue});
    top.setOpSemanticIds(drive1, std::array{glue});
    top.setOpSemanticIds(drive2, std::array{glue});
}

int testFlattenProvenance()
{
    wolvrix::lib::core::Design design;
    buildTwoInstanceDesign(design);

    PassManager manager;
    manager.addPass(std::make_unique<HierFlattenPass>());
    PassDiagnostics diags;
    const PassManagerResult result = manager.run(design, diags);
    if (!result.success || diags.hasError())
    {
        return fail("flatten run failed");
    }
    if (design.graphs().size() != 1)
    {
        return fail("expected a single graph after flatten");
    }
    wolvrix::lib::core::Graph &top = *design.findGraph("top");

    const auto* tree = top.semanticTree();
    if (!tree || !tree->isFlat() || !top.validateSemanticTree().empty() ||
        tree->size() != 3 || top.operations().size() != 9)
    {
        return fail("flatten lost the source semantic partitions");
    }
    for (const std::string_view name : {"glue", "u_a.out", "u_b.out"})
    {
        const auto node = tree->findNode(tree->root(), name);
        if (!node)
        {
            return fail("flatten lost source node " + std::string(name));
        }
        const auto members = top.semanticNodeOperations(node);
        if (members.size() != 3)
        {
            return fail("unexpected operation count for source node " + std::string(name));
        }
        for (const auto op : members)
        {
            const auto ids = top.opSemanticIds(op);
            if (ids.size() != 1 || ids.front() != node)
                return fail("flatten shared unrelated source partitions");
        }
        if (name != "glue")
        {
            const auto anchors = top.semanticNodeAnchors(node);
            if (anchors.size() != 1 || top.findValue(name == "u_a.out" ? "u_a$out" : "u_b$out") != anchors.front())
                return fail("flatten lost the output value of " + std::string(name));
        }
    }
    return 0;
}

// One top graph with two structurally identical adds stamped with different
// origins, plus a duplicate constant pair for the pool union check.
int testCseUnionAndPool()
{
    wolvrix::lib::core::Design design;
    wolvrix::lib::core::Graph &graph = design.createGraph("top");
    design.markAsTop("top");

    const auto in = graph.createValue(graph.internSymbol("in"), 8, false);
    const auto out = graph.createValue(graph.internSymbol("out"), 8, false);
    graph.bindInputPort("in", in);
    graph.bindOutputPort("out", out);

    const auto constA = graph.createOperation(::wolvrix::lib::dialect::grh::op::constant,
                                              graph.makeInternalOpSym());
    const auto constValA = graph.createValue(graph.makeInternalValSym(), 8, false);
    graph.addResult(constA, constValA);
    graph.setAttr(constA, "constValue", std::string("8'd1"));
    graph.setAttr(constA, std::string(::wolvrix::lib::core::detail::kOriginModulesKey), std::vector<std::string>{"u_a"});

    const auto constB = graph.createOperation(::wolvrix::lib::dialect::grh::op::constant,
                                              graph.makeInternalOpSym());
    const auto constValB = graph.createValue(graph.makeInternalValSym(), 8, false);
    graph.addResult(constB, constValB);
    graph.setAttr(constB, "constValue", std::string("8'd1"));
    graph.setAttr(constB, std::string(::wolvrix::lib::core::detail::kOriginModulesKey), std::vector<std::string>{"u_b"});

    const auto addA = graph.createOperation(::wolvrix::lib::dialect::grh::op::add,
                                            graph.makeInternalOpSym());
    graph.addOperand(addA, in);
    graph.addOperand(addA, constValA);
    const auto sumA = graph.createValue(graph.makeInternalValSym(), 8, false);
    graph.addResult(addA, sumA);
    graph.setAttr(addA, std::string(::wolvrix::lib::core::detail::kOriginModulesKey), std::vector<std::string>{"u_a"});

    const auto addB = graph.createOperation(::wolvrix::lib::dialect::grh::op::add,
                                            graph.makeInternalOpSym());
    graph.addOperand(addB, in);
    graph.addOperand(addB, constValB);
    const auto sumB = graph.createValue(graph.makeInternalValSym(), 8, false);
    graph.addResult(addB, sumB);
    graph.setAttr(addB, std::string(::wolvrix::lib::core::detail::kOriginModulesKey), std::vector<std::string>{"u_b"});

    const auto sink = graph.createOperation(::wolvrix::lib::dialect::grh::op::add,
                                            graph.makeInternalOpSym());
    graph.addOperand(sink, sumA);
    graph.addOperand(sink, sumB);
    graph.addResult(sink, out);
    graph.setAttr(sink, std::string(::wolvrix::lib::core::detail::kOriginModulesKey), std::vector<std::string>{"top"});

    auto opCount = [&]() {
        std::size_t count = 0;
        for (const auto opId : graph.operations())
        {
            if (opId.valid())
            {
                ++count;
            }
        }
        return count;
    };
    const std::size_t beforeCount = opCount();
    if (beforeCount != 5)
    {
        return fail("test setup: expected 5 ops, got " + std::to_string(beforeCount));
    }

    PassManager manager;
    manager.addPass(std::make_unique<ConstantFoldPass>());
    manager.addPass(std::make_unique<RedundantElimPass>());
    PassDiagnostics diags;
    const PassManagerResult result = manager.run(design, diags);
    if (!result.success || diags.hasError())
    {
        return fail("const-fold/redundant-elim run failed");
    }

    // const-fold dedups one constant; CSE must still merge the two adds even
    // though their originModules differ (u_a vs u_b).
    const std::size_t afterCount = opCount();
    if (afterCount != 3)
    {
        return fail("expected 3 ops after dedup+CSE (const, add, sink), got " +
                    std::to_string(afterCount));
    }

    std::optional<std::vector<std::string>> addOrigins;
    std::optional<std::vector<std::string>> constOrigins;
    for (const auto opId : graph.operations())
    {
        if (!opId.valid())
        {
            continue;
        }
        if (graph.opKind(opId) == ::wolvrix::lib::dialect::grh::op::constant)
        {
            constOrigins = originsOf(graph, opId);
        }
        else if (graph.opKind(opId) == ::wolvrix::lib::dialect::grh::op::add &&
                 opId != sink)
        {
            addOrigins = originsOf(graph, opId);
        }
    }
    if (!addOrigins || !hasOrigin(*addOrigins, "u_a") || !hasOrigin(*addOrigins, "u_b") ||
        addOrigins->size() != 2)
    {
        return fail("surviving add must carry {u_a,u_b}, got {" +
                    (addOrigins ? joinOrigins(*addOrigins) : std::string("<none>")) + "}");
    }
    if (!constOrigins || !hasOrigin(*constOrigins, "u_a") || !hasOrigin(*constOrigins, "u_b") ||
        constOrigins->size() != 2)
    {
        return fail("pooled constant must carry {u_a,u_b}, got {" +
                    (constOrigins ? joinOrigins(*constOrigins) : std::string("<none>")) + "}");
    }
    return 0;
}

} // namespace

int main()
{
    if (const int rc = testFlattenProvenance())
    {
        return rc;
    }
    if (const int rc = testCseUnionAndPool())
    {
        return rc;
    }
    return 0;
}
