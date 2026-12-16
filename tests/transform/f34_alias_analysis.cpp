#include "dialect/grh/comb_array_update.hpp"
#include "core/detail/rewrite_provenance.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "transform/pass_factory.hpp"
#include "transform/semantic_exchange.hpp"
#include "core/transform.hpp"
#include "ingest/firrtl.hpp"
#include "ingest/node_attributes.hpp"

#include "grhsim_oracle.hpp"

#include <algorithm>
#include <array>
#include <iostream>
#include <limits>
#include <stdexcept>

namespace {
using namespace wolvrix::lib;
using namespace wolvrix::lib::core;

void require(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}

LogicalType logic(int32_t width, bool sign = false)
{
    return {ValueType::Logic, width, sign, LogicDomain::FourState, {}};
}

struct Fixture {
    Design design;
    Graph& graph = design.createGraph("top");
    ::wolvrix::lib::dialect::grh::WriterOrder writerOrder;
    SemanticPathId root;

    Fixture() : root(graph.getOrCreateSemanticTree("test", "top", "top").root())
    {
        design.markAsTop("top");
    }

    ValueId input(const char* name, LogicalType type)
    {
        const auto value = graph.createValue(graph.internSymbol(name), std::move(type));
        graph.bindInputPort(name, value);
        return value;
    }

    ValueId input(const char* name, int32_t width) { return input(name, logic(width)); }

    ValueId compute(OperationKind kind, LogicalType type, std::initializer_list<ValueId> operands)
    {
        const auto op = graph.createOperation(kind);
        const auto value = graph.createValue(std::move(type));
        for (const auto operand : operands) graph.addOperand(op, operand);
        graph.addResult(op, value);
        return value;
    }

    ValueId literal(int32_t width, const char* text)
    {
        const auto value = compute(::wolvrix::lib::dialect::grh::op::constant, logic(width), {});
        graph.setAttr(graph.valueDef(value), "constValue", std::string(text));
        return value;
    }

    ValueId slice(ValueId input, int32_t width)
    {
        const auto value = compute(::wolvrix::lib::dialect::grh::op::sliceStatic, logic(width), {input});
        graph.setAttr(graph.valueDef(value), "sliceStart", int64_t{0});
        graph.setAttr(graph.valueDef(value), "sliceEnd", int64_t{width - 1});
        return value;
    }

    SemanticId own(const char* name, ValueId value)
    {
        const auto def = graph.valueDef(value);
        const auto id = graph.addSemanticNode({0, root, name,
            def ? std::vector<OperationId>{def} : std::vector<OperationId>{}, {value}});
        SemanticBinding binding;
        binding.semantic = id;
        binding.value = value;
        const auto type = graph.valueLogicalType(value);
        binding.shape = type.shape;
        binding.sourceWidth = type.leafWidth();
        binding.sourceSigned = type.isSigned;
        graph.addSemanticBinding(binding);
        return id;
    }

    void run(const char* name)
    {
        std::string error;
        auto pass = transform::makePass(name, {}, error);
        require(bool(pass), "missing pass factory");
        ::wolvrix::lib::core::PassManager manager;
        manager.options().keepDeclaredSymbols = false;
        manager.addPass(std::move(pass));
        ::wolvrix::lib::core::PassDiagnostics diagnostics;
        const auto outcome = manager.run(design, diagnostics);
        if (!outcome.success)
            for (const auto& diagnostic : diagnostics.messages()) std::cerr << diagnostic.message << '\n';
        require(outcome.success, "F34 AliasAnalysis fixture pass failed");
        require(graph.validateUseLists().empty(), "inconsistent operand uses");
        require(graph.validateSemanticTree().empty(), "inconsistent SemanticTree");
        require(graph.validateSemanticBindings().empty(), "inconsistent bindings");
    }

    bool hasOp(OperationId op)
    {
        return std::ranges::find(graph.operations(), op) != graph.operations().end();
    }
};

uint64_t output(const grhsim_test::Observation& observation, const char* name)
{
    auto bits = slang::SVInt::fromString(observation.outputs.at(name));
    bits.setSigned(false);
    return bits.as<uint64_t>().value();
}

void aliasChain()
{
    Fixture f;
    auto& graph = f.graph;
    const auto data = f.input("data", 8);
    const auto dataNode = f.own("data", data);
    const auto alias = graph.createValue(logic(8));
    const auto tail = f.compute(::wolvrix::lib::dialect::grh::op::assign, logic(8), {alias});
    // Create the producer after its consumer to exercise transitive rewriting.
    const auto aliasOp = graph.createOperation(::wolvrix::lib::dialect::grh::op::assign);
    graph.addOperand(aliasOp, data);
    graph.addResult(aliasOp, alias);
    const auto full = f.slice(tail, 8);
    const auto partial = f.slice(tail, 4);
    const auto signedView = f.compute(::wolvrix::lib::dialect::grh::op::assign, logic(8, true), {data});
    const auto sum = f.compute(::wolvrix::lib::dialect::grh::op::add, logic(8), {tail, tail});
    const auto copy = f.compute(::wolvrix::lib::dialect::grh::op::bitNot, logic(8), {tail});
    const auto port = f.compute(::wolvrix::lib::dialect::grh::op::assign, logic(8), {tail});
    const auto portConsumer = f.compute(::wolvrix::lib::dialect::grh::op::bitNot, logic(8), {port});
    const auto aliasNode = f.own("alias", alias);
    const auto tailNode = f.own("tail", tail);
    const auto fullNode = f.own("full", full);
    const auto partialNode = f.own("partial", partial);
    const auto sumNode = f.own("sum", sum);
    const auto copyNode = f.own("copy", copy);
    const auto portNode = f.own("port", port);
    const auto sumOp = graph.valueDef(sum), copyOp = graph.valueDef(copy);
    const auto fullOp = graph.valueDef(full);
    const auto tailOp = graph.valueDef(tail);
    graph.addSemanticBoundaryUse({dataNode, aliasNode, data, aliasOp, 0, "data"});
    graph.addSemanticBoundaryUse({aliasNode, tailNode, alias, tailOp, 0, "data"});
    graph.addSemanticBoundaryUse({tailNode, fullNode, tail, fullOp, 0, "data"});
    graph.addSemanticBoundaryUse({tailNode, partialNode, tail, graph.valueDef(partial), 0, "data"});
    graph.addSemanticBoundaryUse({tailNode, sumNode, tail, sumOp, 0, "data"});
    graph.addSemanticBoundaryUse({tailNode, sumNode, tail, sumOp, 1, "data"});
    graph.addSemanticBoundaryUse({tailNode, copyNode, tail, copyOp, 0, "data"});
    graph.addSemanticBoundaryUse({tailNode, portNode, tail, graph.valueDef(port), 0, "data"});
    graph.bindOutputPort("full", f.compute(::wolvrix::lib::dialect::grh::op::assign, logic(8), {full}));
    graph.bindOutputPort("sum", sum);
    graph.bindOutputPort("copy", copy);
    graph.bindOutputPort("port", port);
    graph.bindOutputPort("port_consumer", portConsumer);
    graph.bindOutputPort("partial", f.compute(::wolvrix::lib::dialect::grh::op::assign, logic(4), {partial}));
    graph.bindOutputPort("signed", signedView);
    f.run("grh.verify");
    const auto checkOutputs = [&] {
        grhsim_test::Oracle oracle(graph);
        const auto actual = oracle.eval({{"data", 0xa5}});
        require(output(actual, "sum") == 0x4a && output(actual, "copy") == 0x5a &&
                output(actual, "port") == 0xa5 && output(actual, "port_consumer") == 0x5a &&
                output(actual, "full") == 0xa5 && output(actual, "partial") == 0x5 &&
                output(actual, "signed") == 0xa5,
                "scalar alias output differs from expected bits");
    };
    checkOutputs();
    f.run("alias-analysis");
    require(f.hasOp(aliasOp) && f.hasOp(tailOp), "alias pass reclaimed assignment operations before DCE");
    require(!graph.semanticTree()->contains(aliasNode) && !graph.semanticTree()->contains(tailNode) &&
            graph.semanticTree()->contains(dataNode),
            "alias pass did not retire the forwarding SemanticNodes");
    require(graph.opOperands(sumOp)[0] == data && graph.opOperands(sumOp)[1] == data &&
            graph.opOperands(copyOp)[0] == data && graph.opOperands(graph.valueDef(partial))[0] == data,
            "alias chain did not redirect consumers");
    const auto sumUses = graph.semanticBoundaryUsesForNode(sumNode);
    require(sumUses.size() == 2 &&
            std::ranges::find(sumUses, SemanticBoundaryUse{dataNode, sumNode, data, sumOp, 0, "data"}) != sumUses.end() &&
            std::ranges::find(sumUses, SemanticBoundaryUse{dataNode, sumNode, data, sumOp, 1, "data"}) != sumUses.end(),
            "alias chain lost exact operand provenance");
    require(graph.semanticBoundaryUsesForNode(copyNode) ==
            std::vector<SemanticBoundaryUse>{{dataNode, copyNode, data, copyOp, 0, "data"}},
            "alias chain lost the source for the other consumer");
    require(graph.semanticTree()->contains(portNode) &&
            graph.semanticBindingsForNode(portNode).front().value == port &&
            graph.opOperands(graph.valueDef(portConsumer))[0] == port,
            "output interface lost its port value");
    require(graph.semanticTree()->contains(fullNode) && graph.semanticTree()->contains(partialNode) &&
            graph.opKind(fullOp) == ::wolvrix::lib::dialect::grh::op::sliceStatic &&
            graph.opKind(graph.valueDef(partial)) == ::wolvrix::lib::dialect::grh::op::sliceStatic,
            "a static bit slice was treated as a node reference");
    checkOutputs();
    f.run("dead-code-elim");
    require(!f.hasOp(aliasOp) && !f.hasOp(tailOp), "DCE left obsolete assignment operations");
    checkOutputs();
}

void multiResultSource()
{
    Fixture f;
    auto& graph = f.graph;
    const auto first = graph.createValue(logic(8)), second = graph.createValue(logic(8));
    const auto imported = graph.createOperation(::wolvrix::lib::dialect::grh::op::dpicImport, graph.internSymbol("dpi"));
    graph.setAttr(imported, "argsName", std::vector<std::string>{"first", "second"});
    graph.setAttr(imported, "argsDirection", std::vector<std::string>{"output", "output"});
    graph.setAttr(imported, "argsWidth", std::vector<int64_t>{8, 8});
    graph.setAttr(imported, "argsSigned", std::vector<bool>{false, false});
    graph.setAttr(imported, "hasReturn", false);
    const auto call = graph.createOperation(::wolvrix::lib::dialect::grh::op::dpicCall, graph.internSymbol("call"));
    graph.addOperand(call, f.literal(1, "1'b1"));
    graph.addResult(call, first);
    graph.addResult(call, second);
    graph.setAttr(call, "targetImportSymbol", std::string("dpi"));
    const auto firstNode = f.own("first", first);
    const auto secondNode = f.own("second", second);
    const auto alias = f.compute(::wolvrix::lib::dialect::grh::op::assign, logic(8), {second});
    const auto aliasOp = graph.valueDef(alias);
    const auto aliasNode = f.own("alias", alias);
    const auto outputView = f.compute(::wolvrix::lib::dialect::grh::op::bitNot, logic(8), {alias});
    const auto consumer = graph.valueDef(outputView);
    const auto outNode = f.own("out", outputView);
    graph.addSemanticBoundaryUse({secondNode, aliasNode, second, aliasOp, 0, "data"});
    graph.addSemanticBoundaryUse({aliasNode, outNode, alias, consumer, 0, "data"});
    const auto key = ingest::node::key({"test", "top", "top", {}, "alias", {}});
    ingest::node::writeSingleCanonical(graph, aliasOp, key, true);
    graph.setAttr(aliasOp, "originModules", std::vector<std::string>{"alias_origin"});
    graph.bindOutputPort("first", first);
    graph.bindOutputPort("out", outputView);
    f.run("grh.verify");
    const auto checkOutputs = [&] {
        grhsim_test::Oracle oracle(graph);
        const auto actual = oracle.eval({});
        require(output(actual, "first") == 17 && output(actual, "out") == 237 &&
                actual.effects == std::vector<std::string>{"call:"}, "external effects or result bits changed");
    };
    checkOutputs();
    f.run("alias-analysis");
    require(graph.opOperands(consumer)[0] == second, "alias lost the selected result");
    const auto firstOwners = graph.valueSemanticIds(first);
    require(firstOwners.size() == 1 && firstOwners.front() == firstNode, "alias polluted another result's anchors");
    require(f.hasOp(aliasOp) && !graph.semanticTree()->contains(aliasNode) &&
            graph.semanticBoundaryUsesForNode(outNode) ==
                std::vector<SemanticBoundaryUse>{{secondNode, outNode, second, consumer, 0, "data"}},
            "alias retirement lost the original result's source identity");
    require(ingest::node::read(graph, call).roots == std::vector<ingest::node::Root>{{key, 1}} &&
            ::wolvrix::lib::core::detail::getOriginModules(graph, call) == std::vector<std::string>{"alias_origin"},
            "alias lost its legacy origin or transferred the root to a different result");
    f.run("dead-code-elim");
    require(f.hasOp(call) && !f.hasOp(aliasOp), "DCE mishandled the alias or its effectful source");
    checkOutputs();
}

void stateAndOrderedUpdates()
{
    Fixture f;
    auto& graph = f.graph;
    const auto clock = f.input("clock", 1), enable = f.input("enable", 1);
    const auto data = f.input("data", 8);
    const auto clockSource = f.own("clock", clock);
    const auto dataSource = f.own("data", data);
    const auto clockView = f.compute(::wolvrix::lib::dialect::grh::op::assign, logic(1), {clock});
    const auto dataView = f.compute(::wolvrix::lib::dialect::grh::op::assign, logic(8), {data});
    const auto clockViewOp = graph.valueDef(clockView), dataViewOp = graph.valueDef(dataView);
    const auto clockNode = f.own("clock_view", clockView);
    const auto dataNode = f.own("data_view", dataView);
    graph.addSemanticBoundaryUse({clockSource, clockNode, clock, clockViewOp, 0, "data"});
    graph.addSemanticBoundaryUse({dataSource, dataNode, data, dataViewOp, 0, "data"});
    const auto zero = f.literal(1, "1'b0"), one = f.literal(1, "1'b1");
    const auto initial = f.literal(8, "8'h23");
    const auto base = ::wolvrix::lib::dialect::grh::createArray(graph, std::array{initial, initial});
    const auto update = ::wolvrix::lib::dialect::grh::createCombArrayUpdate(graph, base, std::array{
        ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{one, std::array{zero}, initial},
        ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{enable, std::array{zero}, dataView}});
    const auto updateOp = graph.valueDef(update);
    const auto updateNode = graph.addSemanticNode({0, f.root, "update", {updateOp}, {update}});
    graph.addSemanticBoundaryUse({dataNode, updateNode, dataView, updateOp, 6, "data"});
    const auto arrayView = f.compute(::wolvrix::lib::dialect::grh::op::assign, graph.valueLogicalType(update), {update});
    const auto arrayViewOp = graph.valueDef(arrayView);
    const auto arrayViewNode = graph.addSemanticNode({0, f.root, "array_view", {arrayViewOp}, {arrayView}});
    graph.addSemanticBoundaryUse({updateNode, arrayViewNode, update, arrayViewOp, 0, "data"});
    const auto row = f.compute(::wolvrix::lib::dialect::grh::op::sliceArray, logic(8), {arrayView, zero});
    const auto rowOp = graph.valueDef(row);
    const auto rowNode = f.own("row", row);
    graph.addSemanticBoundaryUse({arrayViewNode, rowNode, arrayView, rowOp, 0, "data"});
    graph.bindOutputPort("row", row);

    const auto state = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl, graph.internSymbol("state"));
    ::wolvrix::lib::dialect::grh::setStateLogicalType(graph, state, logic(8));
    ::wolvrix::lib::dialect::grh::setStateInitSpec(graph, state, {{::wolvrix::lib::dialect::grh::InitKind::Constant, "8'h12"}});
    const auto read = f.compute(::wolvrix::lib::dialect::grh::op::registerReadPort, logic(8), {});
    graph.setAttr(graph.valueDef(read), "regSymbol", std::string("state"));
    const auto writer = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerWritePort);
    for (const auto value : {enable, dataView, clockView}) graph.addOperand(writer, value);
    graph.setAttr(writer, "regSymbol", std::string("state"));
    graph.setAttr(writer, "eventEdge", std::vector<std::string>{"posedge"});
    f.writerOrder.assign(graph, writer, "state");
    const auto stateNode = graph.addSemanticNode({0, f.root, "state", {state, writer, graph.valueDef(read)}, {read}});
    graph.addSemanticBoundaryUse({clockNode, stateNode, clockView, writer, 2, "clock"});
    graph.addSemanticBoundaryUse({dataNode, stateNode, dataView, writer, 1, "data"});
    SemanticBinding next;
    next.semantic = stateNode;
    next.role = SemanticBindingRole::RegisterNext;
    next.value = dataView;
    next.operation = writer;
    next.sourceWidth = 8;
    graph.addSemanticBinding(next);
    graph.bindOutputPort("state", read);
    f.run("grh.verify");
    const auto checkOutputs = [&] {
        grhsim_test::Oracle oracle(graph);
        const auto disabled = oracle.eval({{"enable", 0}, {"data", 0xb4}, {"clock", 0}});
        const auto enabled = oracle.eval({{"enable", 1}, {"data", 0xb4}, {"clock", 1}});
        require(output(disabled, "row") == 0x23 && output(enabled, "row") == 0xb4 &&
                output(disabled, "state") == 0x12 && output(enabled, "state") == 0xb4,
                "ordered update or register event differs from expected values");
    };
    checkOutputs();
    f.run("alias-analysis");
    require(f.hasOp(clockViewOp) && f.hasOp(dataViewOp) &&
            !graph.semanticTree()->contains(clockNode) && !graph.semanticTree()->contains(dataNode),
            "clock or data alias was retained or its assignment was reclaimed before DCE");
    require(graph.opOperands(writer)[1] == data && graph.opOperands(writer)[2] == clock &&
            graph.semanticBindingsForNode(stateNode).front().value == data,
            "register data or event lost the exact binding");
    const auto stateUses = graph.semanticBoundaryUsesForNode(stateNode);
    require(std::ranges::find(stateUses, SemanticBoundaryUse{clockSource, stateNode, clock, writer, 2, "clock"}) !=
                stateUses.end() &&
            std::ranges::find(stateUses, SemanticBoundaryUse{dataSource, stateNode, data, writer, 1, "data"}) !=
                stateUses.end(), "clock or data alias lost its exact state writer slot");
    require(f.hasOp(arrayViewOp) && !graph.semanticTree()->contains(arrayViewNode) &&
            graph.opOperands(rowOp)[0] == update &&
            graph.semanticBoundaryUsesForNode(rowNode) ==
                std::vector<SemanticBoundaryUse>{{updateNode, rowNode, update, rowOp, 0, "data"}} &&
            graph.opOperands(updateOp)[6] == data &&
            ::wolvrix::lib::dialect::grh::CombArrayUpdateView(graph, updateOp).size() == 2,
            "scalar alias rewriting changed the array access or ordered update");
    checkOutputs();
    f.run("dead-code-elim");
    checkOutputs();
}

void sharedStateReadMembership()
{
    Fixture f;
    auto& graph = f.graph;
    const auto state = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl, graph.internSymbol("state"));
    ::wolvrix::lib::dialect::grh::setStateLogicalType(graph, state, logic(8));
    ::wolvrix::lib::dialect::grh::setStateInitSpec(graph, state, {{::wolvrix::lib::dialect::grh::InitKind::Constant, "8'h12"}});
    const auto read = f.compute(::wolvrix::lib::dialect::grh::op::registerReadPort, logic(8), {});
    const auto readOp = graph.valueDef(read);
    graph.setAttr(readOp, "regSymbol", std::string("state"));
    const auto stateNode = graph.addSemanticNode({0, f.root, "state", {state, readOp}, {read}});
    const auto alias = f.compute(::wolvrix::lib::dialect::grh::op::assign, logic(8), {read});
    const auto aliasOp = graph.valueDef(alias);
    const auto aliasNode = graph.addSemanticNode({0, f.root, "alias", {aliasOp, readOp}, {alias}});
    graph.addSemanticBoundaryUse({stateNode, aliasNode, read, aliasOp, 0, "data"});
    const auto guarded = f.compute(::wolvrix::lib::dialect::grh::op::assign, logic(8), {read});
    const auto guardedOp = graph.valueDef(guarded);
    const auto guardedNode = graph.addSemanticNode(
        {0, f.root, "guarded", {guardedOp, readOp, state}, {guarded}});
    graph.addSemanticBoundaryUse({stateNode, guardedNode, read, guardedOp, 0, "data"});

    const auto consumer = f.compute(::wolvrix::lib::dialect::grh::op::bitXor, logic(8), {alias, guarded});
    const auto consumerOp = graph.valueDef(consumer);
    const auto consumerNode = f.own("consumer", consumer);
    graph.addSemanticBoundaryUse({aliasNode, consumerNode, alias, consumerOp, 0, "data"});
    graph.addSemanticBoundaryUse({guardedNode, consumerNode, guarded, consumerOp, 1, "data"});
    graph.bindOutputPort("result", consumer);
    f.run("grh.verify");
    f.run("alias-analysis");
    require(!graph.semanticTree()->contains(aliasNode), "alias of a shared state read was retained");
    require(graph.semanticTree()->contains(guardedNode), "a register declaration became an ordinary alias");
    require(graph.semanticTree()->contains(stateNode) && f.hasOp(readOp) &&
                graph.opOperands(consumerOp)[0] == read && graph.opOperands(consumerOp)[1] == guarded,
            "alias retirement changed the retained state read or its consumers");
}

void multipleNamedSources()
{
    Fixture f;
    auto& graph = f.graph;
    const auto data = f.input("data", 8);
    const auto firstSource = f.own("first_source", data);
    const auto secondSource = graph.addSemanticNode({0, f.root, "second_source", {}, {data}});
    const auto alias = f.compute(::wolvrix::lib::dialect::grh::op::assign, logic(8), {data});
    const auto aliasOp = graph.valueDef(alias);
    const auto aliasNode = f.own("alias", alias);
    const auto outputValue = f.compute(::wolvrix::lib::dialect::grh::op::bitNot, logic(8), {alias});
    const auto outputNode = f.own("output", outputValue);
    const auto consumer = graph.valueDef(outputValue);
    graph.addSemanticBoundaryUse({firstSource, aliasNode, data, aliasOp, 0, "data"});
    graph.addSemanticBoundaryUse({secondSource, aliasNode, data, aliasOp, 0, "data"});
    graph.addSemanticBoundaryUse({aliasNode, outputNode, alias, consumer, 0, "data"});
    graph.bindOutputPort("out", outputValue);
    const auto checkOutput = [&] {
        grhsim_test::Oracle oracle(graph);
        require(output(oracle.eval({{"data", 0x5a}}), "out") == 0xa5,
                "multiple-source alias changed output bits");
    };
    checkOutput();
    f.run("alias-analysis");
    const auto incoming = graph.semanticBoundaryUsesForNode(aliasNode);
    require(f.hasOp(aliasOp) && graph.semanticTree()->contains(aliasNode) && incoming.size() == 2,
            "two distinct named predecessors were treated as a single predecessor");
    require(graph.semanticBoundaryUsesForNode(outputNode) ==
                std::vector<SemanticBoundaryUse>{{aliasNode, outputNode, alias, consumer, 0, "data"}},
            "retained assignment lost its downstream source reference");
    checkOutput();
}

void solePredecessorWithDistinctRhsSource()
{
    Fixture f;
    auto& graph = f.graph;
    const auto data = f.input("data", 8);
    const auto source = f.own("source", data);
    const auto projection = graph.addSemanticNode({0, f.root, "projection", {}, {}});
    const auto alias = f.compute(::wolvrix::lib::dialect::grh::op::assign, logic(8), {data});
    const auto aliasNode = f.own("alias", alias);
    graph.addSemanticBoundaryUse({source, aliasNode, data, graph.valueDef(alias), 0, "data"});
    // The projected anchor resolves the incoming edge before traversal reaches
    // the assigned value. The assignment slot still records its own source.
    graph.addSemanticBoundaryUse({projection, aliasNode, alias});
    const auto inverse = f.compute(::wolvrix::lib::dialect::grh::op::bitNot, logic(8), {alias});
    const auto inverseNode = f.own("inverse", inverse);
    const auto inverseOp = graph.valueDef(inverse);
    graph.addSemanticBoundaryUse({aliasNode, inverseNode, alias, inverseOp, 0, "data"});
    graph.bindOutputPort("out", inverse);

    const std::array targets{aliasNode};
    require(::wolvrix::lib::transform::singleSemanticRhsPredecessors(graph, targets) == std::vector{projection} &&
                ::wolvrix::lib::transform::semanticRhsSource(graph, aliasNode, graph.valueDef(alias), data).name == source,
            "fixture did not distinguish the reference from the sole resolved predecessor");
    f.run("alias-analysis");
    require(!graph.semanticTree()->contains(aliasNode) && graph.opOperands(inverseOp)[0] == data &&
                graph.semanticBoundaryUsesForNode(inverseNode) ==
                    std::vector<SemanticBoundaryUse>{{source, inverseNode, data, inverseOp, 0, "data"}},
            "sole predecessor with a distinct identity blocked the RHS source migration");
}

void namedReferenceAfterConstantFold()
{
    Fixture f;
    auto& graph = f.graph;
    const auto input = f.input("in", 2);
    const auto data = f.compute(::wolvrix::lib::dialect::grh::op::bitXor, logic(2), {input, f.literal(2, "2'd1")});
    const auto source = f.own("source", data);
    const auto other = graph.addSemanticNode({0, f.root, "other", {}, {data}});
    const auto folded = f.compute(::wolvrix::lib::dialect::grh::op::bitOr, logic(2), {data, f.literal(2, "2'd0")});
    const auto alias = f.own("folded", folded);
    const auto foldedOp = graph.valueDef(folded);
    graph.addSemanticBoundaryUse({source, alias, data});
    const auto inverse = f.compute(::wolvrix::lib::dialect::grh::op::bitNot, logic(2), {folded});
    const auto consumer = f.own("inverse", inverse);
    const auto consumerOp = graph.valueDef(inverse);
    graph.addSemanticBoundaryUse({alias, consumer, folded, consumerOp, 0, "data"});
    graph.bindOutputPort("out", inverse);

    std::string error;
    constexpr std::array<std::string_view, 1> options{"-semantics=2state"};
    auto fold = transform::makePass("constant-analysis", options, error);
    require(bool(fold), "missing two-state constant-analysis");
    ::wolvrix::lib::core::PassManager manager;
    manager.addPass(std::move(fold));
    ::wolvrix::lib::core::PassDiagnostics diagnostics;
    require(manager.run(f.design, diagnostics).success && graph.opKind(foldedOp) == ::wolvrix::lib::dialect::grh::op::assign,
            "OR with zero did not fold to assignment");
    require(::wolvrix::lib::transform::semanticRhsSource(graph, alias, foldedOp, data).name == source,
            "the surviving named reference was lost on a shared value");
    graph.addSemanticBoundaryUse({other, alias, data});
    require(::wolvrix::lib::transform::semanticRhsSource(graph, alias, foldedOp, data).name == 0,
            "conflicting named references resolved to an arbitrary source");
    graph.replaceSemanticBoundaryUsesForNode(alias, std::array{SemanticBoundaryUse{source, alias, data}});
    f.run("alias-analysis");
    require(!graph.semanticTree()->contains(alias) && graph.opOperands(consumerOp)[0] == data &&
                graph.semanticBoundaryUsesForNode(consumer) ==
                    std::vector<SemanticBoundaryUse>{{source, consumer, data, consumerOp, 0, "data"}},
            "folded alias did not migrate to its named source");
}

void retainedAliasSourceReference()
{
    Fixture f;
    auto& graph = f.graph;
    const auto data = f.input("data", 8);
    const auto dataNode = f.own("data_node", data);
    const auto extra = f.input("extra", 8);
    const auto alias = f.compute(::wolvrix::lib::dialect::grh::op::assign, logic(8), {data});
    const auto aliasOp = graph.valueDef(alias);
    const auto extraOp = graph.valueDef(f.compute(::wolvrix::lib::dialect::grh::op::bitNot, logic(8), {extra}));
    const auto aliasNode = graph.addSemanticNode({0, f.root, "retained_alias", {aliasOp, extraOp},
                                                  {alias, extra}});
    const auto outputValue = f.compute(::wolvrix::lib::dialect::grh::op::bitNot, logic(8), {alias});
    const auto outputNode = f.own("output", outputValue);
    const auto consumer = graph.valueDef(outputValue);
    graph.addSemanticBoundaryUse({dataNode, aliasNode, data, aliasOp, 0, "data"});
    graph.addSemanticBoundaryUse({aliasNode, outputNode, alias, consumer, 0, "data"});
    graph.bindOutputPort("out", outputValue);
    f.run("grh.verify");
    f.run("alias-analysis");
    require(f.hasOp(aliasOp) && graph.semanticTree()->contains(aliasNode),
            "alias op or its independently anchored name was removed");
    require(graph.semanticBoundaryUsesForNode(aliasNode) ==
                std::vector<SemanticBoundaryUse>{{dataNode, aliasNode, data, aliasOp, 0, "data"}},
            "retained alias lost its named source reference");
    require(graph.semanticBoundaryUsesForNode(outputNode) ==
                std::vector<SemanticBoundaryUse>{{aliasNode, outputNode, alias, consumer, 0, "data"}},
            "retained alias did not remain the downstream source");
}

void externalPortIdentity()
{
    Fixture f;
    auto& graph = f.graph;
    const auto data = f.input("data", 8);
    const auto source = f.own("data", data);
    const auto input = f.compute(::wolvrix::lib::dialect::grh::op::assign, logic(8), {data});
    const auto inputOp = graph.valueDef(input);
    const auto external = f.own("external_input", input);
    const auto box = graph.createOperation(::wolvrix::lib::dialect::grh::op::blackbox);
    graph.setAttr(box, "moduleName", std::string("Opaque"));
    graph.setAttr(box, "instanceName", std::string("box"));
    graph.setAttr(box, "inputPortName", std::vector<std::string>{"in"});
    graph.setAttr(box, "semanticPortNames", std::vector<std::string>{"in"});
    graph.setAttr(box, "semanticPortNodes", std::vector<int64_t>{external});
    const std::array members{external};
    graph.setOpSemanticIds(box, members);
    graph.addOperand(box, input);
    graph.addSemanticBoundaryUse({source, external, data, inputOp, 0, "data"});
    const auto ordinary = f.compute(::wolvrix::lib::dialect::grh::op::assign, logic(8), {input});
    const auto ordinaryNode = f.own("ordinary", ordinary);
    graph.addSemanticBoundaryUse({external, ordinaryNode, input, graph.valueDef(ordinary), 0, "data"});
    const auto output = f.compute(::wolvrix::lib::dialect::grh::op::bitNot, logic(8), {ordinary});
    const auto outputOp = graph.valueDef(output);
    const auto outputNode = f.own("output", output);
    graph.addSemanticBoundaryUse({ordinaryNode, outputNode, ordinary, outputOp, 0, "data"});
    graph.bindOutputPort("out", output);

    f.run("alias-analysis");
    require(graph.semanticTree()->contains(external) && graph.opOperands(box)[0] == input &&
                !graph.semanticTree()->contains(ordinaryNode) && graph.opOperands(outputOp)[0] == input &&
                graph.semanticBoundaryUsesForNode(outputNode) ==
                    std::vector<SemanticBoundaryUse>{{external, outputNode, input, outputOp, 0, "data"}},
            "external formal was retired or its ordinary consumer could not substitute the reference");
}

void operationOnlyAliasNode()
{
    Fixture f;
    auto& graph = f.graph;
    const auto data = f.input("data", 8);
    const auto dataNode = f.own("data_node", data);
    const auto alias = f.compute(::wolvrix::lib::dialect::grh::op::assign, logic(8), {data});
    const auto aliasOp = graph.valueDef(alias);
    const auto aliasNode = graph.addSemanticNode({0, f.root, "operation_only_alias", {aliasOp}, {}});
    const auto outputValue = f.compute(::wolvrix::lib::dialect::grh::op::bitNot, logic(8), {alias});
    const auto outputNode = f.own("output", outputValue);
    const auto consumer = graph.valueDef(outputValue);
    graph.addSemanticBoundaryUse({dataNode, aliasNode, data, aliasOp, 0, "data"});
    graph.addSemanticBoundaryUse({aliasNode, outputNode, alias, consumer, 0, "data"});
    graph.bindOutputPort("out", outputValue);
    f.run("grh.verify");
    f.run("alias-analysis");
    require(f.hasOp(aliasOp) && graph.semanticTree()->contains(aliasNode),
            "operation-only Node was treated as a single assignment");
    require(graph.semanticBoundaryUsesForNode(outputNode) ==
                std::vector<SemanticBoundaryUse>{{aliasNode, outputNode, alias, consumer, 0, "data"}},
            "retained operation-only Node lost its downstream source reference");
}

void decoderArrayAliases()
{
    ingest::IngestRequest request;
    request.sources.push_back({ingest::SourceLanguage::Firrtl, WOLVRIX_F35_DECODER_ALIAS_INPUT, "decoder-alias"});
    request.tops = {"DecodeAliases"};
    request.firrtl.nodeAnnotations = true;
    request.firrtl.initPolicy = ingest::FirrtlInitPolicy::Zero;
    request.firrtl.invalidPolicy = ingest::FirrtlInvalidPolicy::Zero;
    auto ingested = ingest::readSources(request);
    require(ingested.success(), "decoder-alias FIRRTL ingest failed");
    const auto& graph = *ingested.design->findGraph("DecodeAliases");
    const auto run = [&](const char* name) {
        std::string error;
        auto pass = transform::makePass(name, {}, error);
        require(bool(pass), "missing decoder-alias pass");
        ::wolvrix::lib::core::PassManager manager;
        manager.options().keepDeclaredSymbols = false;
        manager.addPass(std::move(pass));
        ::wolvrix::lib::core::PassDiagnostics diagnostics;
        const auto outcome = manager.run(*ingested.design, diagnostics);
        if (!outcome.success)
            for (const auto& item : diagnostics.messages()) std::cerr << item.message << '\n';
        require(outcome.success, "decoder-alias pass failed");
    };

    run("hier-flatten");
    run("split-static-array");
    const auto find = [&](const char* name) {
        const auto& tree = *graph.semanticTree();
        return tree.findNode(tree.root(), name);
    };
    const auto checkOutputs = [&] {
        grhsim_test::Oracle oracle(graph);
        for (const uint64_t data : {3, 8, 14}) {
            oracle.eval({{"clock", 0}});
            oracle.eval({{"clock", 1}, {"update", 1}, {"inputVec", data}});
            for (const uint64_t index : {0, 1}) {
                for (const uint64_t illegal : {0, 1}) {
                    const auto actual = oracle.eval({{"clock", 1}, {"update", 0}, {"inputVec", 0},
                                                      {"index", index}, {"illegal", illegal}});
                    const uint64_t expected = data | ((index == 0 ? illegal : 0) << 2);
                    require(output(actual, "selected") == expected,
                            "decoder-alias rewrite changed an untouched or overridden exception bit");
                }
            }
        }
    };
    require(find("latchedInst.exceptionVec_0") && !find("csBundle.exceptionVec_0_0") && find("overridden"),
            "array splitting did not retire the copied bit while preserving state and the override");
    checkOutputs();
    run("dead-code-elim");
    run("alias-analysis");
    run("dead-code-elim");
    require(find("latchedInst.exceptionVec_0") && !find("csBundle.exceptionVec_0_0") && find("overridden"),
            "decoder-alias rewrite did not retire the untouched copy while preserving the overridden bit");
    require(graph.validateSemanticTree().empty() && graph.validateSemanticBindings().empty() &&
                graph.validateUseLists().empty(), "decoder-alias rewrite left an inconsistent graph");
    checkOutputs();
}

void sharedAliasChain()
{
    Fixture f;
    auto& graph = f.graph;
    const auto input = f.input("input", 8);
    const auto sum = f.compute(::wolvrix::lib::dialect::grh::op::add, logic(8), {input, f.literal(8, "8'h01")});
    const auto sumNode = f.own("sum", sum);
    const auto otherName = graph.addSemanticNode({0, f.root, "other_sum", {}, {sum}});
    const auto slice = f.slice(sum, 8);
    const auto copy = f.compute(::wolvrix::lib::dialect::grh::op::assign, logic(8), {slice});
    const auto tail = f.compute(::wolvrix::lib::dialect::grh::op::assign, logic(8), {copy});
    const auto sliceOp = graph.valueDef(slice);
    const auto copyOp = graph.valueDef(copy);
    const auto tailOp = graph.valueDef(tail);
    // Earlier rewrites can give one name several equal anchors and owners.
    const auto copyNode = graph.addSemanticNode({0, f.root, "copy", {sliceOp, copyOp}, {sum, slice, copy}});
    const auto tailNode = f.own("tail", tail);
    const auto inverse = f.compute(::wolvrix::lib::dialect::grh::op::bitNot, logic(8), {tail});
    const auto inverseNode = f.own("inverse", inverse);
    const auto inverseOp = graph.valueDef(inverse);
    graph.addSemanticBoundaryUse({sumNode, copyNode, sum, sliceOp, 0, "data"});
    graph.addSemanticBoundaryUse({copyNode, tailNode, copy, tailOp, 0, "data"});
    graph.addSemanticBoundaryUse({tailNode, inverseNode, tail, inverseOp, 0, "data"});
    graph.bindOutputPort("out", inverse);
    f.run("grh.verify");
    f.run("alias-analysis");
    require(f.hasOp(sliceOp) && f.hasOp(copyOp) && f.hasOp(tailOp),
            "alias chain operations were reclaimed before DCE");
    require(graph.semanticTree()->contains(copyNode) && !graph.semanticTree()->contains(tailNode) &&
            graph.semanticTree()->contains(sumNode) && graph.semanticTree()->contains(otherName),
            "alias substitution crossed a source with multiple anchors");
    require(graph.semanticBoundaryUsesForNode(inverseNode) ==
                std::vector<SemanticBoundaryUse>{{copyNode, inverseNode, copy, inverseOp, 0, "data"}},
            "alias chain lost the explicit source with multiple anchors");
    grhsim_test::Oracle oracle(graph);
    require(output(oracle.eval({{"input", 0x5a}}), "out") == 0xa4,
            "alias chain changed the computed result");
}

void portOwnerWithAlias()
{
    Fixture f;
    auto& graph = f.graph;
    const auto input = f.input("input", 8);
    const auto alias = f.compute(::wolvrix::lib::dialect::grh::op::assign, logic(8), {input});
    const auto aliasOp = graph.valueDef(alias);
    const auto portNode = graph.addSemanticNode({0, f.root, "input", {aliasOp}, {input, alias}});
    const auto inverse = f.compute(::wolvrix::lib::dialect::grh::op::bitNot, logic(8), {alias});
    const auto inverseNode = f.own("inverse", inverse);
    const auto inverseOp = graph.valueDef(inverse);
    graph.addSemanticBoundaryUse({portNode, inverseNode, alias, inverseOp, 0, "data"});
    graph.bindOutputPort("out", inverse);
    f.run("alias-analysis");
    const auto anchors = graph.semanticNodeAnchors(portNode);
    require(f.hasOp(aliasOp) && graph.semanticTree()->contains(portNode) &&
                std::ranges::find(anchors, input) != anchors.end(),
            "internal alias removed the top-level input identity");
    require(graph.semanticBoundaryUsesForNode(inverseNode) ==
                std::vector<SemanticBoundaryUse>{{portNode, inverseNode, alias, inverseOp, 0, "data"}},
            "consumer no longer references the retained port owner");
}

void indexedAliasChain()
{
    Fixture f;
    auto& graph = f.graph;
    auto bankType = logic(32);
    bankType.shape = {2, 2};
    auto rowType = logic(16);
    rowType.shape = {2};
    const auto bits = f.input("bits", bankType);
    const auto bank = f.compute(::wolvrix::lib::dialect::grh::op::assign, bankType, {bits});
    const auto bankNode = f.own("bank", bank);
    const auto index = f.literal(1, "1'b1");
    const auto rawRow = f.compute(::wolvrix::lib::dialect::grh::op::sliceArray, rowType, {bank, index});
    const auto row = f.compute(::wolvrix::lib::dialect::grh::op::assign, rowType, {rawRow});
    const auto rowNode = f.own("row", row);
    graph.addSemanticBoundaryUse({bankNode, rowNode, bank, graph.valueDef(rawRow), 0, "data"});
    const auto element = f.compute(::wolvrix::lib::dialect::grh::op::sliceArray, logic(8), {row, index});
    const auto elementNode = f.own("element", element);
    graph.addSemanticBoundaryUse({rowNode, elementNode, row, graph.valueDef(element), 0, "data"});
    const auto inverse = f.compute(::wolvrix::lib::dialect::grh::op::bitNot, logic(8), {element});
    const auto inverseNode = f.own("inverse", inverse);
    const auto inverseOp = graph.valueDef(inverse);
    graph.addSemanticBoundaryUse({elementNode, inverseNode, element, inverseOp, 0, "data"});
    graph.bindOutputPort("inverse", inverse);

    const auto dynamicIndex = f.input("index", 1);
    const auto dynamic = f.compute(::wolvrix::lib::dialect::grh::op::sliceArray, logic(8), {bank, index, dynamicIndex});
    const auto dynamicNode = f.own("dynamic", dynamic);
    const auto dynamicOp = graph.valueDef(dynamic);
    graph.addSemanticBoundaryUse({bankNode, dynamicNode, bank, dynamicOp, 0, "data"});
    const auto dynamicOut = f.compute(::wolvrix::lib::dialect::grh::op::bitNot, logic(8), {dynamic});
    graph.bindOutputPort("dynamic_out", dynamicOut);

    f.run("grh.verify");
    const auto check = [&] {
        grhsim_test::Oracle oracle(graph);
        const auto first = oracle.eval({{"bits", 0x12345678}, {"index", 0}});
        const auto second = oracle.eval({{"bits", 0x12345678}, {"index", 1}});
        require(output(first, "inverse") == 0xed && output(first, "dynamic_out") == 0xcb &&
                output(second, "inverse") == 0xed && output(second, "dynamic_out") == 0xed,
                "array alias changed indexed output bits");
    };
    check();
    f.run("alias-analysis");
    require(!graph.semanticTree()->contains(rowNode) && !graph.semanticTree()->contains(elementNode) &&
                graph.semanticTree()->contains(dynamicNode),
            "constant array aliases and a dynamic index were classified alike");
    require(f.hasOp(graph.valueDef(row)) && f.hasOp(graph.valueDef(element)),
            "array alias ran DCE on the original assignments");
    const auto uses = graph.semanticBoundaryUsesForNode(inverseNode);
    require(uses.size() == 1 && uses.front().source == bankNode && uses.front().operandIndex == 0 &&
                graph.opOperands(uses.front().user)[0] == uses.front().value,
            "composed array reference lost the bank boundary or exact operand slot");
    require(graph.valueWidth(graph.opOperands(inverseOp)[0]) == 8,
            "consumer lost the original selected element width");
    check();
    f.run("grh.verify");
    f.run("dead-code-elim");
    check();
}

void stateArraySource()
{
    Fixture f;
    auto& graph = f.graph;
    const auto clock = f.input("clock", 1);
    auto arrayType = logic(16);
    arrayType.shape = {2};
    const auto data = f.input("data", arrayType);
    const auto enable = f.literal(1, "1'b1");
    const auto state = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl, graph.internSymbol("state"));
    ::wolvrix::lib::dialect::grh::setStateLogicalType(graph, state, arrayType);
    ::wolvrix::lib::dialect::grh::setStateInitSpec(graph, state, {{::wolvrix::lib::dialect::grh::InitKind::Constant, "16'h1234"}});
    const auto read = f.compute(::wolvrix::lib::dialect::grh::op::registerReadPort, arrayType, {});
    const auto readOp = graph.valueDef(read);
    graph.setAttr(readOp, "regSymbol", std::string("state"));
    const auto writer = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerWritePort);
    for (const auto value : {enable, data, clock}) graph.addOperand(writer, value);
    graph.setAttr(writer, "regSymbol", std::string("state"));
    graph.setAttr(writer, "eventEdge", std::vector<std::string>{"posedge"});
    f.writerOrder.assign(graph, writer, "state");
    const auto stateNode = graph.addSemanticNode({0, f.root, "state", {state, readOp, writer}, {read}});
    const auto whole = f.compute(::wolvrix::lib::dialect::grh::op::assign, arrayType, {read});
    const auto wholeNode = f.own("whole", whole);
    graph.addSemanticBoundaryUse({stateNode, wholeNode, read, graph.valueDef(whole), 0, "data"});
    const auto index = f.literal(1, "1'b1");
    const auto scalar = f.compute(::wolvrix::lib::dialect::grh::op::sliceArray, logic(8), {read, index});
    const auto scalarNode = f.own("scalar", scalar);
    graph.addSemanticBoundaryUse({stateNode, scalarNode, read, graph.valueDef(scalar), 0, "data"});
    const auto wholeOut = f.compute(::wolvrix::lib::dialect::grh::op::sliceArray, logic(8), {whole, index});
    const auto wholeOutNode = f.own("whole_out", wholeOut);
    const auto wholeOutOp = graph.valueDef(wholeOut);
    graph.addSemanticBoundaryUse({wholeNode, wholeOutNode, whole, wholeOutOp, 0, "data"});
    const auto scalarOut = f.compute(::wolvrix::lib::dialect::grh::op::bitNot, logic(8), {scalar});
    const auto scalarOutNode = f.own("scalar_out", scalarOut);
    graph.addSemanticBoundaryUse({scalarNode, scalarOutNode, scalar, graph.valueDef(scalarOut), 0, "data"});
    graph.bindOutputPort("whole_out", wholeOut);
    graph.bindOutputPort("scalar_out", scalarOut);
    f.run("grh.verify");
    const auto stateBefore = graph.semanticNodeState(stateNode);
    f.run("alias-analysis");
    require(graph.semanticNodeState(stateNode) == stateBefore && !graph.semanticTree()->contains(wholeNode) &&
                !graph.semanticTree()->contains(scalarNode),
            "array aliases failed to retire while preserving the register source");
    require(graph.opOperands(wholeOutOp)[0] == read &&
                graph.semanticBoundaryUsesForNode(wholeOutNode) ==
                    std::vector<SemanticBoundaryUse>{{stateNode, wholeOutNode, read, wholeOutOp, 0, "data"}},
            "whole-array alias lost the named register dependency");
    const auto checkOutputs = [&] {
        grhsim_test::Oracle oracle(graph);
        const auto before = oracle.eval({{"clock", 0}, {"data", 0xfefe}});
        const auto after = oracle.eval({{"clock", 1}, {"data", 0xfefe}});
        require(output(before, "whole_out") == 0x12 && output(before, "scalar_out") == 0xed &&
                    output(after, "whole_out") == 0xfe && output(after, "scalar_out") == 1,
                "state reference substitution changed initialized or latched values");
    };
    checkOutputs();
    f.run("dead-code-elim");
    checkOutputs();
}

void directRegisterReadAliases()
{
    Fixture f;
    auto& graph = f.graph;
    auto arrayType = logic(16);
    arrayType.shape = {2};
    const auto storage = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl, graph.internSymbol("storage"));
    ::wolvrix::lib::dialect::grh::setStateLogicalType(graph, storage, arrayType);
    ::wolvrix::lib::dialect::grh::setStateInitSpec(graph, storage, {{::wolvrix::lib::dialect::grh::InitKind::Constant, "16'h1234"}});
    const auto storageNode = graph.addSemanticNode({0, f.root, "storage", {storage}, {}});
    const auto index = f.literal(1, "1'b1");
    const auto read = f.compute(::wolvrix::lib::dialect::grh::op::registerReadArrayPort, logic(8), {index});
    const auto readOp = graph.valueDef(read);
    graph.setAttr(readOp, "regSymbol", std::string("storage"));
    constexpr auto noOperand = std::numeric_limits<uint32_t>::max();
    const auto first = f.own("first", read);
    graph.addSemanticBoundaryUse({storageNode, first, read, readOp, noOperand, "data"});
    const auto second = f.own("second", read);
    graph.addSemanticBoundaryUse({first, second, read, {}, noOperand, "data"});
    const auto out = f.compute(::wolvrix::lib::dialect::grh::op::bitNot, logic(8), {read});
    const auto outOp = graph.valueDef(out);
    const auto outNode = f.own("out", out);
    graph.addSemanticBoundaryUse({second, outNode, read, outOp, 0, "data"});
    graph.bindOutputPort("out", out);

    const auto dynamic = f.input("index", 1);
    const auto dynamicRead = f.compute(::wolvrix::lib::dialect::grh::op::registerReadArrayPort, logic(8), {dynamic});
    const auto dynamicOp = graph.valueDef(dynamicRead);
    graph.setAttr(dynamicOp, "regSymbol", std::string("storage"));
    const auto dynamicNode = f.own("dynamic", dynamicRead);
    graph.addSemanticBoundaryUse({storageNode, dynamicNode, dynamicRead, dynamicOp, noOperand, "data"});

    const auto state = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl, graph.internSymbol("state"));
    ::wolvrix::lib::dialect::grh::setStateLogicalType(graph, state, logic(8));
    ::wolvrix::lib::dialect::grh::setStateInitSpec(graph, state, {{::wolvrix::lib::dialect::grh::InitKind::Constant, "8'h5a"}});
    const auto scalar = f.compute(::wolvrix::lib::dialect::grh::op::registerReadPort, logic(8), {});
    const auto scalarOp = graph.valueDef(scalar);
    graph.setAttr(scalarOp, "regSymbol", std::string("state"));
    const auto stateNode = graph.addSemanticNode({0, f.root, "state", {state, scalarOp}, {scalar}});
    const auto scalarAlias = f.own("scalar_alias", scalar);
    graph.addSemanticBoundaryUse({stateNode, scalarAlias, scalar, {}, noOperand, "data"});
    const auto scalarOut = f.compute(::wolvrix::lib::dialect::grh::op::bitNot, logic(8), {scalar});
    const auto scalarOutOp = graph.valueDef(scalarOut);
    const auto scalarOutNode = f.own("scalar_out", scalarOut);
    graph.addSemanticBoundaryUse({scalarAlias, scalarOutNode, scalar, scalarOutOp, 0, "data"});
    graph.bindOutputPort("scalar_out", scalarOut);

    f.run("grh.verify");
    f.run("alias-analysis");
    require(!graph.semanticTree()->contains(first) && !graph.semanticTree()->contains(second) &&
                graph.semanticTree()->contains(storageNode) && graph.semanticTree()->contains(dynamicNode),
            "static register read aliases did not retire or a non-alias state name retired");
    require(graph.opOperands(outOp)[0] == read && graph.opOperands(readOp)[0] == index &&
                graph.semanticBoundaryUsesForNode(outNode) ==
                    std::vector<SemanticBoundaryUse>{{storageNode, outNode, read, readOp, noOperand, "data"}},
            "indexed register alias lost the original storage or changed its consumer");
    require(!graph.semanticTree()->contains(scalarAlias) && graph.semanticTree()->contains(stateNode) &&
                graph.opOperands(scalarOutOp)[0] == scalar &&
                graph.semanticBoundaryUsesForNode(scalarOutNode) ==
                    std::vector<SemanticBoundaryUse>{{stateNode, scalarOutNode, scalar, scalarOutOp, 0, "data"}},
            "shared scalar register read lost the original state or consumer slot");
    f.run("dead-code-elim");
    grhsim_test::Oracle oracle(graph);
    const auto actual = oracle.eval({{"index", 0}});
    require(output(actual, "out") == 0xed && output(actual, "scalar_out") == 0xa5,
            "direct register read alias changed initialized values");
}

void assignmentFromSharedRegisterRead()
{
    enum class PortAlias { Retirable, Unresolved, Protected };
    for (const auto port : {PortAlias::Retirable, PortAlias::Unresolved, PortAlias::Protected}) {
        Fixture f;
        auto& graph = f.graph;
        const auto storage = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl, graph.internSymbol("state"));
        ::wolvrix::lib::dialect::grh::setStateLogicalType(graph, storage, logic(8));
        ::wolvrix::lib::dialect::grh::setStateInitSpec(graph, storage, {{::wolvrix::lib::dialect::grh::InitKind::Constant, "8'h5a"}});
        const auto read = f.compute(::wolvrix::lib::dialect::grh::op::registerReadPort, logic(8), {});
        const auto readOp = graph.valueDef(read);
        graph.setAttr(readOp, "regSymbol", std::string("state"));
        const auto state = f.own("state", read);
        graph.addOpSemanticIds(storage, std::span(&state, 1));
        const auto portAlias = f.own("port_alias", read);
        if (port != PortAlias::Unresolved) graph.addSemanticBoundaryUse({state, portAlias, read});
        if (port == PortAlias::Protected)
            graph.setMetadata("firrtl.externalInstanceSemanticPortNodes", std::vector<int64_t>{portAlias});

        const auto copy = f.compute(::wolvrix::lib::dialect::grh::op::assign, logic(8), {read});
        const auto alias = f.own("alias", copy);
        const auto out = f.compute(::wolvrix::lib::dialect::grh::op::bitNot, logic(8), {copy});
        const auto outNode = f.own("out", out);
        const auto outOp = graph.valueDef(out);
        graph.addSemanticBoundaryUse({alias, outNode, copy, outOp, 0, "data"});
        graph.bindOutputPort("out", out);

        f.run("alias-analysis");
        require(graph.semanticTree()->contains(state), "shared read lost its state owner");
        if (port == PortAlias::Retirable) {
            require(!graph.semanticTree()->contains(alias) && !graph.semanticTree()->contains(portAlias) &&
                        graph.opOperands(outOp)[0] == read &&
                        graph.semanticBoundaryUsesForNode(outNode) ==
                            std::vector<SemanticBoundaryUse>{{state, outNode, read, outOp, 0, "data"}},
                    "alias of a shared read did not forward to the proven register");
        } else {
            require(graph.semanticTree()->contains(alias) && graph.semanticTree()->contains(portAlias),
                    "alias of a read with a retained co-owner was retired");
        }
        f.run("dead-code-elim");
        grhsim_test::Oracle oracle(graph);
        require(output(oracle.eval({}), "out") == 0xa5,
                "alias of a shared read changed its output");
    }
}

void assignmentOwningRegisterRead()
{
    for (const bool ownsStorage : {true, false}) {
        Fixture f;
        auto& graph = f.graph;
        const auto storage = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl, graph.internSymbol("state"));
        ::wolvrix::lib::dialect::grh::setStateLogicalType(graph, storage, logic(8));
        ::wolvrix::lib::dialect::grh::setStateInitSpec(graph, storage, {{::wolvrix::lib::dialect::grh::InitKind::Constant, "8'h5a"}});
        const auto read = f.compute(::wolvrix::lib::dialect::grh::op::registerReadPort, logic(8), {});
        const auto readOp = graph.valueDef(read);
        graph.setAttr(readOp, "regSymbol", std::string("state"));
        const auto state = graph.addSemanticNode({0, f.root, "state",
            ownsStorage ? std::vector<OperationId>{storage} : std::vector<OperationId>{}, {read}});
        if (!ownsStorage) graph.addSemanticNode({0, f.root, "storage_owner", {storage}, {}});
        const auto copy = f.compute(::wolvrix::lib::dialect::grh::op::assign, logic(8), {read});
        const auto copyOp = graph.valueDef(copy);
        const auto alias = graph.addSemanticNode({0, f.root, "alias", {readOp, copyOp}, {copy}});
        const auto out = f.compute(::wolvrix::lib::dialect::grh::op::bitNot, logic(8), {copy});
        const auto outNode = f.own("out", out);
        const auto outOp = graph.valueDef(out);
        graph.addSemanticBoundaryUse({alias, outNode, copy, outOp, 0, "data"});
        graph.bindOutputPort("out", out);

        f.run("alias-analysis");
        require(graph.semanticTree()->contains(state), "register read source was retired");
        const auto readOwners = graph.opSemanticIds(readOp);
        require(readOwners.size() == 1 && readOwners.front() == (ownsStorage ? state : alias),
                "register read operation ownership does not follow its proven storage");
        if (ownsStorage) {
            require(!graph.semanticTree()->contains(alias) && graph.opOperands(outOp)[0] == read &&
                        graph.semanticBoundaryUsesForNode(outNode) ==
                            std::vector<SemanticBoundaryUse>{{state, outNode, read, outOp, 0, "data"}},
                    "retiring the alias did not forward the consumer to the register read");
        } else {
            require(graph.semanticTree()->contains(alias) && graph.opOperands(outOp)[0] == copy,
                    "retired an assignment whose RHS source does not own the register declaration");
        }
        f.run("dead-code-elim");
        grhsim_test::Oracle oracle(graph);
        require(output(oracle.eval({}), "out") == 0xa5,
                "transferring register read ownership changed its output");
    }
}

void packedMuxElementAliases()
{
    Fixture f;
    auto& graph = f.graph;
    auto vectorType = logic(16);
    vectorType.shape = {2};
    auto packedType = logic(32);
    packedType.shape = {2, 2};
    const auto select = f.input("select", 1);
    const auto left = f.input("left", vectorType);
    const auto right = f.input("right", vectorType);
    const auto lane = f.compute(::wolvrix::lib::dialect::grh::op::mux, vectorType, {select, left, right});
    const auto laneNode = f.own("lane", lane);
    const auto upper = f.compute(::wolvrix::lib::dialect::grh::op::assign, logic(16), {lane});
    const auto packed = f.compute(::wolvrix::lib::dialect::grh::op::concat, logic(32), {upper, f.literal(16, "16'h995a")});
    const auto packedUpper = f.compute(::wolvrix::lib::dialect::grh::op::sliceStatic, logic(8), {packed});
    graph.setAttr(graph.valueDef(packedUpper), "sliceStart", int64_t{24});
    graph.setAttr(graph.valueDef(packedUpper), "sliceEnd", int64_t{31});
    const auto packedLower = f.compute(::wolvrix::lib::dialect::grh::op::sliceStatic, logic(24), {packed});
    graph.setAttr(graph.valueDef(packedLower), "sliceStart", int64_t{0});
    graph.setAttr(graph.valueDef(packedLower), "sliceEnd", int64_t{23});
    const auto rebuilt = f.compute(::wolvrix::lib::dialect::grh::op::concat, logic(32), {packedUpper, packedLower});
    const auto array = f.compute(::wolvrix::lib::dialect::grh::op::assign, packedType, {rebuilt});
    for (const bool hasBoundary : {true, false}) {
        const int64_t low = hasBoundary ? 24 : 16;
        const auto element = f.compute(::wolvrix::lib::dialect::grh::op::sliceStatic, logic(8), {array});
        const auto slice = graph.valueDef(element);
        graph.setAttr(slice, "sliceStart", low);
        graph.setAttr(slice, "sliceEnd", low + 7);
        const auto elementNode = graph.addSemanticNode({0, f.root,
            hasBoundary ? "proven" : "unproven", {slice}, {element}});
        if (hasBoundary) graph.addSemanticBoundaryUse({laneNode, elementNode, lane});
        const auto inverse = f.compute(::wolvrix::lib::dialect::grh::op::bitNot, logic(8), {element});
        const auto inverseNode = f.own(hasBoundary ? "out_hi" : "out_lo", inverse);
        graph.addSemanticBoundaryUse({elementNode, inverseNode, element, graph.valueDef(inverse), 0, "data"});
        graph.bindOutputPort(hasBoundary ? "hi" : "lo", inverse);
    }
    const auto* tree = graph.semanticTree();
    const auto proven = tree->findNode(f.root, "proven");
    const auto unproven = tree->findNode(f.root, "unproven");
    const auto inverse = tree->findNode(f.root, "out_hi");
    const auto slice = graph.semanticNodeOperations(proven).front();
    const auto checkOutputs = [&] {
        grhsim_test::Oracle oracle(graph);
        const auto first = oracle.eval({{"select", 1}, {"left", 0x8106}, {"right", 0xa549}});
        const auto second = oracle.eval({{"select", 0}, {"left", 0x8106}, {"right", 0xa549}});
        require(output(first, "hi") == 0x7e && output(first, "lo") == 0xf9 &&
                    output(second, "hi") == 0x5a && output(second, "lo") == 0xb6,
                "packed mux element alias changed its output");
    };
    checkOutputs();
    f.run("alias-analysis");
    require(!tree->contains(proven) && tree->contains(unproven) && tree->contains(laneNode) &&
                graph.opOperands(slice).front() == lane &&
                graph.semanticBoundaryUsesForNode(inverse) ==
                    std::vector<SemanticBoundaryUse>{{laneNode, inverse, lane, slice, 0, "data"}},
            "packed mux element alias did not preserve the indexed source and consumer");
    f.run("dead-code-elim");
    checkOutputs();
}

void wrappedRegisterArrayReadAliases()
{
    Fixture f;
    auto& graph = f.graph;
    auto arrayType = logic(16);
    arrayType.shape = {2};
    const auto storage = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl, graph.internSymbol("storage"));
    ::wolvrix::lib::dialect::grh::setStateLogicalType(graph, storage, arrayType);
    ::wolvrix::lib::dialect::grh::setStateInitSpec(graph, storage, {{::wolvrix::lib::dialect::grh::InitKind::Constant, "16'h1234"}});
    const auto storageNode = graph.addSemanticNode({0, f.root, "storage", {storage}, {}});
    const auto constant = f.literal(1, "1'b1");
    const auto dynamic = f.input("index", 1);
    const auto dynamicNode = f.own("index", dynamic);
    constexpr auto noOperand = std::numeric_limits<uint32_t>::max();

    struct ReadCase {
        ValueId read;
        OperationId readOp;
        ValueId alias;
        SemanticId name;
        OperationId consumer;
        SemanticId output;
    };
    const auto makeAlias = [&](const std::string& name, ValueId index) {
        const auto read = f.compute(::wolvrix::lib::dialect::grh::op::registerReadArrayPort, logic(8), {index});
        const auto readOp = graph.valueDef(read);
        graph.setAttr(readOp, "regSymbol", std::string("storage"));
        const auto alias = f.compute(::wolvrix::lib::dialect::grh::op::assign, logic(8), {read});
        const auto aliasNode = f.own(name.c_str(), alias);
        graph.setOpSemanticIds(readOp, std::span(&aliasNode, 1));
        graph.addSemanticBoundaryUse({storageNode, aliasNode, read, readOp, noOperand, "data"});
        if (index == dynamic)
            graph.addSemanticBoundaryUse({dynamicNode, aliasNode, dynamic, readOp, 0, "data"});
        const auto value = f.compute(::wolvrix::lib::dialect::grh::op::bitNot, logic(8), {alias});
        const auto outOp = graph.valueDef(value);
        const auto outName = name + "_out";
        const auto outNode = f.own(outName.c_str(), value);
        graph.addSemanticBoundaryUse({aliasNode, outNode, alias, outOp, 0, "data"});
        graph.bindOutputPort(outName, value);
        return ReadCase{read, readOp, alias, aliasNode, outOp, outNode};
    };
    const auto fixed = makeAlias("fixed", constant);
    const auto variable = makeAlias("variable", dynamic);
    f.run("grh.verify");
    f.run("alias-analysis");
    require(!graph.semanticTree()->contains(fixed.name) && graph.semanticTree()->contains(variable.name) &&
                graph.semanticTree()->contains(storageNode), "wrapped register read did not preserve the indexed alias distinction");
    require(graph.opOperands(fixed.readOp).front() == constant &&
                graph.semanticBoundaryUsesForNode(fixed.output) ==
                    std::vector<SemanticBoundaryUse>{{storageNode, fixed.output, fixed.read, fixed.readOp, noOperand, "data"}} &&
                graph.opOperands(variable.consumer).front() == variable.alias,
            "wrapped register read lost its index, source or consumer");
    f.run("dead-code-elim");
    f.run("grh.verify");
    grhsim_test::Oracle oracle(graph);
    const auto low = oracle.eval({{"index", 0}});
    const auto high = oracle.eval({{"index", 1}});
    require(output(low, "fixed_out") == 0xed && output(high, "fixed_out") == 0xed &&
                output(low, "variable_out") == 0xcb && output(high, "variable_out") == 0xed,
            "wrapped register read changed the selected register value");
}

void packedRegisterArrayElementAlias()
{
    Fixture f;
    auto& graph = f.graph;
    auto arrayType = logic(32);
    arrayType.shape = {2, 2};
    const auto storage = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl, graph.internSymbol("storage"));
    ::wolvrix::lib::dialect::grh::setStateLogicalType(graph, storage, arrayType);
    ::wolvrix::lib::dialect::grh::setStateInitSpec(graph, storage, {{::wolvrix::lib::dialect::grh::InitKind::Constant, "32'h12345678"}});
    const auto state = graph.addSemanticNode({0, f.root, "storage", {storage}, {}});
    const auto index = f.literal(1, "1'b1");
    auto subarrayType = logic(16);
    subarrayType.shape = {2};
    const auto read = f.compute(::wolvrix::lib::dialect::grh::op::registerReadArrayPort, subarrayType, {index});
    const auto readOp = graph.valueDef(read);
    graph.setAttr(readOp, "regSymbol", std::string("storage"));
    constexpr auto noOperand = std::numeric_limits<uint32_t>::max();

    const auto select = [&](const char* name, int64_t start) {
        const auto value = f.compute(::wolvrix::lib::dialect::grh::op::sliceStatic, logic(8), {read});
        const auto slice = graph.valueDef(value);
        graph.setAttr(slice, "sliceStart", start);
        graph.setAttr(slice, "sliceEnd", start + 7);
        const auto node = f.own(name, value);
        graph.addSemanticBoundaryUse({state, node, read, readOp, noOperand, "data"});
        return std::pair{value, node};
    };
    const auto [member, memberNode] = select("member", 8);
    const auto [crossing, crossingNode] = select("crossing", 4);
    const std::array<SemanticId, 2> readOwners{memberNode, crossingNode};
    graph.setOpSemanticIds(readOp, readOwners);
    const auto memberOut = f.compute(::wolvrix::lib::dialect::grh::op::bitNot, logic(8), {member});
    const auto memberOutOp = graph.valueDef(memberOut);
    const auto memberOutNode = f.own("member_out", memberOut);
    graph.addSemanticBoundaryUse({memberNode, memberOutNode, member, memberOutOp, 0, "data"});
    graph.bindOutputPort("member_out", memberOut);
    graph.bindOutputPort("crossing_out", f.compute(::wolvrix::lib::dialect::grh::op::bitNot, logic(8), {crossing}));

    f.run("grh.verify");
    f.run("alias-analysis");
    require(!graph.semanticTree()->contains(memberNode) && graph.semanticTree()->contains(crossingNode) &&
                graph.semanticTree()->contains(state), "only the aligned register array element should retire");
    require(graph.opOperands(memberOutOp).front() == member && graph.opOperands(readOp).front() == index &&
                graph.semanticBoundaryUsesForNode(memberOutNode) ==
                    std::vector<SemanticBoundaryUse>{{state, memberOutNode, read, readOp, noOperand, "data"}},
            "register array element alias lost its packed selection or state dependency");
    f.run("dead-code-elim");
    f.run("grh.verify");
    grhsim_test::Oracle oracle(graph);
    const auto actual = oracle.eval({});
    require(output(actual, "member_out") == 0xed && output(actual, "crossing_out") == 0xdc,
            "register array element alias changed the selected bits");
}

void combinationalArrayWithRegisterRead()
{
    Fixture f;
    auto& graph = f.graph;
    const auto clock = f.input("clock", 1);
    const auto data = f.input("data", 8);
    const auto enable = f.literal(1, "1'b1");
    const auto index = f.literal(1, "1'b0");

    const auto state = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl, graph.internSymbol("state"));
    ::wolvrix::lib::dialect::grh::setStateLogicalType(graph, state, logic(8));
    ::wolvrix::lib::dialect::grh::setStateInitSpec(graph, state, {{::wolvrix::lib::dialect::grh::InitKind::Constant, "8'h12"}});
    const auto read = f.compute(::wolvrix::lib::dialect::grh::op::registerReadPort, logic(8), {});
    const auto readOp = graph.valueDef(read);
    graph.setAttr(readOp, "regSymbol", std::string("state"));
    const auto writer = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerWritePort);
    for (const auto value : {enable, data, clock}) graph.addOperand(writer, value);
    graph.setAttr(writer, "regSymbol", std::string("state"));
    graph.setAttr(writer, "eventEdge", std::vector<std::string>{"posedge"});
    f.writerOrder.assign(graph, writer, "state");
    const auto stateNode = graph.addSemanticNode({0, f.root, "state", {state, writer, readOp}, {read}});

    const auto base = ::wolvrix::lib::dialect::grh::createArray(graph, std::array{read, f.literal(8, "8'h34")});
    const auto baseOp = graph.valueDef(base);
    const auto baseNode = graph.addSemanticNode({0, f.root, "base", {baseOp, readOp}, {base}});
    graph.addSemanticBoundaryUse({stateNode, baseNode, read, baseOp, 0, "data"});

    const auto copy = f.compute(::wolvrix::lib::dialect::grh::op::assign, graph.valueLogicalType(base), {base});
    const auto copyNode = f.own("copy", copy);
    graph.addSemanticBoundaryUse({baseNode, copyNode, base, graph.valueDef(copy), 0, "data"});
    const auto element = f.compute(::wolvrix::lib::dialect::grh::op::sliceArray, logic(8), {copy, index});
    const auto elementNode = f.own("element", element);
    const auto elementOp = graph.valueDef(element);
    graph.addSemanticBoundaryUse({copyNode, elementNode, copy, elementOp, 0, "data"});
    graph.bindOutputPort("element", element);

    const auto checkOutputs = [&] {
        grhsim_test::Oracle oracle(graph);
        const auto before = oracle.eval({{"clock", 0}, {"data", 0x3c}});
        const auto after = oracle.eval({{"clock", 1}, {"data", 0x3c}});
        require(output(before, "element") == 0x12 && output(after, "element") == 0x3c,
                "whole-array alias changed the observed register values");
    };
    f.run("grh.verify");
    checkOutputs();
    f.run("alias-analysis");
    require(!graph.semanticTree()->contains(copyNode) &&
                graph.semanticTree()->contains(baseNode) &&
                graph.semanticTree()->contains(stateNode),
            "whole-array copy of a combinational source was retained or retired its source");
    require(f.hasOp(readOp) && std::ranges::find(graph.opSemanticIds(readOp), baseNode) !=
                graph.opSemanticIds(readOp).end() && graph.opOperands(elementOp)[0] == base &&
                graph.semanticBoundaryUsesForNode(elementNode) ==
                    std::vector<SemanticBoundaryUse>{{baseNode, elementNode, base, elementOp, 0, "data"}},
            "whole-array alias lost the source read or consumer dependency");
    checkOutputs();
    f.run("dead-code-elim");
    checkOutputs();
}

void signedConsumerType()
{
    Fixture f;
    auto& graph = f.graph;
    auto arrayType = logic(16);
    arrayType.shape = {2};
    const auto data = f.input("data", arrayType);
    const auto dataNode = f.own("data", data);
    const auto index = f.literal(1, "1'b1");
    const auto element = f.compute(::wolvrix::lib::dialect::grh::op::sliceArray, logic(8, true), {data, index});
    const auto elementNode = f.own("element", element);
    graph.addSemanticBoundaryUse({dataNode, elementNode, data, graph.valueDef(element), 0, "data"});
    const auto shift = f.compute(::wolvrix::lib::dialect::grh::op::aShr, logic(8, true), {element, index});
    const auto shiftNode = f.own("shift", shift);
    const auto shiftOp = graph.valueDef(shift);
    graph.addSemanticBoundaryUse({elementNode, shiftNode, element, shiftOp, 0, "data"});
    graph.bindOutputPort("shift", shift);

    const auto scalar = f.input("scalar", 8);
    const auto scalarNode = f.own("scalar", scalar);
    const auto signView = f.compute(::wolvrix::lib::dialect::grh::op::assign, logic(8, true), {scalar});
    const auto signViewNode = f.own("sign_view", signView);
    graph.addSemanticBoundaryUse({scalarNode, signViewNode, scalar, graph.valueDef(signView), 0, "data"});
    const auto signViewOut = f.compute(::wolvrix::lib::dialect::grh::op::aShr, logic(8, true), {signView, index});
    graph.bindOutputPort("sign_view_out", signViewOut);
    const auto check = [&] {
        grhsim_test::Oracle oracle(graph);
        const auto negative = oracle.eval({{"data", 0x805a}, {"scalar", 0x80}});
        const auto positive = oracle.eval({{"data", 0x705a}, {"scalar", 0x70}});
        require(output(negative, "shift") == 0xc0 && output(negative, "sign_view_out") == 0xc0 &&
                    output(positive, "shift") == 0x38 && output(positive, "sign_view_out") == 0x38,
                "alias substitution changed the signed consumer result");
    };
    f.run("grh.verify");
    check();
    f.run("alias-analysis");
    require(!graph.semanticTree()->contains(elementNode) && graph.valueSigned(graph.opOperands(shiftOp)[0]),
            "indexed alias rejected a signed result or lost the consumer's signed interpretation");
    require(graph.semanticTree()->contains(signViewNode) &&
                graph.opOperands(graph.valueDef(signViewOut))[0] == signView,
            "sign-conversion root was treated as an indexed reference");
    const auto uses = graph.semanticBoundaryUsesForNode(shiftNode);
    require(uses.size() == 1 && uses.front().source == dataNode && uses.front().operandIndex == 0 &&
                graph.opOperands(uses.front().user)[0] == uses.front().value,
            "typed consumer view lost the original source or exact operand slot");
    f.run("grh.verify");
    check();
}

} // namespace

int main()
{
    try {
        aliasChain();
        multiResultSource();
        stateAndOrderedUpdates();
        sharedStateReadMembership();
        multipleNamedSources();
        solePredecessorWithDistinctRhsSource();
        namedReferenceAfterConstantFold();
        retainedAliasSourceReference();
        externalPortIdentity();
        operationOnlyAliasNode();
        decoderArrayAliases();
        sharedAliasChain();
        portOwnerWithAlias();
        indexedAliasChain();
        stateArraySource();
        directRegisterReadAliases();
        assignmentFromSharedRegisterRead();
        assignmentOwningRegisterRead();
        packedMuxElementAliases();
        wrappedRegisterArrayReadAliases();
        packedRegisterArrayElementAlias();
        combinationalArrayWithRegisterRead();
        signedConsumerType();
    } catch (const std::exception& error) {
        std::cerr << "[f34-alias-analysis] " << error.what() << '\n';
        return 1;
    }
    return 0;
}
