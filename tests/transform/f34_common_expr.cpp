#include "core/comb_array_update.hpp"
#include "core/semantic_exchange.hpp"
#include "core/transform.hpp"
#include "ingest/node_attributes.hpp"
#include "transform/common_expr.hpp"
#include "transform/dead_code_elim.hpp"
#include "grhsim_oracle.hpp"

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>

namespace {
using namespace wolvrix::lib;
using namespace grh;

void require(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}

struct Fixture {
    Design design;
    Graph& graph = design.createGraph("Top");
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

    SemanticId own(const std::string& name, ValueId value) {
        const auto op = graph.valueDef(value);
        const auto node = graph.addSemanticNode({0, tree.root(), name, op ? std::vector{op} :
                                                  std::vector<OperationId>{}, {value}});
        SemanticBinding binding;
        binding.semantic = node;
        binding.value = value;
        binding.sourceWidth = graph.valueWidth(value);
        graph.addSemanticBinding(binding);
        return node;
    }

    void pass(std::unique_ptr<transform::Pass> pass) {
        transform::PassManager manager;
        manager.options().keepDeclaredSymbols = false;
        manager.addPass(std::move(pass));
        transform::PassDiagnostics diagnostics;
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
    f.graph.setMetadata("firrtl.nodeSchema", int64_t{2});
    for (std::size_t i = 0; i < copies.size(); ++i) {
        const auto name = "copy" + std::to_string(i);
        copies[i] = f.compute(OperationKind::kNot, 8, {input});
        const auto op = f.graph.valueDef(copies[i]);
        nodes[i] = f.own(name, copies[i]);
        const auto origin = ingest::node::key({"fixture", "Top", "Top", {}, name, {}});
        ingest::node::Attributes attrs;
        attrs.members = {origin};
        attrs.origins = {origin};
        attrs.roots = {{origin, 0}};
        ingest::node::write(f.graph, op, std::move(attrs));
        const auto result = f.compute(OperationKind::kAnd, 8, {gate, copies[i]});
        consumers[i] = f.graph.valueDef(result);
        const auto output = "out" + std::to_string(i);
        const auto consumer = f.own(output, result);
        f.graph.bindOutputPort(output, result);
        f.graph.addSemanticBoundaryUse({nodes[i], consumer, copies[i], consumers[i], 1, "data"});
    }
    const auto representative = f.graph.valueDef(copies[0]);
    const auto before = f.graph.operations().size();
    {
        SemanticExchangeOptions options;
        options.directory = WOLVRIX_F34_TEST_ARTIFACT_DIR;
        options.pass = "common-expr";
        SemanticNodeExchange trace(f.graph, options);
        f.pass(std::make_unique<transform::CommonExprPass>());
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

void arrayValueIdentity()
{
    Fixture f;
    const auto base = f.input("base", 16, {2});
    const auto enable = f.input("enable", 1);
    const auto index = f.input("index", 1);
    const auto data = f.input("data", 8);
    const std::array coordinate{index};
    const std::array writes{CombArrayUpdateEntry{enable, coordinate, data}};
    const std::array arrays{f.graph.createCombArrayUpdate(base, writes), f.graph.createCombArrayUpdate(base, writes)};
    std::array<ValueId, 2> representatives;
    std::array<OperationId, 10> consumers;
    for (std::size_t i = 0; i < consumers.size(); ++i) {
        const auto read = f.compute(OperationKind::kSliceArray, 8, {arrays[i / 5], index});
        f.own("read" + std::to_string(i), read);
        if (i % 5 == 0) representatives[i / 5] = read;
        const auto out = f.compute(OperationKind::kAssign, 8, {read});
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

void partitionOwnersAreRejected()
{
    Fixture f;
    const auto input = f.input("input", 257);
    const auto first = f.compute(OperationKind::kNot, 257, {input});
    const auto second = f.compute(OperationKind::kNot, 257, {input});
    const auto firstOp = f.graph.valueDef(first);
    const auto secondOp = f.graph.valueDef(second);
    const auto firstNode = f.own("first", first);
    const auto secondNode = f.own("second", second);
    f.graph.setAttr(firstOp, "grhsim.partition", std::vector<std::string>{"left"});
    f.graph.setAttr(secondOp, "grhsim.partition", std::vector<std::string>{"right"});
    require(!ingest::node::sameScope(f.graph, firstOp, secondOp), "different execution owners compared equal");
    const auto firstState = f.graph.semanticNodeState(firstNode);
    const auto secondState = f.graph.semanticNodeState(secondNode);
    const auto stamp = transform::DesignStamp::capture(f.graph);
    transform::PassManager manager;
    manager.addPass(std::make_unique<transform::CommonExprPass>());
    transform::PassDiagnostics diagnostics;
    const auto result = manager.run(f.design, diagnostics);
    require(!result.success && stamp.matches(f.graph), "CSE accepted or mutated a partitioned graph");
    require(f.graph.semanticNodeState(firstNode) == firstState &&
            f.graph.semanticNodeState(secondNode) == secondState,
            "CSE changed memberships from different execution owners");
}
} // namespace

int main()
{
    try {
        retainedBindings();
        arrayValueIdentity();
        partitionOwnersAreRejected();
    } catch (const std::exception& error) {
        std::cerr << "[f34-common-expr] " << error.what() << '\n';
        return 1;
    }
}
