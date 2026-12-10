#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "emit/grhsim_cpp.hpp"
#include "transform/activity_schedule.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

using namespace wolvrix::lib::core;
using namespace wolvrix::lib::transform;
namespace grh = wolvrix::lib::dialect::grh;

namespace {

int fail(const char *message, const Diagnostics *diagnostics = nullptr)
{
    std::cerr << "[emit-grhsim-cpp-state-order] " << message << '\n';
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

constexpr const char *harnessSource = R"cpp(
#include "grhsim_top.hpp"

#include <iostream>

int main()
{
    GrhSIM_top sim;
    sim.init();
    const auto check = [&](unsigned expected, unsigned expectedAlt, const char *step) {
        sim.eval();
        if (sim.result == expected && sim.result_alt == expectedAlt) {
            return true;
        }
        std::cerr << step << ": expected " << expected << ',' << expectedAlt << ", got "
                  << static_cast<unsigned>(sim.result) << ','
                  << static_cast<unsigned>(sim.result_alt) << '\n';
        return false;
    };

    sim.clock_a = false;
    sim.clock_b = true;
    sim.data_a = 0x11;
    sim.data_b = 0x22;
    sim.mask_a = 0x0f;
    sim.enable_extra = false;
    if (!check(0x4e, 0x4e, "initial state")) return 1;

    sim.clock_a = true;
    if (!check(0x41, 0x11, "clock_a rising alone")) return 1;

    sim.clock_b = false;
    if (!check(0x22, 0x12, "clock_b falling alone")) return 1;

    sim.clock_a = false;
    sim.clock_b = true;
    if (!check(0x22, 0x12, "opposite edges")) return 1;

    sim.data_a = 0x33;
    sim.data_b = 0x44;
    sim.clock_a = true;
    sim.clock_b = false;
    // Each full writer supplies the upper nibble. The masked writer wins
    // the overlap, but the two states use opposite event orders.
    if (!check(0x43, 0x34, "simultaneous events with extra writers disabled")) return 1;

    sim.enable_extra = true;
    if (!check(0x43, 0x34, "enable change without an edge")) return 1;

    sim.clock_a = false;
    sim.clock_b = true;
    if (!check(0x43, 0x34, "opposite edges with extra writers enabled")) return 1;

    sim.clock_a = true;
    sim.clock_b = false;
    // The first two clock_b writers clear the upper nibble. The last clock_b
    // writer overwrites the lower nibble set by the intervening clock_a writer.
    if (!check(0x04, 0x34, "simultaneous events with interleaved enabled writers")) return 1;

    return 0;
}
)cpp";

constexpr const char *harnessMakefile = R"make(
ifeq ($(origin CXX),default)
CXX := clang++
endif
include Makefile

.PHONY: check
check: state_order_check
	./state_order_check

state_order_check: state_order_check.cpp grhsim_top.hpp $(LIB)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(LDFLAGS) -o $@ state_order_check.cpp $(LIB) $(LDLIBS)
)make";

bool containsWrite(const std::filesystem::path &path, const std::string &name)
{
    const std::string marker = "// op " + name + " [";
    std::ifstream source(path);
    for (std::string line; std::getline(source, line);) {
        if (line.find(marker) != std::string::npos) return true;
    }
    return false;
}

int testStateOrder(bool splitOrderedWrites)
{
    Design design;
    auto &graph = design.createGraph("top");
    design.markAsTop("top");
    const auto value = [&](const std::string &name, int32_t width) {
        return graph.createValue(graph.internSymbol(name), width, false, ValueType::Logic);
    };
    const auto input = [&](const std::string &name, int32_t width) {
        const auto port = value(name, width);
        graph.bindInputPort(name, port);
        return port;
    };
    const auto clockA = input("clock_a", 1);
    const auto clockB = input("clock_b", 1);
    const auto dataA = input("data_a", 8);
    const auto dataB = input("data_b", 8);
    const auto maskA = input("mask_a", 8);
    const auto enableExtra = input("enable_extra", 1);

    const auto enabled = value("enabled", 1);
    const auto one = graph.createOperation(grh::op::constant, graph.internSymbol("one"));
    graph.addResult(one, enabled);
    graph.setAttr(one, "constValue", std::string("1'b1"));

    const auto state = [&](const std::string &name, const std::string &output) {
        const auto decl = graph.createOperation(grh::op::registerDecl, graph.internSymbol(name));
        grh::setStateLogicalType(graph, decl, graph.valueLogicalType(dataA));
        grh::setStateInitSpec(graph, decl, {{grh::InitKind::Constant, "8'h4e"}});
        const auto result = value(output, 8);
        const auto read = graph.createOperation(grh::op::registerReadPort, graph.internSymbol("read_" + name));
        graph.setAttr(read, "regSymbol", name);
        graph.addResult(read, result);
        graph.bindOutputPort(output, result);
    };
    state("state", "result");
    state("state_alt", "result_alt");

    const auto writer = [&](OperationKind kind, const std::string &name, const std::string &target,
                            std::initializer_list<ValueId> operands, const char *edge, int64_t order) {
        const auto op = graph.createOperation(kind, graph.internSymbol(name));
        for (const auto operand : operands) {
            graph.addOperand(op, operand);
        }
        graph.setAttr(op, "regSymbol", target);
        graph.setAttr(op, "eventEdge", std::vector<std::string>{edge});
        graph.setAttr(op, "writerOrder", order);
        return op;
    };
    const auto high = writer(grh::op::registerWriteMaskPort, "write_a", "state",
                             {enabled, dataA, maskA, clockA}, "posedge", INT64_C(0x100000000));
    const auto highAlt = writer(grh::op::registerWriteMaskPort, "write_b_alt", "state_alt",
                                {enabled, dataB, maskA, clockB}, "negedge", INT64_C(0x100000000));
    const auto low = writer(grh::op::registerWritePort, "write_b", "state",
                            {enabled, dataB, clockB}, "negedge", 1);
    const auto lowAlt = writer(grh::op::registerWritePort, "write_a_alt", "state_alt",
                               {enabled, dataA, clockA}, "posedge", 1);
    const auto earlyExtra = writer(grh::op::registerWriteMaskPort, "write_b_early", "state",
                                   {enableExtra, dataA, dataB, clockB}, "negedge", 2);
    const auto lateExtra = writer(grh::op::registerWriteMaskPort, "write_b_late", "state",
                                  {enableExtra, dataB, maskA, clockB}, "negedge", INT64_C(0x100000001));

    constexpr std::size_t splitWriterCount = 16385;
    constexpr std::size_t writersPerChunk = 2048;
    if (splitOrderedWrites) {
        const auto disabled = value("disabled", 1);
        const auto zero = graph.createOperation(grh::op::constant, graph.internSymbol("zero"));
        graph.addResult(zero, disabled);
        graph.setAttr(zero, "constValue", std::string("1'b0"));
        // Put write_a at the end of chunk 0 and write_b_late at the start of chunk 1.
        constexpr std::size_t writersBeforeHigh = writersPerChunk - 3;
        for (std::size_t i = 0; i < splitWriterCount - 6; ++i) {
            const int64_t order = i < writersBeforeHigh ? 3 + static_cast<int64_t>(i)
                                                        : INT64_C(0x100000002) + static_cast<int64_t>(i);
            writer(grh::op::registerWritePort, "disabled_write_" + std::to_string(i), "state",
                   {disabled, dataA, clockB}, "negedge", order);
        }
    }

    SessionStore session;
    PassManager manager;
    manager.options().session = &session;
    ActivityScheduleOptions scheduleOptions{.path = "top"};
    if (splitOrderedWrites) scheduleOptions.maxOpInCommitSupernode = splitWriterCount;
    manager.addPass(std::make_unique<ActivitySchedulePass>(scheduleOptions));
    PassDiagnostics passDiagnostics;
    if (!manager.run(design, passDiagnostics).success) {
        return fail("activity-schedule failed", &passDiagnostics);
    }
    const auto slot = session.find("top.activity_schedule.op_to_supernode");
    const auto *mapping = slot == session.end() ? nullptr :
        dynamic_cast<const SessionSlotValue<ActivityScheduleOpToSupernode> *>(slot->second.get());
    if (mapping == nullptr) {
        return fail("activity-schedule did not publish its operation mapping");
    }
    const auto group = [&](OperationId op) { return mapping->value.at(op.index - 1); };
    const auto posedgeGroup = group(high);
    const auto negedgeGroup = group(low);
    if (posedgeGroup == kInvalidActivitySupernodeId || negedgeGroup == kInvalidActivitySupernodeId ||
        posedgeGroup == negedgeGroup || group(highAlt) != negedgeGroup || group(lowAlt) != posedgeGroup ||
        group(earlyExtra) != negedgeGroup || group(lateExtra) != negedgeGroup) {
        return fail("expected interleaved writer orders across the two clock groups");
    }

    const auto outputDir = std::filesystem::path(WOLF_SV_EMIT_ARTIFACT_DIR) /
        (splitOrderedWrites ? "grhsim_cpp_state_order_split" : "grhsim_cpp_state_order");
    EmitOptions options;
    options.session = &session;
    options.outputDir = outputDir.string();
    options.attributes = {{"perf", "off"}, {"waveform", "off"}};
    EmitDiagnostics emitDiagnostics;
    wolvrix::lib::emit::EmitGrhSimCpp emitter(&emitDiagnostics);
    const auto emitted = emitter.emit(design, options);
    if (!emitted.success || emitDiagnostics.hasError()) {
        return fail("model emission failed", &emitDiagnostics);
    }

    if (splitOrderedWrites) {
        const auto chunkCount = std::ranges::count_if(emitted.artifacts, [](const std::string &artifact) {
            const auto name = std::filesystem::path(artifact).filename().string();
            return name.starts_with("grhsim_top_state_ordered_write_") && name.ends_with(".cpp");
        });
        constexpr std::ptrdiff_t expectedChunks = (splitWriterCount - 1) / writersPerChunk + 1;
        if (chunkCount != expectedChunks ||
            !containsWrite(outputDir / "grhsim_top_state_ordered_write_0.cpp", "write_a") ||
            !containsWrite(outputDir / "grhsim_top_state_ordered_write_1.cpp", "write_b_late")) {
            return fail("expected the conflicting writers in consecutive ordered-write chunks");
        }
    } else {
        std::ifstream eval(outputDir / "grhsim_top_eval.cpp");
        std::string line;
        while (std::getline(eval, line) && line != "void GrhSIM_top::commit_ordered_writes()") {
        }
        int eventChecks = 0;
        while (std::getline(eval, line) && line != "}") {
            if (line.find("grhsim_event_edge_kind::") != std::string::npos) {
                ++eventChecks;
            }
        }
        if (eventChecks != 5) {
            return fail("expected five event checks for six ordered writers");
        }
    }

    std::ofstream source(outputDir / "state_order_check.cpp");
    std::ofstream makefile(outputDir / "Harness.mk");
    source << harnessSource;
    makefile << harnessMakefile;
    source.close();
    makefile.close();
    if (!source || !makefile) {
        return fail("could not write the generated-model harness");
    }

    const std::string command = "make --no-print-directory -C " + quote(outputDir.string()) + " -f Harness.mk check";
    return std::system(command.c_str()) == 0 ? 0 : fail("generated-model harness failed");
}

} // namespace

int main()
{
    if (const int result = testStateOrder(false); result != 0) return result;
    return testStateOrder(true);
}
