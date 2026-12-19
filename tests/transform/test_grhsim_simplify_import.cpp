#include "core/attributes.hpp"
#include "core/load.hpp"
#include "core/store.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim-simplify/simplify.hpp"

#include "grhsim_oracle.hpp"

#include <initializer_list>
#include <iostream>
#include <stdexcept>
#include <tuple>

namespace {

using namespace wolvrix::lib::core;
namespace grh = wolvrix::lib::dialect::grh;
namespace sim = wolvrix::lib::dialect::grhsim;
namespace simplify = wolvrix::lib::transform::simplify;

void require(bool condition, std::string_view message)
{
    if (!condition) throw std::runtime_error(std::string(message));
}

LogicalType logic(int32_t width = 1, std::vector<int64_t> shape = {}, bool isSigned = false)
{
    return {ValueType::Logic, width, isSigned, LogicDomain::FourState, std::move(shape)};
}

ValueId input(Graph& graph, std::string_view name, const LogicalType& type)
{
    const auto value = graph.createValue(graph.internSymbol(name), type);
    graph.bindInputPort(name, value);
    return value;
}

OperationId operation(Graph& graph, OperationKind kind, std::string_view name,
                      std::initializer_list<ValueId> operands = {},
                      std::initializer_list<ValueId> results = {})
{
    const auto operation = graph.createOperation(kind, graph.internSymbol(name));
    for (const auto operand : operands) graph.addOperand(operation, operand);
    for (const auto result : results) graph.addResult(operation, result);
    return operation;
}

OperationId declaration(Graph& graph, OperationKind kind, std::string_view name, const LogicalType& type)
{
    const auto op = operation(graph, kind, name);
    grh::setStateLogicalType(graph, op, type);
    return op;
}

OperationId writer(Graph& graph, OperationKind kind, std::string_view name,
                   std::string_view state, int64_t order, std::initializer_list<ValueId> operands,
                   std::initializer_list<std::string> edges = {"posedge"})
{
    const auto op = operation(graph, kind, name, operands);
    const bool latch = kind == grh::op::latchWritePort;
    graph.setAttr(op, latch ? "latchSymbol" : "regSymbol", std::string(state));
    graph.setAttr(op, "writerOrder", order);
    if (!latch) graph.setAttr(op, "eventEdge", std::vector<std::string>(edges));
    return op;
}

std::string checkpoint(const Design& design)
{
    const auto snapshot = StoreJson().storeToString(design);
    require(snapshot.has_value(), "Could not serialize graph");
    return *snapshot;
}

void testImport()
{
    Design design;
    auto& graph = design.createGraph("top");
    design.markAsTop("top");
    const auto clk = input(graph, "clk", logic());
    const auto reset = input(graph, "reset", logic());
    const auto enable = input(graph, "enable", logic());
    const auto data = input(graph, "data", logic(8));
    const auto widthTwoCondition = input(graph, "wide_condition", logic(2));
    const auto array = graph.createTemporaryValue(logic(32, {4}));
    const auto arrayCreate = operation(graph, grh::op::arrayCreate, "array", {data, data, data, data}, {array});
    const auto address = input(graph, "address", logic(2));
    const auto mask = input(graph, "mask", logic(8));
    const auto creationHole = graph.createTemporaryValue(logic());
    const auto result = graph.createValue(graph.internSymbol("result"), logic(8));
    graph.bindOutputPort("data_out", result);

    const auto scalar = declaration(graph, grh::op::registerDecl, "scalar_q", logic(8));
    grh::setStateInitSpec(graph, scalar, {{grh::InitKind::Constant, "8'h5a"}});
    const auto memory = declaration(graph, grh::op::registerDecl, "memory_q", logic(32, {4}));
    const auto latch = declaration(graph, grh::op::latch, "latch_q", logic(8));
    const auto scalarWrite = writer(graph, grh::op::registerWritePort, "scalar_write", "scalar_q", 8,
                                    {enable, data, reset, clk, reset}, {"negedge", "posedge", "negedge"});
    const auto scalarMaskedWrite = writer(graph, grh::op::registerWriteMaskPort, "masked_write", "scalar_q", 3,
                                          {enable, data, mask, clk, reset}, {"posedge", "negedge"});
    graph.setAttr(scalarMaskedWrite, "firrtl.asyncResetOperand", int64_t{4});
    const auto fill = writer(graph, grh::op::registerFillPort, "fill", "memory_q", 9, {enable, data, clk});
    const auto full = writer(graph, grh::op::registerWritePort, "memory_full", "memory_q", 11, {enable, array, clk});
    const auto indexed = writer(graph, grh::op::registerWriteArrayPort, "memory_elem", "memory_q", 4,
                                 {enable, address, data, clk});
    const auto indexedMasked = writer(graph, grh::op::registerWriteArrayMaskPort, "memory_masked", "memory_q", 2,
                                       {enable, address, data, mask, clk});
    const auto latchWrite = writer(graph, grh::op::latchWritePort, "latch_write", "latch_q", 1, {enable, data, mask}, {});
    const auto stateRead = operation(graph, grh::op::registerReadArrayPort, "memory_read", {address}, {result});
    graph.setAttr(stateRead, "regSymbol", std::string("memory_q"));
    const auto latchRead = operation(graph, grh::op::latchReadPort, "latch_read", {}, {graph.createTemporaryValue(logic(8))});
    graph.setAttr(latchRead, "latchSymbol", std::string("latch_q"));

    const auto eventTask = operation(graph, grh::op::systemTask, "event_task", {enable, data, clk});
    graph.setAttr(eventTask, "name", std::string("strobe"));
    graph.setAttr(eventTask, "eventEdge", std::vector<std::string>{"posedge"});
    const auto alwaysTask = operation(graph, grh::op::systemTask, "always_task", {widthTwoCondition, data});
    graph.setAttr(alwaysTask, "name", std::string("display"));
    graph.setAttr(alwaysTask, "procKind", std::string("always_comb"));
    graph.setAttr(alwaysTask, "hasTiming", false);

    const auto dpiImport = operation(graph, grh::op::dpicImport, "foreign");
    graph.setAttr(dpiImport, "argsName", std::vector<std::string>{"data"});
    graph.setAttr(dpiImport, "argsDirection", std::vector<std::string>{"input"});
    graph.setAttr(dpiImport, "argsWidth", std::vector<int64_t>{8});
    graph.setAttr(dpiImport, "argsSigned", std::vector<bool>{true});
    graph.setAttr(dpiImport, "hasReturn", true);
    graph.setAttr(dpiImport, "returnWidth", int64_t{8});
    const auto held = graph.createTemporaryValue(logic(8));
    const auto eventDpi = operation(graph, grh::op::dpicCall, "event_dpi", {enable, data, clk}, {held});
    graph.setAttr(eventDpi, "targetImportSymbol", std::string("foreign"));
    graph.setAttr(eventDpi, "eventEdge", std::vector<std::string>{"posedge"});
    const auto alwaysDpi = operation(graph, grh::op::dpicCall, "always_dpi", {enable, data},
                                      {graph.createTemporaryValue(logic(8))});
    graph.setAttr(alwaysDpi, "targetImportSymbol", std::string("foreign"));
    const auto sampled = operation(graph, grh::op::systemFunction, "sampled", {}, {graph.createTemporaryValue(logic(32))});
    graph.setAttr(sampled, "name", std::string("random"));

    auto& tree = graph.getOrCreateSemanticTree("example", "top", "top");
    const auto source = tree.addNode(tree.root(), "source");
    const auto sink = tree.addNode(tree.root(), "sink");
    graph.addOpSemanticIds(scalarWrite, std::span(&source, 1));
    graph.addOpSemanticIds(arrayCreate, std::span(&source, 1));
    graph.addValueSemanticIds(result, std::span(&source, 1));
    graph.addSemanticBoundaryUse({source, sink, data, arrayCreate, 0, "data"});

    const auto base = checkpoint(design);
    require(graph.eraseValue(creationHole), "Could not prepare sparse value IDs");
    require(simplify::importGraph(graph, 4), "Import should change GRH");
    require(!simplify::importGraph(graph, 1), "Import must be idempotent");
    require(graph.findOperation("scalar_q") == scalar && graph.findOperation("memory_q") == memory &&
            graph.findOperation("latch_q") == latch && graph.outputPortValue("data_out") == result,
            "Declaration or port identity changed");
    require(grh::stateInitSpec(graph, scalar).front().value == "8'h5a" &&
            grh::stateLogicalType(graph, memory).shape == std::vector<int64_t>{4},
            "State type or initialization changed");

    const std::tuple<OperationId, OperationKind, int64_t, std::size_t> writers[]{
        {scalarWrite, sim::op::registerWritePort, 8, 3},
        {scalarMaskedWrite, sim::op::registerWriteMaskPort, 3, 4},
        {fill, sim::op::registerFillPort, 9, 3},
        {full, sim::op::registerWritePort, 11, 3},
        {indexed, sim::op::registerWriteArrayPort, 4, 4},
        {indexedMasked, sim::op::registerWriteArrayMaskPort, 2, 5},
        {latchWrite, sim::op::latchWritePort, 1, 3},
    };
    for (const auto& [op, kind, order, operands] : writers) {
        require(graph.opKind(op) == kind && graph.opOperands(op).size() == operands &&
                readAttribute<int64_t>(graph, op, "writerOrder") == order &&
                !readAttribute<std::vector<std::string>>(graph, op, "eventEdge"),
                "Incorrect explicit writer geometry or order");
    }
    require(graph.opOperands(indexed)[2] == address && graph.opOperands(indexedMasked).back() == mask &&
            graph.opKind(stateRead) == grh::op::registerReadArrayPort &&
            graph.opKind(latchRead) == grh::op::latchReadPort,
            "State/read address or mask changed");
    const auto gate = graph.opOperands(scalarWrite).front();
    require(graph.opOperands(scalarMaskedWrite).front() == gate, "Equivalent gates were not shared");
    const auto joined = graph.valueDef(gate);
    require(graph.opKind(joined) == grh::op::bitOr && graph.opOperands(joined).size() == 2, "Expected deduplicated two-edge gate");
    const auto first = graph.valueDef(graph.opOperands(joined)[0]);
    const auto second = graph.valueDef(graph.opOperands(joined)[1]);
    require(graph.opKind(first) == sim::op::edgeDetect && graph.opOperands(first).front() == clk &&
            readAttribute<std::string>(graph, first, "edge") == "posedge" &&
            graph.opKind(second) == sim::op::edgeDetect && graph.opOperands(second).front() == reset &&
            readAttribute<std::string>(graph, second, "edge") == "negedge",
            "Edge polarities or canonical detector order changed");
    require(readAttribute<bool>(graph, second, "initialAsyncReset") == true &&
            !readAttribute<bool>(graph, first, "initialAsyncReset").value_or(false),
            "Only the asynchronous reset may fire on initial settlement");
    const auto edgePulse = graph.opResults(first).front();
    for (const auto op : {eventTask, eventDpi}) {
        require(graph.opOperands(op).front() == edgePulse && readAttribute<bool>(graph, op, "eventDriven") == true,
                "Clocked call should share its fire pulse");
    }
    const auto constantOne = graph.opOperands(alwaysTask).front();
    require(graph.opOperands(alwaysDpi).front() == constantOne &&
            readAttribute<std::string>(graph, graph.valueDef(constantOne), "constValue") == "1'h1" &&
            readAttribute<bool>(graph, alwaysTask, "eventDriven") == false &&
            readAttribute<bool>(graph, alwaysDpi, "eventDriven") == false,
            "Eventless calls must use unconditional fire");
    require(graph.opKind(graph.valueDef(graph.opOperands(alwaysTask)[1])) == grh::op::reduceOr &&
            graph.valueSigned(graph.opOperands(eventDpi)[2]) && graph.opResults(eventDpi).front() == held &&
            graph.opKind(eventTask) == sim::op::systemTask && graph.opKind(alwaysTask) == sim::op::systemTask &&
            graph.opKind(eventDpi) == sim::op::dpicCall && graph.opKind(alwaysDpi) == sim::op::dpicCall &&
            graph.opKind(sampled) == sim::op::systemFunction && readAttribute<std::string>(graph, sampled, "effect") == "sample",
            "Call condition, kind, held result or argument type changed");

    require((!graph.semanticTree() || graph.semanticTree()->nodeIds().empty()) &&
            graph.opSemanticIds(scalarWrite).empty() && graph.valueSemanticIds(result).empty() &&
            readAttribute<std::vector<std::string>>(graph, scalarWrite, simplify::sourceAttr) ==
                std::vector<std::string>{"source"},
            "Semantic ownership must become an operation source annotation");
    require(simplify::verifyGraph(graph, 4).empty(), "Imported graph did not pass stage-one verification");
    const auto sources = std::get<std::vector<std::string>>(graph.metadata(simplify::valueSourcesMetadata).value());
    const auto restored = checkpoint(design);
    auto loaded = LoadJson().load(restored);
    const auto& restoredGraph = *loaded.findGraph("top");
    for (std::size_t index = 0; index < sources.size(); index += 2)
        require(restoredGraph.findValue(sources[index]).valid(), "Value source name was lost in JSON round-trip");

    auto singleThread = LoadJson().load(base);
    auto multiThread = LoadJson().load(base);
    require(simplify::importGraph(*singleThread.findGraph("top"), 1) &&
            simplify::importGraph(*multiThread.findGraph("top"), 4) &&
            checkpoint(singleThread) == checkpoint(multiThread),
            "Changing thread count changed the imported checkpoint");
}

void testImportObservations()
{
    Design design;
    auto& graph = design.createGraph("top");
    design.markAsTop("top");
    const auto clk = input(graph, "clk", logic());
    const auto enable = input(graph, "enable", logic());
    const auto data = input(graph, "data", logic(8));
    const auto mask = input(graph, "mask", logic(8));
    const auto q = graph.createValue(graph.internSymbol("q_read"), logic(8));
    const auto held = graph.createValue(graph.internSymbol("held_read"), logic(8));
    for (const auto& [kind, name, output] : {
             std::tuple{grh::op::registerDecl, "q", q}, std::tuple{grh::op::latch, "held", held}}) {
        const bool latch = kind == grh::op::latch;
        const auto state = declaration(graph, kind, name, logic(8));
        grh::setStateInitSpec(graph, state, {{grh::InitKind::Constant, "8'h00"}});
        const auto read = operation(graph, latch ? grh::op::latchReadPort : grh::op::registerReadPort,
                                    std::string(name) + "_reader", {}, {output});
        graph.setAttr(read, latch ? "latchSymbol" : "regSymbol", std::string(name));
        graph.bindOutputPort(name, output);
    }
    writer(graph, grh::op::registerWritePort, "copy_on_rise", "q", 0, {enable, data, clk});
    writer(graph, grh::op::registerWriteMaskPort, "mask_on_fall", "q", 1, {enable, held, mask, clk}, {"negedge"});
    writer(graph, grh::op::latchWritePort, "update_latch", "held", 0, {enable, data, mask}, {});
    const auto task = operation(graph, grh::op::systemTask, "report_edge", {enable, q, held, clk});
    graph.setAttr(task, "name", std::string("strobe"));
    graph.setAttr(task, "procKind", std::string("always"));
    graph.setAttr(task, "eventEdge", std::vector<std::string>{"posedge"});
    const auto alwaysTask = operation(graph, grh::op::systemTask, "report_change", {enable, data});
    graph.setAttr(alwaysTask, "name", std::string("display"));
    graph.setAttr(alwaysTask, "procKind", std::string("always_comb"));

    auto converted = design.clone();
    auto& convertedGraph = *converted.findGraph("top");
    require(simplify::importGraph(convertedGraph, 4), "Could not import oracle fixture");
    grhsim_test::Oracle reference(graph, {"q", "held"}, nullptr, true);
    grhsim_test::Oracle candidate(convertedGraph, {"q", "held"}, nullptr, true);
    for (uint64_t step = 0; step < 64; ++step) {
        const std::map<std::string, uint64_t> inputs{
            {"clk", (step / 2) % 2}, {"enable", (step % 7) != 0},
            {"data", (step * 43) % 256}, {"mask", (step * 17) % 256}};
        require(reference.eval(inputs) == candidate.eval(inputs),
                "Import changed oracle observations at step " + std::to_string(step));
    }
}

void testOrderRejection()
{
    Design design;
    auto& graph = design.createGraph("top");
    design.markAsTop("top");
    const auto clk = input(graph, "clk", logic());
    const auto data = input(graph, "data", logic());
    declaration(graph, grh::op::registerDecl, "q", logic());
    writer(graph, grh::op::registerWritePort, "first", "q", 0, {data, data, clk});
    writer(graph, grh::op::registerWritePort, "duplicate", "q", 0, {data, data, clk});
    const auto before = checkpoint(design);
    try {
        simplify::importGraph(graph, 4);
    } catch (const std::invalid_argument& error) {
        require(std::string_view(error.what()).find("duplicate") != std::string_view::npos,
                "Duplicate priority error must identify the operation");
        require(checkpoint(design) == before, "Rejected import changed its input");
        return;
    }
    throw std::runtime_error("Import accepted two equal writer orders");
}

void requireRejectedImport(Design& design, std::string_view expected)
{
    const auto before = checkpoint(design);
    try {
        simplify::importGraph(*design.findGraph("top"), 4);
    } catch (const std::invalid_argument& error) {
        require(std::string_view(error.what()).find(expected) != std::string_view::npos, error.what());
        require(checkpoint(design) == before, "Rejected import changed its input");
        return;
    }
    throw std::runtime_error("Import accepted input requiring diagnostic: " + std::string(expected));
}

void testBlackboxRejection()
{
    Design design;
    auto& graph = design.createGraph("top");
    design.markAsTop("top");
    const auto blackbox = operation(graph, grh::op::blackbox, "external");
    graph.setAttr(blackbox, "moduleName", std::string("missing_model"));
    graph.setAttr(blackbox, "instanceName", std::string("u_ext"));
    requireRejectedImport(design, "blackbox module 'missing_model' at instance 'u_ext'");
}

void testInoutDriverRejection()
{
    Design design;
    auto& graph = design.createGraph("top");
    design.markAsTop("top");
    const auto data = input(graph, "data", logic());
    const auto in = graph.createTemporaryValue(logic());
    const auto out = graph.createTemporaryValue(logic());
    const auto enable = graph.createTemporaryValue(logic());
    graph.bindInoutPort("pad", in, out, enable);
    operation(graph, grh::op::assign, "out_driver", {data}, {out});
    operation(graph, grh::op::assign, "enable_driver", {data}, {enable});

    auto invalid = design.clone();
    auto& invalidGraph = *invalid.findGraph("top");
    operation(invalidGraph, grh::op::assign, "input_driver",
              {invalidGraph.inputPorts().front().value}, {invalidGraph.inoutPorts().front().in});
    constexpr std::string_view diagnostic = "Inout port 'pad' input is already driven by input_driver";
    requireRejectedImport(invalid, diagnostic);

    require(simplify::importGraph(graph, 4), "Import rejected an externally driven inout input");
    require(simplify::verifyGraph(graph, 4).empty(), "Verify rejected an externally driven inout input");
    operation(graph, grh::op::assign, "input_driver", {data}, {in});
    const auto issues = simplify::verifyGraph(graph, 4);
    require(std::ranges::find(issues, diagnostic) != issues.end(),
            "Stage-one verification accepted an internally driven inout input");
}

void testMemoryInitRejection()
{
    Design design;
    auto& graph = design.createGraph("top");
    design.markAsTop("top");
    const auto memory = declaration(graph, grh::op::registerDecl, "memory_q", logic(32, {4}));
    grh::setStateInitSpec(graph, memory, {{grh::InitKind::Fill, "8'h00"}});
    graph.setAttr(memory, "initSpecStarts", std::vector<int64_t>{5});
    requireRejectedImport(design, "Initializer start is outside the state");
}

} // namespace

int main()
{
    try {
        testImport();
        testImportObservations();
        testOrderRejection();
        testBlackboxRejection();
        testInoutDriverRejection();
        testMemoryInitRejection();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
