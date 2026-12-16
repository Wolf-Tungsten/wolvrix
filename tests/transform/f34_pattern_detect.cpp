#include "transform/pass_factory.hpp"
#include "transform/semantic_exchange.hpp"
#include "dialect/grh/ops.hpp"
#include "core/transform.hpp"
#include "grhsim_oracle.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>

namespace {
using namespace wolvrix::lib::core;
namespace transform = wolvrix::lib::transform;

void require(bool value, const char* message)
{
    if (!value) throw std::runtime_error(message);
}

struct Fixture {
    Design design;
    Graph& graph = design.createGraph("top");
    SemanticTree& tree = graph.getOrCreateSemanticTree("f34-pattern", "test", "top");

    Fixture() { design.markAsTop("top"); }

    ValueId value(int32_t width, LogicDomain domain = LogicDomain::FourState, bool sign = false)
    {
        return graph.createValue({ValueType::Logic, width, sign, domain});
    }

    ValueId input(const char* name, int32_t width, bool sign = false)
    {
        const auto result = value(width, LogicDomain::FourState, sign);
        graph.bindInputPort(name, result);
        return result;
    }

    ValueId op(OperationKind kind, int32_t width, std::initializer_list<ValueId> operands,
               LogicDomain domain = LogicDomain::FourState)
    {
        const auto operation = graph.createOperation(kind);
        const auto result = value(width, domain);
        for (const auto operand : operands) graph.addOperand(operation, operand);
        graph.addResult(operation, result);
        return result;
    }

    ValueId constant(int32_t width, const char* literal)
    {
        const auto result = op(::wolvrix::lib::dialect::grh::op::constant, width, {});
        graph.setAttr(graph.valueDef(result), "constValue", std::string(literal));
        return result;
    }

    ValueId slice(ValueId source, int64_t low, int64_t high)
    {
        const auto result = op(::wolvrix::lib::dialect::grh::op::sliceStatic, high - low + 1, {source});
        graph.setAttr(graph.valueDef(result), "sliceStart", low);
        graph.setAttr(graph.valueDef(result), "sliceEnd", high);
        return result;
    }

    SemanticId own(const char* name, ValueId result)
    {
        const auto operation = graph.valueDef(result);
        const auto node = graph.addSemanticNode({0, tree.root(), name,
            operation ? std::vector{operation} : std::vector<OperationId>{}, {result}});
        SemanticBinding binding;
        binding.semantic = node;
        binding.value = result;
        binding.sourceWidth = graph.valueWidth(result);
        binding.sourceSigned = graph.valueSigned(result);
        graph.addSemanticBinding(binding);
        return node;
    }

    void location(ValueId result, uint32_t line)
    {
        SrcLoc loc;
        loc.file = "test.fir";
        loc.line = line;
        graph.setOpSrcLoc(graph.valueDef(result), loc);
        graph.setValueSrcLoc(result, loc);
    }

    void pass(std::string_view name, bool binary = false)
    {
        std::vector<std::string_view> arguments;
        if (binary) arguments.emplace_back("-semantics=2state");
        std::string error;
        auto pass = transform::makePass(name, arguments, error);
        require(bool(pass), error.c_str());
        ::wolvrix::lib::core::PassManager manager;
        manager.options().keepDeclaredSymbols = false;
        manager.addPass(std::move(pass));
        ::wolvrix::lib::core::PassDiagnostics diagnostics;
        const auto result = manager.run(design, diagnostics);
        if (!result.success)
            for (const auto& message : diagnostics.messages()) std::cerr << message.message << '\n';
        require(result.success, "pass failed");
        require(graph.validateSemanticTree().empty() && graph.validateSemanticBindings().empty() &&
            graph.validateUseLists().empty(), "pass broke semantic or physical indexes");
    }

    bool hasReference(SemanticId source, SemanticId target, ValueId input, OperationId operation, uint32_t slot)
    {
        const auto references = graph.semanticBoundaryUsesForOperation(operation);
        return std::ranges::find(references,
            SemanticBoundaryUse{source, target, input, operation, slot, "data"}) != references.end();
    }

    bool live(OperationId operation) const
    {
        return std::ranges::find(graph.operations(), operation) != graph.operations().end();
    }
};

void concatEquality()
{
    Fixture f;
    const auto high = f.input("high", 2, true), low = f.input("low", 3);
    const auto highNode = f.own("high", high), lowNode = f.own("low", low);
    const auto concat = f.op(::wolvrix::lib::dialect::grh::op::concat, 5, {high, low});
    const auto concatNode = f.own("concat", concat);
    const auto constant = f.constant(5, "5'h0d");
    const auto constantNode = f.own("constant", constant);
    const auto match = f.op(::wolvrix::lib::dialect::grh::op::eq, 1, {concat, constant});
    const auto matchNode = f.own("match", match);
    const auto concatOp = f.graph.valueDef(concat), matchOp = f.graph.valueDef(match);
    f.graph.addSemanticBoundaryUse({highNode, concatNode, high, concatOp, 0, "data"});
    f.graph.addSemanticBoundaryUse({lowNode, concatNode, low});
    f.graph.addSemanticBoundaryUse({concatNode, matchNode, concat, matchOp, 0, "data"});
    f.graph.addSemanticBoundaryUse({constantNode, matchNode, constant, matchOp, 1, "data"});
    f.location(constant, 7);
    f.location(match, 8);
    f.graph.bindOutputPort("match", match);
    const auto binding = f.graph.semanticBindingsForNode(matchNode);

    {
        ::wolvrix::lib::transform::SemanticExchangeOptions options;
        options.directory = WOLVRIX_F34_TEST_ARTIFACT_DIR;
        options.pass = "pattern-detect";
        ::wolvrix::lib::transform::SemanticNodeExchange trace(f.graph, options);
        f.pass("pattern-detect");
        trace.finish("post-pattern-detect");
        std::ifstream journal(options.directory / "evolution.tsv");
        const std::string contents{std::istreambuf_iterator<char>(journal), {}};
        require(contents.find("pattern_concat_equality") != std::string::npos,
                "PatternDetect did not record its CAT operand changes");
    }
    require(f.graph.opKind(matchOp) == ::wolvrix::lib::dialect::grh::op::bitAnd && f.graph.valueDef(match) == matchOp &&
        f.graph.outputPortValue("match") == match && f.graph.semanticBindingsForNode(matchNode) == binding,
        "CAT comparison did not preserve its result and binding");
    require(f.graph.semanticNodeAnchors(matchNode) == std::vector{match}, "synthesized values became source anchors");
    const auto comparisons = f.graph.opOperands(matchOp);
    for (uint32_t i = 0; i < 2; ++i) {
        const auto comparison = f.graph.valueDef(comparisons[i]);
        const auto args = f.graph.opOperands(comparison);
        const auto literal = f.graph.valueDef(args[1]);
        require(f.graph.opKind(comparison) == ::wolvrix::lib::dialect::grh::op::eq && args[0] == (i ? low : high) &&
            f.hasReference(i ? lowNode : highNode, matchNode, args[0], comparison, 0),
            "CAT comparison lost field-specific source slot");
        require(f.graph.opSemanticIds(comparison).size() == 1 && f.graph.opSemanticIds(comparison).front() == matchNode &&
            f.graph.opSemanticIds(literal).size() == 1 && f.graph.opSemanticIds(literal).front() == matchNode &&
            f.graph.opSrcLoc(comparison)->line == 8 && f.graph.opSrcLoc(literal)->line == 7 &&
            f.graph.valueSrcLoc(args[1])->line == 7, "generated operation did not preserve its owner and relevant origin");
    }
    require(f.graph.semanticBoundaryUsesForOperation(matchOp).empty(), "CAT sources retained false AND operand slots");
    require(f.live(concatOp) && f.tree.contains(constantNode), "PatternDetect performed hidden DCE");

    f.pass("dead-code-elim");
    require(!f.live(concatOp) && !f.tree.contains(concatNode) && !f.tree.contains(constantNode) &&
        f.graph.semanticBindingsForNode(concatNode).empty() && f.graph.semanticBindingsForNode(constantNode).empty(),
        "DCE did not reclaim the replaced CAT members and endpoints");
    require(::wolvrix::lib::transform::semanticConnections(f.graph).complete, "DCE lost the live dependencies");
    grhsim_test::Oracle oracle(f.graph);
    for (uint64_t highBits = 0; highBits < 4; ++highBits)
        for (uint64_t lowBits = 0; lowBits < 8; ++lowBits) {
            const bool expected = ((highBits << 3) | lowBits) == 0x0d;
            require(oracle.eval({{"high", highBits}, {"low", lowBits}}).outputs.at("match") ==
                (expected ? "1'h1" : "1'h0"), "CAT output differs from the original bit-vector equality");
        }
}

void oneHot()
{
    Fixture f;
    const auto amount = f.input("amount", 3);
    const auto amountNode = f.own("amount", amount);
    const auto shift = f.op(::wolvrix::lib::dialect::grh::op::shl, 6, {f.constant(6, "6'h1"), amount});
    const auto shiftNode = f.own("shift", shift);
    const auto shiftOp = f.graph.valueDef(shift);
    f.graph.addSemanticBoundaryUse({amountNode, shiftNode, amount, shiftOp, 1, "data"});
    const auto shiftCopy = f.op(::wolvrix::lib::dialect::grh::op::assign, 6, {shift});
    const auto shiftCopyNode = f.own("shiftCopy", shiftCopy);
    const auto truncated = f.slice(shiftCopy, 0, 3);
    const auto truncNode = f.own("truncated", truncated);
    const auto truncCopy = f.op(::wolvrix::lib::dialect::grh::op::assign, 4, {truncated});
    const auto truncCopyNode = f.own("truncCopy", truncCopy);
    const auto hit = f.slice(f.op(::wolvrix::lib::dialect::grh::op::assign, 4, {truncCopy}), 2, 2);
    const auto hitNode = f.own("hit", hit);
    const auto hitOp = f.graph.valueDef(hit);
    const auto hitInput = f.graph.opOperands(hitOp)[0];
    f.graph.addSemanticBoundaryUse({truncCopyNode, hitNode, hitInput, hitOp, 0, "data"});
    const SemanticBoundaryUse oldHitBoundary{truncCopyNode, hitNode, hitInput};
    f.graph.addSemanticBoundaryUse(oldHitBoundary);
    const auto wide = f.slice(shift, 4, 5);
    f.own("wide", wide);
    f.graph.bindOutputPort("hit", hit);
    f.graph.bindOutputPort("wide", wide);
    const auto retainedBit = f.slice(shiftCopy, 2, 2);
    const auto retainedWide = f.slice(shiftCopy, 4, 5);
    const auto combined = f.op(::wolvrix::lib::dialect::grh::op::concat, 3, {retainedBit, retainedWide});
    const auto combinedNode = f.own("combined", combined);
    const auto retainedBitOp = f.graph.valueDef(retainedBit);
    f.graph.addOpSemanticIds(retainedBitOp, std::span(&combinedNode, 1));
    const SemanticBoundaryUse survivingBoundary{shiftCopyNode, combinedNode, shiftCopy};
    f.graph.addSemanticBoundaryUse(survivingBoundary);
    f.graph.bindOutputPort("combined", combined);

    const auto narrowAmount = f.input("narrowAmount", 2);
    const auto narrowShift = f.op(::wolvrix::lib::dialect::grh::op::shl, 6, {f.constant(6, "6'h1"), narrowAmount});
    const auto impossible = f.slice(narrowShift, 4, 4);
    f.graph.bindOutputPort("impossible", impossible);

    f.pass("pattern-detect");
    require(f.graph.opKind(hitOp) == ::wolvrix::lib::dialect::grh::op::sliceStatic, "default semantics changed a four-state shift");
    f.pass("pattern-detect", true);
    require(f.graph.opKind(hitOp) == ::wolvrix::lib::dialect::grh::op::eq && f.graph.opOperands(hitOp)[0] == amount &&
        f.hasReference(amountNode, hitNode, amount, hitOp, 0), "one-hot comparison lost its shift amount source");
    require(f.graph.semanticBoundaryUsesForOperation(hitOp).size() == 1 &&
        f.graph.opKind(f.graph.valueDef(impossible)) == ::wolvrix::lib::dialect::grh::op::sliceStatic,
        "one-hot comparison used an index that cannot be represented");
    const auto hitBoundaries = f.graph.semanticBoundaryUsesForNode(hitNode);
    const auto combinedBoundaries = f.graph.semanticBoundaryUsesForNode(combinedNode);
    require(std::ranges::find(hitBoundaries, oldHitBoundary) == hitBoundaries.end(),
        "one-hot comparison kept the obsolete implicit boundary");
    require(f.graph.opKind(retainedBitOp) == ::wolvrix::lib::dialect::grh::op::eq &&
        std::ranges::find(combinedBoundaries, survivingBoundary) != combinedBoundaries.end(),
        "one-hot comparison lost an implicit boundary still used by another operand");
    f.pass("dead-code-elim");
    require(!f.tree.contains(truncCopyNode) && !f.tree.contains(truncNode) &&
        f.tree.contains(shiftCopyNode) && f.tree.contains(shiftNode) && f.live(shiftOp),
        "DCE mishandled a shift with a remaining non-single-bit use");
    grhsim_test::Oracle oracle(f.graph);
    for (uint64_t bits = 0; bits < 8; ++bits) {
        const auto outputs = oracle.eval({{"amount", bits}, {"narrowAmount", bits & 3}}).outputs;
        require(outputs.at("hit") == (bits == 2 ? "1'h1" : "1'h0") &&
            outputs.at("wide") == (bits == 4 ? "2'h1" : bits == 5 ? "2'h2" : "2'h0") &&
            outputs.at("combined") == (bits == 2 ? "3'h4" : bits == 4 ? "3'h1" : bits == 5 ? "3'h2" : "3'h0") &&
            outputs.at("impossible") == "1'h0", "one-hot output differs from the width-truncated left shift");
    }
}

} // namespace

int main()
{
    try {
        concatEquality();
        oneHot();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
