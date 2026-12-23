#include "../../lib/transform/constant_state.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "core/store.hpp"
#include "core/transform.hpp"
#include "transform/pass_factory.hpp"
#include "transform/constant_analysis.hpp"
#include "transform/dead_code_elim.hpp"
#include "transform/grhsim/used-bits.hpp"
#include "transform/verify.hpp"
#include "grhsim_oracle.hpp"

#include <array>
#include <iostream>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using namespace wolvrix::lib::core;
namespace transform = wolvrix::lib::transform;
using slang::SVInt;

void require(bool condition, const std::string& message)
{
    if (!condition) throw std::runtime_error(message);
}

struct Fixture {
    Design design;
    Graph& graph = design.createGraph("top");
    ::wolvrix::lib::dialect::grh::WriterOrder writerOrder;
    bool nodes;
    std::map<std::string, SemanticId> identities;

    explicit Fixture(bool annotated) : nodes(annotated) { design.markAsTop("top"); }

    LogicalType type(int32_t width, std::vector<int64_t> shape = {}) const
    {
        return {ValueType::Logic, width, false, LogicDomain::FourState, std::move(shape)};
    }

    void own(const std::string& name, ValueId value, bool state = false)
    {
        if (!nodes) return;
        auto& tree = graph.getOrCreateSemanticTree("constant-state", "test", "top");
        const auto operation = graph.valueDef(value);
        const auto id = graph.addSemanticNode({0, tree.root(), name,
            operation ? std::vector<OperationId>{operation} : std::vector<OperationId>{}, {value}});
        SemanticBinding binding;
        binding.semantic = id;
        binding.role = state ? SemanticBindingRole::RegisterCurrent : SemanticBindingRole::Value;
        binding.value = value;
        binding.operation = operation;
        binding.sourceWidth = graph.valueLogicalType(value).leafWidth();
        binding.shape.assign(graph.valueShape(value).begin(), graph.valueShape(value).end());
        graph.addSemanticBinding(binding);
        identities.emplace(name, id);
    }

    ValueId input(const std::string& name, int32_t width)
    {
        const auto value = graph.createValue(graph.internSymbol(name), type(width));
        graph.bindInputPort(name, value);
        own(name, value);
        return value;
    }

    ValueId operation(const std::string& name, OperationKind kind, const LogicalType& resultType,
                      std::span<const ValueId> args = {})
    {
        const auto op = graph.createOperation(kind);
        for (const auto arg : args) graph.addOperand(op, arg);
        const auto result = graph.createValue(graph.internSymbol(name), resultType);
        graph.addResult(op, result);
        return result;
    }

    ValueId constant(const std::string& name, int32_t width, const std::string& literal)
    {
        const auto value = operation(name, ::wolvrix::lib::dialect::grh::op::constant, type(width));
        graph.setAttr(graph.valueDef(value), "constValue", literal);
        return value;
    }

    OperationId state(const std::string& name, const LogicalType& stateType, const ::wolvrix::lib::dialect::grh::InitSpec& init,
                      bool latch = false, bool memory = false)
    {
        const auto declaration = graph.createOperation(latch ? ::wolvrix::lib::dialect::grh::op::latch : ::wolvrix::lib::dialect::grh::op::registerDecl,
            graph.internSymbol(name));
        ::wolvrix::lib::dialect::grh::setStateLogicalType(graph, declaration, stateType);
        ::wolvrix::lib::dialect::grh::setStateInitSpec(graph, declaration, init);
        if (memory) graph.setAttr(declaration, "firrtl.memory", std::string(name));
        return declaration;
    }

    ValueId read(const std::string& name, const std::string& symbol, std::span<const ValueId> indices = {})
    {
        const auto declaration = graph.findOperation(symbol);
        auto resultType = ::wolvrix::lib::dialect::grh::stateLogicalType(graph, declaration);
        for (std::size_t axis = 0; axis < indices.size(); ++axis) resultType.width /= resultType.shape[axis];
        resultType.shape.erase(resultType.shape.begin(), resultType.shape.begin() + indices.size());
        const bool latch = graph.opKind(declaration) == ::wolvrix::lib::dialect::grh::op::latch;
        const auto value = operation(name, latch ? ::wolvrix::lib::dialect::grh::op::latchReadPort :
            indices.empty() ? ::wolvrix::lib::dialect::grh::op::registerReadPort : ::wolvrix::lib::dialect::grh::op::registerReadArrayPort, resultType, indices);
        graph.setAttr(graph.valueDef(value), latch ? "latchSymbol" : "regSymbol", symbol);
        // Projected state bindings require the declaration's original shape;
        // ordinary value bindings cover projected reads independently here.
        own(name, value, indices.empty() && !latch);
        return value;
    }

    OperationId writer(const std::string& symbol, OperationKind kind, std::span<const ValueId> head,
                       std::span<const ValueId> events = {}, std::vector<std::string> edges = {})
    {
        const auto op = graph.createOperation(kind);
        for (const auto arg : head) graph.addOperand(op, arg);
        for (const auto event : events) graph.addOperand(op, event);
        graph.setAttr(op, kind == ::wolvrix::lib::dialect::grh::op::latchWritePort ? "latchSymbol" : "regSymbol", symbol);
        if (kind != ::wolvrix::lib::dialect::grh::op::latchWritePort) graph.setAttr(op, "eventEdge", std::move(edges));
        writerOrder.assign(graph, op, symbol);
        return op;
    }

    std::string snapshot() const
    {
        wolvrix::lib::core::StoreJson store;
        const auto json = store.storeToString(design);
        require(json.has_value(), "constant-state fixture store failed");
        return *json;
    }

    std::map<OperationId, SVInt, bool(*)(OperationId, OperationId)> facts(bool twoState = true) const
    {
        const auto before = snapshot();
        std::map<OperationId, SVInt, bool(*)(OperationId, OperationId)> result(
            [](auto left, auto right) { return left.index < right.index; });
        for (const auto& proof : transform::detail::findConstantStateReads(graph, twoState))
            result.emplace(proof.operation, proof.bits);
        require(snapshot() == before, "read-only state proof mutated its graph");
        return result;
    }

    void run(bool twoState = true)
    {
        transform::ConstantAnalysisOptions options;
        options.twoState = twoState;
        ::wolvrix::lib::core::PassManager manager;
        manager.options().keepDeclaredSymbols = false;
        manager.addPass(std::make_unique<transform::ConstantAnalysisPass>(options));
        manager.addPass(std::make_unique<transform::GrhVerifyPass>());
        ::wolvrix::lib::core::PassDiagnostics diagnostics;
        const auto result = manager.run(design, diagnostics);
        if (!result.success) for (const auto& message : diagnostics.messages()) std::cerr << message.message << '\n';
        require(result.success, "constant-state analysis/verify failed");
        require(graph.validateSemanticTree().empty() && graph.validateSemanticBindings().empty() &&
            graph.validateUseLists().empty(), "constant-state rewrite left invalid references");
        if (nodes) for (const auto& [name, id] : identities)
            require(graph.semanticTree()->contains(id) && graph.semanticNodeState(id).name == name,
                "constant-state rewrite changed semantic identity");
    }
};

void expect(const Fixture& fixture, ValueId read, uint64_t value, bool twoState = true)
{
    const auto facts = fixture.facts(twoState);
    const auto found = facts.find(fixture.graph.valueDef(read));
    require(found != facts.end() && !found->second.hasUnknown() &&
        found->second.as<uint64_t>() == value, "missing or incorrect initialized-state invariant");
}

void compareTrace(Fixture& fixture, const std::vector<std::map<std::string, uint64_t>>& trace,
                  const std::string& output, const std::vector<uint64_t>& expected)
{
    auto before = Design::fromJsonString(fixture.snapshot());
    grhsim_test::Oracle original(*before.findGraph("top"));
    const auto operations = fixture.graph.operations().size();
    fixture.run();
    require(fixture.graph.operations().size() == operations, "constant-state analysis performed implicit DCE");
    grhsim_test::Oracle folded(fixture.graph);
    for (std::size_t i = 0; i < trace.size(); ++i) {
        const auto reference = original.eval(trace[i]), candidate = folded.eval(trace[i]);
        require(reference == candidate, "constant-state rewrite changed event/state/effect observations");
        const auto bits = SVInt::fromString(reference.outputs.at(output));
        require(!bits.hasUnknown() && bits.as<uint64_t>() == expected[i],
            "independent event trace did not match expected values");
    }
}

void scalarHoldReset(bool nodes)
{
    Fixture fixture(nodes);
    auto& graph = fixture.graph;
    fixture.state("r", fixture.type(8), {{::wolvrix::lib::dialect::grh::InitKind::Constant, "8'd37"}});
    const auto clock = fixture.input("clock", 1), reset = fixture.input("reset", 1);
    const auto clock2 = fixture.input("clock2", 1), enable = fixture.input("enable", 1);
    const auto current = fixture.read("current", "r");
    const auto resetValue = fixture.constant("reset_value", 8, "8'd37");
    const auto next = fixture.operation("next", ::wolvrix::lib::dialect::grh::op::mux, fixture.type(8), std::array{reset, resetValue, current});
    fixture.writer("r", ::wolvrix::lib::dialect::grh::op::registerWritePort, std::array{enable, next}, std::array{clock}, {"posedge"});
    fixture.writer("r", ::wolvrix::lib::dialect::grh::op::registerWritePort, std::array{reset, resetValue},
        std::array{clock2, reset}, {"negedge", "posedge"});
    graph.bindOutputPort("result", current);
    expect(fixture, current, 37);
    expect(fixture, current, 37, false);
    compareTrace(fixture, {{{"clock", 0}, {"clock2", 0}, {"reset", 0}, {"enable", 0}},
        {{"clock", 1}, {"enable", 1}}, {{"clock", 0}, {"reset", 1}},
        {{"clock2", 1}, {"reset", 0}}, {{"clock2", 0}, {"clock", 1}}}, "result", {37, 37, 37, 37, 37});
}

void changingState(bool nodes, bool conflictingWriter)
{
    Fixture fixture(nodes);
    auto& graph = fixture.graph;
    fixture.state("r", fixture.type(8), {{::wolvrix::lib::dialect::grh::InitKind::Constant, "8'd3"}});
    const auto clock = fixture.input("clock", 1), one = fixture.constant("one", 1, "1'b1");
    const auto initial = fixture.constant("initial", 8, "8'd3"), other = fixture.constant("other", 8, "8'd4");
    const auto current = fixture.read("current", "r");
    if (conflictingWriter)
        fixture.writer("r", ::wolvrix::lib::dialect::grh::op::registerWritePort, std::array{one, initial}, std::array{clock}, {"posedge"});
    fixture.writer("r", ::wolvrix::lib::dialect::grh::op::registerWritePort, std::array{one, other}, std::array{clock}, {"posedge"});
    graph.bindOutputPort("result", current);
    require(fixture.facts().empty(), "constant writes proved an unequal initial value invariant");
    compareTrace(fixture, {{{"clock", 0}}, {{"clock", 1}}, {{"clock", 0}}, {{"clock", 1}}},
        "result", {3, 4, 4, 4});
    require(graph.opKind(graph.valueDef(current)) == ::wolvrix::lib::dialect::grh::op::registerReadPort,
        "changing register read was replaced");
}

void largeMemory()
{
    Fixture fixture(false);
    const LogicalType type{ValueType::Logic, int64_t{1} << 34, false, LogicDomain::FourState, {268435456}};
    fixture.state("mem", type, {{::wolvrix::lib::dialect::grh::InitKind::Fill, "64'b0"}}, false, true);
    const auto address = fixture.input("addr", 28);
    const auto data = fixture.read("data", "mem", std::array{address});
    fixture.graph.bindOutputPort("out", data);
    require(fixture.facts().empty(), "oversized memory truncated during constant-state analysis");
}

void memoryUniform(bool nodes, bool masked)
{
    Fixture fixture(nodes);
    auto& graph = fixture.graph;
    fixture.state("mem", fixture.type(32, {2, 2}), {{::wolvrix::lib::dialect::grh::InitKind::Fill, "8'd9"}}, false, true);
    const auto clock = fixture.input("clock", 1), enable = fixture.input("enable", 1);
    const auto row = fixture.input("row", 1), column = fixture.input("column", 1);
    const auto current = fixture.read("current", "mem", std::array{row, column});
    const auto data = fixture.constant("data", 8, masked ? "8'hf9" : "8'd9");
    const auto mask = fixture.constant("mask", 8, "8'h0f");
    if (masked)
        fixture.writer("mem", ::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort,
            std::array{enable, row, column, data, mask}, std::array{clock}, {"posedge"});
    else fixture.writer("mem", ::wolvrix::lib::dialect::grh::op::registerWriteArrayPort,
        std::array{enable, row, column, data}, std::array{clock}, {"posedge"});
    graph.bindOutputPort("result", current);
    expect(fixture, current, 9);
    compareTrace(fixture, {{{"clock", 0}, {"enable", 0}, {"row", 0}, {"column", 0}},
        {{"clock", 1}, {"enable", 1}, {"row", 1}, {"column", 0}},
        {{"clock", 0}, {"row", 0}, {"column", 1}}, {{"clock", 1}, {"row", 1}, {"column", 1}}},
        "result", {9, 9, 9, 9});
}

void memoryReadAlias()
{
    Fixture fixture(true);
    auto& graph = fixture.graph;
    fixture.state("ram", fixture.type(4, {2}), {{::wolvrix::lib::dialect::grh::InitKind::Fill, "2'd0"}}, false, true);
    const auto clock = fixture.input("clock", 1), enable = fixture.input("enable", 1);
    const auto index = fixture.input("index", 1), data = fixture.constant("data", 2, "2'd0");
    fixture.writer("ram", ::wolvrix::lib::dialect::grh::op::registerWriteArrayPort,
        std::array{enable, index, data}, std::array{clock}, {"posedge"});
    const auto memoryRead = fixture.read("memory_read", "ram", std::array{index});
    const auto read = fixture.operation("read", ::wolvrix::lib::dialect::grh::op::assign, fixture.type(2), std::array{memoryRead});
    fixture.own("read", read);
    const auto alias = fixture.operation("alias", ::wolvrix::lib::dialect::grh::op::assign, fixture.type(2), std::array{read});
    fixture.own("alias", alias);
    const auto output = fixture.operation("output", ::wolvrix::lib::dialect::grh::op::assign, fixture.type(2), std::array{alias});
    graph.bindOutputPort("out", output);
    const auto readNode = fixture.identities.at("read"), aliasNode = fixture.identities.at("alias");
    const auto aliasOp = graph.valueDef(alias);
    const SemanticBoundaryUse source{readNode, aliasNode, read, aliasOp, 0, "data"};
    graph.replaceSemanticBoundaryUsesForNode(aliasNode, std::span(&source, 1));

    fixture.run();
    require(graph.opKind(graph.valueDef(memoryRead)) == ::wolvrix::lib::dialect::grh::op::constant &&
            graph.opKind(graph.valueDef(read)) == ::wolvrix::lib::dialect::grh::op::constant,
        "constant-analysis did not fold an invariant memory read");
    require(graph.opKind(aliasOp) == ::wolvrix::lib::dialect::grh::op::assign &&
            graph.semanticBoundaryUsesForOperation(aliasOp) == std::vector{source},
        "constant-analysis erased the named memory read assignment");

    ::wolvrix::lib::core::PassManager manager;
    manager.options().keepDeclaredSymbols = false;
    std::string error;
    auto aliasPass = transform::makePass("alias-analysis", {}, error);
    require(bool(aliasPass), error);
    manager.addPass(std::move(aliasPass));
    manager.addPass(std::make_unique<transform::GrhVerifyPass>());
    ::wolvrix::lib::core::PassDiagnostics diagnostics;
    require(manager.run(fixture.design, diagnostics).success, "memory read AliasAnalysis/verify failed");
    require(!graph.semanticTree()->contains(aliasNode) && graph.semanticTree()->contains(readNode),
        "AliasAnalysis did not replace the named memory read assignment with the read");
}

void narrowedFeedbackTail()
{
    for (const bool changing : {false, true}) {
        Fixture fixture(true);
        auto& graph = fixture.graph;
        fixture.state("counter", fixture.type(8), {{::wolvrix::lib::dialect::grh::InitKind::Constant, "8'd0"}});
        const auto clock = fixture.input("clock", 1);
        const auto clean = fixture.input("clean", 1);
        const auto enabled = fixture.constant("enabled", 1, "1'b1");
        const auto zero = fixture.constant("zero", 8, "8'd0");
        const auto increment = fixture.constant("increment", 8, changing ? "8'd1" : "8'd0");
        const auto current = fixture.read("current", "counter");
        const auto sum = fixture.operation("sum", ::wolvrix::lib::dialect::grh::op::add, fixture.type(9),
            std::array{current, increment});
        fixture.own("sum", sum);
        const auto low = fixture.operation("low", ::wolvrix::lib::dialect::grh::op::sliceStatic, fixture.type(8), std::array{sum});
        const auto lowOp = graph.valueDef(low);
        graph.setAttr(lowOp, "sliceStart", int64_t{0});
        graph.setAttr(lowOp, "sliceEnd", int64_t{7});
        const auto tail = fixture.operation("tail", ::wolvrix::lib::dialect::grh::op::assign, fixture.type(8), std::array{low});
        fixture.own("tail", tail);
        const auto sumNode = fixture.identities.at("sum");
        const auto tailNode = fixture.identities.at("tail");
        graph.addSemanticBoundaryUse({sumNode, tailNode, sum, {}, UINT32_MAX, "data"});
        const auto next = fixture.operation("next", ::wolvrix::lib::dialect::grh::op::mux, fixture.type(8),
            std::array{clean, zero, tail});
        fixture.writer("counter", ::wolvrix::lib::dialect::grh::op::registerWritePort,
            std::array{enabled, next}, std::array{clock}, {"posedge"});
        const auto observed = fixture.operation("observed", ::wolvrix::lib::dialect::grh::op::assign, fixture.type(8),
            std::array{tail});
        graph.bindOutputPort("observed", observed);
        const auto log = graph.createOperation(::wolvrix::lib::dialect::grh::op::systemTask, graph.internSymbol("log"));
        for (const auto operand : {enabled, tail, clock}) graph.addOperand(log, operand);
        graph.setAttr(log, "name", std::string("display"));
        graph.setAttr(log, "eventEdge", std::vector<std::string>{"posedge"});
        graph.setAttr(log, "procKind", std::string("always"));
        graph.setAttr(log, "hasTiming", true);
        auto originalDesign = Design::fromJsonString(fixture.snapshot());

        transform::grhsim::UsedBitsOptions options;
        options.twoState = true;
        ::wolvrix::lib::core::PassManager widthManager;
        widthManager.options().keepDeclaredSymbols = false;
        widthManager.addPass(std::make_unique<transform::grhsim::UsedBitsPass>(options));
        ::wolvrix::lib::core::PassDiagnostics diagnostics;
        require(widthManager.run(fixture.design, diagnostics).success, "feedback UsedBits failed");
        require(graph.valueWidth(sum) == 8 && graph.opKind(lowOp) == ::wolvrix::lib::dialect::grh::op::assign,
            "UsedBits retained a full-width feedback slice");

        fixture.run();
        require((graph.opKind(graph.valueDef(sum)) == ::wolvrix::lib::dialect::grh::op::constant) == !changing &&
                (graph.opKind(graph.valueDef(observed)) == ::wolvrix::lib::dialect::grh::op::constant) == !changing,
            "constant analysis changed the counter proof");
        require(graph.opKind(graph.valueDef(tail)) == ::wolvrix::lib::dialect::grh::op::assign &&
                graph.opKind(lowOp) == ::wolvrix::lib::dialect::grh::op::assign,
            "constant analysis erased feedback tail forwarding");

        ::wolvrix::lib::core::PassManager finalManager;
        finalManager.options().keepDeclaredSymbols = false;
        finalManager.addPass(std::make_unique<transform::DeadCodeElimPass>());
        std::string error;
        auto aliasPass = transform::makePass("alias-analysis", {}, error);
        require(bool(aliasPass), error);
        finalManager.addPass(std::move(aliasPass));
        finalManager.addPass(std::make_unique<transform::GrhVerifyPass>());
        require(finalManager.run(fixture.design, diagnostics).success, "feedback DCE/AliasAnalysis failed");
        require(!graph.semanticTree()->contains(tailNode) && graph.semanticTree()->contains(sumNode) &&
                graph.opOperands(log)[1] == sum,
            "AliasAnalysis failed to retire the feedback tail to the typed sum");

        grhsim_test::Oracle original(*originalDesign.findGraph("top")), candidate(graph);
        const std::array<uint64_t, 7> expected{1, 2, 2, 3, 3, 1, 1};
        for (std::size_t step = 0; step < expected.size(); ++step) {
            const std::map<std::string, uint64_t> inputs{{"clock", step % 2}, {"clean", step == 5}};
            const auto reference = original.eval(inputs), optimized = candidate.eval(inputs);
            const auto value = SVInt::fromString(optimized.outputs.at("observed"));
            require(reference == optimized && !value.hasUnknown() &&
                    value.as<uint64_t>() == (changing ? expected[step] : 0),
                "feedback tail rewrite changed the counter output or log");
        }
    }
}

void memorySuffixInit(bool nodes)
{
    Fixture fixture(nodes);
    auto& graph = fixture.graph;
    ::wolvrix::lib::dialect::grh::InitStep fill{::wolvrix::lib::dialect::grh::InitKind::Fill, "8'd7"};
    fill.start = 2; fill.count = 2;
    fixture.state("mem", fixture.type(32, {2, 2}), {{::wolvrix::lib::dialect::grh::InitKind::Constant, "32'h09090505"}, fill}, false, true);
    const auto clock = fixture.input("clock", 1), one = fixture.constant("one", 1, "1'b1");
    const auto row0 = fixture.constant("row0", 1, "1'b0"), row1 = fixture.constant("row1", 1, "1'b1");
    const auto suffix = fixture.constant("suffix", 16, "16'h0505");
    fixture.writer("mem", ::wolvrix::lib::dialect::grh::op::registerWriteArrayPort,
        std::array{one, row0, suffix}, std::array{clock}, {"posedge"});
    const auto current = fixture.read("current", "mem", std::array{row1, row0});
    const auto packed = fixture.read("packed", "mem");
    graph.bindOutputPort("result", current);
    expect(fixture, current, 7);
    expect(fixture, packed, 0x07070505);
    compareTrace(fixture, {{{"clock", 0}}, {{"clock", 1}}, {{"clock", 0}}}, "result", {7, 7, 7});
}

void memoryFillAndMask(bool nodes, bool dynamicMask)
{
    Fixture fixture(nodes);
    auto& graph = fixture.graph;
    fixture.state("mem", fixture.type(16, {2}), {{::wolvrix::lib::dialect::grh::InitKind::Fill, "8'h5a"}}, false, true);
    const auto clock = fixture.input("clock", 1), one = fixture.constant("one", 1, "1'b1");
    const auto data = fixture.constant("data", dynamicMask ? 16 : 8, dynamicMask ? "16'h5a5a" : "8'h5a");
    if (dynamicMask) {
        const auto mask = fixture.input("mask", 16);
        fixture.writer("mem", ::wolvrix::lib::dialect::grh::op::registerWriteMaskPort,
            std::array{one, data, mask}, std::array{clock}, {"posedge"});
    } else fixture.writer("mem", ::wolvrix::lib::dialect::grh::op::registerFillPort,
        std::array{one, data}, std::array{clock}, {"posedge"});
    const auto index = fixture.input("index", 1), current = fixture.read("current", "mem", std::array{index});
    graph.bindOutputPort("result", current);
    expect(fixture, current, 0x5a);
    compareTrace(fixture, {{{"clock", 0}, {"index", 0}, {"mask", 0}},
        {{"clock", 1}, {"index", 1}, {"mask", 0xffff}}, {{"clock", 0}, {"mask", 0x1234}},
        {{"clock", 1}, {"index", 0}}}, "result", {0x5a, 0x5a, 0x5a, 0x5a});
}

void dynamicReadBounds(bool nodes)
{
    Fixture fixture(nodes);
    fixture.state("nonzero", fixture.type(16, {2}), {{::wolvrix::lib::dialect::grh::InitKind::Fill, "8'd9"}}, false, true);
    fixture.state("zero", fixture.type(16, {2}), {{::wolvrix::lib::dialect::grh::InitKind::Fill, "8'd0"}}, false, true);
    const auto index = fixture.input("index", 8);
    const auto nonzero = fixture.read("nonzero_read", "nonzero", std::array{index});
    const auto zero = fixture.read("zero_read", "zero", std::array{index});
    const auto facts = fixture.facts();
    require(!facts.contains(fixture.graph.valueDef(nonzero)), "dynamic out-of-range read folded to nonzero");
    expect(fixture, zero, 0);
    fixture.graph.bindOutputPort("result", nonzero);
    compareTrace(fixture, {{{"index", 0}}, {{"index", 1}}, {{"index", 2}}, {{"index", 255}}},
        "result", {9, 9, 0, 0});
}

void partialStateThroughMux(bool nodes)
{
    Fixture fixture(nodes);
    auto& graph = fixture.graph;
    const auto clock = fixture.input("clock", 1), select = fixture.input("select", 1);
    const auto index = fixture.input("index", 1), enable = fixture.input("enable", 1);
    const auto on = fixture.constant("on", 1, "1'b1");
    const auto channel = fixture.constant("channel", 3, "3'b100");
    fixture.state("queue", fixture.type(6, {2}), {{::wolvrix::lib::dialect::grh::InitKind::Fill, "3'b000"}}, false, true);
    fixture.state("request", fixture.type(3), {{::wolvrix::lib::dialect::grh::InitKind::Constant, "3'b000"}});
    fixture.writer("queue", ::wolvrix::lib::dialect::grh::op::registerWriteArrayPort, std::array{enable, index, channel},
        std::array{clock}, {"posedge"});
    const auto queued = fixture.read("queued", "queue", std::array{index});
    const auto selected = fixture.operation("selected", ::wolvrix::lib::dialect::grh::op::mux, fixture.type(3),
        std::array{select, channel, queued});
    fixture.writer("request", ::wolvrix::lib::dialect::grh::op::registerWritePort, std::array{on, selected},
        std::array{clock}, {"posedge"});
    const auto current = fixture.read("current", "request");
    const auto slice = [&](const std::string& name, int64_t low, int64_t high) {
        const auto value = fixture.operation(name, ::wolvrix::lib::dialect::grh::op::sliceStatic, fixture.type(high - low + 1),
            std::array{current});
        graph.setAttr(graph.valueDef(value), "sliceStart", low);
        graph.setAttr(graph.valueDef(value), "sliceEnd", high);
        graph.bindOutputPort(name, value);
        return value;
    };
    const auto lower = slice("lower", 0, 1), upper = slice("upper", 2, 2);
    fixture.run();
    const auto lowDefinition = graph.valueDef(lower);
    const auto literal = graph.opAttrRange(lowDefinition).find("constValue");
    require(graph.opKind(lowDefinition) == ::wolvrix::lib::dialect::grh::op::constant && literal &&
            exactlyEqual(SVInt::fromString(*literal->value().get<std::string>()), SVInt(2, 0, false)),
        "constant low bits did not cross a varying queue and request register");
    require(graph.opKind(graph.valueDef(upper)) == ::wolvrix::lib::dialect::grh::op::sliceStatic &&
            graph.opKind(graph.valueDef(current)) == ::wolvrix::lib::dialect::grh::op::registerReadPort,
        "initially zero but changeable high bit was folded");
}

void uncertainInitialization(bool nodes)
{
    for (const auto mode : {0, 1, 2, 3}) {
        Fixture fixture(nodes);
        ::wolvrix::lib::dialect::grh::InitSpec init;
        if (mode == 0) init = {{::wolvrix::lib::dialect::grh::InitKind::Random}};
        if (mode == 1) {
            ::wolvrix::lib::dialect::grh::InitStep step{::wolvrix::lib::dialect::grh::InitKind::Readmem}; step.file = "external-not-read.mem"; step.format = "hex";
            init = {step};
        }
        if (mode == 2) { ::wolvrix::lib::dialect::grh::InitStep step{::wolvrix::lib::dialect::grh::InitKind::Fill}; step.random = true; init = {step}; }
        if (mode == 3) {
            ::wolvrix::lib::dialect::grh::InitStep step{::wolvrix::lib::dialect::grh::InitKind::Fill, "8'd0"}; step.start = 1; step.count = 1; init = {step};
        }
        fixture.state("r", fixture.type(16, {2}), init);
        fixture.read("current", "r");
        require(fixture.facts().empty(), "unsupported or uncovered initializer proved constant");
    }
    Fixture fixture(nodes);
    fixture.state("r", fixture.type(8), {{::wolvrix::lib::dialect::grh::InitKind::Constant, "8'b1xz001z1"}});
    const auto current = fixture.read("current", "r");
    require(fixture.facts(false).empty(), "four-state unknown initialization became a known invariant");
    expect(fixture, current, 0x85);
    fixture.graph.bindOutputPort("result", current);
    compareTrace(fixture, {{}}, "result", {0x85});
}

void latchAndDisabledWriter(bool nodes, bool latch)
{
    Fixture fixture(nodes);
    fixture.state("r", fixture.type(8), {{::wolvrix::lib::dialect::grh::InitKind::Constant, "8'd11"}}, latch);
    const auto enable = fixture.input("enable", 1), data = fixture.input("data", 8);
    const auto clock = fixture.input("clock", 1), zero = fixture.constant("zero", 8, "8'b0");
    const auto current = fixture.read("current", "r");
    if (latch) fixture.writer("r", ::wolvrix::lib::dialect::grh::op::latchWritePort, std::array{enable, current, data});
    else fixture.writer("r", ::wolvrix::lib::dialect::grh::op::registerWriteMaskPort,
        std::array{enable, data, zero}, std::array{clock}, {"posedge"});
    fixture.graph.bindOutputPort("result", current);
    expect(fixture, current, 11);
    compareTrace(fixture, {{{"clock", 0}, {"enable", 0}, {"data", 0}},
        {{"clock", 1}, {"enable", 1}, {"data", 255}}, {{"clock", 0}, {"data", 123}}},
        "result", {11, 11, 11});
}

void dependentCandidates(bool nodes, bool changing)
{
    Fixture fixture(nodes);
    fixture.state("a", fixture.type(8), {{::wolvrix::lib::dialect::grh::InitKind::Constant, "8'd3"}});
    fixture.state("b", fixture.type(8), {{::wolvrix::lib::dialect::grh::InitKind::Constant, "8'd3"}});
    const auto a = fixture.read("a_current", "a"), b = fixture.read("b_current", "b");
    const auto clock = fixture.input("clock", 1), one = fixture.constant("one", 1, "1'b1");
    const auto next = changing ? fixture.input("data", 8) : a;
    fixture.writer("a", ::wolvrix::lib::dialect::grh::op::registerWritePort, std::array{one, b}, std::array{clock}, {"posedge"});
    fixture.writer("b", ::wolvrix::lib::dialect::grh::op::registerWritePort, std::array{one, next}, std::array{clock}, {"posedge"});
    fixture.graph.bindOutputPort("result", a);
    if (changing) require(fixture.facts().empty(), "failed induction candidate leaked into dependent state proof");
    else { expect(fixture, a, 3); expect(fixture, b, 3); }
    compareTrace(fixture, {{{"clock", 0}, {"data", 4}}, {{"clock", 1}}, {{"clock", 0}}, {{"clock", 1}}},
        "result", changing ? std::vector<uint64_t>{3, 3, 3, 4} : std::vector<uint64_t>{3, 3, 3, 3});
}

void stateAfterCombinationalPropagation(bool nodes)
{
    Fixture fixture(nodes);
    fixture.state("a", fixture.type(8), {{::wolvrix::lib::dialect::grh::InitKind::Constant, "8'd0"}});
    fixture.state("b", fixture.type(8), {{::wolvrix::lib::dialect::grh::InitKind::Constant, "8'd0"}});
    const auto clock = fixture.input("clock", 1), data = fixture.input("data", 8);
    const auto one = fixture.constant("one", 1, "1'b1");
    const auto a = fixture.read("a_current", "a"), b = fixture.read("b_current", "b");
    const auto masked = fixture.operation("masked", ::wolvrix::lib::dialect::grh::op::bitAnd, fixture.type(8), std::array{a, data});
    fixture.own("masked", masked);
    fixture.writer("a", ::wolvrix::lib::dialect::grh::op::registerWritePort, std::array{one, a}, std::array{clock}, {"posedge"});
    fixture.writer("b", ::wolvrix::lib::dialect::grh::op::registerWritePort, std::array{one, masked}, std::array{clock}, {"posedge"});
    const auto output = fixture.operation("result", ::wolvrix::lib::dialect::grh::op::bitNot, fixture.type(8), std::array{b});
    fixture.own("result", output);
    fixture.graph.bindOutputPort("result", output);

    const auto initial = fixture.facts();
    require(initial.contains(fixture.graph.valueDef(a)) && !initial.contains(fixture.graph.valueDef(b)),
        "fixture did not require combinational propagation between state rounds");
    compareTrace(fixture, {{{"clock", 0}, {"data", 5}}, {{"clock", 1}}, {{"clock", 0}, {"data", 147}},
        {{"clock", 1}}}, "result", {255, 255, 255, 255});
    for (const auto value : {a, masked, b, output})
        require(fixture.graph.opKind(fixture.graph.valueDef(value)) == ::wolvrix::lib::dialect::grh::op::constant,
            "constant analysis stopped before reaching the state and combinational fixed point");
}

void stateBoundaryNegatives(bool nodes)
{
    for (const bool memory : {false, true}) {
        Fixture fixture(nodes);
        fixture.state("r", fixture.type(memory ? 16 : 8, memory ? std::vector<int64_t>{2} : std::vector<int64_t>{}),
            {{memory ? ::wolvrix::lib::dialect::grh::InitKind::Fill : ::wolvrix::lib::dialect::grh::InitKind::Constant, "8'd3"}}, false, memory);
        const auto clock = fixture.input("clock", 1), one = fixture.constant("one", 1, "1'b1");
        const auto data = fixture.input("data", 8), index = fixture.input("index", 1);
        const auto current = fixture.read("current", "r", memory ? std::span<const ValueId>(std::array{index}) : std::span<const ValueId>{});
        if (memory) fixture.writer("r", ::wolvrix::lib::dialect::grh::op::registerWriteArrayPort,
            std::array{one, index, data}, std::array{clock}, {"posedge"});
        else fixture.writer("r", ::wolvrix::lib::dialect::grh::op::registerWritePort,
            std::array{one, data}, std::array{clock}, {"posedge"});
        fixture.graph.bindOutputPort("result", current);
        require(fixture.facts().empty(), "dynamic state payload became an invariant");
        compareTrace(fixture, {{{"clock", 0}, {"data", 6}, {"index", 0}}, {{"clock", 1}},
            {{"clock", 0}, {"index", 1}}, {{"clock", 1}, {"data", 7}}},
            "result", memory ? std::vector<uint64_t>{3, 6, 3, 7} : std::vector<uint64_t>{3, 6, 6, 7});
    }
}

void readLatency(bool nodes)
{
    Fixture fixture(nodes);
    fixture.state("mem", fixture.type(16, {2}), {{::wolvrix::lib::dialect::grh::InitKind::Fill, "8'd9"}}, false, true);
    fixture.state("read_pipe", fixture.type(8), {{::wolvrix::lib::dialect::grh::InitKind::Constant, "8'd0"}});
    const auto clock = fixture.input("clock", 1), enable = fixture.input("enable", 1);
    const auto index = fixture.input("index", 1), memory = fixture.read("memory_read", "mem", std::array{index});
    const auto current = fixture.read("pipe_read", "read_pipe");
    fixture.writer("read_pipe", ::wolvrix::lib::dialect::grh::op::registerWritePort,
        std::array{enable, memory}, std::array{clock}, {"posedge"});
    fixture.graph.bindOutputPort("result", current);
    expect(fixture, memory, 9);
    require(!fixture.facts().contains(fixture.graph.valueDef(current)),
        "constant memory payload erased initialized read latency/enable state");
    compareTrace(fixture, {{{"clock", 0}, {"enable", 0}, {"index", 0}},
        {{"clock", 1}}, {{"clock", 0}, {"enable", 1}, {"index", 1}}, {{"clock", 1}},
        {{"clock", 0}, {"enable", 0}}}, "result", {0, 0, 0, 9, 9});
}

void sampledEffect(bool nodes)
{
    Fixture fixture(nodes);
    fixture.state("fixed", fixture.type(8), {{::wolvrix::lib::dialect::grh::InitKind::Constant, "8'd7"}});
    fixture.state("sampled", fixture.type(8), {{::wolvrix::lib::dialect::grh::InitKind::Constant, "8'd0"}});
    const auto clock = fixture.input("clock", 1), one = fixture.constant("one", 1, "1'b1");
    const auto zero = fixture.constant("zero", 1, "1'b0");
    const auto time = fixture.operation("sampled_time", ::wolvrix::lib::dialect::grh::op::systemFunction, fixture.type(8));
    fixture.graph.setAttr(fixture.graph.valueDef(time), "name", std::string("time"));
    fixture.graph.setAttr(fixture.graph.valueDef(time), "hasSideEffects", true);
    const auto fixed = fixture.read("fixed_read", "fixed"), sampled = fixture.read("sampled_read", "sampled");
    fixture.writer("fixed", ::wolvrix::lib::dialect::grh::op::registerWritePort, std::array{zero, time}, std::array{clock}, {"posedge"});
    fixture.writer("sampled", ::wolvrix::lib::dialect::grh::op::registerWritePort, std::array{one, time}, std::array{clock}, {"posedge"});
    fixture.graph.bindOutputPort("fixed", fixed);
    fixture.graph.bindOutputPort("result", sampled);
    expect(fixture, fixed, 7);
    require(!fixture.facts().contains(fixture.graph.valueDef(sampled)), "sampled system function became constant state");
    compareTrace(fixture, {{{"clock", 0}}, {{"clock", 1}}, {{"clock", 0}}, {{"clock", 1}}},
        "result", {0, 2, 2, 4});
    require(fixture.graph.opKind(fixture.graph.valueDef(time)) == ::wolvrix::lib::dialect::grh::op::systemFunction,
        "constant state discovery erased sampled external effect");
}

void wideState(bool nodes)
{
    Fixture fixture(nodes);
    fixture.state("r", fixture.type(130), {{::wolvrix::lib::dialect::grh::InitKind::Constant, "130'h200000000000000010000000000000003"}});
    const auto current = fixture.read("current", "r");
    const auto clock = fixture.input("clock", 1), one = fixture.constant("one", 1, "1'b1");
    const auto mask = fixture.input("mask", 130);
    fixture.writer("r", ::wolvrix::lib::dialect::grh::op::registerWriteMaskPort,
        std::array{one, current, mask}, std::array{clock}, {"posedge"});
    const auto facts = fixture.facts();
    const auto found = facts.find(fixture.graph.valueDef(current));
    require(found != facts.end() && found->second.getBitWidth() == 130 &&
        exactlyEqual(found->second, SVInt::fromString("130'h200000000000000010000000000000003")),
        "wide initialized state lost high bits");
    fixture.graph.bindOutputPort("result", current);
    auto before = Design::fromJsonString(fixture.snapshot());
    grhsim_test::Oracle reference(*before.findGraph("top"));
    fixture.run();
    grhsim_test::Oracle candidate(fixture.graph);
    for (const auto edge : {0, 1, 0, 1}) {
        const auto expected = reference.eval({{"clock", edge}, {"mask", 0xffff}});
        require(expected == candidate.eval({{"clock", edge}, {"mask", 0xffff}}), "wide masked hold changed state");
        require(exactlyEqual(SVInt::fromString(expected.outputs.at("result")),
            SVInt::fromString("130'h200000000000000010000000000000003")), "wide state oracle high bits changed");
    }
}

void muxArmExtension(bool nodes)
{
    for (const bool binary : {false, true}) for (const unsigned mode : {0u, 1u, 2u, 3u}) {
        Fixture fixture(nodes);
        auto sourceType = fixture.type(8);
        sourceType.isSigned = true;
        auto destinationType = fixture.type(16);
        destinationType.isSigned = mode == 0 || mode == 1;
        fixture.state("source", sourceType, {{::wolvrix::lib::dialect::grh::InitKind::Constant, "8'shff"}});
        const auto initial = mode == 1 ? "16'h00ff" : "16'hffff";
        fixture.state("destination", destinationType, {{::wolvrix::lib::dialect::grh::InitKind::Constant, initial}});
        const auto source = fixture.read("source_current", "source");
        const auto current = fixture.read("destination_current", "destination");
        const auto clock = fixture.input("clock", 1), on = fixture.constant("on", 1, "1'b1");
        auto otherType = fixture.type(mode == 2 ? 8 : 16);
        otherType.isSigned = mode >= 2;
        const auto other = fixture.graph.createValue(fixture.graph.internSymbol("other"), otherType);
        fixture.graph.bindInputPort("other", other);
        const auto payload = fixture.operation("payload", ::wolvrix::lib::dialect::grh::op::mux, destinationType,
            std::array{on, source, other});
        fixture.writer("destination", ::wolvrix::lib::dialect::grh::op::registerWritePort,
            std::array{on, payload}, std::array{clock}, {"posedge"});
        fixture.graph.bindOutputPort("result", current);
        const auto facts = fixture.facts(binary);
        const bool invariant = mode == 1 || mode == 3;
        require(facts.contains(fixture.graph.valueDef(current)) == invariant,
            "state Mux proof used result sign before common-arm extension");
        fixture.run(binary);
        grhsim_test::Oracle candidate(fixture.graph, {}, nullptr, !binary);
        const auto expected = mode == 3 ? "16'hffff" : "16'h00ff";
        const auto unsignedBits = [](SVInt bits) { bits.setSigned(false); return bits; };
        // The legacy test oracle omits common-width Mux arm sizing. After this
        // pass folds the initialized source, the payload is an exact sized
        // literal and this explicit event expectation is independent of it.
        const auto initialObservation = candidate.eval({{"clock", 0}, {"other", 0}});
        require(exactlyEqual(unsignedBits(SVInt::fromString(initialObservation.outputs.at("result"))),
            SVInt::fromString(initial)), "state Mux initial observation differs from explicit expected bits");
        const auto observation = candidate.eval({{"clock", 1}});
        require(exactlyEqual(unsignedBits(SVInt::fromString(observation.outputs.at("result"))),
            SVInt::fromString(expected)), "state Mux event result differs from explicit expected bits");
    }
}

void memoryMultipleWriters(bool nodes)
{
    for (const bool sameAddress : {false, true}) for (const bool overlap : {false, true})
        for (const bool changing : {false, true}) {
            Fixture fixture(nodes);
            fixture.state("mem", fixture.type(16, {2}), {{::wolvrix::lib::dialect::grh::InitKind::Fill, "8'ha5"}}, false, true);
            const auto clock0 = fixture.input("clock0", 1), clock1 = fixture.input("clock1", 1);
            const auto enable0 = fixture.input("enable0", 1), enable1 = fixture.input("enable1", 1);
            const auto address0 = fixture.input("address0", 1), address1 = fixture.input("address1", 1);
            const auto data0 = fixture.constant("data0", 8, "8'hf5");
            const auto mask0 = fixture.constant("mask0", 8, "8'h0f");
            const auto data1 = fixture.constant("data1", 8, overlap ?
                (changing ? "8'he3" : "8'he7") : (changing ? "8'hb0" : "8'ha0"));
            const auto mask1 = fixture.constant("mask1", 8, overlap ? "8'h3c" : "8'hf0");
            const auto first = fixture.writer("mem", ::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort,
                std::array{enable0, address0, data0, mask0}, std::array{clock0}, {"posedge"});
            const auto second = fixture.writer("mem", ::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort,
                std::array{enable1, address1, data1, mask1}, std::array{clock1}, {"posedge"});
            const auto current = fixture.read("current", "mem");
            fixture.graph.bindOutputPort("result", current);
            if (changing) require(fixture.facts().empty(), "changing second memory writer became an invariant");
            else expect(fixture, current, 0xa5a5);
            const uint64_t target = sameAddress ? 0 : 1;
            const std::vector<std::map<std::string, uint64_t>> trace{
                {{"clock0", 0}, {"clock1", 0}, {"enable0", 1}, {"enable1", 1}, {"address0", 0}, {"address1", target}},
                {{"clock0", 1}, {"clock1", 1}},
                {{"clock0", 0}, {"clock1", 0}},
                {{"clock0", 1}, {"enable1", 0}, {"address0", target}},
                {{"clock0", 0}, {"enable1", 1}, {"address1", 1 - target}},
                {{"clock1", 1}}};
            std::vector<uint64_t> expected(6, 0xa5a5);
            if (changing && overlap) expected = sameAddress ?
                std::vector<uint64_t>{0xa5a5, 0xa5a1, 0xa5a1, 0xa5a5, 0xa5a5, 0xa1a5} :
                std::vector<uint64_t>{0xa5a5, 0xa1a5, 0xa1a5, 0xa5a5, 0xa5a5, 0xa5a1};
            else if (changing) expected = sameAddress ?
                std::vector<uint64_t>{0xa5a5, 0xa5b5, 0xa5b5, 0xa5b5, 0xa5b5, 0xb5b5} :
                std::vector<uint64_t>{0xa5a5, 0xb5a5, 0xb5a5, 0xb5a5, 0xb5a5, 0xb5b5};
            compareTrace(fixture, trace, "result", expected);
            require(fixture.graph.opKind(first) == ::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort &&
                fixture.graph.opKind(second) == ::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort &&
                fixture.graph.opOperands(first).back() == clock0 && fixture.graph.opOperands(second).back() == clock1,
                "constant memory analysis changed writer/event identities");
        }
}

void changingResetPriority(bool nodes)
{
    Fixture fixture(nodes);
    fixture.state("r", fixture.type(8), {{::wolvrix::lib::dialect::grh::InitKind::Constant, "8'd3"}});
    const auto clock = fixture.input("clock", 1), reset = fixture.input("reset", 1);
    const auto enable = fixture.input("enable", 1);
    const auto changed = fixture.constant("changed", 8, "8'd9"), initial = fixture.constant("initial", 8, "8'd3");
    fixture.writer("r", ::wolvrix::lib::dialect::grh::op::registerWritePort,
        std::array{enable, changed}, std::array{clock}, {"posedge"});
    fixture.writer("r", ::wolvrix::lib::dialect::grh::op::registerWritePort,
        std::array{reset, initial}, std::array{clock, reset}, {"posedge", "posedge"});
    const auto current = fixture.read("current", "r");
    fixture.graph.bindOutputPort("result", current);
    require(fixture.facts().empty(), "reset-to-initial hid a changing normal writer");
    compareTrace(fixture, {{{"clock", 0}, {"reset", 0}, {"enable", 1}},
        {{"clock", 1}, {"reset", 1}}, {{"clock", 0}, {"reset", 0}},
        {{"clock", 1}}, {{"clock", 0}, {"reset", 1}}, {{"reset", 0}},
        {{"clock", 1}, {"enable", 0}}}, "result", {3, 3, 3, 9, 3, 3, 3});
    require(fixture.graph.opKind(fixture.graph.valueDef(current)) == ::wolvrix::lib::dialect::grh::op::registerReadPort,
        "changing reset-priority state read was folded");
}
} // namespace

int main()
{
    try {
        memoryReadAlias();
        narrowedFeedbackTail();
        largeMemory();
        for (const bool nodes : {false, true}) {
            scalarHoldReset(nodes);
            changingState(nodes, false);
            changingState(nodes, true);
            memoryUniform(nodes, false);
            memoryUniform(nodes, true);
            memorySuffixInit(nodes);
            memoryFillAndMask(nodes, false);
            memoryFillAndMask(nodes, true);
            dynamicReadBounds(nodes);
            partialStateThroughMux(nodes);
            uncertainInitialization(nodes);
            latchAndDisabledWriter(nodes, false);
            latchAndDisabledWriter(nodes, true);
            dependentCandidates(nodes, false);
            dependentCandidates(nodes, true);
            stateAfterCombinationalPropagation(nodes);
            stateBoundaryNegatives(nodes);
            readLatency(nodes);
            sampledEffect(nodes);
            wideState(nodes);
            muxArmExtension(nodes);
            memoryMultipleWriters(nodes);
            changingResetPriority(nodes);
        }
    } catch (const std::exception& error) {
        std::cerr << "F33 constant-state: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
