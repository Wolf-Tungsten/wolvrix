#include "core/transform.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "emit/grhsim_cpp.hpp"
#include "emit/grhsim_repcut_package.hpp"
#include "transform/activity_schedule.hpp"
#include "transform/repcut.hpp"
#include "transform/verify.hpp"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace wolvrix::lib::core;
using namespace wolvrix::lib::transform;
namespace grh = wolvrix::lib::dialect::grh;
namespace op = grh::op;
namespace emit = wolvrix::lib::emit;
namespace fs = std::filesystem;

std::string quote(std::string_view text)
{
    std::string result = "'";
    for (char character : text) {
        if (character == '\'') result += "'\\''";
        else result += character;
    }
    return result + "'";
}

std::string readFile(const fs::path &path)
{
    std::ifstream file(path);
    if (!file) throw std::runtime_error("cannot read " + path.string());
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

void requireSuccess(bool success, const Diagnostics &diagnostics)
{
    if (!success || diagnostics.hasError()) {
        for (const auto &message : diagnostics.messages()) {
            std::cerr << message.message << " [" << message.context << "]\n";
        }
        throw std::runtime_error("fixture transform or emission failed");
    }
}

Design buildDesign()
{
    Design design;
    auto &graph = design.createGraph("PackageTop");
    design.markAsTop("PackageTop");
    const LogicalType bit{ValueType::Logic, 1, false, LogicDomain::TwoState, {}};
    const LogicalType word{ValueType::Logic, 73, false, LogicDomain::TwoState, {}};
    const LogicalType array{ValueType::Logic, 146, false, LogicDomain::TwoState, {2}};
    const auto input = [&](std::string_view name, const LogicalType &type) {
        const auto value = graph.createValue(type);
        graph.bindInputPort(name, value);
        return value;
    };
    const auto clock = input("clock", bit);
    const auto enable = input("enable", bit);
    const auto index = input("index", bit);
    const auto data = input("data", word);
    const auto mask = input("mask", word);
    std::array<ValueId, 4> outputs;
    for (std::size_t stage = 0; stage < outputs.size(); ++stage) {
        const bool shaped = stage == outputs.size() - 1;
        const auto suffix = std::to_string(stage);
        const auto symbol = "state_" + suffix;
        const auto declaration = graph.createOperation(op::registerDecl, graph.internSymbol(symbol));
        grh::setStateLogicalType(graph, declaration, shaped ? array : word);
        grh::setStateInitSpec(graph, declaration, {{shaped ? grh::InitKind::Fill : grh::InitKind::Constant, "73'h0"}});
        const auto read = graph.createTemporaryOperation(shaped ? op::registerReadArrayPort : op::registerReadPort);
        if (shaped) graph.addOperand(read, index);
        graph.setAttr(read, "regSymbol", symbol);
        outputs[stage] = graph.createValue(word);
        graph.addResult(read, outputs[stage]);
        graph.bindOutputPort("out" + suffix, outputs[stage]);

        const auto write = graph.createOperation(shaped ? op::registerWriteArrayMaskPort : op::registerWritePort,
                                                 graph.internSymbol("write_" + suffix));
        graph.addOperand(write, enable);
        if (shaped) {
            graph.addOperand(write, index);
            graph.addOperand(write, outputs[2]);
            graph.addOperand(write, mask);
        } else {
            // Both stages one and two consume the same wide scalar state.
            graph.addOperand(write, stage == 0 ? data : outputs[0]);
        }
        graph.addOperand(write, clock);
        graph.setAttr(write, "regSymbol", symbol);
        graph.setAttr(write, "writerOrder", int64_t{0});
        graph.setAttr(write, "eventEdge", std::vector<std::string>{"posedge"});
    }
    return design;
}

void addDirectOutputs(Graph &graph)
{
    const auto data = graph.inputPortValue("data");
    graph.bindOutputPort("passthrough", data);
    const auto value = graph.createValue(graph.valueLogicalType(data));
    const auto constant = graph.createOperation(op::constant);
    graph.setAttr(constant, "constValue", std::string("73'h1ab1122334455667788"));
    graph.addResult(constant, value);
    graph.bindOutputPort("literal", value);
}

void emitReference(const fs::path &output)
{
    auto design = buildDesign();
    addDirectOutputs(*design.findGraph("PackageTop"));
    SessionStore session;
    PassManager manager;
    manager.options().session = &session;
    manager.addPass(std::make_unique<ActivitySchedulePass>(ActivityScheduleOptions{.path = "PackageTop"}));
    manager.addPass(std::make_unique<GrhVerifyPass>());
    PassDiagnostics passDiagnostics;
    requireSuccess(manager.run(design, passDiagnostics).success, passDiagnostics);

    EmitOptions options;
    options.outputDir = output.string();
    options.topOverrides = {"PackageTop"};
    options.session = &session;
    options.sessionPathPrefix = "PackageTop";
    options.attributes = {{"waveform", "off"}, {"perf", "off"}};
    EmitDiagnostics diagnostics;
    requireSuccess(emit::EmitGrhSimCpp(&diagnostics).emit(design, options).success, diagnostics);
}

void emitPackage(const fs::path &output, std::size_t count, bool pull)
{
    auto design = buildDesign();
    SessionStore session;
    // Replay places the four writers on separate lanes in the four-way case.
    RepcutReplayAssignment assignment{{0, 1, 2, 3, 0, 1, 2}};
    for (auto &partition : assignment.atomPartitions) partition %= count;
    session.emplace("PackageTop.repcut.replay_assignment",
                    std::make_unique<SessionSlotValue<RepcutReplayAssignment>>(std::move(assignment)));
    PassManager manager;
    manager.options().session = &session;
    manager.options().logLevel = LogLevel::Info;
    manager.options().logSink = [](LogLevel, std::string_view, std::string_view message) {
        std::cerr << message << '\n';
    };
    manager.addPass(std::make_unique<GrhVerifyPass>());
    manager.addPass(std::make_unique<RepcutPass>(RepcutOptions{
        .path = "PackageTop", .partitionCount = count, .workDir = (output / "repcut").string(),
        .partitioner = "assignment-replay", .fastReplayMaterializeOnly = true,
    }));
    manager.addPass(std::make_unique<GrhVerifyPass>());
    PassDiagnostics passDiagnostics;
    requireSuccess(manager.run(design, passDiagnostics).success, passDiagnostics);

    auto *wrapper = design.findGraph("PackageTop");
    if (!wrapper) throw std::runtime_error("partitioned test lost its wrapper graph");
    std::size_t actual = 0;
    for (auto id : wrapper->operations()) actual += wrapper->opKind(id) == op::instance;
    if (actual != count) throw std::runtime_error("partitioned test did not materialize the expected unit count");
    for (std::size_t partition = 0; partition < count; ++partition) {
        const auto *unit = design.findGraph("PackageTop_repcut_part" + std::to_string(partition));
        if (!unit || std::ranges::none_of(unit->operations(), [&](auto id) {
                return grh::isRegisterWritePortKind(unit->opKind(id));
            })) {
            throw std::runtime_error("replayed partition has no state updates");
        }
    }

    addDirectOutputs(*wrapper);
    EmitOptions options;
    options.outputDir = output.string();
    options.topOverrides = {"PackageTop"};
    if (pull) {
        options.attributes = {{"input_dirty_tracking", "1"}, {"output_dirty_tracking", "1"},
                              {"repcut_fuse_load_epoch", "1"}, {"repcut_skip_empty_update", "1"},
                              {"repcut_input_summary", "1"}, {"repcut_receiver_pull", "1"}};
    }
    EmitDiagnostics diagnostics;
    requireSuccess(emit::EmitGrhSimRepCutPackage(&diagnostics).emit(design, options).success, diagnostics);
    if (pull && std::ranges::none_of(diagnostics.messages(), [](const auto &message) {
            return message.message.find("receiver-pull: enabled=1") != std::string::npos;
        })) {
        throw std::runtime_error("package did not enable receiver-pull");
    }
}

constexpr std::string_view harness = R"cpp(
#include "grhsim_PackageTop.hpp"
#include <array>
#include <cstdint>
#include <iostream>

int main()
{
    GrhSIM_PackageTop model;
    model.init();
    for (std::uint64_t cycle = 0; cycle < 96; ++cycle) {
        model.enable = cycle % 5 != 2;
        model.index = cycle % 7 < 3;
        model.data = {cycle * 0x9123331f357bdULL, (cycle * 17) & 0x1ff};
        model.mask = {cycle % 3 ? UINT64_MAX : 0xf0f0f0f0f0f0f0f0ULL, cycle % 3 ? 0x1ffu : 0x1b9u};
        for (bool high : {false, true}) {
            model.clock = high;
            model.eval();
            if (model.passthrough != model.data ||
                model.literal != std::array<std::uint64_t, 2>{0x1122334455667788ULL, 0x1ab}) {
                return 1;
            }
            for (const auto &value : {model.out0, model.out1, model.out2, model.out3}) {
                std::cout << std::hex << value[0] << ' ' << value[1] << ' ';
            }
            std::cout << '\n';
        }
    }
}
)cpp";

constexpr std::string_view harnessMakefile = R"make(
ifeq ($(origin CXX),default)
CXX := clang++
endif
include Makefile

.PHONY: check
check: trace-runner

trace-runner: trace.cpp grhsim_PackageTop.hpp $(LIB)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(LDFLAGS) -pthread -o $@ $< $(LIB) $(LDLIBS)
)make";

void buildHarness(const fs::path &path)
{
    {
        std::ofstream source(path / "trace.cpp");
        std::ofstream makefile(path / "trace.mk");
        source << harness;
        makefile << harnessMakefile;
        if (!source || !makefile) throw std::runtime_error("cannot write harness");
    }
    if (std::system(("timeout 90s make --no-print-directory -j2 -C " + quote(path.string()) +
                     " -f trace.mk check CXXFLAGS='-std=c++20 -O1'").c_str()) != 0) {
        throw std::runtime_error("cannot build generated Trace harness");
    }
}

std::string captureTrace(const fs::path &path, std::size_t threads, bool package)
{
    const auto stem = "trace-" + std::to_string(threads);
    const auto output = path / (stem + ".txt");
    const auto runtimeLog = path / (stem + ".log");
    const std::string count = std::to_string(threads);
    const auto command = "timeout 30s env -u WOLVI_REPCUT_HOST_LANE "
        "WOLVI_REPCUT_PIN_THREADS=0 XS_EMU_THREADS=" + count + " " + quote((path / "trace-runner").string()) +
        " >" + quote(output.string()) + " 2>" + quote(runtimeLog.string());
    if (std::system(command.c_str()) != 0) throw std::runtime_error("generated Trace harness failed: " + readFile(runtimeLog));
    if (package && readFile(runtimeLog).find("requested=" + count + " effective=" + count + " ") == std::string::npos) {
        throw std::runtime_error("generated runtime did not use the requested execution lanes");
    }
    return readFile(output);
}

} // namespace

int main()
{
    try {
        const auto root = fs::path(WOLF_SV_EMIT_ARTIFACT_DIR) / "grhsim-repcut-parity";
        const auto reference = root / "reference";
        emitReference(reference);
        buildHarness(reference);
        const auto expected = captureTrace(reference, 1, false);
        for (std::size_t count : {2, 4}) {
            for (bool pull : {false, true}) {
                const auto package = root / (std::string(pull ? "pull-" : "push-") + std::to_string(count));
                emitPackage(package, count, pull);
                buildHarness(package);
                for (std::size_t threads : {std::size_t{1}, count}) {
                    if (captureTrace(package, threads, true) != expected) {
                        throw std::runtime_error("cycle trace mismatch in " + package.string() +
                                                 " with " + std::to_string(threads) + " execution lanes");
                    }
                }
            }
        }
    } catch (const std::exception &error) {
        std::cerr << "[emit-grhsim-repcut-package] " << error.what() << '\n';
        return 1;
    }
    return 0;
}
