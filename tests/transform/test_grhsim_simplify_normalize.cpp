#include "core/attributes.hpp"
#include "core/detail/toposort.hpp"
#include "core/store.hpp"
#include "dialect/grh/ops.hpp"
#include "transform/grhsim-simplify/simplify.hpp"

#include "grhsim_oracle.hpp"

#include <array>
#include <iostream>
#include <stdexcept>
#include <tuple>

namespace {

using namespace wolvrix::lib::core;
namespace op = wolvrix::lib::dialect::grh::op;
namespace simplify = wolvrix::lib::transform::simplify;

void require(bool ok, std::string_view message) {
    if (!ok) throw std::runtime_error(std::string(message));
}

OperationId make(Graph& graph, OperationKind kind, ValueId output, std::initializer_list<ValueId> inputs) {
    const auto operation = graph.createTemporaryOperation(kind);
    for (const auto input : inputs) graph.addOperand(operation, input);
    graph.addResult(operation, output);
    return operation;
}

ValueId literal(Graph& graph, std::string_view value) {
    const auto output = graph.createTemporaryValue(1, false);
    const auto constant = make(graph, op::constant, output, {});
    graph.setAttr(constant, "constValue", std::string(value));
    return output;
}

void acyclic(const Graph& graph) {
    detail::TopoDag<OperationId, OperationIdHash> dag;
    for (const auto operation : graph.operations()) {
        dag.addNode(operation);
        for (const auto operand : graph.opOperands(operation)) {
            if (const auto producer = graph.valueDef(operand)) dag.addEdge(producer, operation);
        }
    }
    dag.toposort();
}

void testComponentBoundaries() {
    // A mux has three inputs. Enumerate every directed graph on three
    // vertices, including self-loops and edges between closed components.
    for (unsigned edges = 0; edges < 512; ++edges) {
        Design design;
        auto& graph = design.createGraph("Top");
        design.markAsTop("Top");
        const auto input = graph.createValue(graph.internSymbol("in"), 1, false);
        graph.bindInputPort("in", input);
        std::array<ValueId, 3> values;
        std::array<unsigned, 3> reach;
        for (unsigned i = 0; i < values.size(); ++i) {
            const auto name = "out" + std::to_string(i);
            values[i] = graph.createValue(graph.internSymbol(name), 1, false);
            graph.bindOutputPort(name, values[i]);
            reach[i] = (edges >> (i * 3)) & 7;
        }
        for (unsigned i = 0; i < values.size(); ++i) {
            const auto arg = [&](unsigned j) { return (reach[i] >> j) & 1 ? values[j] : input; };
            make(graph, op::mux, values[i], {arg(0), arg(1), arg(2)});
        }
        for (unsigned j = 0; j < values.size(); ++j)
            for (auto& row : reach)
                if ((row >> j) & 1) row |= reach[j];
        graph.setMetadata(simplify::valueSourcesMetadata,
                          std::vector<std::string>{"out2", "q", "out1", "z", "out0", "k", "out1", "a"});
        const auto changed = simplify::normalizeGraph(graph, 1);
        bool cyclic = false;
        for (unsigned i = 0; i < values.size(); ++i) {
            const auto owner = graph.valueDef(values[i]);
            const bool loop = (reach[i] >> i) & 1;
            cyclic |= loop;
            require((graph.opKind(owner) == simplify::fixedPoint) == loop, "incorrect cyclic component");
            for (unsigned j = 0; j < i; ++j) {
                const bool together = (reach[i] >> j) & (reach[j] >> i) & 1;
                require((owner == graph.valueDef(values[j])) == together, "incorrect fixed-point boundary");
            }
        }
        require(changed == cyclic, "unexpected normalization status");
        if (changed) {
            const std::vector<std::string> sorted{"out0", "k", "out1", "z", "out1", "a", "out2", "q"};
            require(graph.metadata(simplify::valueSourcesMetadata) == AttributeValue(sorted),
                    "source order changed while contracting components");
        }
    }
}

void testFalseLatchLoop() {
    namespace grh = wolvrix::lib::dialect::grh;
    Design design;
    auto& graph = design.createGraph("Top");
    const LogicalType bit{ValueType::Logic, 1, false, LogicDomain::TwoState, {}};
    const LogicalType pair{ValueType::Logic, 2, false, LogicDomain::TwoState, {}};
    const auto latch = graph.createOperation(op::latch, graph.internSymbol("stored"));
    grh::setStateLogicalType(graph, latch, pair);
    const auto input = graph.createValue(graph.internSymbol("x"), bit);
    const auto en = graph.createValue(graph.internSymbol("en"), bit);
    graph.bindInputPort("x", input);
    graph.bindInputPort("en", en);
    const auto read = graph.createValue(graph.internSymbol("out"), pair);
    graph.bindOutputPort("out", read);
    graph.addDeclaredSymbol(graph.valueSymbol(read));
    graph.setAttr(make(graph, op::latchReadPort, read, {}), "latchSymbol", std::string("stored"));
    const auto low = graph.createTemporaryValue(bit);
    const auto slice = make(graph, op::sliceStatic, low, {read});
    graph.setAttr(slice, "sliceStart", int64_t{0});
    graph.setAttr(slice, "sliceEnd", int64_t{0});
    const auto high = graph.createTemporaryValue(bit);
    make(graph, op::bitNot, high, {low});
    const auto data = graph.createTemporaryValue(pair);
    make(graph, op::concat, data, {high, input});
    const auto mask = graph.createTemporaryValue(pair);
    graph.setAttr(make(graph, op::constant, mask, {}), "constValue", std::string("2'b11"));
    const auto writer = graph.createTemporaryOperation(op::latchWritePort);
    for (const auto value : {en, data, mask}) graph.addOperand(writer, value);
    graph.setAttr(writer, "latchSymbol", std::string("stored"));
    graph.setAttr(writer, "writerOrder", int64_t{0});

    simplify::importGraph(graph, 2);
    require(simplify::normalizeGraph(graph, 2), "latch feedback did not trigger normalization");
    require(graph.outputPortValue("out") == read && graph.isDeclaredSymbol(graph.valueSymbol(read)),
            "latch expansion changed a declared output identity");
    require(design.graphs().size() == 1, "false latch loop became a fixed-point unit");
    acyclic(graph);
    require(!simplify::normalizeGraph(graph, 1), "latch expansion changed on a second run");

    grhsim_test::Oracle oracle(graph, {"stored"}, nullptr, false, &design);
    for (const auto& [enable, x, expected] : {std::tuple{1u, 0u, 2}, {1u, 1u, 1}, {0u, 0u, 1}}) {
        const auto result = oracle.eval({{"en", enable}, {"x", x}});
        require(slang::SVInt::fromString(result.outputs.at("out")).as<int>() == expected &&
                result.outputs.at("out") == result.states.at("stored"), "false latch-loop value differs");
    }
}

void testFalseBitLoop() {
    Design design;
    auto& graph = design.createGraph("Top");
    const auto a = graph.createValue(graph.internSymbol("a"), 2, false);
    const auto low = graph.createTemporaryValue(1, false);
    const auto high = graph.createTemporaryValue(1, false);
    const auto input = graph.createValue(graph.internSymbol("x"), 1, false);
    graph.bindInputPort("x", input);
    graph.bindOutputPort("a", a);
    graph.addDeclaredSymbol(graph.valueSymbol(a));
    make(graph, op::concat, a, {high, input});
    const auto slice = make(graph, op::sliceStatic, low, {a});
    graph.setAttr(slice, "sliceStart", int64_t{0});
    graph.setAttr(slice, "sliceEnd", int64_t{0});
    make(graph, op::bitNot, high, {low});

    require(simplify::normalizeGraph(graph, 4), "false bit loop did not trigger normalization");
    require(design.graphs().size() == 1, "false bit loop became a fixed-point unit");
    require(graph.outputPortValue("a") == a && graph.isDeclaredSymbol(graph.valueSymbol(a)),
            "false loop changed the declared output identity");
    const auto lowSource = graph.opOperands(graph.valueDef(low)).front();
    require(lowSource == input || graph.opOperands(graph.valueDef(lowSource)).front() == input,
            "low slice does not read the original low source");
    acyclic(graph);
    require(!simplify::normalizeGraph(graph, 1), "normalized bit graph changed on a second run");
}

void testFalseArrayLoop() {
    Design design;
    auto& graph = design.createGraph("Top");
    const LogicalType arrayType{ValueType::Logic, 4, false, LogicDomain::FourState, {2}};
    const auto array = graph.createValue(graph.internSymbol("a"), arrayType);
    const auto input = graph.createValue(graph.internSymbol("x"), 2, false);
    const auto element = graph.createTemporaryValue(2, false);
    const auto feedback = graph.createTemporaryValue(2, false);
    graph.bindInputPort("x", input);
    graph.bindOutputPort("a", array);
    const auto zero = literal(graph, "1'b0");
    make(graph, op::arrayCreate, array, {input, feedback});
    make(graph, op::sliceArray, element, {array, zero});
    make(graph, op::bitNot, feedback, {element});

    require(simplify::normalizeGraph(graph, 1), "false array loop did not trigger normalization");
    require(design.graphs().size() == 1, "false array loop became a fixed-point unit");
    require(graph.valueLogicalType(array) == arrayType, "normalized output changed array shape");
    acyclic(graph);
}

void testOrderedArrayOverwrite() {
    Design design;
    auto& graph = design.createGraph("Top");
    const LogicalType arrayType{ValueType::Logic, 2, false, LogicDomain::FourState, {2}};
    const auto array = graph.createValue(graph.internSymbol("a"), arrayType);
    const auto overwritten = graph.createTemporaryValue(1, false);
    const auto low = graph.createValue(graph.internSymbol("low"), 1, false);
    const auto high = graph.createValue(graph.internSymbol("high"), 1, false);
    graph.bindInputPort("low", low);
    graph.bindInputPort("high", high);
    graph.bindOutputPort("a", array);
    const auto zero = literal(graph, "1'b0");
    const auto one = literal(graph, "1'b1");
    make(graph, op::sliceArray, overwritten, {array, zero});
    const auto update = make(graph, op::combArrayUpdate, array,
                             {array, one, zero, overwritten, one, zero, low, one, one, high});
    graph.setAttr(update, "indexCounts", std::vector<int64_t>{1, 1, 1});

    require(simplify::normalizeGraph(graph, 4), "ordered update feedback did not trigger normalization");
    require(design.graphs().size() == 1, "overwritten dependencies survived as a fixed-point unit");
    acyclic(graph);
}

void testNarrowArrayIndex() {
    Design design;
    auto& graph = design.createGraph("Top");
    const LogicalType arrayType{ValueType::Logic, 4, false, LogicDomain::FourState, {4}};
    const auto array = graph.createValue(graph.internSymbol("a"), arrayType);
    const auto first = graph.createValue(graph.internSymbol("first"), 1, false);
    const auto second = graph.createValue(graph.internSymbol("second"), 1, false);
    const auto index = graph.createValue(graph.internSymbol("index"), 1, false);
    const auto selected = graph.createTemporaryValue(1, false);
    const auto feedback = graph.createTemporaryValue(1, false);
    graph.bindInputPort("first", first);
    graph.bindInputPort("second", second);
    graph.bindInputPort("index", index);
    graph.bindOutputPort("a", array);
    make(graph, op::arrayCreate, array, {first, second, first, feedback});
    make(graph, op::sliceArray, selected, {array, index});
    make(graph, op::bitNot, feedback, {selected});

    require(simplify::normalizeGraph(graph, 4), "dynamic indexed array feedback did not trigger normalization");
    require(design.graphs().size() == 1, "an unreachable dynamic array element kept a false dependency");
    acyclic(graph);
}

void testMultiplyPrefixLoop() {
    Design design;
    auto& graph = design.createGraph("Top");
    const auto type = [](int32_t width) {
        return LogicalType{ValueType::Logic, width, false, LogicDomain::TwoState, {}};
    };
    const auto input = graph.createValue(graph.internSymbol("x"), type(1));
    const auto lhs = graph.createTemporaryValue(type(2));
    const auto rhs = graph.createTemporaryValue(type(2));
    const auto low = graph.createTemporaryValue(type(1));
    const auto product = graph.createValue(graph.internSymbol("product"), type(4));
    graph.bindInputPort("x", input);
    graph.bindOutputPort("product", product);
    const auto coefficient = make(graph, op::constant, rhs, {});
    graph.setAttr(coefficient, "constValue", std::string("2'b11"));
    make(graph, op::concat, lhs, {low, input});
    make(graph, op::mul, product, {lhs, rhs});
    const auto slice = make(graph, op::sliceStatic, low, {product});
    graph.setAttr(slice, "sliceStart", int64_t{0});
    graph.setAttr(slice, "sliceEnd", int64_t{0});

    require(simplify::normalizeGraph(graph, 4), "low product feedback did not trigger normalization");
    require(design.graphs().size() == 1, "upper product bits affected the low product prefix");
    acyclic(graph);
}

void testDynamicPackedWindow(OperationKind kind) {
    using slang::SVInt;
    Design design;
    auto& graph = design.createGraph("Top");
    const bool left = kind == op::shl;
    const bool slice = kind == op::sliceDynamic;
    const int32_t width = slice ? 2 : 4;
    const int32_t tapBit = left ? 0 : width - 1;
    const auto input = graph.createValue(graph.internSymbol("input"), 3, false);
    const auto offset = graph.createValue(graph.internSymbol("offset"), 3, false);
    const auto unknown = graph.createValue(graph.internSymbol("unknown"), 1, false);
    const auto unknownOffset = graph.createTemporaryValue(3, false);
    const auto amount = graph.createTemporaryValue(3, false);
    const auto full = graph.createTemporaryValue(4, false);
    const auto tap = graph.createTemporaryValue(1, false);
    const auto output = graph.createValue(graph.internSymbol("result"), width, false);
    graph.bindInputPort("input", input);
    graph.bindInputPort("offset", offset);
    graph.bindInputPort("unknown", unknown);
    graph.bindOutputPort("result", output);
    const auto constant = make(graph, op::constant, unknownOffset, {});
    graph.setAttr(constant, "constValue", std::string("3'bxxx"));
    make(graph, op::mux, amount, {unknown, unknownOffset, offset});
    if (left) make(graph, op::concat, full, {tap, input});
    else make(graph, op::concat, full, {input, tap});
    const auto shift = make(graph, kind, output, {full, amount});
    if (slice) graph.setAttr(shift, "sliceWidth", static_cast<int64_t>(width));
    const auto select = make(graph, op::sliceStatic, tap, {output});
    graph.setAttr(select, "sliceStart", static_cast<int64_t>(tapBit));
    graph.setAttr(select, "sliceEnd", static_cast<int64_t>(tapBit));

    require(simplify::normalizeGraph(graph, 4), "dynamic packed feedback did not trigger normalization");
    require(design.graphs().size() == 1, "disjoint dynamic bit windows remained in a feedback loop");
    acyclic(graph);

    grhsim_test::Oracle oracle(graph, {}, nullptr, true);
    const auto shiftBits = [&](const SVInt& bits, const SVInt& distance) {
        return (left ? bits.shl(distance) : bits.lshr(distance)).resize(width);
    };
    for (uint64_t inputBits = 0; inputBits < 8; ++inputBits) {
        const auto data = SVInt(3, inputBits, false);
        for (uint64_t offsetBits = 0; offsetBits <= 8; ++offsetBits) {
            const bool offsetIsUnknown = offsetBits == 8;
            const auto distance = offsetIsUnknown ? SVInt::createFillX(3, false) : SVInt(3, offsetBits, false);
            const auto provisional = SVInt(4, left ? inputBits : inputBits << 1, false);
            const auto feedback = shiftBits(provisional, distance).slice(tapBit, tapBit);
            const SVInt parts[]{left ? feedback : data, left ? data : feedback};
            const auto expected = shiftBits(SVInt::concat(parts), distance).toString(slang::LiteralBase::Hex, true, width);
            const auto observation = oracle.eval({{"input", inputBits}, {"offset", offsetBits & 7}, {"unknown", offsetIsUnknown}});
            require(observation.outputs.at("result") == expected,
                    "normalized dynamic bit window changed known, out-of-bounds or unknown-offset evaluation");
        }
    }
}

void makeTrueLoop(Design& design) {
    auto& graph = design.createGraph("Top");
    design.markAsTop("Top");
    const auto input = graph.createValue(graph.internSymbol("x"), 1, false);
    const auto left = graph.createValue(graph.internSymbol("left"), 1, false);
    const auto right = graph.createValue(graph.internSymbol("right"), 1, false);
    const auto result = graph.createValue(graph.internSymbol("y"), 1, false);
    graph.bindInputPort("x", input);
    graph.bindOutputPort("y", result);
    const auto producer = make(graph, op::bitXor, left, {input, right});
    graph.setAttr(producer, simplify::sourceAttr, std::vector<std::string>{"top.feedback"});
    graph.setMetadata(simplify::valueSourcesMetadata, std::vector<std::string>{"left", "top.left", "right", "top.right"});
    make(graph, op::bitNot, right, {left});
    make(graph, op::assign, result, {left});
}

void testTrueLoop() {
    Design design;
    makeTrueLoop(design);
    auto& graph = *design.findGraph("Top");
    require(simplify::normalizeGraph(graph, 4), "true loop did not trigger normalization");
    acyclic(graph);
    const auto fixed = graph.valueDef(graph.findValue("left"));
    require(graph.opKind(fixed) == simplify::fixedPoint, "true loop did not become a fixed-point operation");
    require(graph.opOperands(fixed).size() == 1 && graph.opResults(fixed).size() == 1,
            "fixed-point operation should expose exactly the live incoming and outgoing values");
    require(readAttribute<std::vector<std::string>>(graph, fixed, simplify::sourceAttr) ==
                std::vector<std::string>{"top.feedback"}, "fixed-point source annotation was dropped");
    const auto error = simplify::verifyFixedPoint(graph, fixed);
    require(error.empty(), error);
    require(!simplify::normalizeGraph(graph, 1), "normalization changed an already contracted graph");

    StoreJson store;
    const auto checkpoint = store.storeToString(design);
    require(checkpoint.has_value(), "cannot write fixed-point checkpoint");
    auto reread = Design::fromJsonString(*checkpoint);
    const auto& replay = *reread.findGraph("Top");
    const auto replayFixed = replay.valueDef(replay.findValue("left"));
    const auto replayError = simplify::verifyFixedPoint(replay, replayFixed);
    require(replayError.empty(), replayError);

    Design serial;
    makeTrueLoop(serial);
    simplify::normalizeGraph(*serial.findGraph("Top"), 1);
    require(store.storeToString(serial) == checkpoint, "thread count changed fixed-point checkpoint bytes");

    const auto bodyName = readAttribute<std::string>(graph, fixed, "bodyGraph").value();
    require(bodyName.starts_with("grhsim.simplify.fixedpoint.Top."),
            "fixed-point body did not use the simplify graph symbol prefix");
    auto& body = *design.findGraph(bodyName);
    require(graph.metadata(simplify::valueSourcesMetadata) == AttributeValue(std::vector<std::string>{"left", "top.left"}),
            "private value sources remained in outer graph");
    const auto origins = body.metadata(simplify::valueSourcesMetadata);
    require(origins && std::ranges::find(std::get<std::vector<std::string>>(*origins), "top.right") !=
                           std::get<std::vector<std::string>>(*origins).end(),
            "private value sources were lost from the body");
    const auto boundary = body.outputPorts().front().value;
    body.setValueLogicalType(boundary, {ValueType::Logic, 2, false, LogicDomain::FourState, {}});
    require(!simplify::verifyFixedPoint(graph, fixed).empty(), "fixed-point verifier accepted malformed boundary type");
}

} // namespace

int main() {
    try {
        testComponentBoundaries();
        testFalseLatchLoop();
        testFalseBitLoop();
        testFalseArrayLoop();
        testOrderedArrayOverwrite();
        testNarrowArrayIndex();
        testMultiplyPrefixLoop();
        testDynamicPackedWindow(op::shl);
        testDynamicPackedWindow(op::lShr);
        testDynamicPackedWindow(op::sliceDynamic);
        testTrueLoop();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
