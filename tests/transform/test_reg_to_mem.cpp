#include "core/attributes.hpp"
#include "core/detail/repcut_pgo_provenance.hpp"
#include "core/grh_binary.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "emit/grhsim_cpp.hpp"
#include "transform/accumulate_sink.hpp"
#include "transform/activity_schedule.hpp"
#include "transform/pass_factory.hpp"
#include "transform/reg_to_mem.hpp"
#include "transform/verify.hpp"

#include <array>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <utility>

using namespace wolvrix::lib::core;
using namespace wolvrix::lib::transform;
namespace grh = wolvrix::lib::dialect::grh;
namespace ops = grh::op;

namespace {

void check(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}

LogicalType logic(int32_t width, std::vector<int64_t> shape = {})
{
    return {ValueType::Logic, width, false, LogicDomain::TwoState, std::move(shape)};
}

ValueId expression(Graph& graph, OperationKind kind, const LogicalType& type, std::span<const ValueId> inputs = {})
{
    const auto id = graph.createTemporaryOperation(kind);
    for (const auto value : inputs) graph.addOperand(id, value);
    const auto result = graph.createTemporaryValue(type);
    graph.addResult(id, result);
    return result;
}

ValueId literal(Graph& graph, int32_t width, std::string value)
{
    const auto result = expression(graph, ops::constant, logic(width));
    graph.setAttr(graph.valueDef(result), "constValue", std::move(value));
    return result;
}

ValueId input(Graph& graph, std::string_view name, int32_t width)
{
    const auto result = graph.createValue(logic(width));
    graph.bindInputPort(name, result);
    return result;
}

ValueId read(Graph& graph, std::string name)
{
    const auto result = expression(graph, ops::registerReadPort, logic(8));
    graph.setAttr(graph.valueDef(result), "regSymbol", std::move(name));
    return result;
}

OperationId write(Graph& graph, OperationKind kind, std::string name, int64_t order,
                  std::vector<std::string> edges, std::span<const ValueId> inputs)
{
    const auto result = graph.createTemporaryOperation(kind);
    for (const auto value : inputs) graph.addOperand(result, value);
    graph.setAttr(result, "regSymbol", std::move(name));
    graph.setAttr(result, "writerOrder", order);
    graph.setAttr(result, "eventEdge", std::move(edges));
    return result;
}

struct Fixture {
    Design design;
    Graph& graph;
    ValueId select, wideSelect, packed, array, extraRead, lookup, bounded, unbounded, truncated, domainCast;
    ValueId padded, overlap;
    ValueId enable, data, clock, alternate, mask;
    OperationId first, second, third, fill;

    Fixture()
        : graph(design.createGraph("top"))
    {
        design.markAsTop("top");
        select = input(graph, "select", 2);
        wideSelect = input(graph, "wide_select", 3);
        auto fourStateType = logic(2);
        fourStateType.domain = LogicDomain::FourState;
        const auto fourStateSelect = graph.createValue(fourStateType);
        graph.bindInputPort("four_state_select", fourStateSelect);
        enable = input(graph, "enable", 1);
        clock = input(graph, "clock", 1);
        alternate = input(graph, "alternate", 1);
        data = input(graph, "data", 8);
        mask = literal(graph, 8, "8'h0f");
        std::array<ValueId, 5> rows;
        for (std::size_t i = 0; i < rows.size(); ++i) {
            auto name = "row_" + std::to_string(i);
            const auto declaration = graph.createOperation(ops::registerDecl, graph.internSymbol(name));
            grh::setStateLogicalType(graph, declaration, logic(8));
            if (i != 2) grh::setStateInitSpec(graph, declaration,
                {{grh::InitKind::Constant, "8'd" + std::to_string(i + 17)}});
            rows[i] = read(graph, std::move(name));
        }

        first = write(graph, ops::registerWritePort, "row_1", 50, {"posedge"},
                      std::array{enable, data, clock});
        second = write(graph, ops::registerWriteMaskPort, "row_1", 75, {"negedge", "posedge"},
                       std::array{enable, literal(graph, 8, "8'ha5"), mask, alternate, clock});
        third = write(graph, ops::registerWritePort, "row_3", 1, {"negedge"},
                      std::array{enable, data, clock});
        fill = write(graph, ops::registerFillPort, "row_0", 1, {"posedge"},
                     std::array{enable, data, alternate});
        graph.setAttr(second, "firrtl.clockOperand", int64_t{4});

        array = expression(graph, ops::arrayCreate, logic(32, {4}), std::span{rows}.first(4));
        packed = expression(graph, ops::concat, logic(32), std::array{rows[3], rows[2], rows[1], rows[0]});
        lookup = expression(graph, ops::sliceArray, logic(8), std::array{array, select});
        const auto shaped = expression(graph, ops::assign, logic(32, {4}), std::array{packed});
        const auto outOfRange = expression(graph, ops::sliceArray, logic(8), std::array{shaped, wideSelect});
        graph.bindOutputPort("array_bounds", outOfRange);
        const auto step = literal(graph, 5, "5'd8");
        const auto offset = expression(graph, ops::mul, logic(5), std::array{step, select});
        const auto truncatedOffset = expression(graph, ops::mul, logic(4), std::array{select, step});
        const auto wideOffset = expression(graph, ops::shl, logic(6),
                                           std::array{wideSelect, literal(graph, 3, "3'd3")});
        const auto twoStateOffset = expression(graph, ops::mul, logic(5), std::array{step, fourStateSelect});
        const auto dynamic = [&](ValueId index) {
            const auto value = expression(graph, ops::sliceDynamic, logic(8), std::array{packed, index});
            graph.setAttr(graph.valueDef(value), "sliceWidth", int64_t{8});
            return value;
        };
        bounded = dynamic(offset);
        unbounded = dynamic(wideOffset);
        truncated = dynamic(truncatedOffset);
        domainCast = dynamic(twoStateOffset);
        padded = expression(graph, ops::concat, logic(48),
                             std::array{rows[3], rows[3], rows[2], rows[1], rows[0], rows[0]});
        overlap = expression(graph, ops::arrayCreate, logic(32, {4}), std::span{rows}.last(4));
        extraRead = read(graph, "row_1");
        graph.bindOutputPort("packed", packed);
        graph.bindOutputPort("selected", lookup);
        graph.bindOutputPort("bounded", bounded);
        graph.bindOutputPort("unbounded", unbounded);
        graph.bindOutputPort("truncated", truncated);
        graph.bindOutputPort("domain_cast", domainCast);
        graph.bindOutputPort("extra", extraRead);
        graph.bindOutputPort("padded", padded);
        graph.bindOutputPort("overlap", overlap);
    }
};

PassManagerResult run(PassManager& manager, Design& design)
{
    PassDiagnostics diagnostics;
    auto result = manager.run(design, diagnostics);
    if (!result.success) {
        for (const auto& diagnostic : diagnostics.messages())
            std::cerr << '[' << diagnostic.passName << "] " << diagnostic.message << '\n';
    }
    check(result.success, "pass pipeline failed");
    return result;
}

void emit(Design& design, const std::filesystem::path& output)
{
    SessionStore session;
    PassManager manager;
    manager.options().session = &session;
    manager.addPass(std::make_unique<ActivitySchedulePass>(ActivityScheduleOptions{.path = "top"}));
    run(manager, design);
    EmitOptions options;
    options.session = &session;
    options.outputDir = output.string();
    options.attributes = {{"perf", "off"}, {"waveform", "off"}};
    EmitDiagnostics diagnostics;
    wolvrix::lib::emit::EmitGrhSimCpp emitter(&diagnostics);
    const auto result = emitter.emit(design, options);
    if (!result.success) {
        for (const auto& diagnostic : diagnostics.messages()) std::cerr << diagnostic.message << '\n';
    }
    check(result.success, "GrhSIM emission failed");
}

std::string simulate(const std::filesystem::path& model)
{
    std::ofstream(model / "trace.cpp") << R"cpp(
#include "grhsim_top.hpp"

#include <iostream>

int main()
{
    GrhSIM_top sim;
    sim.init();
    for (unsigned i = 0; i < 80; ++i)
    {
        sim.enable = i > 0 && i % 7 != 1;
        sim.clock = (i / 2) % 2;
        sim.alternate = (i / 3) % 2;
        sim.data = i * 21;
        sim.select = (i / 3) % 4;
        sim.wide_select = i % 8;
        sim.four_state_select = (i / 2) % 4;
        sim.eval();
        if ((i == 0 && sim.packed != 0x14001211u) || (i == 2 && sim.extra != 0x25u) ||
            (i == 6 && sim.extra != 0x75u)) return 2;
        std::cout << sim.packed << ' ' << +sim.selected << ' ' << +sim.bounded << ' '
                  << +sim.unbounded << ' ' << +sim.truncated << ' ' << +sim.array_bounds << ' '
                  << +sim.domain_cast << ' ' << +sim.extra << ' ' << sim.padded << ' ' << sim.overlap << '\n';
    }
}
)cpp";
    std::ofstream(model / "Trace.mk") << R"make(
ifeq ($(origin CXX),default)
CXX := clang++
endif
include Makefile

.PHONY: check
check: trace
	./trace > trace.log

trace: trace.cpp grhsim_top.hpp $(LIB)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(LDFLAGS) -o $@ trace.cpp $(LIB) $(LDLIBS)
)make";
    std::string escaped;
    for (const char c : model.string()) escaped += c == '\'' ? "'\\''" : std::string(1, c);
    const auto command = "make --no-print-directory -C '" + escaped + "' -f Trace.mk check";
    check(std::system(command.c_str()) == 0, "generated simulator failed");
    std::ifstream stream(model / "trace.log");
    return {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
}

constexpr std::string_view kReport = "reg-to-mem.report";

std::vector<RegToMemGraphReport> analyze(Design& design, bool keepDeclared, bool rewrite = false)
{
    SessionStore session;
    PassManager manager;
    manager.options().keepDeclaredSymbols = keepDeclared;
    manager.options().session = &session;
    manager.addPass(std::make_unique<RegToMemPass>(
        RegToMemOptions{.analyzeOnly = !rewrite, .reportSessionKey = std::string(kReport)}));
    if (rewrite) manager.addPass(std::make_unique<GrhVerifyPass>());
    const auto result = run(manager, design);
    check(rewrite || !result.changed, "inventory mutated the graph");
    return requireSessionValue<std::vector<RegToMemGraphReport>>(&session, kReport);
}

void testRewrite()
{
    Fixture fixture;
    input(fixture.graph, "_op_0", 1);
    const std::filesystem::path output = WOLV_REG_TO_MEM_ARTIFACT_DIR;
    auto baseline = fixture.design.clone();
    emit(baseline, output / "reference");

    const auto stats = analyze(fixture.design, true);
    check(stats.size() == 1 && stats.front().arrayAnchors == 2 && stats.front().concatAnchors == 2 &&
          stats.front().indexedAnchors == 2 && stats.front().repeatedOrPaddedAnchors == 1 &&
          stats.front().selectedGroups == 1 && stats.front().selectedRows == 4 &&
          stats.front().indexedLookups == 2 && stats.front().overlappingGroups == 1,
          "unexpected anchor census");
    std::string error;
    auto transform = makePass("reg-to-mem", {}, error);
    check(bool(transform), "reg-to-mem is missing from the factory");
    PassManager manager;
    manager.addPass(std::make_unique<GrhVerifyPass>());
    manager.addPass(std::move(transform));
    manager.addPass(std::make_unique<GrhVerifyPass>());
    check(run(manager, fixture.design).changed, "expected register conversion");
    auto& graph = fixture.graph;
    const auto base = graph.valueDef(fixture.packed);
    check(graph.opKind(base) == ops::registerReadPort, "packed output lost its whole-state view");
    const auto target = readAttribute<std::string>(graph, base, "regSymbol").value();
    check(target != "_op_0", "generated state name collided with a graph port");
    const auto declaration = graph.findOperation(target);
    check(grh::stateLogicalType(graph, declaration) == logic(32, {4}), "wrong declaration geometry");
    const auto init = grh::explicitStateInitSpec(graph, declaration);
    check(init.size() == 3 && init[0].value == "8'd17" && init[0].start == 0 &&
          init[1].value == "8'd18" && init[1].start == 1 &&
          init[2].value == "8'd20" && init[2].start == 3, "row initializers moved");
    check(!graph.findOperation("row_0") && !graph.findOperation("row_3") && graph.findOperation("row_4"),
          "wrong declarations removed");
    for (const auto result : {fixture.lookup, fixture.bounded, fixture.extraRead}) {
        check(graph.opKind(graph.valueDef(result)) == ops::registerReadArrayPort, "expected indexed state read");
    }
    for (const auto result : {fixture.unbounded, fixture.truncated, fixture.domainCast}) {
        check(graph.opKind(graph.valueDef(result)) == ops::sliceDynamic, "unsafe dynamic slice was lowered");
    }
    check(graph.opKind(graph.valueDef(fixture.overlap)) == ops::arrayCreate &&
          graph.opKind(graph.valueDef(fixture.padded)) == ops::concat, "aliased layouts lost their original order");
    const auto masked = graph.opOperands(fixture.second);
    check(graph.opKind(fixture.second) == ops::registerWriteArrayMaskPort &&
          masked.size() == 6 && masked[0] == fixture.enable && masked[3] == fixture.mask &&
          masked[4] == fixture.alternate && masked[5] == fixture.clock &&
          grh::firstEventOperandIndex(graph, fixture.second) == 4 &&
          readAttribute<int64_t>(graph, fixture.second, "firrtl.clockOperand") == 5 &&
          readAttribute<int64_t>(graph, fixture.first, "writerOrder") <
              readAttribute<int64_t>(graph, fixture.second, "writerOrder") &&
          graph.opKind(fixture.fill) == ops::registerWriteArrayPort,
          "write operands or priorities changed");
    check(!run(manager, fixture.design).changed, "second application should reach a fixed point");
    emit(fixture.design, output / "converted");
    const auto before = simulate(output / "reference");
    const auto after = simulate(output / "converted");
    check(!before.empty() && before == after, "pre- and post-conversion simulator traces differ");
}

void testProtection()
{
    Fixture fixture;
    const auto decl = fixture.graph.findOperation("row_0");
    fixture.graph.addDeclaredSymbol(fixture.graph.operationSymbol(decl));
    check(analyze(fixture.design, true).front().selectedGroups == 1 &&
          analyze(fixture.design, true).front().unsupportedGroups == 1,
          "declared row must protect its group");
    check(analyze(fixture.design, false).front().selectedRows == 4 &&
          analyze(fixture.design, false).front().unsupportedGroups == 0,
          "declaration-preservation override must allow grouping");

    fixture.graph.setAttr(fixture.first, kAccumulateAttr, true);
    check(analyze(fixture.design, false).front().selectedGroups == 0, "banked writer was grouped");
    fixture.graph.eraseAttr(fixture.first, kAccumulateAttr);

    auto& external = fixture.design.createGraph("external");
    const auto xmr = external.createTemporaryOperation(ops::xmrRead);
    external.setAttr(xmr, "xmrPath", std::string("top.row_1"));
    check(analyze(fixture.design, false).front().selectedGroups == 0, "XMR target was grouped");
}

void testPgoProvenance()
{
    Fixture fixture;
    auto& graph = fixture.graph;
    constexpr auto key = wolvrix::lib::core::detail::repcut_pgo::kOperationIdentityAttr;
    for (std::size_t row = 0; row < 4; ++row) {
        const auto declaration = graph.findOperation("row_" + std::to_string(row));
        graph.addDeclaredSymbol(graph.operationSymbol(declaration));
        graph.setAttr(declaration, key, static_cast<int64_t>(row));
    }
    const auto packed = graph.valueDef(fixture.packed);
    const auto lookup = graph.valueDef(fixture.lookup);
    graph.setAttr(packed, key, int64_t{91});
    graph.setAttr(lookup, key, int64_t{92});
    graph.setAttr(fixture.second, key, int64_t{93});

    const auto report = analyze(fixture.design, false, true);
    check(report.front().selectedGroups == 1 && report.front().selectedRows == 4 &&
          report.front().indexedLookups == 2, "PGO identity blocked declared storage conversion");
    check(graph.opKind(packed) == ops::registerReadPort && graph.opKind(lookup) == ops::registerReadArrayPort &&
          graph.opKind(fixture.second) == ops::registerWriteArrayMaskPort &&
          readAttribute<int64_t>(graph, packed, key) == 91 && readAttribute<int64_t>(graph, lookup, key) == 92 &&
          readAttribute<int64_t>(graph, fixture.second, key) == 93, "converted operation lost its PGO identity");
    const auto storage = graph.findOperation(readAttribute<std::string>(graph, packed, "regSymbol").value());
    check(!graph.opAttrRange(storage).find(key), "merged state inherited a scalar declaration identity");
}

void inventory(const std::filesystem::path& path, bool rewrite)
{
    auto design = wolvrix::lib::store::loadDesignBinaryFile(path);
    for (const auto& report : analyze(design, false, rewrite)) {
        std::cout << report.graph << " array=" << report.arrayAnchors << " concat=" << report.concatAnchors
                  << " indexed=" << report.indexedAnchors << " repeated_or_padded=" << report.repeatedOrPaddedAnchors
                  << " unsupported=" << report.unsupportedGroups << " overlaps=" << report.overlappingGroups
                  << " selected=" << report.selectedGroups << " rows=" << report.selectedRows
                  << " direct_lookups=" << report.indexedLookups << '\n';
        for (const auto& group : report.examples)
            std::cout << group.rows << " x " << group.rowWidth << ' ' << group.firstRow << " -> " << group.lastRow << '\n';
    }
}

} // namespace

int main(int argc, char** argv)
{
    try {
        if (argc >= 2) {
            const bool rewrite = argc == 3 && std::string_view(argv[2]) == "--rewrite";
            if (argc != 2 && !rewrite) throw std::runtime_error("usage: transform-reg-to-mem [checkpoint [--rewrite]]");
            inventory(argv[1], rewrite);
        } else {
            testProtection();
            testPgoProvenance();
            testRewrite();
        }
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
