#include "../../lib/transform/logic_eval.hpp"
#include "../../lib/transform/rewrite.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "core/transform.hpp"
#include "transform/dead_code_elim.hpp"
#include "transform/split_nodes.hpp"
#include "transform/verify.hpp"

#include <algorithm>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using namespace wolvrix::lib::core;
using namespace wolvrix::lib::transform;

void require(bool condition, const std::string& message)
{
    if (!condition) throw std::runtime_error(message);
}

struct Fixture {
    Design design;
    Graph& graph = design.createGraph("top");
    bool nodes;

    explicit Fixture(bool annotated) : nodes(annotated) { design.markAsTop("top"); }

    LogicalType type(int32_t width) const
    {
        return {ValueType::Logic, width, false, LogicDomain::FourState, {}};
    }

    SemanticId own(const std::string& name, ValueId value, std::vector<OperationId> operations = {})
    {
        if (!nodes) return 0;
        auto& tree = graph.getOrCreateSemanticTree("unknown-literals", "test", "top");
        if (operations.empty()) operations.push_back(graph.valueDef(value));
        const auto id = graph.addSemanticNode({0, tree.root(), name, std::move(operations), {value}});
        SemanticBinding binding;
        binding.semantic = id;
        binding.value = value;
        binding.operation = graph.valueDef(value);
        binding.sourceWidth = graph.valueWidth(value);
        graph.addSemanticBinding(binding);
        return id;
    }

    ValueId result(OperationId operation, int32_t width)
    {
        const auto value = graph.createValue(type(width));
        graph.addResult(operation, value);
        return value;
    }

    ValueId slice(const std::string& name, ValueId source, int32_t low, int32_t width)
    {
        const auto operation = graph.createOperation(::wolvrix::lib::dialect::grh::op::sliceStatic);
        graph.addOperand(operation, source);
        graph.setAttr(operation, "sliceStart", int64_t(low));
        graph.setAttr(operation, "sliceEnd", int64_t(low + width - 1));
        const auto value = result(operation, width);
        const auto consumer = own(name, value);
        if (nodes) for (const auto producer : graph.valueSemanticIds(source))
            graph.addSemanticBoundaryUse({producer, consumer, source, operation, 0, "data"});
        return value;
    }
};

void run(Fixture& fixture, bool dce)
{
    PassManager manager;
    manager.options().keepDeclaredSymbols = false;
    if (dce) manager.addPass(std::make_unique<DeadCodeElimPass>());
    else manager.addPass(std::make_unique<SplitNodesPass>());
    manager.addPass(std::make_unique<GrhVerifyPass>());
    PassDiagnostics diagnostics;
    const auto result = manager.run(fixture.design, diagnostics);
    if (!result.success) for (const auto& message : diagnostics.messages()) std::cerr << message.message << '\n';
    require(result.success && (dce || result.changed), "unknown-literal split/verify did not complete");
    require(fixture.graph.validateSemanticTree().empty() && fixture.graph.validateSemanticBindings().empty() &&
        fixture.graph.validateUseLists().empty(), "unknown-literal split left invalid references");
}

slang::SVInt evaluateInitialValue(const Graph& graph, ValueId value)
{
    namespace grh = wolvrix::lib::dialect::grh;
    namespace transform = wolvrix::lib::transform;
    require(bool(value), "unknown-literal fixture lost an output");
    const auto operation = graph.valueDef(value);
    require(bool(operation), "unknown-literal fixture lost a definition");
    if (const auto bits = transform::detail::constantBits(graph, value)) {
        return *bits;
    }
    const auto kind = graph.opKind(operation);
    if (kind == grh::op::registerReadPort) {
        const auto symbol = readAttribute<std::string>(graph, operation, "regSymbol");
        require(symbol.has_value(), "unknown-literal register read lost its symbol");
        const auto declaration = graph.findOperation(*symbol);
        require(declaration && graph.opKind(declaration) == grh::op::registerDecl,
                "unknown-literal register read lost its declaration");
        const auto type = grh::stateLogicalType(graph, declaration);
        require(type == graph.valueLogicalType(value), "unknown-literal register read changed type");
        const auto init = grh::stateInitSpec(graph, declaration);
        require(init.size() == 1 && init.front().kind == grh::InitKind::Constant,
                "unknown-literal register lost its constant initializer");
        if (init.front().value == "x") {
            return slang::SVInt::createFillX(type.width, type.isSigned);
        }
        return slang::SVInt::fromString(init.front().value).resize(type.width);
    }

    std::vector<slang::SVInt> operands;
    for (const auto operand : graph.opOperands(operation)) {
        operands.push_back(evaluateInitialValue(graph, operand));
    }
    const auto bits = transform::detail::evaluateLogicOperation(graph, operation, operands, kind);
    require(bits.has_value(), "unexpected unknown-literal operation " + std::string(toString(kind)));
    return *bits;
}

void checkBits(const Graph& graph, const std::string& pattern, const std::string& stage)
{
    // This fixture has no writers, so every output observes the initial value.
    for (std::size_t bit = 0; bit < pattern.size(); ++bit) {
        const auto name = "bit" + std::to_string(bit);
        const auto expected = slang::SVInt::fromString(std::string("1'b") + pattern[pattern.size() - bit - 1]);
        const auto actual = evaluateInitialValue(graph, graph.outputPortValue(name));
        require(actual.getBitWidth() == 1 && exactlyEqual(actual, expected),
                stage + " " + name + " expected " + expected.toString() + " but was " + actual.toString());
    }
}

void splitUnknownLiteral(bool nodes, bool state, const std::string& pattern, bool defaultInit = false)
{
    Fixture fixture(nodes);
    auto& graph = fixture.graph;
    const auto literal = "8'b" + pattern;
    ValueId source;
    OperationId declaration;
    SemanticId parent = 0;
    if (state) {
        declaration = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl, graph.internSymbol("held"));
        ::wolvrix::lib::dialect::grh::setStateLogicalType(graph, declaration, fixture.type(8));
        if (!defaultInit)
            ::wolvrix::lib::dialect::grh::setStateInitSpec(graph, declaration, {{::wolvrix::lib::dialect::grh::InitKind::Constant, literal}});
        const auto read = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerReadPort);
        graph.setAttr(read, "regSymbol", std::string("held"));
        source = fixture.result(read, 8);
        parent = fixture.own("held", source, {declaration, read});
    } else {
        const auto operation = graph.createOperation(::wolvrix::lib::dialect::grh::op::constant);
        graph.setAttr(operation, "constValue", literal);
        source = fixture.result(operation, 8);
        parent = fixture.own("literal", source);
    }
    // Distinct real consumers make the two nibble cuts profitable, while
    // one-bit consumers also exercise slices inside each nibble.
    for (int32_t half = 0; half < 2; ++half) {
        for (unsigned copy = 0; copy < 20; ++copy) {
            const auto name = "reader" + std::to_string(half) + '_' + std::to_string(copy);
            const auto selected = fixture.slice(name, source, half * 4, 4);
            graph.bindOutputPort(name, selected);
            if (copy == 0) for (int32_t bit = 0; bit < 4; ++bit) {
                const auto bitName = "bit" + std::to_string(half * 4 + bit);
                graph.bindOutputPort(bitName, fixture.slice(bitName, selected, bit, 1));
            }
        }
    }
    checkBits(graph, pattern, "before SplitNodes");
    run(fixture, false);
    if (nodes) {
        require(!graph.semanticTree()->contains(parent), "unknown-literal parent did not retire");
        require(std::count_if(graph.semanticNodeBitSlices().begin(), graph.semanticNodeBitSlices().end(),
            [&](const auto& relation) { return relation.before == parent && relation.width == 4; }) == 2,
            "unknown-literal split did not create two native nibble members");
    }
    if (state) {
        unsigned members = 0;
        for (const auto operation : graph.operations()) if (graph.opKind(operation) == ::wolvrix::lib::dialect::grh::op::registerDecl) {
            ++members;
            require(::wolvrix::lib::dialect::grh::stateLogicalType(graph, operation).width == 4, "unknown initializer retained an unsplit state");
        }
        require(members == 2, "unknown initializer was not materialized into state members");
    }
    checkBits(graph, pattern, "after SplitNodes");
    run(fixture, true);
    checkBits(graph, pattern, "after DCE");
}
} // namespace

int main()
{
    bool failed = false;
    try {
        splitUnknownLiteral(true, true, "xxxxxxxx", true);
    } catch (const std::exception& error) {
        std::cerr << "default four-state register initialization: " << error.what() << '\n';
        failed = true;
    }
    for (const bool nodes : {false, true}) for (const bool state : {false, true})
        for (const std::string pattern : {"1z01x010", "z01001x1"}) {
            const auto name = std::string(state ? "state" : "constant") + " nodes=" +
                std::to_string(nodes) + " pattern=" + pattern;
            try {
                splitUnknownLiteral(nodes, state, pattern);
                std::cout << name << " passed\n";
            } catch (const std::exception& error) {
                std::cerr << name << ": " << error.what() << '\n';
                failed = true;
            }
        }
    return failed ? 1 : 0;
}
