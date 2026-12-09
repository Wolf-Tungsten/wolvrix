#include "dialect/grh/builders.hpp"
#include "dialect/grh/comb_array_update.hpp"
#include "dialect/grh/ops.hpp"
#include "emit/grhsim_cpp.hpp"
#include "transform/activity_schedule.hpp"
#include "transform/verify.hpp"

#include <array>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace wolvrix::lib::core;
using namespace wolvrix::lib::transform;
namespace grh = wolvrix::lib::dialect::grh;

namespace {

constexpr const char *harnessSource = R"cpp(
#include "grhsim_top.hpp"

#include <array>
#include <cstdint>
#include <iostream>

using Leaf = std::array<std::uint64_t, 2>;

template <std::size_t Rows>
std::array<std::uint64_t, (Rows * 73 + 63) / 64> packState(const std::array<Leaf, Rows> &rows)
{
    std::array<std::uint64_t, (Rows * 73 + 63) / 64> words{};
    for (std::size_t row = 0; row < Rows; ++row) {
        for (std::size_t bit = 0; bit < 73; ++bit) {
            const auto offset = row * 73 + bit;
            words[offset / 64] |= ((rows[row][bit / 64] >> (bit % 64)) & 1) << (offset % 64);
        }
    }
    return words;
}

bool testState(GrhSIM_top &sim)
{
    sim.state_row_index = 1;
    sim.state_column = 1;
    const auto check = [&](const std::array<Leaf, 6> &rows, const char *step) {
        sim.eval();
        const auto prefix = std::array{rows[3], rows[4], rows[5]};
        if (sim.whole_state == packState(rows) && sim.prefix_state == packState(prefix) && sim.leaf_state == rows[4]) {
            return true;
        }
        std::cerr << step << ": wide whole, prefix or leaf read differs\n";
        return false;
    };
    std::array<Leaf, 6> initial{};
    initial[4] = {0x77, 0x88};
    if (!check(initial, "partial initialization")) return false;

    sim.state_clock = true;
    sim.write_whole = true;
    const std::array whole{Leaf{0x100, 0x11}, Leaf{0x200, 0x22}, Leaf{0x300, 0x33},
                           Leaf{0x400, 0x44}, Leaf{0x500, 0x55}, Leaf{0x600, 0x66}};
    if (!check(whole, "whole write")) return false;

    sim.state_clock = false;
    if (!check(whole, "opposite edge")) return false;
    sim.state_clock = true;
    sim.write_prefix = true;
    sim.write_leaf = true;
    const Leaf leaf{0xabc, 0x1aa};
    const std::array overlap{whole[0], whole[1], whole[2], Leaf{0x45a, 0x144}, leaf, Leaf{0x65a, 0x166}};
    if (!check(overlap, "overlapping whole, prefix mask and leaf writes")) return false;

    sim.state_clock = false;
    if (!check(overlap, "opposite edge after overlap")) return false;
    sim.state_clock = true;
    sim.write_fill = true;
    std::array<Leaf, 6> filled;
    filled.fill(leaf);
    if (!check(filled, "highest-priority fill")) return false;

    sim.state_clock = false;
    if (!check(filled, "opposite edge after fill")) return false;
    sim.state_clock = true;
    sim.write_whole = false;
    sim.write_fill = false;
    sim.state_row_index = 2;
    sim.eval();
    if (sim.whole_state != packState(filled) || sim.prefix_state != decltype(sim.prefix_state){} ||
        sim.leaf_state != Leaf{}) {
        std::cerr << "out-of-range state prefix or leaf access differs\n";
        return false;
    }
    sim.static_enable = true;
    sim.static_data = 0x5a;
    sim.static_clock = true;
    sim.eval();
    if (sim.static_rows != 0x005a) return false;
    sim.static_data = 0xc3;
    sim.static_clock = false;
    sim.eval();
    if (sim.static_rows != 0xc35a) return false;
    sim.static_enable = false;
    sim.static_clock = true;
    sim.eval();
    if (sim.static_rows != 0xc35a) return false;
    return true;
}

int main()
{
    using Row = std::array<std::uint64_t, 2>;
    const auto pack = [](std::uint64_t a, std::uint64_t b, std::uint64_t c, std::uint64_t d) -> Row {
        return {a | (b << 19) | (c << 38) | (d << 57), d >> 7};
    };
    GrhSIM_top sim;
    sim.init();
    sim.leaf = 0x7cdef;
    sim.row_index = {1, 0};
    sim.column = 3;
    sim.byte_index = 1;
    const auto check = [&](const Row &row, unsigned leaf, unsigned small, const char *step) {
        sim.eval();
        if (sim.selected_row == row && sim.selected_leaf == leaf && sim.small == small && sim.high_first == 0x1122) {
            return true;
        }
        std::cerr << step << ": row = " << sim.selected_row[0] << ", " << sim.selected_row[1]
                  << ", leaf = " << sim.selected_leaf << ", small = " << sim.small << '\n';
        return false;
    };

    if (!check(pack(0x55555, 0x66666, 0x77777, 0x12345), 0x12345, 0x22, "base")) return 1;
    sim.update_leaf = true;
    if (!check(pack(0x55555, 0x66666, 0x77777, 0x7cdef), 0x7cdef, 0x33, "leaf update")) return 1;
    sim.update_row = true;
    if (!check(pack(0x11111, 0x22222, 0x33333, 0x44444), 0x44444, 0x33, "prefix overwrites leaf")) return 1;
    sim.update_all = true;
    if (!check(pack(0x55555, 0x66666, 0x77777, 0x12345), 0x12345, 0x33, "whole overwrites prefix")) return 1;
    sim.row_index = {1, 1};
    if (!check({}, 0, 0x33, "wide index out of bounds")) return 1;
    sim.update_row = false;
    sim.update_all = false;
    sim.row_index = {1, 0};
    sim.column = 4;
    sim.byte_index = 3;
    if (!check(pack(0x55555, 0x66666, 0x77777, 0x12345), 0, 0, "out of bounds updates skipped")) return 1;
    sim.column = 0;
    sim.byte_index = 0;
    if (!check(pack(0x7cdef, 0x66666, 0x77777, 0x12345), 0x7cdef, 0x33, "valid index restored")) return 1;
    return testState(sim) ? 0 : 1;
}
)cpp";

constexpr const char *harnessMakefile = R"make(
ifeq ($(origin CXX),default)
CXX := clang++
endif
include Makefile

.PHONY: check
check: arrays_check
	./arrays_check

arrays_check: arrays_check.cpp grhsim_top.hpp $(LIB)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(LDFLAGS) -o $@ arrays_check.cpp $(LIB) $(LDLIBS)
)make";

int fail(const char *message, const Diagnostics *diagnostics = nullptr)
{
    std::cerr << "[emit-grhsim-cpp-arrays] " << message << '\n';
    if (diagnostics != nullptr) {
        for (const auto &diagnostic : diagnostics->messages()) {
            std::cerr << diagnostic.message << '\n';
        }
    }
    return 1;
}

std::string quote(const std::string &text)
{
    std::string quoted = "'";
    for (const char c : text) {
        quoted += c == '\'' ? "'\\''" : std::string(1, c);
    }
    return quoted + "'";
}

} // namespace

int main()
{
    Design design;
    auto &graph = design.createGraph("top");
    design.markAsTop("top");
    const auto value = [&](int32_t width, std::vector<int64_t> shape = {}) {
        return graph.createValue(LogicalType{ValueType::Logic, width, false, LogicDomain::TwoState, std::move(shape)});
    };
    const auto input = [&](const char *name, int32_t width) {
        const auto port = value(width);
        graph.bindInputPort(name, port);
        return port;
    };
    const auto constant = [&](int32_t width, const char *bits) {
        const auto result = value(width);
        const auto op = graph.createOperation(grh::op::constant);
        graph.addResult(op, result);
        graph.setAttr(op, "constValue", std::string(bits));
        return result;
    };
    const auto output = [&](const char *name, OperationKind kind, std::initializer_list<ValueId> operands,
                            int32_t width, std::vector<int64_t> shape = {}) {
        const auto result = value(width, std::move(shape));
        const auto op = graph.createOperation(kind);
        for (const auto operand : operands) graph.addOperand(op, operand);
        graph.addResult(op, result);
        graph.bindOutputPort(name, result);
        return op;
    };

    const auto rowIndex = input("row_index", 80);
    const auto column = input("column", 3);
    const auto byteIndex = input("byte_index", 2);
    const auto leaf = input("leaf", 19);
    const auto updateLeaf = input("update_leaf", 1);
    const auto updateRow = input("update_row", 1);
    const auto updateAll = input("update_all", 1);
    const auto row0 = grh::createArray(graph, std::array{
        constant(19, "19'h11111"), constant(19, "19'h22222"), constant(19, "19'h33333"), constant(19, "19'h44444")});
    const auto row1 = grh::createArray(graph, std::array{
        constant(19, "19'h55555"), constant(19, "19'h66666"), constant(19, "19'h77777"), constant(19, "19'h12345")});
    const auto base = grh::createArray(graph, std::array{row0, row1});
    const std::array leafIndices{rowIndex, column};
    const std::array rowIndices{rowIndex};
    const auto updated = grh::createCombArrayUpdate(graph, base, std::array{
        grh::CombArrayUpdateEntry{updateLeaf, leafIndices, leaf},
        grh::CombArrayUpdateEntry{updateRow, rowIndices, row0},
        grh::CombArrayUpdateEntry{updateAll, {}, base}});
    output("selected_row", grh::op::sliceArray, {updated, rowIndex}, 76, {4});
    output("selected_leaf", grh::op::sliceArray, {updated, rowIndex, column}, 19);

    const auto low = constant(8, "8'h11");
    const auto high = constant(8, "8'h22");
    const auto replacement = constant(8, "8'h33");
    const auto bytes = grh::createArray(graph, std::array{low, high, replacement});
    const std::array byteIndices{byteIndex};
    const auto updatedBytes = grh::createCombArrayUpdate(graph, bytes,
        std::array{grh::CombArrayUpdateEntry{updateLeaf, byteIndices, replacement}});
    output("small", grh::op::sliceArray, {updatedBytes, byteIndex}, 8);
    output("high_first", grh::op::concat, {low, high}, 16);

    const auto state = graph.createOperation(grh::op::registerDecl, graph.internSymbol("rows"));
    grh::setStateLogicalType(graph, state, LogicalType{ValueType::Logic, 438, false, LogicDomain::TwoState, {2, 3}});
    grh::setStateInitSpec(graph, state, {
        {.kind = grh::InitKind::Fill, .value = "73'h088" "0000000000000077", .start = 4, .count = 1}});
    const auto stateRowIndex = input("state_row_index", 2);
    const auto stateColumn = input("state_column", 2);
    const auto clock = input("state_clock", 1);
    const auto stateRead = [&](const char *name, OperationKind kind, std::initializer_list<ValueId> indices,
                               int32_t width, std::vector<int64_t> shape = {}) {
        graph.setAttr(output(name, kind, indices, width, std::move(shape)), "regSymbol", std::string("rows"));
    };
    stateRead("whole_state", grh::op::registerReadPort, {}, 438, {2, 3});
    stateRead("prefix_state", grh::op::registerReadArrayPort, {stateRowIndex}, 219, {3});
    stateRead("leaf_state", grh::op::registerReadArrayPort, {stateRowIndex, stateColumn}, 73);

    const auto firstStateRow = grh::createArray(graph, std::array{
        constant(73, "73'h011" "0000000000000100"),
        constant(73, "73'h022" "0000000000000200"),
        constant(73, "73'h033" "0000000000000300")});
    const auto secondStateRow = grh::createArray(graph, std::array{
        constant(73, "73'h044" "0000000000000400"),
        constant(73, "73'h055" "0000000000000500"),
        constant(73, "73'h066" "0000000000000600")});
    const auto wholeData = grh::createArray(graph, std::array{firstStateRow, secondStateRow});
    const auto maskedData = constant(73, "73'h100" "000000000000005a");
    const auto maskedBits = constant(73, "73'h100" "00000000000000ff");
    const auto prefixData = grh::createArray(graph, std::array{maskedData, maskedData, maskedData});
    const auto prefixMask = grh::createArray(graph, std::array{maskedBits, maskedBits, maskedBits});
    const auto leafData = constant(73, "73'h1aa" "0000000000000abc");
    const auto stateWrite = [&](OperationKind kind, std::initializer_list<ValueId> operands, int64_t order) {
        const auto op = graph.createOperation(kind);
        for (const auto operand : operands) graph.addOperand(op, operand);
        graph.addOperand(op, clock);
        graph.setAttr(op, "regSymbol", std::string("rows"));
        graph.setAttr(op, "eventEdge", std::vector<std::string>{"posedge"});
        graph.setAttr(op, "writerOrder", order);
    };
    stateWrite(grh::op::registerFillPort, {input("write_fill", 1), leafData}, 40);
    stateWrite(grh::op::registerWriteArrayMaskPort,
               {input("write_prefix", 1), stateRowIndex, prefixData, prefixMask}, 20);
    stateWrite(grh::op::registerWritePort, {input("write_whole", 1), wholeData}, 10);
    stateWrite(grh::op::registerWriteArrayPort,
               {input("write_leaf", 1), stateRowIndex, stateColumn, leafData}, 30);

    const auto staticState = graph.createOperation(grh::op::registerDecl, graph.internSymbol("static_state"));
    grh::setStateLogicalType(graph, staticState,
                            LogicalType{ValueType::Logic, 16, false, LogicDomain::TwoState, {2}});
    graph.setAttr(output("static_rows", grh::op::registerReadPort, {}, 16, {2}),
                  "regSymbol", std::string("static_state"));
    const auto staticEnable = input("static_enable", 1);
    const auto staticData = input("static_data", 8);
    const auto staticClock = input("static_clock", 1);
    for (int64_t index = 0; index < 2; ++index) {
        const auto row = constant(1, index == 0 ? "1'b0" : "1'b1");
        const auto writer = graph.createOperation(grh::op::registerWriteArrayPort);
        for (const auto operand : {staticEnable, row, staticData, staticClock}) graph.addOperand(writer, operand);
        graph.setAttr(writer, "regSymbol", std::string("static_state"));
        graph.setAttr(writer, "eventEdge", std::vector<std::string>{index == 0 ? "posedge" : "negedge"});
        graph.setAttr(writer, "writerOrder", index);
    }

    SessionStore session;
    PassManager manager;
    manager.options().session = &session;
    manager.addPass(std::make_unique<GrhVerifyPass>());
    manager.addPass(std::make_unique<ActivitySchedulePass>(ActivityScheduleOptions{.path = "top"}));
    PassDiagnostics passDiagnostics;
    if (!manager.run(design, passDiagnostics).success) return fail("schedule failed", &passDiagnostics);

    const auto outputDir = std::filesystem::path(WOLF_SV_EMIT_ARTIFACT_DIR) / "grhsim_cpp_arrays";
    EmitOptions options;
    options.session = &session;
    options.outputDir = outputDir.string();
    options.attributes = {{"perf", "off"}, {"waveform", "off"}};
    EmitDiagnostics emitDiagnostics;
    wolvrix::lib::emit::EmitGrhSimCpp emitter(&emitDiagnostics);
    wolvrix::lib::emit::GrhSimExecutionPlan plan;
    if (!emitter.analyzeExecutionPlan(design, options, plan).success ||
        plan.orderedWritesByState.size() != 1 || plan.orderedWritesByState.front().size() != 4) {
        return fail("only the overlapping array writers require an ordered commit", &emitDiagnostics);
    }
    if (!emitter.emit(design, options).success || emitDiagnostics.hasError()) {
        return fail("model emission failed", &emitDiagnostics);
    }

    std::ofstream source(outputDir / "arrays_check.cpp");
    std::ofstream makefile(outputDir / "Harness.mk");
    source << harnessSource;
    makefile << harnessMakefile;
    source.close();
    makefile.close();
    if (!source || !makefile) return fail("could not write the generated-model harness");

    const std::string command = "make --no-print-directory -C " + quote(outputDir.string()) + " -f Harness.mk check";
    return std::system(command.c_str()) == 0 ? 0 : fail("generated-model harness failed");
}
