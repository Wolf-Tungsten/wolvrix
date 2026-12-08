#include "core/attributes.hpp"
#include "core/store.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "transform/comb_lane_pack.hpp"
#include "transform/pass_factory.hpp"

#include <algorithm>
#include <array>
#include <initializer_list>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

using namespace wolvrix::lib::core;
namespace grh = wolvrix::lib::dialect::grh;
namespace op = grh::op;
namespace tx = wolvrix::lib::transform;

namespace {

constexpr std::string_view reportKey = "comb_lane_pack.report";

void require(bool condition, std::string_view message) {
    if (!condition) {
        throw std::runtime_error(std::string(message));
    }
}

LogicalType logic(int32_t width) {
    return {ValueType::Logic, width};
}

ValueId input(Graph& graph, std::string_view name, const LogicalType& type) {
    const auto value = graph.createValue(graph.internSymbol(name), type);
    graph.bindInputPort(name, value);
    return value;
}

ValueId compute(Graph& graph, OperationKind kind, std::string_view name, const LogicalType& type,
                std::initializer_list<ValueId> inputs) {
    const auto result = graph.createValue(graph.internSymbol(name), type);
    const auto producer = graph.createOperation(kind, graph.internSymbol(std::string(name) + "_op"));
    graph.replaceOperands(producer, std::span(inputs));
    graph.addResult(producer, result);
    return result;
}

ValueId constant(Graph& graph, std::string_view name, int32_t width, std::string literal) {
    const auto result = compute(graph, op::constant, name, logic(width), {});
    graph.setAttr(graph.valueDef(result), "constValue", std::move(literal));
    return result;
}

void expose(Graph& graph, std::string_view name, ValueId value) {
    graph.addDeclaredSymbol(graph.valueSymbol(value));
    graph.bindOutputPort(name, value);
}

void declareRegister(Graph& graph, std::string_view name, const LogicalType& type) {
    const auto symbol = graph.internSymbol(name);
    const auto declaration = graph.createOperation(op::registerDecl, symbol);
    grh::setStateLogicalType(graph, declaration, type);
}

ValueId read(Graph& graph, std::string_view name, std::string_view target, const LogicalType& type,
             std::initializer_list<ValueId> indices = {}) {
    const auto kind = indices.size() ? op::registerReadArrayPort : op::registerReadPort;
    const auto result = compute(graph, kind, name, type, indices);
    graph.setAttr(graph.valueDef(result), "regSymbol", std::string(target));
    return result;
}

OperationId write(Graph& graph, std::string_view name, OperationKind kind, std::string_view target,
                  std::initializer_list<ValueId> inputs, int64_t writerOrder = 0) {
    const auto writer = graph.createOperation(kind, graph.internSymbol(name));
    graph.replaceOperands(writer, std::span(inputs));
    graph.setAttr(writer, "regSymbol", std::string(target));
    graph.setAttr(writer, "eventEdge", std::vector<std::string>{"posedge"});
    graph.setAttr(writer, "writerOrder", writerOrder);
    return writer;
}

std::size_t countKind(const Graph& graph, OperationKind kind) {
    return std::ranges::count_if(graph.operations(), [&](OperationId id) {
        return graph.opKind(id) == kind;
    });
}

bool run(Design& design, std::unique_ptr<Pass> pass, SessionStore* session = nullptr) {
    PassManager manager;
    manager.options().session = session;
    manager.addPass(std::move(pass));
    PassDiagnostics diagnostics;
    const auto result = manager.run(design, diagnostics);
    for (const auto& diagnostic : diagnostics.messages()) {
        if (diagnostic.kind == DiagnosticKind::Error) {
            throw std::runtime_error(diagnostic.message + " (" + diagnostic.context + ")");
        }
    }
    require(result.success, "pass failed");
    return result.changed;
}

std::unique_ptr<Pass> factory(std::string_view name, std::initializer_list<std::string_view> args = {}) {
    std::string error;
    auto pass = tx::makePass(name, std::span(args), error);
    require(bool(pass), error);
    return pass;
}

void verify(Design& design) {
    run(design, factory("grh.verify"));
}

std::vector<tx::CombLanePackReport> reports(const SessionStore& session) {
    const auto found = session.find(std::string(reportKey));
    require(found != session.end(), "missing lane pack report");
    const auto* typed = dynamic_cast<const SessionSlotValue<std::vector<tx::CombLanePackReport>>*>(
        found->second.get());
    require(typed != nullptr, "unexpected lane pack report type");
    return typed->value;
}

void checkSlice(const Graph& graph, ValueId value, int64_t low, int64_t width) {
    const auto producer = graph.valueDef(value);
    require(graph.opKind(producer) == op::sliceStatic &&
            readAttribute<int64_t>(graph, producer, "sliceStart") == low &&
            readAttribute<int64_t>(graph, producer, "sliceEnd") == low + width - 1,
            "incorrect lane extraction");
}

void testDeclaredBitwise() {
    Design design;
    auto& graph = design.createGraph("bitwise");
    std::vector<ValueId> roots;
    for (int lane = 0; lane < 4; ++lane) {
        const auto suffix = std::to_string(lane);
        const auto a = input(graph, "a" + suffix, logic(8));
        const auto b = input(graph, "b" + suffix, logic(8));
        const auto c = input(graph, "c" + suffix, logic(8));
        const auto intermediate = compute(graph, op::bitAnd, "and" + suffix, logic(8), {a, b});
        const auto root = compute(graph, op::bitOr, "out" + suffix, logic(8), {intermediate, c});
        expose(graph, "out" + suffix, root);
        roots.push_back(root);
    }

    verify(design);
    SessionStore session;
    require(run(design, factory("comb-lane-pack", {"-output-key", reportKey}), &session),
            "declared bitwise cones did not pack");
    verify(design);
    require(countKind(graph, op::bitAnd) == 1 && countKind(graph, op::bitOr) == 1 &&
            countKind(graph, op::sliceStatic) == 4, "unexpected packed bitwise cone");
    const auto result = reports(session);
    require(result.size() == 1, "expected one bitwise report");
    const auto& report = result.front();
    require(report.graphName == "bitwise" && report.rootSource == "declared" &&
            report.anchorKind == "grh.bitOr" && report.rootKind == "grh.bitOr" &&
            report.groupSize == 4 && report.laneWidth == 8 && report.packedWidth == 32 &&
            report.treeNodes == 2 && report.packedRootValueId != 0 &&
            report.storageTargetSymbols == std::vector<std::string>(4),
            "wrong bitwise report");
    for (int lane = 0; lane < 4; ++lane) {
        const auto name = "out" + std::to_string(lane);
        const auto root = graph.outputPortValue(name);
        require(root == roots[lane] && graph.symbolText(graph.valueSymbol(root)) == name &&
                report.rootSymbols[lane] == name, "declared output identity changed");
        checkSlice(graph, root, lane * 8, 8);
        const auto packed = graph.opOperands(graph.valueDef(root)).front();
        require(packed.index == report.packedRootValueId, "reported packed root ID is stale");
        const auto packedOr = graph.valueDef(packed);
        const auto packedC = graph.opOperands(packedOr)[1];
        const auto concat = graph.valueDef(packedC);
        require(graph.opKind(concat) == op::concat && graph.opOperands(concat)[3 - lane] ==
                graph.findValue("c" + std::to_string(lane)), "incorrect concat lane order");
    }
}

void testMux(LogicDomain domain, bool twoState, bool enabled, bool expectPacked) {
    Design design;
    auto& graph = design.createGraph("mux");
    LogicalType bit{ValueType::Logic, 1, false, domain};
    LogicalType byte{ValueType::Logic, 8, false, domain};
    for (int lane = 0; lane < 4; ++lane) {
        const auto suffix = std::to_string(lane);
        const auto select = input(graph, "sel" + suffix, bit);
        const auto yes = input(graph, "t" + suffix, byte);
        const auto no = input(graph, "f" + suffix, byte);
        const auto root = compute(graph, op::mux, "out" + suffix, byte, {select, yes, no});
        expose(graph, "out" + suffix, root);
    }
    verify(design);
    require(run(design, factory("comb-lane-pack", {
                "-semantics", twoState ? "2state" : "4state", enabled ? "-enable-mux=on" : "-enable-mux=off"})) ==
            expectPacked, "wrong mux domain or option behavior");
    verify(design);
    require(countKind(graph, op::mux) == (expectPacked ? 0 : 4), "wrong count of scalar muxes");
    if (expectPacked) {
        require(countKind(graph, op::replicate) == 4 && countKind(graph, op::bitAnd) == 2 &&
                countKind(graph, op::bitOr) == 1 && countKind(graph, op::bitNot) == 1 &&
                countKind(graph, op::sliceStatic) == 4, "packed mux shape differs from legacy route");
    }
}

void testAccumulate(bool skip, bool observesOutput) {
    Design design;
    auto& graph = design.createGraph("accumulate");
    const auto clean = input(graph, "clean", logic(1));
    const auto clock = input(graph, "clock", logic(1));
    const auto one = constant(graph, "one", 1, "1'b1");
    const auto zero = constant(graph, "zero", 64, "64'h0");
    const auto fullMask = constant(graph, "ones", 64, "64'hffffffffffffffff");
    for (int lane = 0; lane < 4; ++lane) {
        const auto suffix = std::to_string(lane);
        const auto name = "counter" + suffix;
        declareRegister(graph, name, logic(64));
        const auto step = input(graph, "step" + suffix, logic(64));
        const auto current = read(graph, "q" + suffix, name, logic(64));
        if (observesOutput) {
            expose(graph, "q" + suffix, current);
        }
        const auto sum = compute(graph, op::add, "sum" + suffix, logic(64), {current, step});
        const auto next = compute(graph, op::mux, "next" + suffix, logic(64), {clean, zero, sum});
        if (lane % 2 == 0) {
            write(graph, "write" + suffix, op::registerWriteMaskPort, name, {one, next, fullMask, clock});
        } else {
            write(graph, "write" + suffix, op::registerWritePort, name, {one, next, clock});
        }
    }

    verify(design);
    tx::CombLanePackOptions options;
    options.enableDeclaredRoots = false;
    options.twoState = true;
    options.skipAccumulateSinks = skip;
    const bool pack = !skip || observesOutput;
    require(run(design, std::make_unique<tx::CombLanePackPass>(options)) == pack,
            "unexpected accumulate-sink exclusion");
    verify(design);
    require(countKind(graph, op::mux) == (pack ? 0 : 4), "accumulate shape was not preserved as expected");
}

void testStorage() {
    Design design;
    auto& graph = design.createGraph("storage");
    const auto enable = input(graph, "enable", logic(1));
    const auto mask = input(graph, "mask", logic(8));
    const auto clock = input(graph, "clock", logic(1));
    const auto index = input(graph, "index", logic(1));
    const auto byte = logic(8);
    const LogicalType array{ValueType::Logic, 16, false, LogicDomain::FourState, {2}};
    const std::array kinds{op::registerWriteMaskPort, op::registerWritePort,
                           op::registerWriteArrayMaskPort, op::registerFillPort};
    for (std::size_t lane = 0; lane < kinds.size(); ++lane) {
        const auto suffix = std::to_string(lane);
        const auto name = "register" + suffix;
        const auto a = input(graph, "a" + suffix, byte);
        const auto b = input(graph, "b" + suffix, byte);
        const auto c = input(graph, "c" + suffix, byte);
        const auto both = compute(graph, op::bitAnd, "and" + suffix, byte, {a, b});
        const auto next = compute(graph, op::bitOr, "next" + suffix, byte, {both, c});
        declareRegister(graph, name, lane < 2 ? byte : array);
        const auto q = "q" + suffix;
        const auto indices = lane < 2 ? std::initializer_list<ValueId>{}
            : std::initializer_list<ValueId>{index};
        // Make the state observable through a read port.
        expose(graph, q, read(graph, q, name, byte, indices));
        switch (kinds[lane]) {
        case op::registerWriteMaskPort:
            write(graph, "write" + suffix, kinds[lane], name, {enable, next, mask, clock}, lane + 2);
            break;
        case op::registerWriteArrayMaskPort:
            write(graph, "write" + suffix, kinds[lane], name, {enable, index, next, mask, clock}, lane + 2);
            break;
        default:
            write(graph, "write" + suffix, kinds[lane], name, {enable, next, clock}, lane + 2);
            break;
        }
    }

    verify(design);
    SessionStore session;
    require(run(design, factory("comb-lane-pack", {"-enable-declared-roots=false",
                                                  "-output-key=comb_lane_pack.report"}), &session),
            "storage data cones did not pack");
    verify(design);
    const auto result = reports(session);
    require(result.size() == 1 && result.front().rootSource == "storage-data" &&
            result.front().anchorKind == "grh.registerWriteMaskPort", "wrong storage report");
    require(countKind(graph, op::bitAnd) == 1 && countKind(graph, op::bitOr) == 1,
            "unexpected packed storage cone");
    for (std::size_t lane = 0; lane < kinds.size(); ++lane) {
        const auto suffix = std::to_string(lane);
        const auto writer = graph.findOperation("write" + suffix);
        require(bool(writer) && graph.opKind(writer) == kinds[lane], "wrong storage writer identity");
        const auto operands = graph.opOperands(writer);
        const auto dataIndex = lane == 2 ? 2 : 1;
        require(operands.front() == enable && operands.back() == clock &&
                readAttribute<int64_t>(graph, writer, "writerOrder") == static_cast<int64_t>(lane + 2) &&
                readAttribute<std::vector<std::string>>(graph, writer, "eventEdge") ==
                    std::vector<std::string>{"posedge"},
                "enable, clock, edge or writer order changed");
        require((lane != 0 && lane != 2) || operands[dataIndex + 1] == mask, "write mask changed");
        require(lane != 2 || operands[1] == index, "index changed");
        require(result.front().storageTargetSymbols[lane] == "register" + suffix &&
                result.front().anchorSymbols[lane] == "write" + suffix &&
                result.front().rootSymbols[lane] == "next" + suffix, "wrong storage report lane");
        checkSlice(graph, operands[dataIndex], lane * 8, 8);
    }
}

void testTypeIsolation(bool mixedLeafTypes) {
    Design design;
    auto& graph = design.createGraph("types");
    const LogicalType types[]{{ValueType::Logic, 8}, {ValueType::Logic, 8, true},
                              {ValueType::Logic, 8, false, LogicDomain::TwoState}};
    for (int lane = 0; lane < 6; ++lane) {
        const auto suffix = std::to_string(lane);
        const auto& type = types[lane % 3];
        const auto a = input(graph, "a" + suffix, type);
        const auto resultType = mixedLeafTypes ? types[0] : type;
        expose(graph, "q" + suffix, compute(graph, op::bitNot, "q" + suffix, resultType, {a}));
    }
    verify(design);
    require(!run(design, factory("comb-lane-pack", {"-semantics=2state"})),
            "mixed signedness or domain formed a group");
    verify(design);
}

std::string packInterleavedBuckets() {
    Design design;
    auto& graph = design.createGraph("determinism");
    design.markAsTop("determinism");
    for (int lane = 0; lane < 8; ++lane) {
        const auto suffix = std::to_string(lane);
        const auto a = input(graph, "a" + suffix, logic(8));
        const auto kind = lane % 2 == 0 ? op::bitNot : op::assign;
        expose(graph, "q" + suffix, compute(graph, kind, "q" + suffix, logic(8), {a}));
    }

    SessionStore session;
    require(run(design, factory("comb-lane-pack", {"-output-key", reportKey}), &session),
            "interleaved signature buckets did not pack");
    verify(design);
    const auto result = reports(session);
    require(result.size() == 2 && result[0].rootSymbols.front() == "q0" &&
            result[1].rootSymbols.front() == "q1", "groups did not follow anchor order");
    StoreJson json;
    auto serialized = json.storeToString(design);
    require(serialized.has_value(), "cannot serialize packed graph");
    return std::move(*serialized);
}

void testDependencies(bool separateGroups) {
    Design design;
    auto& graph = design.createGraph("dependencies");
    const auto a = input(graph, "a", logic(8));
    const auto b = input(graph, "b", logic(8));
    const auto a0 = compute(graph, op::bitNot, "a0", logic(8), {a});
    auto a1Input = a0;
    expose(graph, "a0", a0);
    if (separateGroups) {
        const auto b0 = compute(graph, op::assign, "b0", logic(8), {b});
        const auto b1Input = compute(graph, op::add, "b1input", logic(8), {a0, b});
        const auto b1 = compute(graph, op::assign, "b1", logic(8), {b1Input});
        expose(graph, "b0", b0);
        expose(graph, "b1", b1);
        a1Input = b0;
    }
    // add is a leaf for lane matching, but remains an edge for dependency analysis.
    const auto throughLeaf = compute(graph, op::add, "a1input", logic(8), {a1Input, b});
    const auto a1 = compute(graph, op::bitNot, "a1", logic(8), {throughLeaf});
    expose(graph, "a1", a1);
    verify(design);
    require(!run(design, factory("comb-lane-pack", {"-min-group-size", "2", "-min-packed-width=16"})),
            separateGroups ? "packing introduced an inter-group cycle" : "packed dependent roots");
    verify(design);
}

void testOptions() {
    PassManager manager;
    manager.addPass(factory("comb-lane-pack", {"-enable-declared-roots=0", "-enable-storage-data-roots=0"}));
    PassDiagnostics diagnostics;
    Design design;
    require(!manager.run(design, diagnostics).success && diagnostics.hasError(),
            "empty root sources were accepted");
    std::string error;
    constexpr std::string_view bad[] = {"-max-tree-nodes=2junk"};
    require(!tx::makePass("comb-lane-pack", bad, error) && !error.empty(), "invalid limit was accepted");
}

} // namespace

int main() {
    try {
        testDeclaredBitwise();
        testMux(LogicDomain::FourState, false, true, false);
        testMux(LogicDomain::FourState, true, true, true);
        testMux(LogicDomain::TwoState, false, true, true);
        testMux(LogicDomain::TwoState, false, false, false);
        testAccumulate(false, false);
        testAccumulate(true, false);
        testAccumulate(true, true);
        testStorage();
        const auto first = packInterleavedBuckets();
        const auto second = packInterleavedBuckets();
        require(first == second, "two packing runs produced different checkpoints");
        testTypeIsolation(false);
        testTypeIsolation(true);
        testDependencies(false);
        testDependencies(true);
        testOptions();
    } catch (const std::exception& error) {
        std::cerr << "[transform-comb-lane-pack] " << error.what() << '\n';
        return 1;
    }
    return 0;
}
