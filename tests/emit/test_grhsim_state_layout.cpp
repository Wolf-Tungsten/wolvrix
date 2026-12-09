#include "../../lib/emit/grhsim_state_layout.hpp"

#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <initializer_list>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using namespace wolvrix::lib::core;
namespace grh = wolvrix::lib::dialect::grh;
namespace op = grh::op;
namespace layout = wolvrix::lib::emit::detail;

void check(bool condition, const char *message)
{
    if (!condition) {
        throw std::runtime_error(message);
    }
}

template <typename Action>
void rejects(Action action, const char *message)
{
    try {
        action();
    } catch (const std::invalid_argument &) {
        return;
    }
    throw std::runtime_error(message);
}

OperationId declare(Graph &graph, OperationKind kind, std::string_view name, const LogicalType &type)
{
    const auto id = graph.createOperation(kind, graph.internSymbol(name));
    grh::setStateLogicalType(graph, id, type);
    return id;
}

OperationId read(Graph &graph, OperationKind kind, std::string_view state,
                 ValueId result, std::initializer_list<ValueId> indices = {})
{
    const auto id = graph.createOperation(kind);
    graph.setAttr(id, kind == op::latchReadPort ? "latchSymbol" : "regSymbol", std::string(state));
    for (const auto index : indices) {
        graph.addOperand(id, index);
    }
    graph.addResult(id, result);
    return id;
}

OperationId write(Graph &graph, OperationKind kind, std::string_view state,
                  std::initializer_list<ValueId> operands, std::vector<std::string> edges, int64_t order)
{
    const auto id = graph.createOperation(kind);
    graph.setAttr(id, kind == op::latchWritePort ? "latchSymbol" : "regSymbol", std::string(state));
    graph.setAttr(id, "writerOrder", order);
    if (kind != op::latchWritePort) {
        graph.setAttr(id, "eventEdge", std::move(edges));
    }
    for (const auto operand : operands) {
        graph.addOperand(id, operand);
    }
    return id;
}

void testShapedState()
{
    Design design;
    auto &graph = design.createGraph("top");
    const LogicalType type{ValueType::Logic, 1752, false, LogicDomain::TwoState, {2, 3, 4}};
    const auto decl = declare(graph, op::registerDecl, "mem", type);
    grh::InitStep fill;
    fill.kind = grh::InitKind::Fill;
    fill.value = "73'h3";
    fill.start = 12;
    fill.count = 2;
    grh::InitStep fromFile;
    fromFile.kind = grh::InitKind::Readmem;
    fromFile.file = "mem.hex";
    fromFile.format = "hex";
    fromFile.start = 14;
    fromFile.count = 5;
    grh::InitStep random;
    random.kind = grh::InitKind::Random;
    random.start = 19;
    random.count = 5;
    random.seed = 25;
    grh::setStateInitSpec(graph, decl, {fill, fromFile, random});

    const auto first = graph.createValue(2, false);
    const auto second = graph.createValue(2, false);
    const auto third = graph.createValue(2, false);
    const auto enable = graph.createValue(1, false);
    const auto clock = graph.createValue(1, false);
    const auto reset = graph.createValue(1, false);
    const auto wholeRead = graph.createValue(type.width, false, ValueType::Logic, {}, LogicDomain::TwoState);
    const auto prefixRead = graph.createValue(LogicalType{ValueType::Logic, 876, false, LogicDomain::TwoState, {3, 4}});
    const auto leafRead = graph.createValue(73, false, ValueType::Logic, {}, LogicDomain::TwoState);
    const auto wholeReadOp = read(graph, op::registerReadPort, "mem", wholeRead);
    const auto prefixReadOp = read(graph, op::registerReadArrayPort, "mem", prefixRead, {first});
    const auto leafReadOp = read(graph, op::registerReadArrayPort, "mem", leafRead, {first, second, third});

    const auto wholeData = graph.createValue(type);
    const auto wholeMask = graph.createValue(type.width, false);
    const auto prefixData = graph.createValue(876, false, ValueType::Logic, {}, LogicDomain::TwoState);
    const auto innerData = graph.createValue(292, false, ValueType::Logic, {}, LogicDomain::TwoState);
    const auto innerMask = graph.createValue(292, false);
    const auto leafData = graph.createValue(73, false, ValueType::Logic, {}, LogicDomain::TwoState);
    const auto leafMask = graph.createValue(73, false);
    constexpr auto highOrder = std::numeric_limits<int64_t>::max();
    const auto wholeWrite = write(graph, op::registerWriteMaskPort, "mem",
                                  {enable, wholeData, wholeMask, clock}, {"posedge"}, highOrder);
    const auto fillWrite = write(graph, op::registerFillPort, "mem",
                                 {enable, leafData, reset}, {"negedge"}, 0);
    const auto prefixWrite = write(graph, op::registerWriteArrayPort, "mem",
                                   {enable, first, prefixData, clock}, {"posedge"}, 8193);
    const auto innerWrite = write(graph, op::registerWriteArrayMaskPort, "mem",
                                  {enable, first, second, innerData, innerMask, clock, reset},
                                  {"posedge", "negedge"}, int64_t{1} << 40);
    const auto leafWrite = write(graph, op::registerWriteArrayMaskPort, "mem",
                                 {enable, first, second, third, leafData, leafMask, reset},
                                 {"negedge"}, 81);

    const auto state = layout::readStateLayout(graph, decl);
    check(state.declaration == decl && state.symbol == "mem" && state.type == type &&
              state.isArray() && !state.isLatch(),
          "array declaration type or identity changed");
    check(state.rowWidth == 73 && state.rowCount == 24 &&
              state.rowStrides == std::vector<std::size_t>{12, 4, 1},
          "row-major geometry did not retain separate wide leaf rows");
    check(state.init.size() == 4 && state.init[0].kind == grh::InitKind::Fill &&
              state.init[0].value == "0" && state.init[1] == fill &&
              state.init[2] == fromFile && state.init[3] == random,
          "typed init steps lost their default, ordering or leaf ranges");
    check(state.firstRow({}) == 0 && state.firstRow(std::array<uint64_t, 1>{1}) == 12 &&
              state.firstRow(std::array<uint64_t, 2>{1, 2}) == 20 &&
              state.firstRow(std::array<uint64_t, 3>{1, 2, 3}) == 23,
          "prefix and full coordinates did not resolve to the first selected row");
    check(!state.firstRow(std::array<uint64_t, 2>{0, 3}) &&
              !state.firstRow(std::array<uint64_t, 1>{std::numeric_limits<uint64_t>::max()}) &&
              !state.firstRow(std::array<uint64_t, 4>{0, 0, 0, 0}),
          "invalid coordinate or excessive rank was accepted");

    const auto whole = layout::decodeStateRead(graph, wholeReadOp, state);
    check(whole.operation == wholeReadOp && whole.result == wholeRead && whole.indices.empty() && whole.rowCount == 24,
          "whole read did not preserve the flat view over all rows");
    const auto prefix = layout::decodeStateRead(graph, prefixReadOp, state);
    check(prefix.result == prefixRead && std::ranges::equal(prefix.indices, std::array{first}) &&
              prefix.rowCount == 12 && prefix.indices.data() == graph.opOperands(prefixReadOp).data(),
          "prefix read did not borrow its IR index or select all remaining rows");
    const auto leaf = layout::decodeStateRead(graph, leafReadOp, state);
    check(leaf.result == leafRead && std::ranges::equal(leaf.indices, std::array{first, second, third}) &&
              leaf.rowCount == 1,
          "full-index read did not select one leaf row");

    std::array writers{layout::decodeStateWrite(graph, wholeWrite, state),
                       layout::decodeStateWrite(graph, fillWrite, state),
                       layout::decodeStateWrite(graph, prefixWrite, state),
                       layout::decodeStateWrite(graph, innerWrite, state),
                       layout::decodeStateWrite(graph, leafWrite, state)};
    check(writers[0].operation == wholeWrite && writers[0].enable == enable && writers[0].data == wholeData &&
              writers[0].mask == wholeMask && writers[0].indices.empty() && writers[0].rowCount == 24 &&
              !writers[0].broadcast,
          "whole masked write lost its payload or selected span");
    check(writers[1].data == leafData && !writers[1].mask && writers[1].indices.empty() &&
              writers[1].rowCount == 24 && writers[1].broadcast,
          "fill did not broadcast exactly one leaf to all rows");
    check(writers[2].data == prefixData && !writers[2].mask &&
              std::ranges::equal(writers[2].indices, std::array{first}) &&
              writers[2].rowCount == 12 && !writers[2].broadcast,
          "unmasked prefix write selected the wrong block");
    const auto &masked = writers[3];
    check(masked.data == innerData && masked.mask == innerMask && masked.rowCount == 4 &&
              std::ranges::equal(masked.indices, std::array{first, second}) &&
              std::ranges::equal(masked.events, std::array{clock, reset}) && masked.eventEdges.size() == 2 &&
              masked.eventEdges[0] == "posedge" && masked.eventEdges[1] == "negedge" &&
              masked.indices.data() == graph.opOperands(innerWrite).data() + 1 &&
              masked.events.data() == graph.opOperands(innerWrite).data() + 5,
          "masked prefix write confused indices, data, mask and borrowed event tail");
    check(writers[4].data == leafData && writers[4].mask == leafMask &&
              std::ranges::equal(writers[4].indices, std::array{first, second, third}) &&
              writers[4].rowCount == 1,
          "masked full-index write did not select one leaf row");
    check(writers[0].writerOrder == highOrder && masked.writerOrder == (int64_t{1} << 40),
          "writerOrder was narrowed");
    std::ranges::sort(writers, {}, &layout::StateWritePort::writerOrder);
    check(writers[0].operation == fillWrite && writers[1].operation == leafWrite &&
              writers[2].operation == prefixWrite && writers[3].operation == innerWrite &&
              writers[4].operation == wholeWrite,
          "decoded mixed-event writes could not be ordered by writerOrder");
}

void testScalarState()
{
    Design design;
    auto &graph = design.createGraph("top");
    const LogicalType type{ValueType::Logic, 9, true, LogicDomain::FourState, {}};
    const auto reg = declare(graph, op::registerDecl, "reg", type);
    const auto latch = declare(graph, op::latch, "hold", type);
    const auto regResult = graph.createValue(type);
    const auto latchResult = graph.createValue(type);
    const auto data = graph.createValue(type);
    const auto mask = graph.createValue(9, false);
    const auto enable = graph.createValue(1, false);
    const auto clock = graph.createValue(1, false);
    const auto regRead = read(graph, op::registerReadPort, "reg", regResult);
    const auto latchRead = read(graph, op::latchReadPort, "hold", latchResult);
    const auto regWrite = write(graph, op::registerWritePort, "reg", {enable, data, clock}, {"posedge"}, 9);
    const auto latchWrite = write(graph, op::latchWritePort, "hold", {enable, data, mask}, {}, 6);
    const auto wrongWidth = graph.createValue(8, false);
    const auto badMask = write(graph, op::registerWriteMaskPort, "reg",
                               {enable, data, wrongWidth, clock}, {"posedge"}, 10);
    const auto missingOrder = graph.createOperation(op::registerWritePort);
    graph.addOperand(missingOrder, enable);
    graph.addOperand(missingOrder, data);
    graph.addOperand(missingOrder, clock);
    graph.setAttr(missingOrder, "regSymbol", std::string("reg"));
    graph.setAttr(missingOrder, "eventEdge", std::vector<std::string>{"posedge"});
    const auto wrongEdges = write(graph, op::registerWritePort, "reg",
                                  {enable, data, clock}, {"posedge", "negedge"}, 11);

    const auto scalar = layout::readStateLayout(graph, reg);
    const auto level = layout::readStateLayout(graph, latch);
    check(scalar.type == type && !scalar.isArray() && !scalar.isLatch() &&
              scalar.rowCount == 1 && scalar.rowWidth == 9 && scalar.rowStrides.empty() &&
              scalar.firstRow({}) == 0,
          "scalar register did not use a single unshaped storage slot");
    check(level.type == type && level.isLatch() && !level.isArray() &&
              level.init.size() == 1 && level.init[0].kind == grh::InitKind::Constant &&
              level.init[0].value == "x",
          "latch lost scalar state type or the four-state default");
    check(layout::decodeStateRead(graph, regRead, scalar).result == regResult &&
              layout::decodeStateRead(graph, latchRead, level).result == latchResult,
          "scalar read returned the wrong result");
    const auto writer = layout::decodeStateWrite(graph, regWrite, scalar);
    const auto latchWriter = layout::decodeStateWrite(graph, latchWrite, level);
    check(writer.enable == enable && writer.data == data && !writer.mask &&
              std::ranges::equal(writer.events, std::array{clock}) &&
              writer.eventEdges.size() == 1 && writer.eventEdges[0] == "posedge" &&
              writer.writerOrder == 9 && writer.rowCount == 1,
          "scalar register write decoded the wrong payload");
    check(latchWriter.enable == enable && latchWriter.data == data && latchWriter.mask == mask &&
              latchWriter.events.empty() && latchWriter.eventEdges.empty() &&
              latchWriter.writerOrder == 6 && latchWriter.rowCount == 1,
          "latch write did not keep its mask and empty event tail");
    rejects([&] { (void)layout::decodeStateWrite(graph, badMask, scalar); },
            "write accepted a mask with the wrong width");
    rejects([&] { (void)layout::decodeStateWrite(graph, missingOrder, scalar); },
            "write accepted a missing writerOrder");
    rejects([&] { (void)layout::decodeStateWrite(graph, wrongEdges, scalar); },
            "write accepted an event tail with the wrong edge count");
    rejects([&] { (void)layout::decodeStateWrite(graph, regWrite, level); },
            "write accepted the wrong state declaration");
}

} // namespace

int main()
{
    try {
        testShapedState();
        testScalarState();
    } catch (const std::exception &error) {
        std::cerr << "grhsim state layout: " << error.what() << '\n';
        return 1;
    }
}
