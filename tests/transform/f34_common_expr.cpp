#include "dialect/grh/comb_array_update.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "transform/pass_factory.hpp"
#include "transform/semantic_exchange.hpp"
#include "core/transform.hpp"
#include "ingest/firrtl.hpp"
#include "ingest/node_attributes.hpp"
#include "transform/common_expr.hpp"
#include "transform/dead_code_elim.hpp"
#include "transform/hier_flatten.hpp"
#include "transform/split_static_array.hpp"
#include "grhsim_oracle.hpp"

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <tuple>

namespace {
using namespace wolvrix::lib;
using namespace wolvrix::lib::core;

void require(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}

struct Fixture {
    Design design;
    Graph& graph = design.createGraph("Top");
    ::wolvrix::lib::dialect::grh::WriterOrder writerOrder;
    SemanticTree& tree = graph.getOrCreateSemanticTree("fixture.fir", "Top", "Top");

    Fixture() { design.markAsTop("Top"); }

    ValueId input(const std::string& name, int width, std::vector<int64_t> shape = {}) {
        const auto value = graph.createValue(graph.internSymbol(name),
            {ValueType::Logic, width, false, LogicDomain::TwoState, std::move(shape)});
        graph.bindInputPort(name, value);
        return value;
    }

    ValueId compute(OperationKind kind, int width, std::initializer_list<ValueId> operands) {
        const auto op = graph.createOperation(kind);
        const auto value = graph.createValue({ValueType::Logic, width, false, LogicDomain::TwoState, {}});
        for (const auto operand : operands) graph.addOperand(op, operand);
        graph.addResult(op, value);
        return value;
    }

    SemanticId own(const std::string& name, ValueId value, SemanticPathId parent = 0) {
        const auto op = graph.valueDef(value);
        const auto node = graph.addSemanticNode({0, parent ? parent : tree.root(), name, op ? std::vector{op} :
                                                  std::vector<OperationId>{}, {value}});
        SemanticBinding binding;
        binding.semantic = node;
        binding.value = value;
        binding.sourceWidth = graph.valueWidth(value);
        graph.addSemanticBinding(binding);
        return node;
    }

    void pass(std::unique_ptr<::wolvrix::lib::core::Pass> pass, bool keepDeclaredSymbols = false) {
        ::wolvrix::lib::core::PassManager manager;
        manager.options().keepDeclaredSymbols = keepDeclaredSymbols;
        manager.addPass(std::move(pass));
        ::wolvrix::lib::core::PassDiagnostics diagnostics;
        const auto result = manager.run(design, diagnostics);
        if (!result.success)
            for (const auto& item : diagnostics.messages()) std::cerr << item.message << '\n';
        require(result.success, "F34 pass failed");
        require(graph.validateSemanticTree().empty() && graph.validateSemanticBindings().empty() &&
                graph.validateUseLists().empty(), "F34 pass left an inconsistent graph");
    }
};

void retainedBindings()
{
    Fixture f;
    const auto input = f.input("input", 8);
    const auto gate = f.input("gate", 8);
    std::array<ValueId, 5> copies;
    std::array<SemanticId, 5> nodes;
    std::array<OperationId, 5> consumers;
    for (std::size_t i = 0; i < copies.size(); ++i) {
        const auto name = "copy" + std::to_string(i);
        copies[i] = f.compute(::wolvrix::lib::dialect::grh::op::bitNot, 8, {input});
        const auto op = f.graph.valueDef(copies[i]);
        nodes[i] = f.own(name, copies[i]);
        const auto origin = ingest::node::key({"fixture", "Top", "Top", {}, name, {}});
        ingest::node::Attributes attrs;
        attrs.members = {origin};
        attrs.origins = {origin};
        attrs.roots = {{origin, 0}};
        ingest::node::write(f.graph, op, std::move(attrs));
        const auto result = f.compute(::wolvrix::lib::dialect::grh::op::bitAnd, 8, {gate, copies[i]});
        consumers[i] = f.graph.valueDef(result);
        const auto output = "out" + std::to_string(i);
        const auto consumer = f.own(output, result);
        f.graph.bindOutputPort(output, result);
        f.graph.addSemanticBoundaryUse({nodes[i], consumer, copies[i], consumers[i], 1, "data"});
    }
    const auto representative = f.graph.valueDef(copies[0]);
    const auto before = f.graph.operations().size();
    {
        ::wolvrix::lib::transform::SemanticExchangeOptions options;
        options.directory = WOLVRIX_F34_TEST_ARTIFACT_DIR;
        options.pass = "common-expr";
        ::wolvrix::lib::transform::SemanticNodeExchange trace(f.graph, options);
        f.pass(std::make_unique<transform::CommonExprPass>(), true);
        trace.finish("post-common-expr");
        std::ifstream journal(options.directory / "evolution.tsv");
        const std::string contents{std::istreambuf_iterator<char>(journal), {}};
        require(contents.find("\tcommon_expression\t") != std::string::npos &&
                contents.find("\"relation\":\"merge\"") != std::string::npos,
                "CommonExpr did not record operand changes and shared Node lineage");
    }
    require(f.graph.operations().size() == before, "CSE performed hidden DCE");
    const auto attrs = ingest::node::read(f.graph, representative);
    require(attrs.origins.size() == 5 && attrs.roots.size() == 5, "CSE lost source origins or result roots");
    f.pass(std::make_unique<transform::DeadCodeElimPass>());
    require(f.graph.operations().size() == before - 4, "DCE did not reclaim four duplicate operations");
    for (std::size_t i = 0; i < copies.size(); ++i) {
        const auto node = f.graph.semanticNodeState(nodes[i]);
        require(node.operations == std::vector{representative} && node.anchors == std::vector{copies[0]},
                "CSE did not preserve active Node and anchor on the representative");
        const auto binding = std::find_if(f.graph.semanticBindings().begin(), f.graph.semanticBindings().end(),
            [&](const auto& entry) { return entry.semantic == nodes[i]; });
        require(binding != f.graph.semanticBindings().end() && binding->value == copies[0],
                "CSE did not migrate the source binding");
        require(f.graph.opOperands(consumers[i])[1] == copies[0], "CSE chose a different representative");
        const auto uses = f.graph.semanticBoundaryUsesForOperation(consumers[i]);
        require(uses.size() == 1 && uses[0].source == nodes[i] && uses[0].value == copies[0] &&
                uses[0].operandIndex == 1, "CSE lost or changed the source consumer slot");
    }
    grhsim_test::Oracle oracle(f.graph);
    for (const uint64_t bits : {0, 19, 255}) {
        const auto outputs = oracle.eval({{"input", bits}, {"gate", 0x5a}}).outputs;
        for (const auto& [_, value] : outputs)
            require(slang::SVInt::fromString(value).as<uint64_t>() == ((~bits) & 0x5a),
                    "CSE disagrees with the independent scalar expectation");
    }
}

void namedExpressionRetirement()
{
    Fixture f;
    const auto index = f.input("index", 9);
    const auto indexNode = f.own("index", index);
    const auto zero = f.compute(::wolvrix::lib::dialect::grh::op::constant, 9, {});
    f.graph.setAttr(f.graph.valueDef(zero), "constValue", std::string("9'h0"));
    f.graph.setMetadata("firrtl.nodeAnnotations", true);

    // GSIM allocates sibling SuperNodes by name and visits them in reverse
    // order. The winner here is neither the first nor the last declaration.
    const std::array names{"_out_T_1", "_out_T_9", "_out_T_5", "_out_T_11"};
    constexpr std::size_t representativeIndex = 1;
    std::array<ValueId, names.size()> copies;
    std::array<SemanticId, names.size()> nodes;
    std::vector<OperationId> consumers;
    std::vector<SemanticId> outputNodes;
    for (std::size_t i = 0; i < names.size(); ++i) {
        const auto predicate = f.compute(::wolvrix::lib::dialect::grh::op::eq, 1, {index, zero});
        const auto predicateOp = f.graph.valueDef(predicate);
        copies[i] = f.compute(::wolvrix::lib::dialect::grh::op::assign, 1, {predicate});
        const auto root = f.graph.valueDef(copies[i]);
        nodes[i] = f.own(names[i], copies[i]);
        f.graph.setOpSemanticIds(predicateOp, std::span(&nodes[i], 1));
        f.graph.addSemanticBoundaryUse({indexNode, nodes[i], index});

        const auto origin = ingest::node::key({"fixture", "Top", "Top", {}, names[i], {}});
        ingest::node::Attributes attrs;
        attrs.members = {origin};
        attrs.origins = {origin};
        attrs.roots = {{origin, 0}};
        ingest::node::write(f.graph, root, std::move(attrs));

        const auto addConsumer = [&] {
            const auto result = f.compute(::wolvrix::lib::dialect::grh::op::assign, 1, {copies[i]});
            const auto operation = f.graph.valueDef(result);
            const auto output = "out" + std::to_string(consumers.size());
            const auto outputNode = f.own(output, result);
            f.graph.bindOutputPort(output, result);
            f.graph.addSemanticBoundaryUse({nodes[i], outputNode, copies[i]});
            f.graph.addSemanticBoundaryUse({nodes[i], outputNode, copies[i], operation, 0, "data"});
            consumers.push_back(operation);
            outputNodes.push_back(outputNode);
        };
        addConsumer();
        if (i == 0) addConsumer();
    }

    const auto operationCount = f.graph.operations().size();
    std::vector<int64_t> sourceOrder(f.tree.nodeCapacity());
    sourceOrder[nodes[representativeIndex]] = 1;
    int64_t nextSourceRank = 2;
    for (std::size_t i = 0; i < nodes.size(); ++i)
        if (i != representativeIndex) sourceOrder[nodes[i]] = nextSourceRank++;
    f.graph.setMetadata("firrtl.commonExprSourceOrder", std::move(sourceOrder));
    f.pass(std::make_unique<transform::CommonExprPass>());
    require(f.graph.operations().size() == operationCount, "CSE performed hidden DCE on named expressions");
    f.pass(std::make_unique<transform::DeadCodeElimPass>());

    const auto representative = nodes[representativeIndex];
    for (std::size_t i = 0; i < names.size(); ++i) {
        require(f.tree.contains(nodes[i]) == (i == representativeIndex),
                "CSE retained a duplicate name or retired the native representative");
    }
    const auto bindings = f.graph.semanticBindingsForNode(representative);
    require(bindings.size() == 1, "CSE lost the representative binding");
    const auto representativeValue = bindings.front().value;
    const auto attrs = ingest::node::read(f.graph, f.graph.valueDef(representativeValue));
    require(attrs.origins.size() == names.size() && attrs.roots.size() == 1,
            "CSE must preserve retired declarations as origins of the surviving result");
    for (const auto operation : consumers) {
        const auto uses = f.graph.semanticBoundaryUsesForOperation(operation);
        require(f.graph.opOperands(operation).front() == representativeValue && uses.size() == 1 &&
                uses.front().source == representative && uses.front().value == representativeValue &&
                uses.front().operandIndex == 0, "CSE did not redirect the named consumer at its original slot");
    }
    for (const auto output : outputNodes) {
        const auto uses = f.graph.semanticBoundaryUsesForNode(output);
        require(std::ranges::any_of(uses, [&](const auto& use) {
            return use.source == representative && use.value == representativeValue && !use.user;
        }), "CSE did not redirect the FIRRTL name reference");
    }

    grhsim_test::Oracle oracle(f.graph);
    for (const uint64_t bits : {0, 19, 511}) {
        const auto outputs = oracle.eval({{"index", bits}}).outputs;
        require(outputs.size() == consumers.size(), "CSE changed the output interface");
        for (const auto& [_, value] : outputs) {
            require(slang::SVInt::fromString(value).as<uint64_t>() == (bits == 0),
                    "CSE changed the equality result");
        }
    }
}

void namedConsumerCount()
{
    Fixture f;
    f.graph.setMetadata("firrtl.nodeAnnotations", true);
    const auto data = f.input("data", 1);
    const auto valid = f.input("valid", 1);
    const auto gate = f.input("gate", 1);
    const auto dataNode = f.own("data", data);
    const auto validNode = f.own("valid", valid);
    const auto first = f.compute(::wolvrix::lib::dialect::grh::op::bitAnd, 1, {data, valid});
    const auto second = f.compute(::wolvrix::lib::dialect::grh::op::bitAnd, 1, {data, valid});
    const auto firstNode = f.own("first", first);
    const auto secondNode = f.own("second", second);
    for (const auto node : {firstNode, secondNode}) {
        f.graph.addSemanticBoundaryUse({dataNode, node, data});
        f.graph.addSemanticBoundaryUse({validNode, node, valid});
    }

    const auto masked = f.compute(::wolvrix::lib::dialect::grh::op::bitAnd, 1, {first, gate});
    const auto inverted = f.compute(::wolvrix::lib::dialect::grh::op::bitNot, 1, {first});
    const auto left = f.compute(::wolvrix::lib::dialect::grh::op::bitOr, 1, {masked, inverted});
    const auto right = f.compute(::wolvrix::lib::dialect::grh::op::assign, 1, {second});
    const auto leftNode = f.own("left", left);
    const auto rightNode = f.own("right", right);
    f.graph.bindOutputPort("left", left);
    f.graph.bindOutputPort("right", right);
    // Two SSA uses belong to one named Node. Each expression has one
    // distinct named consumer and keeps its own producer.
    for (const auto value : {masked, inverted}) {
        const auto operation = f.graph.valueDef(value);
        f.graph.setOpSemanticIds(operation, std::span(&leftNode, 1));
        f.graph.addSemanticBoundaryUse({firstNode, leftNode, first, operation, 0, "data"});
    }
    const auto rightOp = f.graph.valueDef(right);
    f.graph.addSemanticBoundaryUse({secondNode, rightNode, second, rightOp, 0, "data"});

    f.pass(std::make_unique<transform::CommonExprPass>());
    f.pass(std::make_unique<transform::DeadCodeElimPass>());
    require(f.tree.contains(firstNode) && f.tree.contains(secondNode),
            "CSE retired two observable and/or expression names");
    const auto firstBindings = f.graph.semanticBindingsForNode(firstNode);
    const auto secondBindings = f.graph.semanticBindingsForNode(secondNode);
    require(firstBindings.size() == 1 && secondBindings.size() == 1 &&
            firstBindings.front().value == first && secondBindings.front().value == second &&
            f.graph.opOperands(rightOp).front() == second,
            "CSE shared expressions with only one named consumer each");
    grhsim_test::Oracle oracle(f.graph);
    for (const uint64_t dataBit : {0, 1})
        for (const uint64_t validBit : {0, 1})
            for (const uint64_t gateBit : {0, 1}) {
                const auto outputs = oracle.eval({{"data", dataBit}, {"valid", validBit}, {"gate", gateBit}}).outputs;
                const auto leftExpected = ((dataBit & validBit & gateBit) | !(dataBit & validBit));
                const auto rightExpected = dataBit & validBit;
                require(slang::SVInt::fromString(outputs.at("left")).as<uint64_t>() == leftExpected &&
                        slang::SVInt::fromString(outputs.at("right")).as<uint64_t>() == rightExpected,
                        "two-name CSE changed a consumer result");
            }
}

void physicalConsumerCountIgnoresDeadCone()
{
    namespace op = ::wolvrix::lib::dialect::grh::op;
    for (const bool liveConcat : {false, true}) {
        Fixture f;
        f.graph.setMetadata("firrtl.nodeAnnotations", true);
        const auto data = f.input("data", 2);
        const auto gate = f.input("gate", 2);
        const auto first = f.compute(op::bitAnd, 2, {data, gate});
        const auto second = f.compute(op::bitAnd, 2, {data, gate});
        const auto firstUse = f.compute(op::bitNot, 2, {first});
        const auto secondUse = f.compute(op::bitXor, 2, {second, gate});
        const auto result = f.compute(op::bitOr, 2, {firstUse, secondUse});
        const auto node = f.own("out", result);
        f.graph.bindOutputPort("out", result);
        const auto concat = f.compute(op::concat, 4, {first, gate});
        const auto concatOp = f.graph.valueDef(concat);
        const auto useOp = f.graph.valueDef(secondUse);
        for (const auto value : {first, second, firstUse, secondUse, concat})
            f.graph.setOpSemanticIds(f.graph.valueDef(value), std::span(&node, 1));
        if (liveConcat) {
            const auto extra = f.compute(op::assign, 4, {concat});
            f.own("extra", extra);
            f.graph.bindOutputPort("extra", extra);
        }

        f.pass(std::make_unique<transform::CommonExprPass>());
        require(f.graph.valueDef(concat) == concatOp, "CSE erased the concat before DCE");
        require(f.graph.opOperands(useOp).front() == (liveConcat ? first : second),
                "CSE fanout did not distinguish reachable and dead consumers");
    }
}

void namedComparisonWithOneConsumer()
{
    namespace op = ::wolvrix::lib::dialect::grh::op;
    Fixture f;
    f.graph.setMetadata("firrtl.nodeAnnotations", true);
    const auto index = f.input("index", 3);
    const auto gate = f.input("gate", 1);
    const auto indexNode = f.own("index", index);
    const auto zero = f.compute(op::constant, 3, {});
    f.graph.setAttr(f.graph.valueDef(zero), "constValue", std::string("3'h0"));

    const auto intMatch = f.compute(op::eq, 1, {index, zero});
    const auto fpMatch = f.compute(op::eq, 1, {index, zero});
    const auto intNode = f.own("int_match", intMatch);
    const auto fpNode = f.own("fp_match", fpMatch);
    const auto intComparison = f.graph.valueDef(intMatch);
    const auto fpComparison = f.graph.valueDef(fpMatch);
    f.graph.addSemanticBoundaryUse({indexNode, intNode, index, intComparison, 0, "data"});
    f.graph.addSemanticBoundaryUse({indexNode, fpNode, index, fpComparison, 0, "data"});

    const auto intOut = f.compute(op::bitAnd, 1, {intMatch, gate});
    const auto fpTerm = f.compute(op::bitXor, 1, {fpMatch, gate});
    const auto fpOut = f.compute(op::bitOr, 1, {fpTerm, fpMatch});
    const auto intOutNode = f.own("int_out", intOut);
    const auto fpOutNode = f.own("fp_out", fpOut);
    const auto intUser = f.graph.valueDef(intOut);
    const auto fpIntermediate = f.graph.valueDef(fpTerm);
    const auto fpUser = f.graph.valueDef(fpOut);
    f.graph.addSemanticBoundaryUse({intNode, intOutNode, intMatch, intUser, 0, "data"});
    // The unnamed intermediate and the output both use the FP comparison.
    // The two references are part of the same source consumer.
    f.graph.addSemanticBoundaryUse({fpNode, fpOutNode, fpMatch, fpIntermediate, 0, "data"});
    f.graph.addSemanticBoundaryUse({fpNode, fpOutNode, fpMatch, fpUser, 1, "data"});
    f.graph.bindOutputPort("int_out", intOut);
    f.graph.bindOutputPort("fp_out", fpOut);

    const auto checkComparisons = [&] {
        require(f.tree.contains(intNode) && f.tree.contains(fpNode),
                "CSE retired a comparison with one named consumer");
        const auto intBindings = f.graph.semanticBindingsForNode(intNode);
        const auto fpBindings = f.graph.semanticBindingsForNode(fpNode);
        require(intBindings.size() == 1 && intBindings.front().value == intMatch &&
                fpBindings.size() == 1 && fpBindings.front().value == fpMatch,
                "CSE shared comparisons whose SSA uses belong to one named consumer each");
        require(f.graph.valueDef(intMatch) == intComparison && f.graph.valueDef(fpMatch) == fpComparison &&
                f.graph.opOperands(intUser)[0] == intMatch &&
                f.graph.opOperands(fpIntermediate)[0] == fpMatch && f.graph.opOperands(fpUser)[1] == fpMatch,
                "CSE changed the producer of a named comparison or one of its uses");
    };
    f.pass(std::make_unique<transform::CommonExprPass>());
    checkComparisons();
    f.pass(std::make_unique<transform::DeadCodeElimPass>());
    checkComparisons();

    grhsim_test::Oracle oracle(f.graph);
    for (const uint64_t indexBits : {0, 7}) {
        for (const uint64_t gateBit : {0, 1}) {
            const auto outputs = oracle.eval({{"index", indexBits}, {"gate", gateBit}}).outputs;
            const uint64_t match = indexBits == 0;
            require(slang::SVInt::fromString(outputs.at("int_out")).as<uint64_t>() == (match & gateBit) &&
                    slang::SVInt::fromString(outputs.at("fp_out")).as<uint64_t>() == ((match ^ gateBit) | match),
                    "CSE changed a comparison consumer result");
        }
    }
}

void namedWrappedLogic()
{
    namespace op = ::wolvrix::lib::dialect::grh::op;
    for (const auto [kind, count] : {std::pair{op::bitAnd, 4}, std::pair{op::bitAnd, 5},
                                    std::pair{op::bitOr, 2}, std::pair{op::eq, 2}, std::pair{op::mux, 2}}) {
        Fixture f;
        f.graph.setMetadata("firrtl.nodeAnnotations", true);
        const auto match = f.input("match", 1);
        const auto enable = f.input("enable", 1);
        const auto matchNode = f.own("match", match);
        const auto enableNode = f.own("enable", enable);
        const auto fallback = f.compute(op::constant, 1, {});
        f.graph.setAttr(f.graph.valueDef(fallback), "constValue", std::string("1'b0"));
        std::vector<SemanticId> names;
        std::vector<std::pair<ValueId, OperationId>> uses;
        for (int i = 0; i < count; ++i) {
            const auto logic = kind == op::mux ? f.compute(kind, 1, {match, enable, fallback}) :
                                                f.compute(kind, 1, {match, enable});
            const auto logicOp = f.graph.valueDef(logic);
            const auto result = f.compute(op::assign, 1, {logic});
            const auto node = f.own("logic" + std::to_string(i), result);
            names.push_back(node);
            f.graph.setOpSemanticIds(logicOp, std::span(&node, 1));
            f.graph.addSemanticBoundaryUse({matchNode, node, match, logicOp, 0, "data"});
            f.graph.addSemanticBoundaryUse({enableNode, node, enable, logicOp, 1, "data"});

            const auto output = f.compute(op::assign, 1, {result});
            const auto outputName = "out" + std::to_string(i);
            const auto consumer = f.own(outputName, output);
            const auto consumerOp = f.graph.valueDef(output);
            f.graph.addSemanticBoundaryUse({node, consumer, result, consumerOp, 0, "data"});
            f.graph.bindOutputPort(outputName, output);
            uses.emplace_back(result, consumerOp);
        }

        f.pass(std::make_unique<transform::CommonExprPass>());
        f.pass(std::make_unique<transform::DeadCodeElimPass>());
        const auto retained = std::ranges::count_if(names, [&](const auto node) { return f.tree.contains(node); });
        require(retained == (count == 5 ? 1 : count), "CSE used the copy threshold for wrapped logic");
        if (count < 5) {
            for (const auto& [value, consumer] : uses)
                require(f.graph.opOperands(consumer).front() == value, "CSE redirected independent wrapped logic");
        }

        grhsim_test::Oracle oracle(f.graph);
        for (uint64_t bits = 0; bits < 4; ++bits) {
            const auto outputs = oracle.eval({{"match", bits & 1}, {"enable", bits >> 1}}).outputs;
            for (const auto& [_, value] : outputs)
                require(slang::SVInt::fromString(value).as<uint64_t>() ==
                            uint64_t(kind == op::bitOr ? bits != 0 : bits == 3 || (kind == op::eq && bits == 0)),
                        "CSE changed a wrapped logic result");
        }
    }
}

void namedTwoAssignmentNodes()
{
    Fixture f;
    f.graph.setMetadata("firrtl.nodeAnnotations", true);
    const auto data = f.input("data", 1);
    const auto dataNode = f.own("data", data);
    std::array<SemanticId, 2> names;
    std::array<ValueId, 2> values;
    for (std::size_t i = 0; i < names.size(); ++i) {
        values[i] = f.compute(::wolvrix::lib::dialect::grh::op::assign, 1, {data});
        names[i] = f.own("copy" + std::to_string(i), values[i]);
        const auto assignment = f.graph.valueDef(values[i]);
        f.graph.addSemanticBoundaryUse({dataNode, names[i], data, assignment, 0, "data"});
    }
    const auto output = f.compute(::wolvrix::lib::dialect::grh::op::bitXor, 1, {values[0], values[1]});
    const auto outputNode = f.own("out", output);
    f.graph.bindOutputPort("out", output);
    const auto consumer = f.graph.valueDef(output);
    for (std::size_t i = 0; i < names.size(); ++i)
        f.graph.addSemanticBoundaryUse({names[i], outputNode, values[i], consumer,
                                        static_cast<uint32_t>(i), "data"});

    f.pass(std::make_unique<transform::CommonExprPass>());
    f.pass(std::make_unique<transform::DeadCodeElimPass>());
    require(f.tree.contains(names[0]) != f.tree.contains(names[1]),
            "CSE did not retire one of two equivalent named assignment nodes");
    const auto representative = f.tree.contains(names[0]) ? names[0] : names[1];
    const auto bindings = f.graph.semanticBindingsForNode(representative);
    require(bindings.size() == 1, "CSE lost the surviving assignment representative");
    const auto representativeValue = bindings.front().value;
    require(f.graph.opOperands(consumer)[0] == representativeValue &&
            f.graph.opOperands(consumer)[1] == representativeValue,
            "CSE failed to redirect both assignment operands to the representative");
    const auto uses = f.graph.semanticBoundaryUsesForOperation(consumer);
    require(uses.size() == 2 && std::ranges::all_of(uses, [&](const auto& use) {
                return use.source == representative && use.value == representativeValue;
            }),
            "CSE failed to redirect both assignment consumer boundaries");
    grhsim_test::Oracle oracle(f.graph);
    for (const uint64_t bit : {0, 1}) {
        const auto outputs = oracle.eval({{"data", bit}}).outputs;
        require(slang::SVInt::fromString(outputs.at("out")).as<uint64_t>() == 0,
                "CSE changed a two-name assignment result");
    }
}

void namedSliceThroughLocalCopies(bool narrowed)
{
    namespace op = ::wolvrix::lib::dialect::grh::op;
    Fixture f;
    f.graph.setMetadata("firrtl.nodeAnnotations", true);
    const auto tag = f.input("tag", 3);
    const auto tagNode = f.own("tag", tag);
    std::array<SemanticId, 3> slices;
    std::array<ValueId, 3> anchors;
    std::array<OperationId, 3> consumers;
    for (std::size_t index = 0; index < slices.size(); ++index) {
        const auto bits = f.compute(op::sliceStatic, 2, {tag});
        const auto slice = f.graph.valueDef(bits);
        f.graph.setAttr(slice, "sliceStart", int64_t{0});
        f.graph.setAttr(slice, "sliceEnd", int64_t{1});
        const auto localCopy = f.compute(op::assign, 2, {bits});
        if (narrowed)
            f.graph.setAttr(f.graph.valueDef(localCopy), transform::kNarrowedSliceReference, true);
        const auto anchor = f.compute(op::assign, 2, {localCopy});
        const auto node = f.own("tagSlice" + std::to_string(index), anchor);
        f.graph.setOpSemanticIds(slice, std::span(&node, 1));
        f.graph.setOpSemanticIds(f.graph.valueDef(localCopy), std::span(&node, 1));
        f.graph.addSemanticBoundaryUse({tagNode, node, tag, slice, 0});
        slices[index] = node;
        anchors[index] = anchor;

        const auto highName = "high" + std::to_string(index);
        const auto high = f.input(highName, 1);
        const auto highNode = f.own(highName, high);
        const auto result = f.compute(op::concat, 3, {high, anchor});
        const auto outputName = "out" + std::to_string(index);
        const auto output = f.own(outputName, result);
        consumers[index] = f.graph.valueDef(result);
        f.graph.addSemanticBoundaryUse({highNode, output, high, consumers[index], 0});
        f.graph.addSemanticBoundaryUse({node, output, anchor, consumers[index], 1});
        f.graph.bindOutputPort(outputName, result);
    }

    f.pass(std::make_unique<transform::CommonExprPass>());
    f.pass(std::make_unique<transform::DeadCodeElimPass>());
    for (std::size_t index = 0; index < slices.size(); ++index) {
        require(f.tree.contains(slices[index]), "CSE retired a named slice wrapped by local identity copies");
        require(f.graph.opOperands(consumers[index])[1] == anchors[index],
                "CSE redirected an independent slice consumer");
    }
    grhsim_test::Oracle oracle(f.graph);
    for (uint64_t tagBits = 0; tagBits < 8; ++tagBits) {
        const auto outputs = oracle.eval({{"tag", tagBits}, {"high0", 0}, {"high1", 1}, {"high2", 0}}).outputs;
        const auto low = tagBits & 3;
        require(slang::SVInt::fromString(outputs.at("out0")).as<uint64_t>() == low &&
                slang::SVInt::fromString(outputs.at("out1")).as<uint64_t>() == (4 | low) &&
                slang::SVInt::fromString(outputs.at("out2")).as<uint64_t>() == low,
                "CSE changed a local slice consumer output");
    }
}

void sharedAssignmentCanRepresentDuplicate()
{
    Fixture f;
    f.graph.setMetadata("firrtl.nodeAnnotations", true);
    const auto input = f.input("data", 1);
    const auto inputNode = f.own("data", input);
    const auto shared = f.compute(::wolvrix::lib::dialect::grh::op::assign, 1, {input});
    const auto sharedNode = f.own("shared", shared);
    const auto duplicate = f.compute(::wolvrix::lib::dialect::grh::op::assign, 1, {input});
    const auto duplicateNode = f.own("duplicate", duplicate);
    const auto sharedOp = f.graph.valueDef(shared);
    const auto duplicateOp = f.graph.valueDef(duplicate);
    f.graph.addSemanticBoundaryUse({inputNode, sharedNode, input, sharedOp, 0, "data"});
    f.graph.addSemanticBoundaryUse({inputNode, duplicateNode, input, duplicateOp, 0, "data"});

    const auto out = f.compute(::wolvrix::lib::dialect::grh::op::bitAnd, 1, {shared, duplicate});
    const auto outNode = f.own("out", out);
    const auto outOp = f.graph.valueDef(out);
    f.graph.addOpSemanticIds(sharedOp, std::span(&outNode, 1));
    f.graph.addSemanticBoundaryUse({sharedNode, outNode, shared, outOp, 0, "data"});
    f.graph.addSemanticBoundaryUse({duplicateNode, outNode, duplicate, outOp, 1, "data"});
    f.graph.bindOutputPort("out", out);
    std::vector<int64_t> ranks(f.tree.nodeCapacity());
    ranks[sharedNode] = 1;
    ranks[duplicateNode] = 2;
    f.graph.setMetadata("firrtl.commonExprSourceOrder", std::move(ranks));

    f.pass(std::make_unique<transform::CommonExprPass>());
    f.pass(std::make_unique<transform::DeadCodeElimPass>());
    require(f.tree.contains(sharedNode) && !f.tree.contains(duplicateNode),
            "CSE could not keep a shared assignment as the named representative");
    const auto owners = f.graph.opSemanticIds(sharedOp);
    require(owners.size() == 2 && std::ranges::find(owners, outNode) != owners.end() &&
            std::ranges::find(owners, sharedNode) != owners.end() &&
            f.graph.opOperands(outOp)[0] == shared && f.graph.opOperands(outOp)[1] == shared,
            "CSE changed shared assignment ownership or failed to redirect the duplicate");
    grhsim_test::Oracle oracle(f.graph);
    for (const uint64_t bit : {0, 1})
        require(slang::SVInt::fromString(oracle.eval({{"data", bit}}).outputs.at("out")).as<uint64_t>() == bit,
                "CSE changed the output of a shared assignment");
}

void sharedAssignmentWithSamePhysicalInput()
{
    for (const bool sameInput : {false, true}) {
        Fixture f;
        f.graph.setMetadata("firrtl.nodeAnnotations", true);
        const auto input = f.input("data", 1);
        f.own("first_source", input);
        f.own("second_source", input);

        const auto expression = f.compute(::wolvrix::lib::dialect::grh::op::bitNot, 1, {input});
        const auto alternate = sameInput ? expression : f.compute(::wolvrix::lib::dialect::grh::op::bitNot, 1, {input});
        const auto intermediate = f.compute(::wolvrix::lib::dialect::grh::op::assign, 1, {alternate});
        const auto duplicate = f.compute(::wolvrix::lib::dialect::grh::op::assign, 1, {intermediate});
        const auto representative = f.compute(::wolvrix::lib::dialect::grh::op::assign, 1, {expression});
        const auto duplicateNode = f.own("duplicate", duplicate);
        const auto representativeNode = f.own("representative", representative);
        const auto duplicateOp = f.graph.valueDef(duplicate);
        const auto representativeOp = f.graph.valueDef(representative);

        const auto out = f.compute(::wolvrix::lib::dialect::grh::op::bitAnd, 1, {duplicate, representative});
        const auto outNode = f.own("out", out);
        const auto outOp = f.graph.valueDef(out);
        f.graph.addOpSemanticIds(duplicateOp, std::span(&outNode, 1));
        f.graph.addSemanticBoundaryUse({duplicateNode, outNode, duplicate, outOp, 0, "data"});
        f.graph.addSemanticBoundaryUse({representativeNode, outNode, representative, outOp, 1, "data"});
        f.graph.bindOutputPort("out", out);
        std::vector<int64_t> ranks(f.tree.nodeCapacity());
        ranks[representativeNode] = 1;
        ranks[duplicateNode] = 2;
        f.graph.setMetadata("firrtl.commonExprSourceOrder", std::move(ranks));

        f.pass(std::make_unique<transform::CommonExprPass>());
        require(f.tree.contains(representativeNode) && f.tree.contains(duplicateNode) != sameInput,
                "CSE did not distinguish identical and independently computed copy inputs");
        if (sameInput) {
            require(f.graph.opOperands(outOp)[0] == representative &&
                    std::ranges::find(f.graph.opSemanticIds(representativeOp), outNode) !=
                        f.graph.opSemanticIds(representativeOp).end(),
                    "CSE did not move the shared assignment's consumer to the representative");
            const auto boundaries = f.graph.semanticBoundaryUsesForOperation(outOp);
            require(boundaries.size() == 2 && std::ranges::all_of(boundaries, [&](const auto& boundary) {
                        return boundary.source == representativeNode && boundary.value == representative;
                    }), "CSE did not migrate the shared assignment's data boundary");
        }
        f.pass(std::make_unique<transform::DeadCodeElimPass>());
        grhsim_test::Oracle oracle(f.graph);
        for (const uint64_t bit : {0, 1})
            require(slang::SVInt::fromString(oracle.eval({{"data", bit}}).outputs.at("out")).as<uint64_t>() == (1 ^ bit),
                    "CSE changed a shared assignment result");
    }
}

void sharedMuxRetiresDuplicateLanes()
{
    Fixture f;
    f.graph.setMetadata("firrtl.nodeAnnotations", true);
    const std::array selectors{f.input("select", 1), f.input("yes", 1), f.input("no", 1)};
    const std::array inputs{f.own("select", selectors[0]), f.own("yes", selectors[1]),
                            f.own("no", selectors[2])};
    std::array<SemanticId, 5> lanes;
    std::array<SemanticId, 5> outputs;
    std::array<OperationId, 5> laneOps;
    std::array<OperationId, 5> outputOps;
    for (std::size_t i = 0; i < lanes.size(); ++i) {
        const auto name = std::to_string(i);
        const auto lane = f.compute(::wolvrix::lib::dialect::grh::op::mux, 1, {selectors[0], selectors[1], selectors[2]});
        lanes[i] = f.own("lane" + name, lane);
        laneOps[i] = f.graph.valueDef(lane);
        for (uint32_t input = 0; input < inputs.size(); ++input)
            f.graph.addSemanticBoundaryUse({inputs[input], lanes[i], selectors[input], laneOps[i], input, "data"});

        const auto outputGate = f.input("gate" + name, 1);
        const auto out = f.compute(::wolvrix::lib::dialect::grh::op::mux, 1, {outputGate, lane, selectors[2]});
        outputs[i] = f.own("out" + name, out);
        outputOps[i] = f.graph.valueDef(out);
        f.graph.addOpSemanticIds(laneOps[i], std::span(&outputs[i], 1));
        f.graph.addSemanticBoundaryUse({lanes[i], outputs[i], lane, outputOps[i], 1, "data"});
        f.graph.bindOutputPort("out" + name, out);
    }
    std::vector<int64_t> ranks(f.tree.nodeCapacity());
    for (std::size_t i = 0; i < lanes.size(); ++i)
        ranks[lanes[i]] = static_cast<int64_t>(lanes.size() - i);
    f.graph.setMetadata("firrtl.commonExprSourceOrder", std::move(ranks));

    f.pass(std::make_unique<transform::CommonExprPass>());
    f.pass(std::make_unique<transform::DeadCodeElimPass>());
    const auto representative = lanes.back();
    const auto op = laneOps.back();
    const auto value = f.graph.opResults(op).front();
    require(f.tree.contains(representative), "CSE retired the ranked mux representative");
    grhsim_test::Oracle oracle(f.graph);
    for (std::size_t i = 0; i < lanes.size(); ++i) {
        require(i == lanes.size() - 1 || !f.tree.contains(lanes[i]), "CSE retained an equivalent mux lane");
        const auto owners = f.graph.opSemanticIds(op);
        require(std::ranges::find(owners, outputs[i]) != owners.end() &&
                f.graph.opOperands(outputOps[i])[1] == value, "CSE lost a mux consumer membership");
        const auto uses = f.graph.semanticBoundaryUsesForOperation(outputOps[i]);
        require(std::ranges::find(uses, SemanticBoundaryUse{representative, outputs[i], value, outputOps[i], 1, "data"})
                    != uses.end(), "CSE lost a mux consumer boundary");
    }
    for (uint64_t bits = 0; bits < 16; ++bits) {
        const auto select = (bits >> 3) & 1;
        const auto yes = (bits >> 2) & 1;
        const auto no = (bits >> 1) & 1;
        const auto gate = bits & 1;
        const auto values = oracle.eval({{"select", select}, {"yes", yes}, {"no", no},
                                        {"gate0", gate}, {"gate1", gate}, {"gate2", gate},
                                        {"gate3", gate}, {"gate4", gate}}).outputs;
        for (const auto& [name, result] : values)
            require(slang::SVInt::fromString(result).as<uint64_t>() == (gate && select ? yes : no),
                    "CSE changed the output of a shared mux lane");
    }
}

void namedCrossInstanceExpressions()
{
    Fixture f;
    f.graph.setMetadata("firrtl.nodeAnnotations", true);
    const auto enable = f.input("enable", 1);
    const auto valid = f.input("valid", 1);
    const auto enableNode = f.own("enable", enable);
    const auto validNode = f.own("valid", valid);
    const auto busy = f.tree.addPath(f.tree.root(), "intBusyTable");
    const auto tags = f.tree.addPath(f.tree.root(), "rcTagTable");
    const auto duplicate = f.compute(::wolvrix::lib::dialect::grh::op::bitAnd, 1, {enable, valid});
    const auto representative = f.compute(::wolvrix::lib::dialect::grh::op::bitAnd, 1, {enable, valid});
    const auto duplicateNode = f.own("_tmp_T", duplicate, busy);
    const auto representativeNode = f.own("writeEnable", representative, tags);
    for (const auto node : {duplicateNode, representativeNode}) {
        f.graph.addSemanticBoundaryUse({enableNode, node, enable});
        f.graph.addSemanticBoundaryUse({validNode, node, valid});
    }
    std::array<OperationId, 3> consumers;
    for (std::size_t i = 0; i < consumers.size(); ++i) {
        const bool useDuplicate = i < 2;
        const auto value = useDuplicate ? duplicate : representative;
        const auto source = useDuplicate ? duplicateNode : representativeNode;
        const auto output = f.compute(::wolvrix::lib::dialect::grh::op::assign, 1, {value});
        consumers[i] = f.graph.valueDef(output);
        const auto name = "out" + std::to_string(i);
        const auto target = f.own(name, output);
        f.graph.bindOutputPort(name, output);
        f.graph.addSemanticBoundaryUse({source, target, value, consumers[i], 0, "data"});
    }
    f.tree.flatten();
    f.pass(std::make_unique<transform::CommonExprPass>());
    f.pass(std::make_unique<transform::DeadCodeElimPass>());
    require(!f.tree.contains(duplicateNode) && f.tree.contains(representativeNode),
            "CSE failed to retire a duplicate with the same named inputs across instances");
    for (const auto operation : consumers) {
        const auto uses = f.graph.semanticBoundaryUsesForOperation(operation);
        require(f.graph.opOperands(operation).front() == representative && uses.size() == 1 &&
                uses.front().source == representativeNode && uses.front().value == representative,
                "CSE changed a cross-instance consumer's boundary or result");
    }
    grhsim_test::Oracle oracle(f.graph);
    for (const uint64_t validBit : {0, 1}) {
        const auto outputs = oracle.eval({{"enable", 1}, {"valid", validBit}}).outputs;
        require(outputs.size() == consumers.size(), "CSE changed the cross-instance output interface");
        for (const auto& [_, value] : outputs)
            require(slang::SVInt::fromString(value).as<uint64_t>() == validBit,
                    "CSE changed the cross-instance expression result");
    }
}

void representativeUsesEarlierDependencyOrder()
{
    Fixture f;
    f.graph.setMetadata("firrtl.nodeAnnotations", true);
    const auto input = f.input("input", 1);
    const auto inputNode = f.own("input", input);
    const auto forwarded = f.compute(::wolvrix::lib::dialect::grh::op::assign, 1, {input});
    const auto forwardingNode = f.own("aForward", forwarded);
    f.graph.addSemanticBoundaryUse({inputNode, forwardingNode, input, f.graph.valueDef(forwarded), 0, "data"});

    const auto duplicate = f.compute(::wolvrix::lib::dialect::grh::op::bitNot, 1, {forwarded});
    const auto duplicateNode = f.own("zDuplicate", duplicate);
    const auto duplicateOp = f.graph.valueDef(duplicate);
    f.graph.addSemanticBoundaryUse({forwardingNode, duplicateNode, forwarded, duplicateOp, 0, "data"});
    const auto representative = f.compute(::wolvrix::lib::dialect::grh::op::bitNot, 1, {input});
    const auto representativeNode = f.own("aRepresentative", representative);
    f.graph.addSemanticBoundaryUse({inputNode, representativeNode, input, f.graph.valueDef(representative), 0, "data"});

    for (const auto& [name, node, value] : std::array{
             std::tuple{"one", duplicateNode, duplicate},
             std::tuple{"two", duplicateNode, duplicate},
             std::tuple{"three", representativeNode, representative}}) {
        const auto result = f.compute(::wolvrix::lib::dialect::grh::op::assign, 1, {value});
        const auto consumer = f.own(name, result);
        f.graph.addSemanticBoundaryUse({node, consumer, value, f.graph.valueDef(result), 0, "data"});
        f.graph.bindOutputPort(name, result);
    }
    f.tree.flatten();
    f.pass(std::make_unique<transform::SplitStaticArrayPass>());
    f.graph.eraseSemanticNode(forwardingNode);
    f.graph.replaceAllUses(forwarded, input);
    f.graph.addSemanticBoundaryUse({inputNode, duplicateNode, input, duplicateOp, 0, "data"});

    f.pass(std::make_unique<transform::CommonExprPass>());
    require(f.tree.contains(representativeNode) && !f.tree.contains(duplicateNode),
            "CSE lost the earlier name after an upstream forwarding node retired");
    grhsim_test::Oracle oracle(f.graph);
    for (const auto &[_, value] : oracle.eval({{"input", 0}}).outputs)
        require(slang::SVInt::fromString(value).as<uint64_t>() == 1, "CSE changed a consumer value");
}

void representativeRetiresDuplicateRegisterDataName()
{
    Fixture f;
    f.graph.setMetadata("firrtl.nodeAnnotations", true);
    const auto data = f.input("data", 1);
    const auto enable = f.input("enable", 1);
    const auto clock = f.input("clock", 1);
    const auto dataNode = f.own("data", data);
    const auto enableNode = f.own("enable", enable);
    const auto clockNode = f.own("clock", clock);

    const auto representative = f.compute(::wolvrix::lib::dialect::grh::op::assign, 1, {data});
    const auto representativeNode = f.own("aRepresentative", representative);
    const auto representativeOp = f.graph.valueDef(representative);
    f.graph.addSemanticBoundaryUse({dataNode, representativeNode, data, representativeOp, 0, "data"});

    const auto duplicate = f.compute(::wolvrix::lib::dialect::grh::op::assign, 1, {data});
    const auto duplicateNode = f.own("zRegisterDataAlias", duplicate);
    const auto duplicateOp = f.graph.valueDef(duplicate);
    f.graph.addSemanticBoundaryUse({dataNode, duplicateNode, data, duplicateOp, 0, "data"});

    const auto enableCopy = f.compute(::wolvrix::lib::dialect::grh::op::assign, 1, {enable});
    const auto enableCopyNode = f.own("enableCopy", enableCopy);
    const auto writeEnable = f.compute(::wolvrix::lib::dialect::grh::op::assign, 1, {enable});
    const auto writeEnableNode = f.own("writeEnable", writeEnable);
    for (const auto [node, value] : {std::pair{enableCopyNode, enableCopy}, std::pair{writeEnableNode, writeEnable}})
        f.graph.addSemanticBoundaryUse({enableNode, node, enable, f.graph.valueDef(value), 0, "data"});

    const auto state = f.graph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl, f.graph.internSymbol("state"));
    const LogicalType stateType{ValueType::Logic, 1, false, LogicDomain::TwoState, {}};
    ::wolvrix::lib::dialect::grh::setStateLogicalType(f.graph, state, stateType);
    ::wolvrix::lib::dialect::grh::setStateInitSpec(f.graph, state, {{::wolvrix::lib::dialect::grh::InitKind::Constant, "1'b0"}});
    const auto read = f.compute(::wolvrix::lib::dialect::grh::op::registerReadPort, 1, {});
    const auto readOp = f.graph.valueDef(read);
    f.graph.setAttr(readOp, "regSymbol", std::string("state"));

    const auto writer = f.graph.createOperation(::wolvrix::lib::dialect::grh::op::registerWritePort);
    for (const auto value : {writeEnable, duplicate, clock}) f.graph.addOperand(writer, value);
    f.graph.setAttr(writer, "regSymbol", std::string("state"));
    f.graph.setAttr(writer, "eventEdge", std::vector<std::string>{"posedge"});
    f.writerOrder.assign(f.graph, writer, "state");
    const auto stateNode = f.graph.addSemanticNode(
        {0, f.tree.root(), "state", {state, writer, readOp}, {read}});
    f.graph.bindOutputPort("state", read);
    f.graph.addSemanticBoundaryUse({writeEnableNode, stateNode, writeEnable, writer, 0, "data"});
    f.graph.addSemanticBoundaryUse({duplicateNode, stateNode, duplicate, writer, 1, "data"});
    f.graph.addSemanticBoundaryUse({clockNode, stateNode, clock, writer, 2, "clock"});
    SemanticBinding next;
    next.semantic = stateNode;
    next.role = SemanticBindingRole::RegisterNext;
    next.value = duplicate;
    next.operation = writer;
    next.sourceWidth = 1;
    f.graph.addSemanticBinding(next);

    const auto output = f.compute(::wolvrix::lib::dialect::grh::op::assign, 1, {representative});
    const auto outputNode = f.own("output", output);
    const auto outputOp = f.graph.valueDef(output);
    f.graph.addSemanticBoundaryUse({representativeNode, outputNode, representative, outputOp, 0, "data"});
    f.graph.bindOutputPort("output", output);

    std::vector<int64_t> sourceOrder(f.tree.nodeCapacity());
    sourceOrder[representativeNode] = 1;
    sourceOrder[duplicateNode] = 2;
    sourceOrder[enableCopyNode] = 3;
    sourceOrder[writeEnableNode] = 4;
    f.graph.setMetadata("firrtl.commonExprSourceOrder", std::move(sourceOrder));

    f.pass(std::make_unique<transform::CommonExprPass>());
    require(f.tree.contains(representativeNode) && !f.tree.contains(duplicateNode),
            "CSE did not use the earlier representative for equivalent register data names");
    require(f.graph.opOperands(writer)[1] == representative,
            "CSE did not redirect the register data operand to the representative");
    require(f.tree.contains(writeEnableNode) && f.graph.opOperands(writer)[0] == writeEnable,
            "CSE retired the name used by the register enable");
    const auto nextBindings = f.graph.semanticBindingsForNode(stateNode);
    require(nextBindings.size() == 1 && nextBindings.front().role == SemanticBindingRole::RegisterNext &&
            nextBindings.front().value == representative && nextBindings.front().operation == writer,
            "CSE did not migrate the register-next binding with the equivalent data value");
    const auto stateUses = f.graph.semanticBoundaryUsesForNode(stateNode);
    require(std::ranges::find(stateUses,
                SemanticBoundaryUse{representativeNode, stateNode, representative, writer, 1, "data"}) !=
                stateUses.end(), "CSE did not migrate the register data boundary source");
    require(std::ranges::find(stateUses,
                SemanticBoundaryUse{clockNode, stateNode, clock, writer, 2, "clock"}) != stateUses.end(),
            "CSE changed the register event boundary");

    f.pass(std::make_unique<transform::DeadCodeElimPass>());
    require(f.graph.opOperands(writer)[1] == representative &&
            f.graph.semanticBindingsForNode(stateNode).front().value == representative,
            "DCE invalidated the migrated register data value");
    grhsim_test::Oracle oracle(f.graph);
    const auto beforeEdge = oracle.eval({{"data", 1}, {"enable", 1}, {"clock", 0}}).outputs;
    const auto afterEdge = oracle.eval({{"data", 1}, {"enable", 1}, {"clock", 1}}).outputs;
    const auto held = oracle.eval({{"data", 0}, {"enable", 1}, {"clock", 1}}).outputs;
    require(slang::SVInt::fromString(beforeEdge.at("state")).as<uint64_t>() == 0 &&
            slang::SVInt::fromString(afterEdge.at("state")).as<uint64_t>() == 1 &&
            slang::SVInt::fromString(held.at("state")).as<uint64_t>() == 1 &&
            slang::SVInt::fromString(held.at("output")).as<uint64_t>() == 0,
            "CSE changed the captured value or the register's rising-edge behavior");
}

void equivalentScalarRegisterReads()
{
    Fixture f;
    f.graph.setMetadata("firrtl.nodeAnnotations", true);
    const auto tag = f.input("tag", 8);
    const auto tagNode = f.own("tag", tag);
    const LogicalType type{ValueType::Logic, 8, false, LogicDomain::TwoState, {}};
    const auto addState = [&](const std::string& name, std::string init) {
        const auto declaration = f.graph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl, f.graph.internSymbol(name));
        ::wolvrix::lib::dialect::grh::setStateLogicalType(f.graph, declaration, type);
        ::wolvrix::lib::dialect::grh::setStateInitSpec(f.graph, declaration, {{::wolvrix::lib::dialect::grh::InitKind::Constant, std::move(init)}});
        return f.graph.addSemanticNode({0, f.tree.root(), name, {declaration}, {}});
    };
    const auto state = addState("state", "8'h12");
    const auto otherState = addState("otherState", "8'h34");
    const std::array names{"zRepresentative", "aDuplicate", "other"};
    std::array<SemanticId, names.size()> nodes;
    std::array<ValueId, names.size()> predicates;
    std::array<OperationId, names.size()> reads;
    for (std::size_t i = 0; i < names.size(); ++i) {
        const bool other = i == 2;
        const auto read = f.compute(::wolvrix::lib::dialect::grh::op::registerReadPort, 8, {});
        f.graph.setAttr(f.graph.valueDef(read), "regSymbol", std::string(other ? "otherState" : "state"));
        const auto predicate = f.compute(::wolvrix::lib::dialect::grh::op::eq, 1, {read, tag});
        predicates[i] = predicate;
        nodes[i] = f.own(names[i], predicate);
        const auto readOp = f.graph.valueDef(read);
        reads[i] = readOp;
        const auto source = other ? otherState : state;
        const std::array readOwners{source, nodes[i]};
        f.graph.setOpSemanticIds(readOp, readOwners);
        const auto op = f.graph.valueDef(predicate);
        f.graph.addSemanticBoundaryUse({source, nodes[i], read, readOp});
        f.graph.addSemanticBoundaryUse({tagNode, nodes[i], tag, op, 1, "data"});
        for (int copy = 0; copy < (i == 1 ? 2 : 1); ++copy) {
            const auto name = std::string(names[i]) + std::to_string(copy);
            const auto value = f.compute(::wolvrix::lib::dialect::grh::op::assign, 1, {predicate});
            const auto output = f.own(name, value);
            f.graph.addSemanticBoundaryUse({nodes[i], output, predicate, f.graph.valueDef(value), 0, "data"});
            f.graph.bindOutputPort(name, value);
        }
    }

    f.pass(std::make_unique<transform::CommonExprPass>());
    require(f.tree.contains(nodes[0]) && !f.tree.contains(nodes[1]) && f.tree.contains(nodes[2]),
            "CSE failed to distinguish repeated reads from reads of another register");
    require(f.graph.valueUsers(predicates[1]).empty(), "CSE left users of the duplicate comparison");
    require(std::ranges::equal(f.graph.opSemanticIds(reads[1]), std::span(&state, 1)),
            "CSE lost the duplicate comparison's register ownership");
    grhsim_test::Oracle oracle(f.graph);
    for (const uint64_t input : {0x12, 0x34}) {
        const auto outputs = oracle.eval({{"tag", input}}).outputs;
        for (const auto& [name, value] : outputs) {
            const bool expected = name == "other0" ? input == 0x34 : input == 0x12;
            require(slang::SVInt::fromString(value).as<uint64_t>() == expected,
                    "CSE changed a comparison against register state");
        }
    }
}

void equivalentStaticRegisterArrayReads()
{
    ingest::IngestRequest request;
    request.sources.push_back({ingest::SourceLanguage::Firrtl, WOLVRIX_F34_ARRAY_READ_INPUT, "array-read"});
    request.tops = {"Top"};
    request.firrtl.nodeAnnotations = true;
    request.firrtl.initPolicy = ingest::FirrtlInitPolicy::Zero;
    request.firrtl.invalidPolicy = ingest::FirrtlInvalidPolicy::Zero;
    auto ingested = ingest::readSources(request);
    require(ingested.success(), "array-read FIRRTL ingest failed");
    const auto run = [&](std::unique_ptr<::wolvrix::lib::core::Pass> pass) {
        ::wolvrix::lib::core::PassManager manager;
        manager.options().keepDeclaredSymbols = false;
        manager.addPass(std::move(pass));
        ::wolvrix::lib::core::PassDiagnostics diagnostics;
        const auto result = manager.run(*ingested.design, diagnostics);
        if (!result.success)
            for (const auto& item : diagnostics.messages()) std::cerr << item.message << '\n';
        require(result.success, "array-read pass failed");
    };
    run(std::make_unique<transform::HierFlattenPass>());
    run(std::make_unique<transform::SplitStaticArrayPass>());
    const auto& graph = *ingested.design->findGraph("Top");
    const auto& tree = *graph.semanticTree();
    const auto find = [&](const std::string& name) { return tree.findNode(tree.root(), name); };
    constexpr std::array matches{"_w_hit_vec_vmid_hit_T", "_hitVec_hit_vmid_hit_T", "_hitVec_hit_vmid_hit_T_96",
                                 "sameIndex3", "sameIndex4"};
    for (const std::string prefix : {"a.", "b."}) {
        for (const auto* name : matches) {
            const auto node = find(prefix + name);
            require(node && std::ranges::any_of(graph.semanticNodeOperations(node), [&](OperationId op) {
                return graph.opKind(op) == ::wolvrix::lib::dialect::grh::op::registerReadArrayPort;
            }), "array-read fixture did not retain indexed state under the comparison");
        }
    }

    run(std::make_unique<transform::CommonExprPass>());
    run(std::make_unique<transform::DeadCodeElimPass>());
    require(graph.validateSemanticTree().empty() && graph.validateSemanticBindings().empty() &&
                graph.validateUseLists().empty(), "array-read sharing left an inconsistent graph");
    for (const std::string prefix : {"a.", "b."}) {
        require(std::ranges::count_if(matches, [&](const char* name) { return find(prefix + name) != 0; }) == 1,
                "array-read sharing failed to retain one name per register");
        require(find(prefix + "otherIndex") && find(prefix + "dynamicIndex"),
                "array-read sharing merged a distinct index");
    }

    grhsim_test::Oracle oracle(graph);
    for (const uint64_t tag : {18, 52, 86}) {
        for (const uint64_t index : {0, 1}) {
            oracle.eval({{"clock", 0}});
            const auto outputs = oracle.eval({{"clock", 1}, {"tag", tag}, {"index", index}}).outputs;
            const auto expected = [&](uint64_t data) {
                return ((tag == data) ? 124u : 0u) | ((tag == 52) ? 2u : 0u) |
                       (tag == (index == 0 ? data : 52));
            };
            require(slang::SVInt::fromString(outputs.at("left")).as<uint64_t>() == expected(18) &&
                    slang::SVInt::fromString(outputs.at("right")).as<uint64_t>() == expected(86),
                    "array-read sharing changed the indexed comparison results");
        }
    }
}

void equivalentDynamicRegisterArrayReads()
{
    Fixture f;
    f.graph.setMetadata("firrtl.nodeAnnotations", true);
    const auto row = f.input("row", 2);
    const auto column = f.input("column", 2);
    const auto rowNode = f.own("row", row);
    const auto columnNode = f.own("column", column);
    const auto addState = [&](const char* name, const char* initializer) {
        const auto storage = f.graph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl, f.graph.internSymbol(name));
        ::wolvrix::lib::dialect::grh::setStateLogicalType(f.graph, storage, {ValueType::Logic, 32, false, LogicDomain::TwoState, {2, 2}});
        ::wolvrix::lib::dialect::grh::setStateInitSpec(f.graph, storage, {{::wolvrix::lib::dialect::grh::InitKind::Constant, initializer}});
        return f.graph.addSemanticNode({0, f.tree.root(), name, {storage}, {}});
    };
    const auto state = addState("state", "32'hd1b28546");
    const auto otherState = addState("otherState", "32'h1d2b5864");
    const auto addComparison = [&](const char* name, bool swapped, bool other, int consumers) {
        const auto first = f.compute(::wolvrix::lib::dialect::grh::op::assign, 2, {swapped ? column : row});
        const auto second = f.compute(::wolvrix::lib::dialect::grh::op::assign, 2, {swapped ? row : column});
        const auto read = f.compute(::wolvrix::lib::dialect::grh::op::registerReadArrayPort, 8, {first, second});
        const auto readOp = f.graph.valueDef(read);
        f.graph.setAttr(readOp, "regSymbol", std::string(other ? "otherState" : "state"));
        const auto view = f.compute(::wolvrix::lib::dialect::grh::op::assign, 8, {read});
        const auto value = f.compute(::wolvrix::lib::dialect::grh::op::bitNot, 8, {view});
        const auto node = f.own(name, value);
        for (const auto op : {f.graph.valueDef(first), f.graph.valueDef(second), readOp, f.graph.valueDef(view)})
            f.graph.setOpSemanticIds(op, std::span(&node, 1));
        f.graph.addSemanticBoundaryUse({other ? otherState : state, node, view, f.graph.valueDef(view)});
        f.graph.addSemanticBoundaryUse({rowNode, node, row, f.graph.valueDef(swapped ? second : first), 0});
        f.graph.addSemanticBoundaryUse({columnNode, node, column, f.graph.valueDef(swapped ? first : second), 0});
        for (int i = 0; i < consumers; ++i) {
            const auto outputName = std::string(name) + std::to_string(i);
            const auto result = f.compute(::wolvrix::lib::dialect::grh::op::assign, 8, {value});
            const auto output = f.own(outputName, result);
            f.graph.addSemanticBoundaryUse({node, output, value, f.graph.valueDef(result), 0});
            f.graph.bindOutputPort(outputName, result);
        }
        return node;
    };
    const auto representative = addComparison("representative", false, false, 2);
    const auto duplicate = addComparison("duplicate", false, false, 1);
    const auto differentIndices = addComparison("swapped", true, false, 1);
    const auto differentState = addComparison("differentState", false, true, 1);

    f.pass(std::make_unique<transform::CommonExprPass>());
    require(f.tree.contains(representative) != f.tree.contains(duplicate),
            "CSE kept duplicate dynamic register reads behind identity views");
    require(f.tree.contains(differentIndices) && f.tree.contains(differentState),
            "CSE shared a different register or index order");
    f.pass(std::make_unique<transform::DeadCodeElimPass>());
    grhsim_test::Oracle oracle(f.graph);
    const auto invertedElement = [](uint32_t packed, uint64_t first, uint64_t second) {
        if (first >= 2 || second >= 2) return uint32_t{0xff};
        return ((packed >> (8 * (2 * first + second))) & 0xffu) ^ 0xffu;
    };
    for (uint64_t r = 0; r < 4; ++r) {
        for (uint64_t c = 0; c < 4; ++c) {
            const auto outputs = oracle.eval({{"row", r}, {"column", c}}).outputs;
            for (const auto& [name, value] : outputs) {
                const auto expected = name == "swapped0" ? invertedElement(0xd1b28546, c, r) :
                    invertedElement(name == "differentState0" ? 0x1d2b5864 : 0xd1b28546, r, c);
                require(slang::SVInt::fromString(value).as<uint64_t>() == expected,
                        "CSE changed a dynamic register read result");
            }
        }
    }
}

void representativeRetiresDuplicateRegisterReadIndex()
{
    Fixture f;
    f.graph.setMetadata("firrtl.nodeAnnotations", true);
    const auto selector = f.input("selector", 3);
    const auto selectorNode = f.own("selector", selector);
    const auto storage = f.graph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl, f.graph.internSymbol("state"));
    ::wolvrix::lib::dialect::grh::setStateLogicalType(f.graph, storage, {ValueType::Logic, 24, false, LogicDomain::TwoState, {3}});
    ::wolvrix::lib::dialect::grh::setStateInitSpec(f.graph, storage, {{::wolvrix::lib::dialect::grh::InitKind::Constant, "24'ha76329"}});
    const auto storageNode = f.graph.addSemanticNode({0, f.tree.root(), "state", {storage}, {}});

    std::array<ValueId, 5> indices;
    std::array<SemanticId, 5> indexNodes;
    std::array<SemanticId, 5> readNodes;
    std::array<OperationId, 5> readOps;
    for (std::size_t i = 0; i < indices.size(); ++i) {
        const auto slice = f.compute(::wolvrix::lib::dialect::grh::op::sliceStatic, 2, {selector});
        const auto sliceOp = f.graph.valueDef(slice);
        f.graph.setAttr(sliceOp, "sliceStart", int64_t{0});
        f.graph.setAttr(sliceOp, "sliceEnd", int64_t{1});
        const auto index = f.compute(::wolvrix::lib::dialect::grh::op::assign, 2, {slice});
        indices[i] = index;
        const auto indexNode = f.own(i == 1 ? "zRepresentative" : "duplicate" + std::to_string(i), index);
        indexNodes[i] = indexNode;
        f.graph.setOpSemanticIds(sliceOp, std::span(&indexNode, 1));
        f.graph.addSemanticBoundaryUse({selectorNode, indexNode, selector, sliceOp, 0});

        const auto read = f.compute(::wolvrix::lib::dialect::grh::op::registerReadArrayPort, 8, {index});
        const auto readOp = f.graph.valueDef(read);
        readOps[i] = readOp;
        f.graph.setAttr(readOp, "regSymbol", std::string("state"));
        const auto output = "out" + std::to_string(i);
        const auto readNode = f.own(output, read);
        readNodes[i] = readNode;
        f.graph.addSemanticBoundaryUse({indexNode, readNode, index});
        f.graph.addSemanticBoundaryUse({storageNode, readNode, read, readOp});
        f.graph.bindOutputPort(output, read);
    }
    std::vector<int64_t> sourceOrder(f.tree.nodeCapacity());
    for (std::size_t i = 0; i < indexNodes.size(); ++i)
        sourceOrder[indexNodes[i]] = static_cast<int64_t>(i + 2);
    sourceOrder[indexNodes[1]] = 1;
    f.graph.setMetadata("firrtl.commonExprSourceOrder", std::move(sourceOrder));

    f.pass(std::make_unique<transform::CommonExprPass>());
    require(f.tree.contains(indexNodes[1]) &&
                std::ranges::count_if(indexNodes, [&](auto node) { return f.tree.contains(node); }) == 1,
            "CSE did not keep the earlier representative for an indexed register read");
    f.pass(std::make_unique<transform::DeadCodeElimPass>());
    for (std::size_t i = 0; i < readOps.size(); ++i) {
        require(f.graph.opOperands(readOps[i]).front() == indices[1],
                "CSE did not redirect an indexed register read to the surviving value");
        const auto uses = f.graph.semanticBoundaryUsesForNode(readNodes[i]);
        require(std::ranges::find(uses, SemanticBoundaryUse{indexNodes[1], readNodes[i], indices[1]}) != uses.end(),
                "CSE did not migrate the register read index boundary");
    }
    grhsim_test::Oracle oracle(f.graph);
    constexpr std::array<uint64_t, 4> expected{0x29, 0x63, 0xa7, 0};
    for (uint64_t value = 0; value < 8; ++value) {
        const auto outputs = oracle.eval({{"selector", value}}).outputs;
        for (const auto& [_, result] : outputs)
            require(slang::SVInt::fromString(result).as<uint64_t>() == expected[value & 3],
                    "CSE changed a register read that uses the equivalent index");
    }
}

void namedArrayBoundariesKeepIndependentRepresentatives()
{
    ingest::IngestRequest request;
    request.sources.push_back({ingest::SourceLanguage::Firrtl, WOLVRIX_F35_ARRAY_BOUNDARY_INPUT, "array-boundary"});
    request.tops = {"Top"};
    request.firrtl.nodeAnnotations = true;
    auto ingested = ingest::readSources(request);
    require(ingested.success(), "array boundary FIRRTL ingest failed");
    for (const std::string_view name : {"xmr-resolve", "hier-flatten", "comb-loop-elim", "split-static-array",
            "dead-code-elim", "expr-opt", "used-bits", "split-nodes", "dead-code-elim", "constant-analysis",
            "dead-code-elim", "alias-analysis", "pattern-detect", "common-expr", "dead-code-elim"}) {
        const bool binary = name == "expr-opt" || name == "used-bits" || name == "split-nodes" ||
                            name == "constant-analysis" || name == "pattern-detect";
        const std::vector<std::string_view> arguments = binary ? std::vector<std::string_view>{"-semantics=2state"}
                                                              : std::vector<std::string_view>{};
        std::string error;
        auto pass = transform::makePass(name, arguments, error);
        require(bool(pass), "array boundary pipeline rejected a pass");
        ::wolvrix::lib::core::PassManager manager;
        manager.options().keepDeclaredSymbols = false;
        manager.addPass(std::move(pass));
        ::wolvrix::lib::core::PassDiagnostics diagnostics;
        const auto result = manager.run(*ingested.design, diagnostics);
        if (!result.success)
            for (const auto& diagnostic : diagnostics.messages()) std::cerr << diagnostic.message << '\n';
        require(result.success, "array boundary pipeline failed");
    }

    const auto& graph = *ingested.design->findGraph("Top");
    const auto& tree = *graph.semanticTree();
    require(graph.validateSemanticTree().empty() && graph.validateSemanticBindings().empty() &&
                graph.validateUseLists().empty(), "array boundary sharing left an inconsistent graph");
    for (const std::string prefix : {"ld.", "st."}) {
        const auto find = [&](const char* name) { return tree.findNode(tree.root(), prefix + name); };
        require(find("arrayBit") && find("third"), "CSE retired a distinct array expression or its scalar representative");
        for (const auto name : {"first", "second", "fourth", "fifth"})
            require(!find(name), "CSE kept a duplicate under the same array boundary");
    }
    for (const auto* name : {"arrayBit", "third"}) {
        const auto left = graph.semanticNodeState(tree.findNode(tree.root(), std::string("ld.") + name));
        const auto right = graph.semanticNodeState(tree.findNode(tree.root(), std::string("st.") + name));
        require(left.anchors.size() == 1 && right.anchors.size() == 1 && left.anchors != right.anchors,
                "Physical CSE shared independently retained named anchors");
        require(std::ranges::none_of(right.operations, [&](OperationId operation) {
                    return std::ranges::find(left.operations, operation) != left.operations.end();
                }), "Physical CSE shared operations across independent array boundaries");
    }
    grhsim_test::Oracle oracle(graph);
    for (uint64_t source = 0; source < 4; ++source)
        for (uint64_t index = 0; index < 2; ++index)
            for (uint64_t gate = 0; gate < 2; ++gate) {
                const auto outputs = oracle.eval({{"source", source}, {"index", index}, {"gate", gate}}).outputs;
                const uint64_t expected = ((source >> index) & gate & 1) ? 0 : 31;
                require(slang::SVInt::fromString(outputs.at("left")).as<uint64_t>() == expected &&
                            slang::SVInt::fromString(outputs.at("right")).as<uint64_t>() == expected,
                        "CSE changed the indexed values of two array instances");
            }
}

void arrayMembersUseCreationOrderInSourceRanks()
{
    Fixture f;
    f.graph.setMetadata("firrtl.nodeAnnotations", true);
    const auto input = f.input("input", 1);
    const auto inputNode = f.own("input", input);
    constexpr int64_t laneCount = 12;
    const auto packed = f.graph.createValue({ValueType::Logic, laneCount, false, LogicDomain::TwoState, {laneCount}});
    const auto pack = f.graph.createOperation(::wolvrix::lib::dialect::grh::op::arrayCreate);
    for (int64_t lane = 0; lane < laneCount; ++lane) f.graph.addOperand(pack, input);
    f.graph.addResult(pack, packed);
    const auto arrayNode = f.graph.addSemanticNode({0, f.tree.root(), "lanes", {pack}, {packed}});
    f.graph.addSemanticBoundaryUse({inputNode, arrayNode, input});
    f.tree.flatten();

    f.pass(std::make_unique<transform::SplitStaticArrayPass>());
    const auto second = f.tree.findNode(f.tree.root(), "lanes_2");
    const auto tenth = f.tree.findNode(f.tree.root(), "lanes_10");
    const auto metadata = f.graph.metadata("firrtl.commonExprSourceOrder");
    const auto* ranks = metadata ? std::get_if<std::vector<int64_t>>(&*metadata) : nullptr;
    require(second && tenth > second && ranks && tenth < ranks->size() &&
                (*ranks)[tenth] > 0 && (*ranks)[second] > (*ranks)[tenth],
            "worklist visited array members in name order instead of creation order");
}

void namedConsumersAfterArrayDependencyCycle()
{
    Fixture f;
    f.graph.setMetadata("firrtl.nodeAnnotations", true);
    const auto data = f.input("data", 1);
    const auto gate = f.input("gate", 1);
    const auto index = f.input("index", 1);
    const auto dataNode = f.own("data", data);
    const auto gateNode = f.own("gate", gate);
    const auto indexNode = f.own("index", index);

    const auto initial = ::wolvrix::lib::dialect::grh::createArray(f.graph, std::array{data, gate});
    const auto lane = f.compute(::wolvrix::lib::dialect::grh::op::sliceArray, 1, {initial, index});
    const auto laneNode = f.own("lane", lane);
    const auto updated = ::wolvrix::lib::dialect::grh::createArray(f.graph, std::array{data, lane});
    const auto updatedOp = f.graph.valueDef(updated);
    // The array's earlier snapshot supplies the lane that feeds its final value.
    const auto arrayNode = f.graph.addSemanticNode(
        {0, f.tree.root(), "array", {f.graph.valueDef(initial), updatedOp}, {updated}});
    f.graph.addSemanticBoundaryUse({arrayNode, laneNode, initial, f.graph.valueDef(lane), 0, "data"});
    f.graph.addSemanticBoundaryUse({indexNode, laneNode, index, f.graph.valueDef(lane), 1, "data"});
    f.graph.addSemanticBoundaryUse({dataNode, arrayNode, data, updatedOp, 0, "data"});
    f.graph.addSemanticBoundaryUse({laneNode, arrayNode, lane, updatedOp, 1, "data"});

    const auto selected = f.compute(::wolvrix::lib::dialect::grh::op::sliceArray, 1, {updated, index});
    const auto selectedNode = f.own("selected", selected);
    const auto selectedOp = f.graph.valueDef(selected);
    f.graph.addSemanticBoundaryUse({arrayNode, selectedNode, updated, selectedOp, 0, "data"});
    f.graph.addSemanticBoundaryUse({indexNode, selectedNode, index, selectedOp, 1, "data"});

    std::array<SemanticId, 2> nodes;
    std::size_t port = 0;
    for (std::size_t i = 0; i < nodes.size(); ++i) {
        const auto value = f.compute(::wolvrix::lib::dialect::grh::op::bitXor, 1, {selected, gate});
        const auto op = f.graph.valueDef(value);
        nodes[i] = f.own(i == 0 ? "aDuplicate" : "zRepresentative", value);
        f.graph.addSemanticBoundaryUse({selectedNode, nodes[i], selected, op, 0, "data"});
        f.graph.addSemanticBoundaryUse({gateNode, nodes[i], gate, op, 1, "data"});
        for (std::size_t j = 0; j <= i; ++j) {
            const auto output = f.compute(::wolvrix::lib::dialect::grh::op::assign, 1, {value});
            const auto name = "out" + std::to_string(port++);
            const auto consumer = f.own(name, output);
            f.graph.bindOutputPort(name, output);
            f.graph.addSemanticBoundaryUse({nodes[i], consumer, value, f.graph.valueDef(output), 0, "data"});
        }
    }
    f.tree.flatten();
    f.pass(std::make_unique<transform::SplitStaticArrayPass>());
    const auto connections = ::wolvrix::lib::transform::semanticConnections(f.graph).connections;
    const auto dependsOn = [&](SemanticId target, SemanticId source) {
        return std::ranges::any_of(connections, [&](const auto& edge) {
            return edge.source == source && edge.target == target && edge.kind == "dependency";
        });
    };
    require(dependsOn(laneNode, arrayNode) && dependsOn(arrayNode, laneNode),
            "array snapshots did not create the expected semantic dependency cycle");
    require(dependsOn(selectedNode, arrayNode) && dependsOn(nodes[1], selectedNode),
            "the semantic cycle did not reach the expression candidates");
    const auto metadata = f.graph.metadata("firrtl.commonExprSourceOrder");
    const auto* ranks = metadata ? std::get_if<std::vector<int64_t>>(&*metadata) : nullptr;
    require(ranks && (*ranks)[arrayNode] == 0 && (*ranks)[laneNode] == 0 &&
            (*ranks)[selectedNode] > 0 && (*ranks)[selectedNode] < (*ranks)[nodes[1]] &&
            (*ranks)[nodes[1]] < (*ranks)[nodes[0]],
            "semantic dependency cycle prevented the downstream source order");

    f.pass(std::make_unique<transform::CommonExprPass>());
    f.pass(std::make_unique<transform::DeadCodeElimPass>());
    require(f.tree.contains(arrayNode) && f.tree.contains(laneNode) &&
            !f.tree.contains(nodes[0]) && f.tree.contains(nodes[1]),
            "CSE failed to retire a downstream duplicate after a semantic dependency cycle");
    grhsim_test::Oracle oracle(f.graph);
    for (uint64_t bits = 0; bits < 8; ++bits) {
        const auto dataBit = bits & 1;
        const auto gateBit = (bits >> 1) & 1;
        const auto indexBit = bits >> 2;
        const auto outputs = oracle.eval({{"data", dataBit}, {"gate", gateBit}, {"index", indexBit}}).outputs;
        const auto expected = (indexBit ? gateBit : dataBit) ^ gateBit;
        require(outputs.size() == 3, "CSE changed the downstream output ports");
        for (const auto& [_, output] : outputs)
            require(slang::SVInt::fromString(output).as<uint64_t>() == expected,
                    "CSE changed the result of an array-indexed computation");
    }
}

void namedEquivalentPredecessors()
{
    Fixture f;
    f.graph.setMetadata("firrtl.nodeAnnotations", true);
    const auto data = f.input("data", 1);
    const auto gate = f.input("gate", 1);
    const auto dataNode = f.own("data", data);
    const auto gateNode = f.own("gate", gate);
    const std::array predecessorNames{"aPredecessor", "zPredecessor"};
    const std::array resultNames{"zDuplicate", "aRepresentative"};
    std::array<ValueId, 2> results;
    std::array<SemanticId, 2> predecessorNodes, resultNodes;
    std::vector<OperationId> consumers;
    for (std::size_t i = 0; i < resultNodes.size(); ++i) {
        const auto predecessor = f.compute(::wolvrix::lib::dialect::grh::op::bitNot, 1, {data});
        predecessorNodes[i] = f.own(predecessorNames[i], predecessor);
        f.graph.addSemanticBoundaryUse({dataNode, predecessorNodes[i], data});
        // Flattened array input wiring adds an unnamed, same-type copy.
        const auto operand = i == 1 ? f.compute(::wolvrix::lib::dialect::grh::op::assign, 1, {predecessor}) : predecessor;
        results[i] = f.compute(::wolvrix::lib::dialect::grh::op::bitAnd, 1, {operand, gate});
        resultNodes[i] = f.own(resultNames[i], results[i]);
        const auto operation = f.graph.valueDef(results[i]);
        const auto referenceUser = i == 1 ? f.graph.valueDef(operand) : operation;
        if (i == 1) f.graph.setOpSemanticIds(referenceUser, std::span(&resultNodes[i], 1));
        f.graph.addSemanticBoundaryUse({predecessorNodes[i], resultNodes[i], predecessor, referenceUser, 0, "data"});
        f.graph.addSemanticBoundaryUse({gateNode, resultNodes[i], gate, operation, 1, "data"});
        for (std::size_t j = 0; j < 2 - i; ++j) {
            const auto out = f.compute(::wolvrix::lib::dialect::grh::op::assign, 1, {results[i]});
            const auto name = "out" + std::to_string(consumers.size());
            const auto target = f.own(name, out);
            f.graph.bindOutputPort(name, out);
            const auto user = f.graph.valueDef(out);
            f.graph.addSemanticBoundaryUse({resultNodes[i], target, results[i], user, 0, "data"});
            consumers.push_back(user);
        }
    }

    f.pass(std::make_unique<transform::CommonExprPass>());
    require(f.tree.contains(predecessorNodes[0]) && f.tree.contains(predecessorNodes[1]),
            "CSE retired a predecessor that only had one named consumer");
    f.pass(std::make_unique<transform::DeadCodeElimPass>());
    require(!f.tree.contains(resultNodes[0]) && f.tree.contains(resultNodes[1]),
            "CSE failed to choose the earlier of two equivalent results with different predecessor names");
    for (const auto consumer : consumers) {
        const auto uses = f.graph.semanticBoundaryUsesForOperation(consumer);
        require(f.graph.opOperands(consumer).front() == results[1] && uses.size() == 1 &&
                uses.front().source == resultNodes[1] && uses.front().operandIndex == 0,
                "CSE failed to preserve a consumer slot after merging across equivalent predecessors");
    }
    grhsim_test::Oracle oracle(f.graph);
    for (const uint64_t bit : {0, 1}) {
        const auto outputs = oracle.eval({{"data", bit}, {"gate", 1}}).outputs;
        require(outputs.size() == consumers.size(), "CSE changed the interface after predecessor equivalence");
        for (const auto& [_, value] : outputs)
            require(slang::SVInt::fromString(value).as<uint64_t>() == 1 - bit,
                    "CSE changed the result after predecessor equivalence");
    }
}

void namedPredecessorsShareUnownedValueWithOwnedBoundaries()
{
    Fixture f;
    f.graph.setMetadata("firrtl.nodeAnnotations", true);
    const auto data = f.input("data", 1);
    const auto gate = f.input("gate", 1);
    const auto dataNode = f.own("data", data);
    const auto gateNode = f.own("gate", gate);
    const auto shared = f.compute(::wolvrix::lib::dialect::grh::op::bitNot, 1, {data});

    const auto makeBoundary = [&](const std::string& name) {
        const auto boundaryValue = f.compute(::wolvrix::lib::dialect::grh::op::assign, 1, {shared});
        const auto boundaryNode = f.own(name, boundaryValue);
        const auto assignment = f.graph.valueDef(boundaryValue);
        f.graph.setOpSemanticIds(assignment, {});
        f.graph.addSemanticBoundaryUse(
            {dataNode, boundaryNode, data, f.graph.valueDef(shared), 0, "data"});
        return std::pair{boundaryNode, assignment};
    };

    constexpr std::size_t resultCount = 5;
    std::array<std::pair<SemanticId, OperationId>, resultCount> boundaries;
    for (std::size_t index = 0; index < boundaries.size(); ++index)
        boundaries[index] = makeBoundary("boundary" + std::to_string(index));
    std::array<SemanticId, resultCount> resultNodes;
    std::array<ValueId, resultCount> results;
    std::array<OperationId, resultCount> consumers;
    for (std::size_t index = 0; index < boundaries.size(); ++index) {
        results[index] = f.compute(::wolvrix::lib::dialect::grh::op::bitAnd, 1, {shared, gate});
        resultNodes[index] = f.own("result" + std::to_string(index), results[index]);
        const auto operation = f.graph.valueDef(results[index]);
        f.graph.addSemanticBoundaryUse({boundaries[index].first, resultNodes[index], shared,
                                        boundaries[index].second, 0, "data"});
        f.graph.addSemanticBoundaryUse({gateNode, resultNodes[index], gate, operation, 1, "data"});

        const auto output = f.compute(::wolvrix::lib::dialect::grh::op::assign, 1, {results[index]});
        const auto outputName = "out" + std::to_string(index);
        const auto outputNode = f.own(outputName, output);
        f.graph.bindOutputPort(outputName, output);
        consumers[index] = f.graph.valueDef(output);
        f.graph.addSemanticBoundaryUse({resultNodes[index], outputNode, results[index],
                                        consumers[index], 0, "data"});
    }

    std::vector<int64_t> sourceOrder(f.tree.nodeCapacity());
    for (std::size_t index = 0; index < resultNodes.size(); ++index)
        sourceOrder[resultNodes[index]] = static_cast<int64_t>(index + 1);
    f.graph.setMetadata("firrtl.commonExprSourceOrder", std::move(sourceOrder));

    f.pass(std::make_unique<transform::CommonExprPass>());
    f.pass(std::make_unique<transform::DeadCodeElimPass>());
    require(std::ranges::count_if(resultNodes, [&](SemanticId node) { return f.tree.contains(node); }) == 1,
            "equivalent boundary Nodes split a cohort despite sharing the same unowned input value");
    for (const auto consumer : consumers)
        require(f.graph.opOperands(consumer).front() == results[0],
                "CSE failed to redirect a consumer through the equivalent-input cohort");

    grhsim_test::Oracle oracle(f.graph);
    for (const uint64_t bit : {0, 1}) {
        const auto outputs = oracle.eval({{"data", bit}, {"gate", 1}}).outputs;
        require(slang::SVInt::fromString(outputs.at("out0")).as<uint64_t>() == 1 - bit &&
                slang::SVInt::fromString(outputs.at("out1")).as<uint64_t>() == 1 - bit,
                "CSE changed outputs while grouping equivalent boundary values");
    }
}

void namedConsumersUseEquivalentInputValues()
{
    Fixture f;
    f.graph.setMetadata("firrtl.nodeAnnotations", true);
    const auto data = f.input("data", 1);
    const auto gate = f.input("gate", 1);
    const auto gateNode = f.own("gate", gate);
    const auto shared = f.compute(::wolvrix::lib::dialect::grh::op::bitNot, 1, {data});
    const auto sourceA = f.own("sourceA", shared);
    const auto sourceB = f.own("sourceB", shared);
    constexpr std::size_t resultCount = 5;
    std::array<SemanticId, resultCount> resultNodes;
    std::array<ValueId, resultCount> results;
    for (std::size_t i = 0; i < resultCount; ++i) {
        results[i] = f.compute(::wolvrix::lib::dialect::grh::op::bitAnd, 1, {shared, gate});
        const auto name = "result" + std::to_string(i);
        resultNodes[i] = f.own(name, results[i]);
        const auto operation = f.graph.valueDef(results[i]);
        const auto source = i % 2 == 0 ? sourceA : sourceB;
        f.graph.addSemanticBoundaryUse({source, resultNodes[i], shared, operation, 0, "data"});
        f.graph.addSemanticBoundaryUse({gateNode, resultNodes[i], gate, operation, 1, "data"});
        const auto output = f.compute(::wolvrix::lib::dialect::grh::op::assign, 1, {results[i]});
        const auto outputName = "out" + std::to_string(i);
        const auto outputNode = f.own(outputName, output);
        f.graph.bindOutputPort(outputName, output);
        f.graph.addSemanticBoundaryUse(
            {resultNodes[i], outputNode, results[i], f.graph.valueDef(output), 0, "data"});
    }

    f.pass(std::make_unique<transform::CommonExprPass>());
    const auto surviving = std::ranges::count_if(resultNodes, [&](SemanticId node) {
        return f.tree.contains(node);
    });
    require(surviving == 1,
            "CSE failed to group consumers whose named predecessors share an equivalent value");
    grhsim_test::Oracle oracle(f.graph);
    for (const uint64_t bit : {0, 1}) {
        const auto outputs = oracle.eval({{"data", bit}, {"gate", 1}}).outputs;
        require(outputs.size() == resultCount, "CSE changed the output interface for equivalent inputs");
        for (const auto& [_, value] : outputs)
            require(slang::SVInt::fromString(value).as<uint64_t>() == 1 - bit,
                    "CSE changed a result while grouping equivalent input values");
    }
}

void namedSharedConcatPredecessors()
{
    Fixture f;
    f.graph.setMetadata("firrtl.nodeAnnotations", true);
    const auto hi = f.input("hi", 1);
    const auto lo = f.input("lo", 1);
    const auto packed = f.compute(::wolvrix::lib::dialect::grh::op::concat, 2, {hi, lo});
    const auto shared = f.compute(::wolvrix::lib::dialect::grh::op::assign, 2, {packed});
    const auto reversed = f.compute(::wolvrix::lib::dialect::grh::op::concat, 2, {lo, hi});
    const auto other = f.compute(::wolvrix::lib::dialect::grh::op::assign, 2, {reversed});
    const std::array sources{shared, shared, other};
    std::array<SemanticId, 3> predecessors;
    std::array<SemanticId, 3> results;
    for (std::size_t i = 0; i < sources.size(); ++i) {
        predecessors[i] = f.own("predecessor" + std::to_string(i), sources[i]);
        const auto value = f.compute(::wolvrix::lib::dialect::grh::op::assign, 2, {sources[i]});
        results[i] = f.own("result" + std::to_string(i), value);
        f.graph.addSemanticBoundaryUse({predecessors[i], results[i], sources[i], f.graph.valueDef(value), 0, "data"});
        const auto out = f.compute(::wolvrix::lib::dialect::grh::op::assign, 2, {value});
        const auto name = "out" + std::to_string(i);
        const auto target = f.own(name, out);
        f.graph.bindOutputPort(name, out);
        f.graph.addSemanticBoundaryUse({results[i], target, value, f.graph.valueDef(out), 0, "data"});
    }

    f.pass(std::make_unique<transform::CommonExprPass>());
    require(f.tree.contains(results[0]) != f.tree.contains(results[1]) && f.tree.contains(results[2]),
            "CSE failed to distinguish shared concat anchors from differently ordered bits");
    for (std::size_t i = 0; i < predecessors.size(); ++i) {
        const auto bindings = f.graph.semanticBindingsForNode(predecessors[i]);
        require(f.tree.contains(predecessors[i]) && bindings.size() == 1 && bindings.front().value == sources[i],
                "CSE changed a predecessor binding");
    }
    grhsim_test::Oracle oracle(f.graph);
    const auto outputs = oracle.eval({{"hi", 1}, {"lo", 0}}).outputs;
    require(slang::SVInt::fromString(outputs.at("out0")).as<uint64_t>() == 2 &&
            slang::SVInt::fromString(outputs.at("out1")).as<uint64_t>() == 2 &&
            slang::SVInt::fromString(outputs.at("out2")).as<uint64_t>() == 1,
            "CSE changed the packed predecessor results");
}

void namedAssignmentsWithSharedIntermediate()
{
    for (const bool anchored : {false, true}) {
        Fixture f;
        f.graph.setMetadata("firrtl.nodeAnnotations", true);
        const auto hi = f.input("hi", 1);
        const auto lo = f.input("lo", 1);
        const auto hiNode = f.own("hi", hi);
        const auto loNode = f.own("lo", lo);
        const auto packed = f.compute(::wolvrix::lib::dialect::grh::op::concat, 2, {hi, lo});
        const auto pack = f.graph.valueDef(packed);
        const auto inverted = f.compute(::wolvrix::lib::dialect::grh::op::bitNot, 2, {packed});
        const auto otherOwner = f.graph.addSemanticNode(
            {0, f.tree.root(), "inverted", {f.graph.valueDef(inverted)}, anchored ? std::vector{packed} : std::vector<ValueId>{}});
        const auto first = f.compute(::wolvrix::lib::dialect::grh::op::assign, 2, {packed});
        const auto second = f.compute(::wolvrix::lib::dialect::grh::op::assign, 2, {packed});
        const auto firstNode = f.own("first", first);
        const auto secondNode = f.own("second", second);
        const std::array owners{otherOwner, firstNode, secondNode};
        f.graph.setOpSemanticIds(pack, owners);
        for (const auto node : {firstNode, secondNode}) {
            f.graph.addSemanticBoundaryUse({hiNode, node, hi});
            f.graph.addSemanticBoundaryUse({loNode, node, lo});
        }
        const auto left = f.compute(::wolvrix::lib::dialect::grh::op::assign, 2, {first});
        const auto right = f.compute(::wolvrix::lib::dialect::grh::op::assign, 2, {second});
        const auto leftNode = f.own("left", left);
        const auto rightNode = f.own("right", right);
        const auto leftOp = f.graph.valueDef(left);
        const auto rightOp = f.graph.valueDef(right);
        f.graph.addSemanticBoundaryUse({firstNode, leftNode, first, leftOp, 0, "data"});
        f.graph.addSemanticBoundaryUse({secondNode, rightNode, second, rightOp, 0, "data"});
        f.graph.bindOutputPort("left", left);
        f.graph.bindOutputPort("right", right);
        f.graph.bindOutputPort("inverted", inverted);

        std::vector<int64_t> sourceOrder(f.tree.nodeCapacity());
        sourceOrder[secondNode] = 1;
        sourceOrder[firstNode] = 2;
        f.graph.setMetadata("firrtl.commonExprSourceOrder", std::move(sourceOrder));

        f.pass(std::make_unique<transform::CommonExprPass>());
        require(!f.tree.contains(firstNode) && f.tree.contains(secondNode),
                "CSE retained an equivalent assignment with a shared intermediate");
        const auto remaining = f.graph.opSemanticIds(pack);
        require(remaining.size() == 2 && std::ranges::find(remaining, otherOwner) != remaining.end() &&
                    std::ranges::find(remaining, secondNode) != remaining.end(),
                "CSE changed the other owners of the packing operation");
        if (anchored)
            require(f.graph.semanticNodeAnchors(otherOwner) == std::vector{packed},
                    "CSE changed the other owner's anchor");
        require(f.graph.opOperands(leftOp).front() == second &&
                f.graph.semanticBoundaryUsesForOperation(leftOp) ==
                    std::vector<SemanticBoundaryUse>{{secondNode, leftNode, second, leftOp, 0, "data"}},
                "CSE failed to redirect the retired assignment's consumer");
        f.pass(std::make_unique<transform::DeadCodeElimPass>());
        grhsim_test::Oracle oracle(f.graph);
        for (const uint64_t bits : {0, 1, 2, 3}) {
            const auto outputs = oracle.eval({{"hi", bits >> 1}, {"lo", bits & 1}}).outputs;
            require(slang::SVInt::fromString(outputs.at("left")).as<uint64_t>() == bits &&
                    slang::SVInt::fromString(outputs.at("right")).as<uint64_t>() == bits &&
                    slang::SVInt::fromString(outputs.at("inverted")).as<uint64_t>() == (bits ^ 3),
                    "CSE changed an output using the shared packing operation");
        }
        }
}

void namedProjectionPredecessors()
{
    Fixture f;
    f.graph.setMetadata("firrtl.nodeAnnotations", true);
    const auto data = f.input("data", 2);
    const auto gate = f.input("gate", 1);
    const auto dataNode = f.own("data", data);
    const auto gateNode = f.own("gate", gate);
    const auto directCopy = f.compute(::wolvrix::lib::dialect::grh::op::assign, 1, {gate});
    const auto directCopyNode = f.own("directCopy", directCopy);
    f.graph.addSemanticBoundaryUse({gateNode, directCopyNode, gate, f.graph.valueDef(directCopy), 0, "data"});
    const auto directCopyOutput = f.compute(::wolvrix::lib::dialect::grh::op::bitNot, 1, {directCopy});
    f.graph.bindOutputPort("directCopy", directCopyOutput);
    const auto slice = [&](int64_t bit) {
        const auto value = f.compute(::wolvrix::lib::dialect::grh::op::sliceStatic, 1, {data});
        const auto op = f.graph.valueDef(value);
        f.graph.setAttr(op, "sliceStart", bit);
        f.graph.setAttr(op, "sliceEnd", bit);
        return value;
    };
    const auto direct = slice(1);
    const auto directOp = f.graph.valueDef(direct);
    const auto directNode = f.graph.addSemanticNode({0, f.tree.root(), "zSplit", {directOp}, {direct}});
    SemanticBinding slicedBinding;
    slicedBinding.semantic = directNode;
    slicedBinding.value = direct;
    slicedBinding.sourceWidth = 2;
    slicedBinding.sourceBitOffset = 1;
    slicedBinding.sourceBitWidth = 1;
    f.graph.addSemanticBinding(slicedBinding);
    // The split child still resolves to the source value's owner when its
    // explicit boundary row was dropped by an upstream rewrite.

    const auto namedProjection = [&](const std::string& name, int64_t bit) {
        const auto projected = slice(bit);
        const auto endpoint = f.compute(::wolvrix::lib::dialect::grh::op::assign, 1, {projected});
        const auto node = f.own(name, endpoint);
        const auto operation = f.graph.valueDef(projected);
        f.graph.setOpSemanticIds(operation, std::span(&node, 1));
        f.graph.addSemanticBoundaryUse({dataNode, node, data, operation, 0, "data"});
        return std::pair{node, endpoint};
    };
    const std::array predecessors{std::pair{directNode, direct},
                                  namedProjection("aNamed", 1), namedProjection("otherBit", 0)};
    std::array<SemanticId, 3> resultNodes;
    std::array<ValueId, 3> results;
    std::array<OperationId, 3> consumers;
    for (std::size_t i = 0; i < results.size(); ++i) {
        const auto [source, endpoint] = predecessors[i];
        results[i] = f.compute(::wolvrix::lib::dialect::grh::op::bitAnd, 1, {endpoint, gate});
        resultNodes[i] = f.own("result" + std::to_string(i), results[i]);
        const auto op = f.graph.valueDef(results[i]);
        f.graph.addSemanticBoundaryUse({source, resultNodes[i], endpoint, op, 0, "data"});
        f.graph.addSemanticBoundaryUse({gateNode, resultNodes[i], gate, op, 1, "data"});
        const auto output = "out" + std::to_string(i);
        const auto out = f.compute(::wolvrix::lib::dialect::grh::op::assign, 1, {results[i]});
        const auto target = f.own(output, out);
        f.graph.bindOutputPort(output, out);
        const auto user = f.graph.valueDef(out);
        f.graph.addSemanticBoundaryUse({resultNodes[i], target, results[i], user, 0, "data"});
        consumers[i] = user;
        if (i == 0) {
            const auto extra = f.compute(::wolvrix::lib::dialect::grh::op::assign, 1, {results[i]});
            const auto extraNode = f.own("extra", extra);
            f.graph.bindOutputPort("extra", extra);
            f.graph.addSemanticBoundaryUse({resultNodes[i], extraNode, results[i], f.graph.valueDef(extra), 0, "data"});
        }
    }

    f.pass(std::make_unique<transform::CommonExprPass>());
    f.pass(std::make_unique<transform::DeadCodeElimPass>());
    require(f.tree.contains(resultNodes[0]) && !f.tree.contains(resultNodes[1]) && f.tree.contains(resultNodes[2]),
            "CSE failed to group downstream consumers of the same named bit projection");
    require(f.graph.opOperands(consumers[1]).front() == results[0] &&
            f.graph.opOperands(consumers[2]).front() == results[2],
            "CSE did not keep the distinct source bit");
    require(f.graph.semanticBindingsForNode(directNode) == std::vector{slicedBinding},
            "CSE changed the split node's explicit source-bit binding");

    grhsim_test::Oracle oracle(f.graph);
    for (const uint64_t bits : {0, 1, 2, 3}) {
        const auto outputs = oracle.eval({{"data", bits}, {"gate", 1}}).outputs;
        require(slang::SVInt::fromString(outputs.at("directCopy")).as<uint64_t>() == 0,
                "CSE changed a direct input assignment");
        for (std::size_t i = 0; i < results.size(); ++i) {
            const auto& value = outputs.at("out" + std::to_string(i));
            const auto expected = i == 2 ? bits & 1 : bits >> 1;
            require(slang::SVInt::fromString(value).as<uint64_t>() == expected,
                    "CSE changed the selected bit after predecessor equivalence");
        }
    }
}

void splitArrayNormalizesIdentityConcatAnchors()
{
    Fixture f;
    f.graph.setMetadata("firrtl.nodeAnnotations", true);
    std::array<ValueId, 4> lanes;
    std::array<SemanticId, 4> laneNodes;
    for (std::size_t index = 0; index < lanes.size(); ++index) {
        const auto name = "lane" + std::to_string(index);
        lanes[index] = f.input(name, 1);
        laneNodes[index] = f.own(name, lanes[index]);
    }

    const auto makeNamedConcat = [&](const std::string& name, bool reverse, std::size_t aliasCount) {
        std::array<ValueId, 4> inputs{lanes[3], lanes[2], lanes[1], lanes[0]};
        if (reverse) std::ranges::reverse(inputs);
        const auto concat = f.graph.createOperation(::wolvrix::lib::dialect::grh::op::concat);
        const auto packed = f.graph.createValue({ValueType::Logic, 4, false, LogicDomain::TwoState, {}});
        for (const auto input : inputs) f.graph.addOperand(concat, input);
        f.graph.addResult(concat, packed);

        std::vector<OperationId> ownedOperations{concat};
        ValueId anchor = packed;
        for (std::size_t index = 0; index < aliasCount; ++index) {
            anchor = f.compute(::wolvrix::lib::dialect::grh::op::assign, 4, {anchor});
            ownedOperations.push_back(f.graph.valueDef(anchor));
        }
        const auto node = f.graph.addSemanticNode(
            {0, f.tree.root(), name, ownedOperations, {anchor}});
        SemanticBinding binding;
        binding.semantic = node;
        binding.value = anchor;
        binding.sourceWidth = 4;
        f.graph.addSemanticBinding(binding);
        for (std::size_t index = 0; index < inputs.size(); ++index)
            f.graph.addSemanticBoundaryUse(
                {laneNodes[index], node, inputs[index], concat, static_cast<uint32_t>(index), "data"});

        const auto output = f.compute(::wolvrix::lib::dialect::grh::op::assign, 4, {anchor});
        const auto outputName = name + "Out";
        const auto outputNode = f.own(outputName, output);
        f.graph.bindOutputPort(outputName, output);
        f.graph.addSemanticBoundaryUse({node, outputNode, anchor, f.graph.valueDef(output), 0, "data"});
        return std::tuple{node, packed, anchor};
    };

    std::array<std::tuple<SemanticId, ValueId, ValueId>, 2> sameOrder;
    for (std::size_t index = 0; index < sameOrder.size(); ++index)
        sameOrder[index] = makeNamedConcat("same" + std::to_string(index), false, index % 2 + 1);
    const auto differentOrder = makeNamedConcat("differentOrder", true, 2);
    const auto [source, packed, anchor] = sameOrder.front();
    const auto inverted = f.compute(::wolvrix::lib::dialect::grh::op::bitNot, 4, {anchor});
    const auto invertedNode = f.own("same0Inverted", inverted);
    f.graph.bindOutputPort("same0Inverted", inverted);
    f.graph.addSemanticBoundaryUse({source, invertedNode, anchor, f.graph.valueDef(inverted), 0, "data"});
    f.tree.flatten();

    f.pass(std::make_unique<transform::SplitStaticArrayPass>());
    for (const auto& [node, packed, _] : sameOrder) {
        const auto state = f.graph.semanticNodeState(node);
        require(state.anchors == std::vector{packed},
                "split-static-array did not move the concat alias chain onto its implementation anchor");
        require(state.operations.size() == 1 && state.operations.front() == f.graph.valueDef(packed),
                "split-static-array did not remove alias operations from the concat Node");
        const auto bindings = f.graph.semanticBindingsForNode(node);
        require(bindings.size() == 1 && bindings.front().value == packed,
                "split-static-array did not migrate the concat anchor binding");
    }
    require(f.graph.validateSemanticTree().empty() && f.graph.validateSemanticBindings().empty(),
            "split-static-array left concat anchor metadata inconsistent");

    f.pass(std::make_unique<transform::CommonExprPass>());
    f.pass(std::make_unique<transform::DeadCodeElimPass>());
    require(std::ranges::count_if(sameOrder, [&](const auto& item) { return f.tree.contains(std::get<0>(item)); }) == 1,
            "CSE did not retire duplicate concat names after split-pass anchor normalization");
    require(f.tree.contains(std::get<0>(differentOrder)),
            "CSE merged concat operands with a different bit order");

    grhsim_test::Oracle oracle(f.graph);
    for (uint64_t bits = 0; bits < 16; ++bits) {
        const auto outputs = oracle.eval({{"lane0", bits & 1}, {"lane1", (bits >> 1) & 1},
                                          {"lane2", (bits >> 2) & 1}, {"lane3", (bits >> 3) & 1}}).outputs;
        const auto expected = ((bits >> 3) & 1) * 8 + ((bits >> 2) & 1) * 4 +
                              ((bits >> 1) & 1) * 2 + (bits & 1);
        const auto reversed = (bits & 1) * 8 + ((bits >> 1) & 1) * 4 +
                              ((bits >> 2) & 1) * 2 + ((bits >> 3) & 1);
        for (std::size_t index = 0; index < sameOrder.size(); ++index)
            require(slang::SVInt::fromString(outputs.at("same" + std::to_string(index) + "Out")).as<uint64_t>() ==
                        expected,
                    "split-pass anchor normalization changed concat semantics");
        require(slang::SVInt::fromString(outputs.at("differentOrderOut")).as<uint64_t>() == reversed,
                "split-pass anchor normalization changed concat operand order");
        require(slang::SVInt::fromString(outputs.at("same0Inverted")).as<uint64_t>() == (expected ^ 15),
                "split-pass anchor normalization changed inverted concat output");
    }
}

void projectionWrapperCannotShareWithItsConsumer()
{
    Fixture f;
    f.graph.setMetadata("firrtl.nodeAnnotations", true);
    const auto data = f.input("data", 2);
    const auto consumer = f.graph.createOperation(::wolvrix::lib::dialect::grh::op::assign);
    const auto slice = f.compute(::wolvrix::lib::dialect::grh::op::sliceStatic, 1, {data});
    f.graph.setAttr(f.graph.valueDef(slice), "sliceStart", int64_t{1});
    f.graph.setAttr(f.graph.valueDef(slice), "sliceEnd", int64_t{1});
    const auto wrapped = f.compute(::wolvrix::lib::dialect::grh::op::assign, 1, {slice});
    f.own("wrapped", wrapped);

    const auto copy = f.graph.createValue(f.graph.valueLogicalType(wrapped));
    f.graph.addOperand(consumer, wrapped);
    f.graph.addResult(consumer, copy);
    f.own("copy", copy);
    const auto out = f.compute(::wolvrix::lib::dialect::grh::op::bitAnd, 1, {wrapped, copy});
    f.graph.bindOutputPort("out", out);

    f.pass(std::make_unique<transform::CommonExprPass>());
    require(f.graph.opOperands(consumer).front() != copy, "CSE made a projection consumer read its own result");
    grhsim_test::Oracle oracle(f.graph);
    require(slang::SVInt::fromString(oracle.eval({{"data", 2}}).outputs.at("out")).as<uint64_t>() == 1,
            "CSE changed the result of the projection and its consumer");
}

void packedArrayConsumers()
{
    for (const bool shaped : {false, true}) {
        Fixture f;
        f.graph.setMetadata("firrtl.nodeAnnotations", true);
        const auto data = f.input("data", 3);
        const auto dataNode = f.own("data", data);
        const auto first = f.compute(::wolvrix::lib::dialect::grh::op::bitNot, 3, {data});
        const auto second = f.compute(::wolvrix::lib::dialect::grh::op::bitNot, 3, {data});
        const auto firstNode = f.own("first", first);
        const auto secondNode = f.own("second", second);
        for (const auto node : {firstNode, secondNode})
            f.graph.addSemanticBoundaryUse({dataNode, node, data});

        const auto packed = f.compute(::wolvrix::lib::dialect::grh::op::concat, 6, {first, first});
        const auto pack = f.graph.valueDef(packed);
        const auto view = f.graph.createOperation(::wolvrix::lib::dialect::grh::op::assign);
        const auto lanes = f.graph.createValue({ValueType::Logic, 6, false, LogicDomain::TwoState,
                                               shaped ? std::vector<int64_t>{2} : std::vector<int64_t>{}});
        f.graph.addOperand(view, packed);
        f.graph.addResult(view, lanes);
        const auto lanesNode = f.own("lanes", lanes);
        f.graph.setOpSemanticIds(pack, std::span(&lanesNode, 1));
        f.graph.addSemanticBoundaryUse({firstNode, lanesNode, first});

        const auto out = f.compute(::wolvrix::lib::dialect::grh::op::assign, 6, {lanes});
        const auto scalar = f.compute(::wolvrix::lib::dialect::grh::op::assign, 3, {second});
        f.graph.addSemanticBoundaryUse({secondNode, f.own("scalar", scalar), second});
        f.graph.bindOutputPort("out", out);
        f.graph.bindOutputPort("scalar", scalar);

        f.pass(std::make_unique<transform::CommonExprPass>());
        require(f.tree.contains(firstNode) != shaped && f.tree.contains(secondNode),
                "CSE did not distinguish two packed array lanes from repeated uses in one scalar Node");
        f.pass(std::make_unique<transform::DeadCodeElimPass>());
        grhsim_test::Oracle oracle(f.graph);
        for (const uint64_t input : {0, 3, 7}) {
            const auto outputs = oracle.eval({{"data", input}}).outputs;
            const auto value = input ^ 7;
            require(slang::SVInt::fromString(outputs.at("out")).as<uint64_t>() == ((value << 3) | value) &&
                    slang::SVInt::fromString(outputs.at("scalar")).as<uint64_t>() == value,
                    "CSE changed the scalar or array-lane value");
        }
    }
}

void arrayValueIdentity()
{
    Fixture f;
    const auto base = f.input("base", 16, {2});
    const auto enable = f.input("enable", 1);
    const auto index = f.input("index", 1);
    const auto data = f.input("data", 8);
    const std::array coordinate{index};
    const std::array writes{::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{enable, coordinate, data}};
    const std::array arrays{::wolvrix::lib::dialect::grh::createCombArrayUpdate(f.graph, base, writes), ::wolvrix::lib::dialect::grh::createCombArrayUpdate(f.graph, base, writes)};
    std::array<ValueId, 2> representatives;
    std::array<OperationId, 10> consumers;
    for (std::size_t i = 0; i < consumers.size(); ++i) {
        const auto read = f.compute(::wolvrix::lib::dialect::grh::op::sliceArray, 8, {arrays[i / 5], index});
        f.own("read" + std::to_string(i), read);
        if (i % 5 == 0) representatives[i / 5] = read;
        const auto out = f.compute(::wolvrix::lib::dialect::grh::op::assign, 8, {read});
        consumers[i] = f.graph.valueDef(out);
        f.graph.bindOutputPort("out" + std::to_string(i), out);
    }
    f.pass(std::make_unique<transform::CommonExprPass>());
    for (std::size_t i = 0; i < consumers.size(); ++i)
        require(f.graph.opOperands(consumers[i]).front() == representatives[i / 5],
                "CSE failed to share repeated reads within an update identity or crossed distinct updates");
    grhsim_test::Oracle oracle(f.graph);
    for (const uint64_t enabled : {0, 1})
        for (const uint64_t row : {0, 1}) {
            const uint64_t expected = enabled ? 0x39 : (0xa715 >> (row * 8)) & 0xff;
            for (const auto& [_, value] : oracle.eval({{"base", 0xa715}, {"enable", enabled},
                                                       {"index", row}, {"data", 0x39}}).outputs)
                require(slang::SVInt::fromString(value).as<uint64_t>() == expected,
                        "CSE changed the independently expected indexed array value");
        }
}

void equivalentConstantSpellings()
{
    Fixture f;
    f.graph.setMetadata("firrtl.nodeAnnotations", true);
    const auto input = f.input("request", 3);
    const auto inputNode = f.own("request", input);
    constexpr std::array literals{"3'b001", "3'h1", "3'd1", "3'o1", "3'b01", "3'd2"};
    std::array<SemanticId, literals.size()> comparisons;
    for (std::size_t i = 0; i < literals.size(); ++i) {
        const auto constant = f.compute(::wolvrix::lib::dialect::grh::op::constant, 3, {});
        f.graph.setAttr(f.graph.valueDef(constant), "constValue", std::string(literals[i]));
        const auto equal = f.compute(::wolvrix::lib::dialect::grh::op::eq, 1, {input, constant});
        const auto result = f.compute(::wolvrix::lib::dialect::grh::op::assign, 1, {equal});
        comparisons[i] = f.own("compare" + std::to_string(i), result);
        f.graph.setOpSemanticIds(f.graph.valueDef(constant), std::span(&comparisons[i], 1));
        f.graph.setOpSemanticIds(f.graph.valueDef(equal), std::span(&comparisons[i], 1));
        f.graph.addSemanticBoundaryUse({inputNode, comparisons[i], input, f.graph.valueDef(equal), 0, "data"});
        const auto out = f.compute(::wolvrix::lib::dialect::grh::op::assign, 1, {result});
        const auto name = "out" + std::to_string(i);
        const auto outNode = f.own(name, out);
        f.graph.addSemanticBoundaryUse({comparisons[i], outNode, result, f.graph.valueDef(out), 0, "data"});
        f.graph.bindOutputPort(name, out);
    }
    std::vector<int64_t> ranks(f.tree.nodeCapacity());
    for (std::size_t i = 0; i < comparisons.size(); ++i)
        ranks[comparisons[i]] = static_cast<int64_t>(i + 2);
    ranks[comparisons[1]] = 1;
    f.graph.setMetadata("firrtl.commonExprSourceOrder", std::move(ranks));

    f.pass(std::make_unique<transform::CommonExprPass>());
    f.pass(std::make_unique<transform::DeadCodeElimPass>());
    require(!f.tree.contains(comparisons[0]) && f.tree.contains(comparisons[1]),
            "CSE did not use equal literal bits to select the earlier comparison");
    require(f.tree.contains(comparisons.back()) &&
                std::ranges::count_if(comparisons, [&](auto node) { return f.tree.contains(node); }) == 2,
            "CSE did not distinguish equal and different constants");
    grhsim_test::Oracle oracle(f.graph);
    for (uint64_t inputValue = 0; inputValue < 8; ++inputValue) {
        const auto outputs = oracle.eval({{"request", inputValue}}).outputs;
        for (std::size_t i = 0; i < comparisons.size(); ++i) {
            const auto expected = inputValue == (i + 1 < comparisons.size() ? 1 : 2);
            require(slang::SVInt::fromString(outputs.at("out" + std::to_string(i))).as<uint64_t>() == expected,
                    "CSE changed the value of a constant comparison");
        }
    }
}

void constantForwardingKeepsIndependentSources()
{
    Fixture f;
    f.graph.setMetadata("firrtl.nodeAnnotations", true);
    constexpr std::array literals{"3'b001", "3'h1"};
    std::array<ValueId, literals.size()> aliases;
    std::array<OperationId, literals.size()> outputs;
    for (std::size_t i = 0; i < literals.size(); ++i) {
        const auto suffix = std::to_string(i);
        const auto constant = f.compute(::wolvrix::lib::dialect::grh::op::constant, 3, {});
        f.graph.setAttr(f.graph.valueDef(constant), "constValue", std::string(literals[i]));
        const auto source = f.own("source" + suffix, constant);
        aliases[i] = f.compute(::wolvrix::lib::dialect::grh::op::assign, 3, {constant});
        const auto copy = f.graph.valueDef(aliases[i]);
        f.graph.setAttr(copy, "firrtl.constantAssignment", true);
        const auto alias = f.own("copy" + suffix, aliases[i]);
        f.graph.addSemanticBoundaryUse({source, alias, constant, copy, 0, "data"});
        for (const auto* prefix : {"out", "extra"}) {
            const auto name = prefix + suffix;
            const auto output = f.compute(::wolvrix::lib::dialect::grh::op::assign, 3, {aliases[i]});
            const auto operation = f.graph.valueDef(output);
            const auto owner = f.own(name, output);
            f.graph.bindOutputPort(name, output);
            f.graph.addSemanticBoundaryUse({alias, owner, aliases[i], operation, 0, "data"});
            outputs[i] = operation;
        }
    }
    f.pass(std::make_unique<transform::CommonExprPass>());
    f.pass(std::make_unique<transform::DeadCodeElimPass>());
    for (std::size_t i = 0; i < aliases.size(); ++i)
        require(f.graph.opOperands(outputs[i]).front() == aliases[i],
                "CSE redirected a constant copy to an independently named source");
    grhsim_test::Oracle oracle(f.graph);
    for (const auto& [name, value] : oracle.eval({}).outputs) {
        (void)name;
        require(slang::SVInt::fromString(value).as<uint64_t>() == 1,
                "CSE changed the value forwarded from a constant");
    }
}

void sharedConstantDoesNotInventNamedDependency()
{
    Fixture f;
    const auto literal = f.compute(::wolvrix::lib::dialect::grh::op::constant, 1, {});
    f.graph.setAttr(f.graph.valueDef(literal), "constValue", std::string("1'h1"));
    const auto source = f.own("source", literal);
    const auto shared = f.compute(::wolvrix::lib::dialect::grh::op::assign, 1, {literal});
    const auto assign = f.graph.valueDef(shared);
    f.graph.setAttr(assign, "firrtl.constantAssignment", true);
    const auto explicitConsumer = f.own("explicitConsumer", shared);
    const auto independent = f.own("independent", shared);
    f.graph.addSemanticBoundaryUse({source, explicitConsumer, literal, assign, 0, "data"});

    const auto snapshot = transform::semanticConnections(f.graph);
    require(std::ranges::any_of(snapshot.connections, [&](const auto& edge) {
        return edge.source == source && edge.target == explicitConsumer && edge.kind == "dependency";
    }), "the explicit use of a named constant lost its dependency");
    require(std::ranges::none_of(snapshot.connections, [&](const auto& edge) {
        return edge.target == independent && edge.kind == "dependency";
    }), "a shared literal invented a dependency on an independent named constant");
}

void equivalentArrayCoordinates()
{
    Fixture f;
    f.graph.setMetadata("firrtl.nodeAnnotations", true);
    const auto array = f.input("array", 16, {2});
    const auto arrayNode = f.own("array", array);
    const auto dynamicIndex = f.input("index", 2);
    const auto indexNode = f.own("index", dynamicIndex);
    const std::array indices{
        f.compute(::wolvrix::lib::dialect::grh::op::constant, 1, {}),
        f.compute(::wolvrix::lib::dialect::grh::op::constant, 32, {}),
        f.compute(::wolvrix::lib::dialect::grh::op::constant, 2, {}),
        f.compute(::wolvrix::lib::dialect::grh::op::constant, 3, {}),
        f.compute(::wolvrix::lib::dialect::grh::op::constant, 4, {}),
        f.compute(::wolvrix::lib::dialect::grh::op::constant, 1, {}),
        f.compute(::wolvrix::lib::dialect::grh::op::constant, 2, {}),
        dynamicIndex};
    const std::array literals{"1'b0", "32'b0", "2'b0", "3'b0", "4'b0", "1'b1", "2'b10"};
    for (std::size_t i = 0; i < literals.size(); ++i)
        f.graph.setAttr(f.graph.valueDef(indices[i]), "constValue", std::string(literals[i]));

    std::array<SemanticId, indices.size()> reads;
    for (std::size_t i = 0; i < indices.size(); ++i) {
        const auto read = f.compute(::wolvrix::lib::dialect::grh::op::sliceArray, 8, {array, indices[i]});
        const auto readOp = f.graph.valueDef(read);
        const auto result = f.compute(::wolvrix::lib::dialect::grh::op::assign, 8, {read});
        reads[i] = f.own("read" + std::to_string(i), result);
        f.graph.setOpSemanticIds(readOp, std::span(&reads[i], 1));
        f.graph.addSemanticBoundaryUse({arrayNode, reads[i], array, readOp, 0, "data"});
        if (indices[i] == dynamicIndex)
            f.graph.addSemanticBoundaryUse({indexNode, reads[i], dynamicIndex, readOp, 1, "data"});
        const auto out = f.compute(::wolvrix::lib::dialect::grh::op::assign, 8, {result});
        const auto outName = "out" + std::to_string(i);
        const auto outNode = f.own(outName, out);
        f.graph.addSemanticBoundaryUse({reads[i], outNode, result, f.graph.valueDef(out), 0, "data"});
        f.graph.bindOutputPort(outName, out);
    }

    f.pass(std::make_unique<transform::CommonExprPass>());
    f.pass(std::make_unique<transform::DeadCodeElimPass>());
    require(std::ranges::count_if(std::span(reads).first(5), [&](auto node) { return f.tree.contains(node); }) == 1,
            "CSE failed to retire duplicate array reads with differently sized indices");
    for (std::size_t i = 5; i < reads.size(); ++i)
        require(f.tree.contains(reads[i]), "CSE retired an array read at a distinct coordinate");
    grhsim_test::Oracle oracle(f.graph);
    for (uint64_t index = 0; index < 4; ++index) {
        const std::array<uint64_t, reads.size()> expected{
            0x15, 0x15, 0x15, 0x15, 0x15, 0xa7, 0, index < 2 ? (uint64_t{0xa715} >> (index * 8)) & 0xff : 0};
        const auto outputs = oracle.eval({{"array", 0xa715}, {"index", index}}).outputs;
        for (std::size_t i = 0; i < expected.size(); ++i)
            require(slang::SVInt::fromString(outputs.at("out" + std::to_string(i))).as<uint64_t>() == expected[i],
                    "CSE changed an indexed array result");
    }
}

void namedAssignmentsWithResolvedInputs()
{
    enum class InputKind { Shared, Distinct, Unresolved, Array, ArrayCohort };
    for (const auto inputKind : {InputKind::Shared, InputKind::Distinct, InputKind::Unresolved,
                                InputKind::Array, InputKind::ArrayCohort}) {
        Fixture f;
        f.graph.setMetadata("firrtl.nodeAnnotations", true);
        const bool arrayCohort = inputKind == InputKind::ArrayCohort;
        const bool arrayInput = inputKind == InputKind::Array || arrayCohort;
        const auto input = arrayInput ? f.input("input", 2, {2}) : f.input("input", 1);
        auto firstInput = input;
        auto secondInput = input;
        if (inputKind == InputKind::Distinct) {
            firstInput = f.compute(::wolvrix::lib::dialect::grh::op::assign, 1, {input});
            secondInput = f.compute(::wolvrix::lib::dialect::grh::op::assign, 1, {input});
            f.own("first_input", firstInput);
            f.own("second_input", secondInput);
        } else if (arrayInput) {
            const auto arrayNode = f.own("input", input);
            const auto index = f.compute(::wolvrix::lib::dialect::grh::op::constant, 1, {});
            f.graph.setAttr(f.graph.valueDef(index), "constValue", std::string("1'b0"));
            firstInput = f.compute(::wolvrix::lib::dialect::grh::op::sliceArray, 1, {input, index});
            secondInput = firstInput;
            const auto readNode = f.own("read", firstInput);
            f.graph.addSemanticBoundaryUse({arrayNode, readNode, input, f.graph.valueDef(firstInput), 0, "data"});
        } else if (inputKind == InputKind::Shared) {
            f.own("input", input);
        }
        const auto extra = f.input("extra", 1);
        f.own("extra", extra);
        const bool retireDuplicates = inputKind == InputKind::Shared || arrayCohort;
        std::vector<SemanticId> nodes(retireDuplicates ? 5 : 2);
        for (std::size_t i = 0; i < nodes.size(); ++i) {
            const auto data = i == 0 ? firstInput : secondInput;
            const auto packed = f.compute(::wolvrix::lib::dialect::grh::op::concat, 2, {data, extra});
            const auto copy = f.compute(::wolvrix::lib::dialect::grh::op::assign, 2, {packed});
            nodes[i] = f.own("expression" + std::to_string(i), copy);
            f.graph.setOpSemanticIds(f.graph.valueDef(packed), std::span(&nodes[i], 1));
            const auto out = f.compute(::wolvrix::lib::dialect::grh::op::assign, 2, {copy});
            const auto outName = "out" + std::to_string(i);
            const auto outNode = f.own(outName, out);
            f.graph.addSemanticBoundaryUse({nodes[i], outNode, copy, f.graph.valueDef(out), 0, "data"});
            f.graph.bindOutputPort(outName, out);
        }
        std::vector<int64_t> ranks(f.tree.nodeCapacity());
        for (std::size_t i = 0; i < nodes.size(); ++i)
            ranks[nodes[i]] = static_cast<int64_t>(i + 2);
        ranks[nodes[1]] = 1;
        f.graph.setMetadata("firrtl.commonExprSourceOrder", std::move(ranks));

        f.pass(std::make_unique<transform::CommonExprPass>());
        require(f.tree.contains(nodes[1]), "CSE retired the earlier ranked representative");
        for (const auto node : nodes) {
            if (node != nodes[1])
                require(f.tree.contains(node) != retireDuplicates,
                        "CSE did not distinguish resolved scalar, distinct, unresolved and array inputs");
        }
        f.pass(std::make_unique<transform::DeadCodeElimPass>());
        grhsim_test::Oracle oracle(f.graph);
        for (uint64_t data = 0; data < (arrayInput ? 4 : 2); ++data) {
            for (uint64_t extraBit = 0; extraBit < 2; ++extraBit) {
                const auto outputs = oracle.eval({{"input", data}, {"extra", extraBit}}).outputs;
                for (const auto& [_, value] : outputs)
                    require(slang::SVInt::fromString(value).as<uint64_t>() == (((data & 1) << 1) | extraBit),
                            "CSE changed a concatenated output");
            }
        }
    }
}

void partitionOwnersAreRejected()
{
    Fixture f;
    const auto input = f.input("input", 257);
    const auto first = f.compute(::wolvrix::lib::dialect::grh::op::bitNot, 257, {input});
    const auto second = f.compute(::wolvrix::lib::dialect::grh::op::bitNot, 257, {input});
    const auto firstOp = f.graph.valueDef(first);
    const auto secondOp = f.graph.valueDef(second);
    const auto firstNode = f.own("first", first);
    const auto secondNode = f.own("second", second);
    f.graph.setAttr(firstOp, "grhsim.partition", std::vector<std::string>{"left"});
    f.graph.setAttr(secondOp, "grhsim.partition", std::vector<std::string>{"right"});
    const auto firstState = f.graph.semanticNodeState(firstNode);
    const auto secondState = f.graph.semanticNodeState(secondNode);
    const auto stamp = ::wolvrix::lib::core::DesignStamp::capture(f.graph);
    ::wolvrix::lib::core::PassManager manager;
    manager.addPass(std::make_unique<transform::CommonExprPass>());
    ::wolvrix::lib::core::PassDiagnostics diagnostics;
    const auto result = manager.run(f.design, diagnostics);
    require(!result.success && stamp.matches(f.graph), "CSE accepted or mutated a partitioned graph");
    require(diagnostics.hasError() && diagnostics.messages().size() == 1 &&
            diagnostics.messages().front().message.find("requires unpartitioned GRH input") != std::string::npos,
            "CSE did not report unsupported execution ownership");
    require(f.graph.semanticNodeState(firstNode) == firstState &&
            f.graph.semanticNodeState(secondNode) == secondState,
            "CSE changed memberships from different execution owners");
}
} // namespace

int main()
{
    try {
        retainedBindings();
        namedExpressionRetirement();
        namedConsumerCount();
        physicalConsumerCountIgnoresDeadCone();
        namedComparisonWithOneConsumer();
        namedWrappedLogic();
        namedTwoAssignmentNodes();
        namedSliceThroughLocalCopies(false);
        namedSliceThroughLocalCopies(true);
        sharedAssignmentCanRepresentDuplicate();
        sharedAssignmentWithSamePhysicalInput();
        sharedMuxRetiresDuplicateLanes();
        namedCrossInstanceExpressions();
        representativeUsesEarlierDependencyOrder();
        representativeRetiresDuplicateRegisterDataName();
        equivalentScalarRegisterReads();
        equivalentStaticRegisterArrayReads();
        equivalentDynamicRegisterArrayReads();
        representativeRetiresDuplicateRegisterReadIndex();
        namedArrayBoundariesKeepIndependentRepresentatives();
        arrayMembersUseCreationOrderInSourceRanks();
        namedConsumersAfterArrayDependencyCycle();
        namedEquivalentPredecessors();
        namedPredecessorsShareUnownedValueWithOwnedBoundaries();
        namedConsumersUseEquivalentInputValues();
        namedSharedConcatPredecessors();
        namedAssignmentsWithSharedIntermediate();
        namedProjectionPredecessors();
        splitArrayNormalizesIdentityConcatAnchors();
        projectionWrapperCannotShareWithItsConsumer();
        packedArrayConsumers();
        arrayValueIdentity();
        equivalentConstantSpellings();
        constantForwardingKeepsIndependentSources();
        sharedConstantDoesNotInventNamedDependency();
        equivalentArrayCoordinates();
        namedAssignmentsWithResolvedInputs();
        partitionOwnersAreRejected();
    } catch (const std::exception& error) {
        std::cerr << "[f34-common-expr] " << error.what() << '\n';
        return 1;
    }
}
