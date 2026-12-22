#include "core/grh.hpp"
#include "core/store.hpp"
#include "emit/grhsim_repcut_package.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#if defined(__linux__)
#include <sched.h>
#endif

using namespace wolvrix::lib::emit;
using namespace wolvrix::lib::grh;

namespace
{
    int fail(const std::string &message)
    {
        std::cerr << "[emit_grhsim_repcut_package] " << message << '\n';
        return 1;
    }

    std::string readFile(const std::filesystem::path &path)
    {
        std::ifstream input(path);
        return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
    }

    bool containsFiles(const std::filesystem::path &directory)
    {
        if (!std::filesystem::exists(directory)) return false;
        for (const auto &entry : std::filesystem::recursive_directory_iterator(directory))
        {
            if (entry.is_regular_file()) return true;
        }
        return false;
    }

    std::string shellQuote(std::string_view text)
    {
        std::string quoted = "'";
        for (const char ch : text)
        {
            quoted += ch == '\'' ? "'\\''" : std::string(1, ch);
        }
        return quoted + "'";
    }

    std::string diagnosticsSummary(const EmitDiagnostics &diagnostics)
    {
        std::string text;
        for (const auto &message : diagnostics.messages())
        {
            if (!text.empty()) text += " | ";
            text += message.message;
            if (!message.context.empty()) text += " [" + message.context + "]";
        }
        return text;
    }

    ValueId value(Graph &graph, const std::string &name, int32_t width)
    {
        return graph.createValue(graph.internSymbol(name), width, false);
    }

    ValueId input(Graph &graph, const std::string &name, int32_t width)
    {
        const auto id = value(graph, name, width);
        graph.bindInputPort(name, id);
        return id;
    }

    ValueId constant(Graph &graph, const std::string &name, int32_t width, const std::string &literal)
    {
        const auto result = value(graph, name, width);
        const auto op = graph.createOperation(OperationKind::kConstant, graph.internSymbol(name + "_op"));
        graph.setAttr(op, "constValue", literal);
        graph.addResult(op, result);
        return result;
    }

    ValueId binary(Graph &graph, const std::string &name, int32_t width,
                   OperationKind kind, ValueId lhs, ValueId rhs)
    {
        const auto result = value(graph, name, width);
        const auto op = graph.createOperation(kind, graph.internSymbol(name + "_op"));
        graph.addOperand(op, lhs);
        graph.addOperand(op, rhs);
        graph.addResult(op, result);
        return result;
    }

    ValueId reg(Graph &graph, const std::string &name, int32_t width,
                ValueId clock, ValueId reset, ValueId enable, ValueId data)
    {
        const auto storage = graph.createOperation(OperationKind::kRegister, graph.internSymbol(name));
        graph.setAttr(storage, "width", static_cast<int64_t>(width));
        graph.setAttr(storage, "isSigned", false);
        graph.setAttr(storage, "initValue", std::to_string(width) + "'h0");
        const auto result = value(graph, name + "_value", width);
        const auto read = graph.createOperation(OperationKind::kRegisterReadPort,
                                                graph.internSymbol(name + "_read"));
        graph.setAttr(read, "regSymbol", name);
        graph.addResult(read, result);
        const auto writeEnable = binary(graph, name + "_write_enable", 1,
                                         OperationKind::kOr, reset, enable);
        const auto zero = constant(graph, name + "_zero", width, std::to_string(width) + "'h0");
        const auto next = value(graph, name + "_next", width);
        const auto select = graph.createOperation(OperationKind::kMux,
                                                   graph.internSymbol(name + "_reset_mux"));
        graph.addOperand(select, reset);
        graph.addOperand(select, zero);
        graph.addOperand(select, data);
        graph.addResult(select, next);
        const auto mask = constant(graph, name + "_mask", width,
                                   std::to_string(width) + "'b" + std::string(width, '1'));
        const auto write = graph.createOperation(OperationKind::kRegisterWritePort,
                                                 graph.internSymbol(name + "_write"));
        graph.setAttr(write, "regSymbol", name);
        graph.setAttr(write, "eventEdge", std::vector<std::string>{"posedge"});
        graph.addOperand(write, writeEnable);
        graph.addOperand(write, next);
        graph.addOperand(write, mask);
        graph.addOperand(write, clock);
        return result;
    }

    void instance(Graph &top, const std::string &name, const std::string &module,
                  const std::vector<ValueId> &inputs, const std::vector<ValueId> &outputs,
                  std::vector<std::string> inputNames, std::vector<std::string> outputNames)
    {
        const auto op = top.createOperation(OperationKind::kInstance, top.internSymbol(name));
        top.setAttr(op, "instanceName", name);
        top.setAttr(op, "moduleName", module);
        top.setAttr(op, "inputPortName", std::move(inputNames));
        top.setAttr(op, "outputPortName", std::move(outputNames));
        top.setAttr(op, "inoutPortName", std::vector<std::string>{});
        for (const auto id : inputs) top.addOperand(op, id);
        for (const auto id : outputs) top.addResult(op, id);
    }

    Design buildDesign()
    {
        Design design;
        Graph &effect = design.createGraph("EarlyDpi");
        const auto effectClock = input(effect, "clock", 1);
        const auto effectInput = input(effect, "in8", 8);
        const auto effectCondition = constant(effect, "condition", 1, "1'b1");
        const auto effectResult = value(effect, "result", 8);
        const auto dpiImport = effect.createOperation(OperationKind::kDpicImport,
                                                       effect.internSymbol("repcut_test_dpi"));
        effect.setAttr(dpiImport, "argsDirection", std::vector<std::string>{"input", "output"});
        effect.setAttr(dpiImport, "argsWidth", std::vector<int64_t>{8, 8});
        effect.setAttr(dpiImport, "argsName", std::vector<std::string>{"in_value", "out_value"});
        effect.setAttr(dpiImport, "argsSigned", std::vector<bool>{false, false});
        effect.setAttr(dpiImport, "argsType", std::vector<std::string>{"logic", "logic"});
        effect.setAttr(dpiImport, "hasReturn", false);
        const auto dpiCall = effect.createOperation(OperationKind::kDpicCall,
                                                     effect.internSymbol("dpi_call"));
        effect.setAttr(dpiCall, "targetImportSymbol", std::string("repcut_test_dpi"));
        effect.setAttr(dpiCall, "eventEdge", std::vector<std::string>{"posedge"});
        effect.setAttr(dpiCall, "inArgName", std::vector<std::string>{"in_value"});
        effect.setAttr(dpiCall, "outArgName", std::vector<std::string>{"out_value"});
        effect.setAttr(dpiCall, "hasReturn", false);
        effect.addOperand(dpiCall, effectCondition);
        effect.addOperand(dpiCall, effectInput);
        effect.addOperand(dpiCall, effectClock);
        effect.addResult(dpiCall, effectResult);
        effect.bindOutputPort("result", effectResult);

        // Standard-stream descriptors are process-wide, unlike fopen handles.
        for (unsigned stream = 0; stream < 3; ++stream)
        {
            const auto suffix = std::to_string(stream);
            const auto text = effect.createValue(effect.internSymbol("stream_text_" + suffix),
                                                  0, false, ValueType::String);
            const auto textOp = effect.createOperation(OperationKind::kConstant,
                                                        effect.internSymbol("stream_text_op_" + suffix));
            effect.setAttr(textOp, "constValue", "\"repcut-standard-stream-" + suffix + "\"");
            effect.addResult(textOp, text);
            const auto print = effect.createOperation(OperationKind::kSystemTask,
                                                       effect.internSymbol("stream_print_" + suffix));
            effect.setAttr(print, "name", std::string("fdisplay"));
            effect.setAttr(print, "procKind", std::string("initial"));
            effect.setAttr(print, "hasTiming", false);
            effect.setAttr(print, "hasSideEffects", true);
            effect.addOperand(print, effectCondition);
            const std::string descriptors[] = {"32'd1", "32'h80000001", "32'h80000002"};
            effect.addOperand(print, constant(effect, "stream_descriptor_" + suffix, 32, descriptors[stream]));
            effect.addOperand(print, text);
        }

        // Two instances of the same graph must own independent model state.
        Graph &bank = design.createGraph("RegisterBank");
        const auto bankClock = input(bank, "clock", 1);
        const auto reset = input(bank, "reset", 1);
        const auto enable = input(bank, "enable", 1);
        const auto data8 = input(bank, "data8", 8);
        const auto data65 = input(bank, "data65", 65);
        const auto data130 = input(bank, "data130", 130);
        const auto data1025 = input(bank, "data1025", 1025);
        const auto mask65 = input(bank, "mask65", 65);
        const auto mask130 = input(bank, "mask130", 130);
        const auto next65 = binary(bank, "next65", 65, OperationKind::kXor, data65, mask65);
        const auto next130 = binary(bank, "next130", 130, OperationKind::kXor, data130, mask130);
        bank.bindOutputPort("q8", reg(bank, "reg8", 8, bankClock, reset, enable, data8));
        bank.bindOutputPort("q65", reg(bank, "reg65", 65, bankClock, reset, enable, next65));
        bank.bindOutputPort("q130", reg(bank, "reg130", 130, bankClock, reset, enable, next130));
        bank.bindOutputPort("q1025", reg(bank, "reg1025", 1025, bankClock, reset, enable, data1025));
        for (const int32_t width : {1, 16, 32, 64})
        {
            const auto suffix = std::to_string(width);
            const auto data = input(bank, "data" + suffix, width);
            bank.bindOutputPort("q" + suffix, reg(bank, "reg" + suffix, width,
                                                 bankClock, reset, enable, data));
        }
        for (const int32_t width : {1, 64, 130})
        {
            const auto suffix = std::to_string(width);
            const auto data = input(bank, "undriven" + suffix, width);
            bank.bindOutputPort("zero" + suffix, reg(bank, "zero_reg" + suffix, width,
                                                      bankClock, reset, enable, data));
        }

        Graph &top = design.createGraph("RepCutTop");
        const auto clock = input(top, "clock", 1);
        const auto topReset = input(top, "reset", 1);
        const auto topEnable = input(top, "enable", 1);
        const auto in8 = input(top, "in8", 8);
        const auto in65 = input(top, "in65", 65);
        const auto in130 = input(top, "in130", 130);
        const auto in1025 = input(top, "in1025", 1025);
        const auto dpiResult = value(top, "dpi_result", 8);
        const auto first8 = value(top, "first8", 8);
        const auto first65 = value(top, "first65", 65);
        const auto first130 = value(top, "first130", 130);
        const auto first1025 = value(top, "first1025", 1025);
        const auto second8 = value(top, "second8", 8);
        const auto second65 = value(top, "second65", 65);
        const auto second130 = value(top, "second130", 130);
        const auto second1025 = value(top, "second1025", 1025);
        const auto mask65A = constant(top, "mask65_a", 65, "65'h10123456789abcdef");
        const auto mask65B = constant(top, "mask65_b", 65, "65'h0fedcba9876543210");
        const auto mask130A = constant(top, "mask130_a", 130,
                                      "130'h2" "0123456789abcdef" "fedcba9876543210");
        const auto mask130B = constant(top, "mask130_b", 130,
                                      "130'h1" "89abcdef01234567" "76543210fedcba98");
        top.bindOutputPort("dpi_result", dpiResult);
        top.bindOutputPort("first8", first8);
        top.bindOutputPort("first65", first65);
        top.bindOutputPort("first130", first130);
        top.bindOutputPort("first1025", first1025);
        top.bindOutputPort("second8", second8);
        top.bindOutputPort("second65", second65);
        top.bindOutputPort("second130", second130);
        top.bindOutputPort("second1025", second1025);
        instance(top, "effect", "EarlyDpi", {clock, in8}, {dpiResult},
                 {"clock", "in8"}, {"result"});
        std::vector<std::string> bankInputs = {
            "clock", "reset", "enable", "data8", "data65", "data130", "mask65", "mask130", "data1025"};
        std::vector<std::string> bankOutputs = {"q8", "q65", "q130", "q1025"};
        std::vector<ValueId> firstInputs = {
            clock, topReset, topEnable, dpiResult, in65, in130, mask65A, mask130A, in1025};
        std::vector<ValueId> secondInputs = {
            clock, topReset, topEnable, first8, first65, first130, mask65B, mask130B, first1025};
        std::vector<ValueId> firstOutputs = {first8, first65, first130, first1025};
        std::vector<ValueId> secondOutputs = {second8, second65, second130, second1025};
        for (const int32_t width : {1, 16, 32, 64})
        {
            const auto suffix = std::to_string(width);
            const auto first = value(top, "first" + suffix, width);
            const auto second = value(top, "second" + suffix, width);
            top.bindOutputPort("first" + suffix, first);
            top.bindOutputPort("second" + suffix, second);
            firstInputs.push_back(input(top, "in" + suffix, width));
            secondInputs.push_back(first);
            firstOutputs.push_back(first);
            secondOutputs.push_back(second);
            bankInputs.push_back("data" + suffix);
            bankOutputs.push_back("q" + suffix);
        }
        for (const int32_t width : {1, 64, 130})
        {
            const auto suffix = std::to_string(width);
            const auto undriven = value(top, "undriven" + suffix, width);
            const auto alias = value(top, "undriven_alias" + suffix, width);
            const auto assign = top.createOperation(OperationKind::kAssign,
                                                      top.internSymbol("undriven_assign" + suffix));
            top.addOperand(assign, undriven);
            top.addResult(assign, alias);
            const auto first = value(top, "firstZero" + suffix, width);
            const auto second = value(top, "secondZero" + suffix, width);
            top.bindOutputPort("firstZero" + suffix, first);
            top.bindOutputPort("secondZero" + suffix, second);
            firstInputs.push_back(undriven);
            secondInputs.push_back(alias);
            firstOutputs.push_back(first);
            secondOutputs.push_back(second);
            bankInputs.push_back("undriven" + suffix);
            bankOutputs.push_back("zero" + suffix);
        }
        instance(top, "part_0", "RegisterBank",
                 firstInputs, firstOutputs, bankInputs, bankOutputs);
        instance(top, "part_1", "RegisterBank",
                 secondInputs, secondOutputs, bankInputs, bankOutputs);
        design.markAsTop(top.symbol());
        return design;
    }

    Design buildNameCollisionDesign(const std::string &topName,
                                    const std::vector<std::string> &instanceNames)
    {
        Design design;
        // This is a real, reachable input graph, not an unused reservation:
        // old private names derived from instance part_0 collide with it.
        Graph &bank = design.createGraph("Gpart_0_model");
        const auto clock = input(bank, "clock", 1);
        const auto reset = input(bank, "reset", 1);
        const auto enable = input(bank, "enable", 1);
        const auto data = input(bank, "data", 8);
        bank.bindOutputPort("q", reg(bank, "state", 8, clock, reset, enable, data));

        Graph &top = design.createGraph(topName);
        const auto topClock = input(top, "clock", 1);
        const auto topReset = input(top, "reset", 1);
        const auto topEnable = input(top, "enable", 1);
        const auto topData = input(top, "data", 8);
        for (std::size_t index = 0; index < instanceNames.size(); ++index)
        {
            const std::string outputName = "out" + std::to_string(index);
            const auto output = value(top, outputName, 8);
            top.bindOutputPort(outputName, output);
            instance(top, instanceNames[index], bank.symbol(),
                     {topClock, topReset, topEnable, topData}, {output},
                     {"clock", "reset", "enable", "data"}, {"q"});
        }
        design.markAsTop(top.symbol());
        return design;
    }

    int runNameCollisionCase(const std::filesystem::path &artifactRoot,
                             const std::string &compiler,
                             const std::string &topName,
                             const std::vector<std::string> &instanceNames)
    {
        const auto caseRoot = artifactRoot / ("names_" + topName);
        const auto packageDir = caseRoot / "package";
        std::filesystem::create_directories(packageDir);
        const Design design = buildNameCollisionDesign(topName, instanceNames);
        wolvrix::lib::store::StoreJson store;
        const auto original = store.storeToString(design);
        EmitOptions options;
        options.outputDir = packageDir.string();
        options.topOverrides = {topName};
        EmitDiagnostics diagnostics;
        EmitGrhSimRepCutPackage emitter(&diagnostics);
        if (!emitter.emit(design, options).success || diagnostics.hasError())
        {
            return fail("name-collision package " + topName + " failed: " + diagnosticsSummary(diagnostics));
        }
        if (!original || store.storeToString(design) != original)
        {
            return fail("name-collision emission changed the original graph " + topName);
        }
        const auto harnessPath = caseRoot / "harness.cpp";
        {
            std::ofstream harness(harnessPath);
            harness << "#include \"grhsim_" << topName << ".hpp\"\n"
                    << "#include <cstdint>\n#include <cstdio>\n\nint main() {\n"
                    << "  GrhSIM_" << topName << " sim;\n"
                    << "  sim.init();\n  sim.clock = false;\n  sim.reset = false;\n"
                    << "  sim.enable = true;\n  sim.data = 0;\n  sim.eval();\n"
                    << "  auto check = [&](std::uint8_t expected) { return ";
            for (std::size_t index = 0; index < instanceNames.size(); ++index)
            {
                if (index != 0) harness << " && ";
                harness << "sim.out" << index << " == expected";
            }
            harness << "; };\n  if (!check(0)) return 1;\n"
                    << "  for (unsigned cycle = 0; cycle < 5; ++cycle) {\n"
                    << "    sim.clock = false;\n    sim.data = 17 + cycle * 31;\n    sim.eval();\n"
                    << "    sim.clock = true;\n    sim.eval();\n"
                    << "    if (!check(sim.data)) return 2;\n  }\n"
                    << "  sim.clock = false;\n  sim.reset = true;\n  sim.enable = false;\n  sim.eval();\n"
                    << "  sim.clock = true;\n  sim.eval();\n  if (!check(0)) return 3;\n"
                    << "  std::puts(\"name-collision-harness-ok\");\n  return 0;\n}\n";
            if (!harness) return fail("cannot write name-collision behavior harness");
        }
        const auto buildLog = caseRoot / "build.log";
        const auto compile =
            "timeout 180s make -C " + shellQuote(packageDir.string()) + " -j2 CXX=" + shellQuote(compiler) +
            " CXXFLAGS='-std=c++20 -O0' > " + shellQuote(buildLog.string()) + " 2>&1";
        if (std::system(compile.c_str()) != 0)
        {
            return fail("name-collision library " + topName + " failed to compile:\n" + readFile(buildLog));
        }
        const auto executable = caseRoot / "harness";
        const auto link = "timeout 60s " + shellQuote(compiler) + " -std=c++20 -O0 -pthread -I" +
            shellQuote(packageDir.string()) + " " + shellQuote(harnessPath.string()) + " " +
            shellQuote((packageDir / ("libgrhsim_" + topName + ".a")).string()) + " -o " +
            shellQuote(executable.string()) + " >> " + shellQuote(buildLog.string()) + " 2>&1";
        if (std::system(link.c_str()) != 0)
        {
            return fail("name-collision harness " + topName + " failed to link:\n" + readFile(buildLog));
        }
        const auto runLog = caseRoot / "run.log";
        const auto run =
            "timeout 30s env -u WOLVI_REPCUT_PIN_THREADS -u WOLVI_REPCUT_HOST_LANE -u WOLVI_REPCUT_HOST_SPIN_US "
            "-u WOLVI_REPCUT_WORKER_SPIN_US -u WOLVI_REPCUT_TIMING_JSONL XS_EMU_THREADS=1 " +
            shellQuote(executable.string()) + " > " + shellQuote(runLog.string()) + " 2>&1";
        if (std::system(run.c_str()) != 0 ||
            readFile(runLog).find("name-collision-harness-ok") == std::string::npos)
        {
            return fail("name-collision harness " + topName + " failed to run:\n" + readFile(runLog));
        }
        return 0;
    }

    constexpr std::string_view kHarness = R"cpp(
#include "grhsim_RepCutTop.hpp"
#include <atomic>
#include <array>
#include <cstdint>
#include <cstdio>
#include <string_view>
#include <stdexcept>

using Wide65 = std::array<std::uint64_t, 2>;
using Wide130 = std::array<std::uint64_t, 3>;
// Two full communication chunks plus a partial final chunk.
using Wide1025 = std::array<std::uint64_t, 17>;
static unsigned dpi_calls;
static std::atomic<bool> throw_next_dpi{false};
extern "C" void repcut_test_dpi(std::uint8_t input, std::uint8_t *output) {
    if (throw_next_dpi.exchange(false)) throw std::runtime_error("repcut-test-worker-error");
    ++dpi_calls;
    *output = static_cast<std::uint8_t>(input + 7);
}

struct Inputs {
    bool clock{};
    bool reset{};
    bool enable{};
    std::uint8_t in8{};
    Wide65 in65{};
    Wide130 in130{};
    Wide1025 in1025{};
    bool in1{};
    std::uint16_t in16{};
    std::uint32_t in32{};
    std::uint64_t in64{};
};
struct Outputs {
    std::uint8_t dpi{};
    std::uint8_t first8{};
    Wide65 first65{};
    Wide130 first130{};
    std::uint8_t second8{};
    Wide65 second65{};
    Wide130 second130{};
    Wide1025 first1025{};
    Wide1025 second1025{};
    std::array<std::uint64_t, 4> firstScalars{};
    std::array<std::uint64_t, 4> secondScalars{};
    bool operator==(const Outputs &) const = default;
};
struct Wrapper {
    WolviRepCutGrhSimSim model;
    void init() { model.init(); }
    void set_runtime_profile_enabled(bool enabled) { model.set_runtime_profile_enabled(enabled); }
    void dump_runtime_profile() const { model.dump_runtime_profile(); }
    Outputs eval(const Inputs &in) {
        model.set_clock(in.clock);
        model.set_reset(in.reset);
        model.set_enable(in.enable);
        model.set_in8(in.in8);
        model.set_in65(in.in65);
        model.set_in130(in.in130);
        model.set_in1025(in.in1025);
        model.set_in1(in.in1);
        model.set_in16(in.in16);
        model.set_in32(in.in32);
        model.set_in64(in.in64);
        model.step();
        if (model.get_firstZero1() || model.get_secondZero1() ||
            model.get_firstZero64() || model.get_secondZero64() ||
            model.get_firstZero130() != Wide130{} || model.get_secondZero130() != Wide130{})
            throw std::runtime_error("undriven wrapper input was not zero");
        return {model.get_dpi_result(), model.get_first8(), model.get_first65(),
                model.get_first130(), model.get_second8(), model.get_second65(),
                model.get_second130(), model.get_first1025(), model.get_second1025(),
                {model.get_first1(), model.get_first16(), model.get_first32(), model.get_first64()},
                {model.get_second1(), model.get_second16(), model.get_second32(), model.get_second64()}};
    }
};
struct Facade {
    GrhSIM_RepCutTop model;
    void init() { model.init(); }
    void set_runtime_profile_enabled(bool enabled) { model.set_runtime_profile_enabled(enabled); }
    void dump_runtime_profile() const { model.dump_runtime_profile(); }
    Outputs eval(const Inputs &in) {
        model.clock = in.clock;
        model.reset = in.reset;
        model.enable = in.enable;
        model.in8 = in.in8;
        model.in65 = in.in65;
        model.in130 = in.in130;
        model.in1025 = in.in1025;
        model.in1 = in.in1;
        model.in16 = in.in16;
        model.in32 = in.in32;
        model.in64 = in.in64;
        model.eval();
        if (model.firstZero1 || model.secondZero1 || model.firstZero64 || model.secondZero64 ||
            model.firstZero130 != Wide130{} || model.secondZero130 != Wide130{})
            throw std::runtime_error("undriven facade input was not zero");
        return {model.dpi_result, model.first8, model.first65, model.first130,
                model.second8, model.second65, model.second130, model.first1025, model.second1025,
                {model.first1, model.first16, model.first32, model.first64},
                {model.second1, model.second16, model.second32, model.second64}};
    }
};
template <std::size_t N>
std::array<std::uint64_t, N> xored(std::array<std::uint64_t, N> a,
                                  const std::array<std::uint64_t, N> &b) {
    for (std::size_t i = 0; i < N; ++i) a[i] ^= b[i];
    return a;
}
template <class Simulation>
int run() {
    const Wide65 mask65a{0x0123456789abcdefULL, 1};
    const Wide65 mask65b{0xfedcba9876543210ULL, 0};
    const Wide130 mask130a{0xfedcba9876543210ULL, 0x0123456789abcdefULL, 2};
    const Wide130 mask130b{0x76543210fedcba98ULL, 0x89abcdef01234567ULL, 1};
    Simulation sim;
    sim.init();
    sim.set_runtime_profile_enabled(true);
    Inputs in;
    Outputs expected;
    unsigned expectedCalls = 0;
    unsigned sample = 0;
    auto check = [&](const char *phase) {
        const Outputs actual = sim.eval(in);
        if (!(actual == expected) || dpi_calls != expectedCalls) {
            std::fprintf(stderr, "mismatch at %s sample=%u calls=%u/%u dpi=%u/%u "
                                 "first8=%u/%u second8=%u/%u\n", phase, sample,
                         dpi_calls, expectedCalls, actual.dpi, expected.dpi,
                         actual.first8, expected.first8, actual.second8, expected.second8);
            for (std::size_t i = 0; i < actual.first130.size(); ++i) {
                std::fprintf(stderr, " word%zu first130=%llx/%llx second130=%llx/%llx\n", i,
                             (unsigned long long)actual.first130[i],
                             (unsigned long long)expected.first130[i],
                             (unsigned long long)actual.second130[i],
                             (unsigned long long)expected.second130[i]);
            }
            return false;
        }
        std::printf("sample=%u calls=%u dpi=%u first=%u/%llx/%llx/%llx/%llx/%llx "
                    "second=%u/%llx/%llx/%llx/%llx/%llx\n", sample++, dpi_calls,
                    actual.dpi, actual.first8,
                    (unsigned long long)actual.first65[0], (unsigned long long)actual.first65[1],
                    (unsigned long long)actual.first130[0], (unsigned long long)actual.first130[1],
                    (unsigned long long)actual.first130[2], actual.second8,
                    (unsigned long long)actual.second65[0], (unsigned long long)actual.second65[1],
                    (unsigned long long)actual.second130[0], (unsigned long long)actual.second130[1],
                    (unsigned long long)actual.second130[2]);
        return true;
    };
    // A high clock on the first eval establishes the edge baseline; it must
    // not be mistaken for a rising edge before a previous sample exists.
    in.clock = true;
    if (!check("initial-high")) return 1;
    for (unsigned cycle = 0; cycle < 24; ++cycle) {
        in.clock = false;
        in.reset = cycle == 3 || cycle == 17;
        in.enable = cycle % 5 != 3;
        in.in8 = static_cast<std::uint8_t>(cycle * 19 + 5);
        in.in1 = (cycle & 1) != 0;
        in.in16 = static_cast<std::uint16_t>(0xffffu - cycle * 257u);
        in.in32 = 0xffffffffu - cycle * 65537u;
        in.in64 = 0xffffffffffffffffULL - cycle * 0x100000001ULL;
        in.in65 = {0x123456789abcdef0ULL ^ (0x0102040810204081ULL * cycle), cycle & 1u};
        in.in130 = {0xfedcba9876543210ULL ^ (0x0001000100010001ULL * cycle),
                    0x0123456789abcdefULL + cycle, cycle & 3u};
        // Exercise unchanged blocks, each boundary word, and nonzero-to-zero
        // transitions without depending on an implementation-side dirty flag.
        if (cycle == 12) in.in1025 = {};
        else in.in1025[cycle % 17] ^= (0xfedcba9876543210ULL + cycle) | 1;
        in.in1025.back() &= 1;
        if (!check("low")) return 2;
        const Outputs previous = expected;
        in.clock = true;
        expected.dpi = static_cast<std::uint8_t>(in.in8 + 7);
        ++expectedCalls;
        if (in.reset) {
            const auto dpi = expected.dpi;
            expected = {};
            expected.dpi = dpi;
        } else if (in.enable) {
            expected.first8 = expected.dpi;
            expected.first65 = xored(in.in65, mask65a);
            expected.first130 = xored(in.in130, mask130a);
            expected.second8 = previous.first8;
            expected.second65 = xored(previous.first65, mask65b);
            expected.second130 = xored(previous.first130, mask130b);
            expected.first1025 = in.in1025;
            expected.second1025 = previous.first1025;
            expected.firstScalars = {in.in1, in.in16, in.in32, in.in64};
            expected.secondScalars = previous.firstScalars;
        }
        if (!check("rising")) return 3;
        // Neither a repeated eval nor changed data without a new clock edge
        // may call DPI twice or advance either register bank.
        if (!check("held-high")) return 4;
        in.in8 ^= 0xa5;
        in.in1 = !in.in1;
        in.in16 ^= 0xffffu;
        in.in32 ^= 0xffffffffu;
        in.in64 ^= 0xffffffffffffffffULL;
        in.in65[0] ^= ~std::uint64_t{};
        in.in130[0] ^= ~std::uint64_t{};
        in.in1025[8] ^= ~std::uint64_t{};
        // Synchronous reset toggles without a rising edge must not clear state.
        in.reset = !in.reset;
        if (!check("changed-data-high")) return 5;
    }
    sim.init();
    dpi_calls = expectedCalls = 0;
    in = {};
    expected = {};
    if (!check("reinit-low")) return 6;
    // Exercise exception publication and shutdown, then reuse the wrapper.
    // With Host lane 0 this early DPI phase runs on a background worker;
    // the default Host lane exercises the participating-Host exception path.
    throw_next_dpi.store(true);
    in.clock = true;
    try {
        sim.eval(in);
        std::fprintf(stderr, "DPI exception was not propagated\n");
        return 7;
    } catch (const std::runtime_error &error) {
        if (std::string_view(error.what()) != "repcut-test-worker-error") return 8;
    }
    sim.init();
    dpi_calls = expectedCalls = 0;
    in = {};
    expected = {};
    if (!check("reinit-after-exception")) return 9;
    in.clock = true;
    expected.dpi = 7;
    ++expectedCalls;
    if (!check("recovered-rising")) return 10;
    sim.dump_runtime_profile();
    std::puts("grhsim-repcut-harness-ok");
    return 0;
}
int main(int argc, char **argv) {
    if (argc != 2) return 10;
    return std::string_view(argv[1]) == "wrapper" ? run<Wrapper>() : run<Facade>();
}
)cpp";

    int runSenderMulticastCase(const std::filesystem::path &root, const std::string &compiler)
    {
        Design design;
        auto &src = design.createGraph("Sender");
        auto clk = input(src, "clock", 1);
        auto d = input(src, "data", 64);
        auto low = constant(src, "zero", 1, "1'b0");
        auto high = constant(src, "one", 1, "1'b1");
        auto word = reg(src, "hold", 64, clk, low, high, d);
        auto port = binary(src, "bundle", 65, OperationKind::kConcat, high, word);
        src.bindOutputPort("q", port);
        src.bindOutputPort("zflag", clk);
        auto &alias = design.createGraph("AliasedFlag");
        auto flag = input(alias, "a", 1);
        alias.bindInputPort("b", flag);
        alias.bindOutputPort("seen", flag);
        auto &echo = design.createGraph("FlagReceiver");
        echo.bindOutputPort("seen", input(echo, "flag", 1));
        auto &sink = design.createGraph("Receiver");
        auto bus = input(sink, "bus", 65);
        sink.bindOutputPort("seen", bus);
        auto &top = design.createGraph("Multicast");
        auto clock = input(top, "clock", 1);
        auto data = input(top, "data", 64);
        auto link = value(top, "link", 65);
        auto flagLink = value(top, "flag_link", 1);
        instance(top, "src", "Sender", {clock, data}, {link, flagLink}, {"clock", "data"}, {"q", "zflag"});
        auto aliasSeen = value(top, "aliased_flag", 1);
        auto echoSeen = value(top, "unique_flag", 1);
        instance(top, "alias", "AliasedFlag", {flagLink, flagLink}, {aliasSeen}, {"a", "b"}, {"seen"});
        instance(top, "echo", "FlagReceiver", {flagLink}, {echoSeen}, {"flag"}, {"seen"});
        top.bindOutputPort("alias_seen", aliasSeen);
        top.bindOutputPort("echo_seen", echoSeen);
        for (const std::string n : {"left","right"})
        {
            auto observed = value(top,n+"_observed",65);
            instance(top,n,"Receiver",{link},{observed},{"bus"},{"seen"});
            top.bindOutputPort(n,observed);
        }
        design.markAsTop(top.symbol());
        auto pkg = root/"multicast";
        EmitOptions options;
        options.outputDir = pkg.string();
        options.topOverrides = {"Multicast"};
        options.attributes["input_dirty_tracking"] = "1";
        options.attributes["output_dirty_tracking"] = "1";
        EmitDiagnostics diag;
        EmitGrhSimRepCutPackage emitter(&diag);
        if (!emitter.emit(design,options).success) return fail(diagnosticsSummary(diag));
        const auto update = readFile(pkg/"wolvi_repcut_grhsim_sim_update_0.cpp");
        const std::string guard = "if (unit_src_->output_changes_[0u])";
        if (update.find(guard) == std::string::npos || update.find(guard) != update.rfind(guard))
            return fail("multicast should share one sender gate");
        const auto harness = root/"sender-probe.cpp";
        std::ofstream file(harness);
        file << R"cpp(#include "Gsrc.h"
#include "grhsim_Multicast.hpp"
#include <array>
int main() {
    Gsrc src;
    GrhSIM_Multicast sim;
    using Wide = std::array<std::uint64_t,2>;
    for (unsigned epoch=0; epoch<3; ++epoch) {
        src.init(); sim.init();
        src.in_0=false; src.in_1=19+epoch;
        src.eval();
        if (src.output_changes_[0]!=2 || src.out_0!=Wide{0,1}) return 1;
        src.eval();
        if (src.output_changes_[0]) return 2;
        src.in_0=true; src.eval();
        if (src.output_changes_[0]!=1 || src.out_0!=Wide{19+epoch,1}) return 3;
        src.in_0=false; src.in_1=100; src.eval();
        if (src.output_changes_[0]) return 4;
        sim.clock=false; sim.data=19+epoch; sim.eval(); sim.eval();
        if (sim.left!=Wide{0,1} || sim.right!=sim.left || sim.echo_seen || sim.alias_seen) return 5;
        sim.clock=true; sim.eval(); sim.eval();
        if (sim.left!=Wide{19+epoch,1} || sim.right!=sim.left || !sim.echo_seen || !sim.alias_seen) return 6;
        sim.clock=false; sim.data=31; sim.eval(); sim.eval();
        if (sim.right!=Wide{19+epoch,1} || sim.left!=sim.right || sim.echo_seen || sim.alias_seen) return 7;
    }
}
)cpp";
        file.close();
        const auto log = root/"sender-probe.log";
        const auto exe = root/"sender-probe";
        const auto build = "make -s -j4 -C " + shellQuote(pkg.string()) + " CXX=" + shellQuote(compiler) +
            " CXXFLAGS='-std=c++20 -O0' > " + shellQuote(log.string()) + " 2>&1 && " + shellQuote(compiler) +
            " -std=c++20 -pthread -I" + shellQuote(pkg.string()) + " " + shellQuote(harness.string()) + " " +
            shellQuote((pkg/"libgrhsim_Multicast.a").string()) + " -o " + shellQuote(exe.string());
        if (std::system(build.c_str()) != 0) return fail("sender probe build: " + readFile(log));
        for (unsigned n : {1u,2u})
            if (std::system(("XS_EMU_THREADS="+std::to_string(n)+" "+shellQuote(exe.string())).c_str())!=0)
                return fail("sender baseline, multicast, reinit or falling-edge check failed");
        return 0;
    }

    unsigned availableCpuCount();

    int runInputDirtyTrackingCase(const std::filesystem::path &artifactRoot,
                                  const std::string &compiler)
    {
        struct RestoreEnvironment
        {
            std::vector<std::pair<std::string, std::optional<std::string>>> saved;
            ~RestoreEnvironment()
            {
                for (const auto &[key, old] : saved)
                {
                    if (old) ::setenv(key.c_str(), old->c_str(), 1);
                    else ::unsetenv(key.c_str());
                }
            }
        } restore;
        for (const auto *key : {"WOLVRIX_GRHSIM_INPUT_DIRTY_TRACKING", "WOLVRIX_GRHSIM_INPUT_BIT_ACTIVATION",
                                "WOLVRIX_GRHSIM_INPUT_FULLPASS_SPECIALIZATION", "WOLVRIX_REPCUT_PROPAGATE_COPIES",
                                "WOLVRIX_REPCUT_PRODUCER_ORDER"})
        {
            const auto *old = std::getenv(key);
            restore.saved.emplace_back(key, old ? std::optional<std::string>(old) : std::nullopt);
            ::unsetenv(key);
        }
        constexpr int32_t width = 8200; // Includes both eight-word chunks and a partial tail.
        Design design;
        auto assign = [&](Graph &graph, const std::string &name, ValueId source,
                          int32_t resultWidth = 0, bool isSigned = false) {
            const auto result = graph.createValue(graph.internSymbol(name),
                                                  resultWidth ? resultWidth : graph.valueWidth(source), isSigned);
            const auto op = graph.createOperation(OperationKind::kAssign, graph.internSymbol(name + "_op"));
            graph.addOperand(op, source);
            graph.addResult(op, result);
            return result;
        };
        auto slice = [&](Graph &graph, const std::string &name, ValueId source, int64_t lo, int64_t hi) {
            const auto result = value(graph, name, static_cast<int32_t>(hi - lo + 1));
            const auto op = graph.createOperation(OperationKind::kSliceStatic, graph.internSymbol(name + "_op"));
            graph.setAttr(op, "sliceStart", lo);
            graph.setAttr(op, "sliceEnd", hi);
            graph.addOperand(op, source);
            graph.addResult(op, result);
            return result;
        };
        auto &producer = design.createGraph("DirtyProducer");
        const auto pa = input(producer, "a", width);
        const auto pb = input(producer, "b", width);
        producer.bindOutputPort("a_out", assign(producer, "a_copy", pa));
        producer.bindOutputPort("b_out", assign(producer, "b_copy", pb));
        auto &sink = design.createGraph("DirtySink");
        const auto a = input(sink, "zbus", width);
        const auto busInput = input(sink, "abus", width);
        const auto b = assign(sink, "bus_copy", assign(sink, "bus_forward", busInput));
        const auto direct = input(sink, "direct", width);
        const auto alias = input(sink, "alias_one", width);
        sink.bindInputPort("alias_two", alias);
        const auto combined = binary(sink, "whole_xor", width, OperationKind::kXor, a, direct);
        const auto forwarded = assign(sink, "internal_copy", combined);
        const auto annotated = assign(sink, "annotated", forwarded);
        sink.setAttr(sink.valueDef(annotated), "keep", true);
        sink.bindOutputPort("whole", assign(sink, "whole_port", annotated));
        sink.bindOutputPort("low", binary(sink, "low_xor", 64, OperationKind::kXor,
                                           slice(sink, "low0", b, 0, 63),
                                           slice(sink, "low2", b, 128, 191)));
        const auto tailByte = slice(sink, "tail_value", b, 8192, 8199);
        sink.bindOutputPort("tail", tailByte);
        sink.bindOutputPort("aliased", assign(sink, "alias_copy", alias));
        const auto narrow = assign(sink, "narrow", tailByte, 5);
        const auto signedNarrow = assign(sink, "as_signed", narrow, 5, true);
        sink.bindOutputPort("extended", assign(sink, "extend", signedNarrow, 8));
        auto &top = design.createGraph("DirtyTop");
        const auto ta = input(top, "a", width);
        const auto tb = input(top, "b", width);
        const auto td = input(top, "direct", width);
        const auto wa = value(top, "wire_a", width);
        const auto wb = value(top, "wire_b", width);
        const auto whole = value(top, "whole", width);
        const auto low = value(top, "low", 64);
        const auto tail = value(top, "tail", 8);
        const auto aliased = value(top, "aliased", width);
        const auto extended = value(top, "extended", 8);
        top.bindOutputPort("whole", whole);
        top.bindOutputPort("low", low);
        top.bindOutputPort("tail", tail);
        top.bindOutputPort("aliased", aliased);
        top.bindOutputPort("extended", extended);
        instance(top, "source", "DirtyProducer", {ta, tb}, {wa, wb}, {"a", "b"}, {"a_out", "b_out"});
        instance(top, "sink", "DirtySink", {wa, wb, td, wa, wa}, {whole, low, tail, aliased, extended},
                 {"zbus", "abus", "direct", "alias_one", "alias_two"},
                 {"whole", "low", "tail", "aliased", "extended"});
        design.markAsTop(top.symbol());
        const auto caseRoot = artifactRoot / "input_dirty_tracking";
        std::filesystem::create_directories(caseRoot);
        const auto harnessPath = caseRoot / "harness.cpp";
        {
            std::ofstream harness(harnessPath);
            harness << R"cpp(#include "grhsim_DirtyTop.hpp"
#include "Gsink.h"
#include <array>
#include <cstdint>
#include <stdexcept>
int main() {
    GrhSIM_DirtyTop sim;
    std::uint64_t random = 0x9e3779b97f4a7c15ULL;
    for (unsigned epoch = 0; epoch < 3; ++epoch) {
        sim.init();
        for (unsigned step = 0; step < 600; ++step) {
            random ^= random << 13; random ^= random >> 7; random ^= random << 17;
            const auto word = step % 129;
            if (step % 5 != 0) sim.a[word] ^= random;
            if (step % 3 != 0) sim.b[(word * 17) % 129] ^= random;
            if (step % 7 != 0) sim.direct[(word * 11) % 129] ^= random;
            sim.a.back() &= 255; sim.b.back() &= 255; sim.direct.back() &= 255;
            if (step < 256) sim.b.back() = step;
            sim.eval(); sim.eval(); // Cross-partition publication takes one step.
            for (unsigned i = 0; i < 129; ++i)
                if (sim.whole[i] != (sim.a[i] ^ sim.direct[i]) || sim.aliased[i] != sim.a[i]) return 1;
            if (sim.low != (sim.b[0] ^ sim.b[2]) || sim.tail != sim.b.back()) return 2;
            const unsigned lowFive = sim.b.back() & 31u;
            if (sim.extended != (lowFive & 16u ? lowFive | 224u : lowFive)) return 9;
            sim.eval(); // Unchanged publication must not leave a stale dirty flag.
            if (sim.low != (sim.b[0] ^ sim.b[2])) return 3;
        }
    }
#ifdef TEST_TRACKED
    Gsink unit;
    unit.init();
    unit.eval_tracked();
    unit.in_0.back() = 3;
    unit.in_1[0] = 2; unit.in_1[2] = 7;
    unit.in_2.back() = 5; // Untracked top input must still be compared.
    unit.input_changes_[0] = 1; unit.input_changes_[64] = 1;
    unit.eval_tracked();
    if (unit.out_0.back() != 6 || unit.out_1 != 5) return 4;
    if (unit.input_changes_[0] || unit.input_changes_[64]) return 5;
    unit.eval_tracked();
    try { unit.eval(); return 6; } catch (const std::logic_error &) {}
    unit.init();
    unit.eval();
    unit.in_0.back() = 9;
    unit.eval();
    if (unit.out_0.back() != 9) return 7;
    try { unit.eval_tracked(); return 8; } catch (const std::logic_error &) {}
    unit.init();
    unit.eval_tracked();
#endif
    return 0;
}
)cpp";
        }
        wolvrix::lib::store::StoreJson store;
        const auto original = store.storeToString(design);
        if (!original) return fail("cannot serialize dirty-input fixture");
        {
            EmitOptions options;
            options.outputDir = (caseRoot / "missing_profile").string();
            options.topOverrides = {"DirtyTop"};
            options.attributes["repcut_activity_pack"] = "1";
            options.attributes["pgo_profile_path"] = (caseRoot / "missing.bin").string();
            EmitDiagnostics diagnostics;
            EmitGrhSimRepCutPackage emitter(&diagnostics);
            if (emitter.emit(design, options).success || !diagnostics.hasError() ||
                diagnosticsSummary(diagnostics).find("activity packing requires") == std::string::npos)
                return fail("Unexpected missing-profile result: " + diagnosticsSummary(diagnostics));
        }
        for (const std::string mode : {"default", "off", "on", "whole", "fullpass", "local", "probe", "probe_local"})
        {
            const bool tracked = mode != "off" && mode != "default";
            const auto package = caseRoot / mode;
            EmitOptions options;
            options.outputDir = package.string();
            options.topOverrides = {"DirtyTop"};
            const bool local = mode == "local" || mode == "probe_local";
            const bool probe = mode.starts_with("probe");
            if (local || mode == "off")
            {
                options.attributes["repcut_propagate_copies"] = local ? "1" : "0";
                options.attributes["repcut_producer_order"] = local ? "1" : "0";
                options.attributes["repcut_dedup_logic"] = local ? "1" : "0";
            }
            if (probe) options.attributes["emit_pgo_probe_hooks"] = "1";
            if (probe && local) options.attributes["repcut_activity_pack"] = "1";
            ::setenv("WOLVRIX_GRHSIM_INPUT_BIT_ACTIVATION", mode == "whole" ? "0" : "1", 1);
            ::setenv("WOLVRIX_GRHSIM_INPUT_FULLPASS_SPECIALIZATION", mode == "fullpass" ? "1" : "0", 1);
            ::unsetenv("WOLVRIX_GRHSIM_INPUT_DIRTY_TRACKING");
            if (mode != "default")
            {
                ::setenv("WOLVRIX_GRHSIM_INPUT_DIRTY_TRACKING", "1", 1);
                options.attributes["input_dirty_tracking"] = tracked ? "1" : "0";
            }
            EmitDiagnostics diagnostics;
            EmitGrhSimRepCutPackage emitter(&diagnostics);
            if (!emitter.emit(design, options).success || diagnostics.hasError())
                return fail("dirty-input " + mode + " emit failed: " + diagnosticsSummary(diagnostics));
            const bool dedup = diagnosticsSummary(diagnostics).find("GrhSIM RepCut logic dedup ") != std::string::npos;
            if (dedup != (local && !probe)) return fail("unexpected logic dedup mode in " + mode);
            if (store.storeToString(design) != original)
                return fail("dirty-input " + mode + " modified the source graph");
            if (probe)
            {
                const auto layout = package / "grhsim_Gsink_model_pgo_layout.bin";
                if (readFile(layout).empty()) return fail("missing dirty-input probe layout");
                if (local)
                {
                    for (const auto &entry : std::filesystem::directory_iterator(package))
                    {
                        const auto ext = entry.path().extension();
                        if (ext != ".bin" && ext != ".hpp" && ext != ".cpp") continue;
                        if (readFile(entry.path()) != readFile(caseRoot / "probe" / entry.path().filename()))
                            return fail("local optimizations changed the probe: " + entry.path().string());
                    }
                }
                continue;
            }
            if (mode == "local" || mode == "on")
            {
                std::string body;
                for (const auto &entry : std::filesystem::directory_iterator(package))
                {
                    if (entry.path().filename().string().starts_with("grhsim_Gsink_model_sched_") &&
                        entry.path().extension() == ".cpp")
                        body += readFile(entry.path());
                }
                if (body.find("whole_port_op [kAssign]") == std::string::npos ||
                    body.find("alias_copy_op [kAssign]") == std::string::npos)
                    return fail("copy propagation lost an output binding");
                // Internal assignments are emitted as unnamed local snapshots.
                // One XOR and the annotated copy must survive in both modes.
                std::size_t snapshots = 0;
                for (std::size_t pos = 0; (pos = body.find("const auto grhsim_v", pos)) != std::string::npos; ++pos)
                    ++snapshots;
                if (snapshots != (local ? 2u : 5u))
                    return fail("unexpected snapshot count in dirty-input " + mode);
                if (local && body.find("grhsim_slice_words<1>((repcut_port_") == std::string::npos)
                    return fail("slice did not read the propagated input");
            }
            const auto sinkHeader = readFile(package / "Gsink.h");
            if (tracked && (sinkHeader.find("std::array<std::int8_t, 128>") == std::string::npos ||
                            readFile(package / "Gsource.h").find("eval_tracked") != std::string::npos))
                return fail("dirty-input selection should track only the two unique internal inputs");
            if (!tracked && sinkHeader.find("eval_tracked") != std::string::npos)
                return fail("disabled dirty-input option changed the adapter API");
            if (mode == "off")
            {
                for (const auto &entry : std::filesystem::directory_iterator(package))
                {
                    const auto extension = entry.path().extension();
                    if (extension != ".cpp" && extension != ".hpp" && extension != ".h") continue;
                    if (readFile(entry.path()) != readFile(caseRoot / "default" / entry.path().filename()))
                        return fail("explicit dirty-input off differs from default: " + entry.path().string());
                }
            }
            const auto log = caseRoot / (mode + ".log");
            const auto executable = caseRoot / (mode + "_harness");
            const auto build = "timeout 180s make -C " + shellQuote(package.string()) + " -j2 CXX=" +
                shellQuote(compiler) + " CXXFLAGS='-std=c++20 -O2' > " + shellQuote(log.string()) + " 2>&1";
            const auto link = "timeout 60s " + shellQuote(compiler) + " -std=c++20 -O2 -pthread " +
                (tracked ? "-DTEST_TRACKED " : "") + "-I" + shellQuote(package.string()) + " " +
                shellQuote(harnessPath.string()) + " " + shellQuote((package / "libgrhsim_DirtyTop.a").string()) +
                " -o " + shellQuote(executable.string()) + " >> " + shellQuote(log.string()) + " 2>&1";
            if (std::system(build.c_str()) != 0 || std::system(link.c_str()) != 0)
                return fail("dirty-input " + mode + " build failed:\n" + readFile(log));
            for (const unsigned threads : {1u, 2u})
            {
                if (threads > availableCpuCount()) continue;
                const auto run = "timeout 30s env -u WOLVI_REPCUT_PIN_THREADS -u WOLVI_REPCUT_TIMING_JSONL -u WOLVI_REPCUT_HOST_LANE "
                    "-u WOLVI_REPCUT_HOST_SPIN_US -u WOLVI_REPCUT_WORKER_SPIN_US " +
                    std::string(threads == 2 ? "WOLVI_REPCUT_HOST_SPIN_US=0 WOLVI_REPCUT_WORKER_SPIN_US=0 " : "") +
                    "XS_EMU_THREADS=" +
                    std::to_string(threads) + " " + shellQuote(executable.string()) + " >> " +
                    shellQuote(log.string()) + " 2>&1";
                if (std::system(run.c_str()) != 0)
                    return fail("dirty-input " + mode + " N=" + std::to_string(threads) +
                                " behavior failed:\n" + readFile(log));
            }
        }
        return 0;
    }

    int runAccumulateBankCase(const std::filesystem::path &artifactRoot,
                              const std::string &compiler)
    {
        Design design;
        auto addConst = [&](Graph &g, const std::string &name, int32_t w, const std::string &lit) {
            const auto v = value(g, name, w);
            const auto op = g.createOperation(OperationKind::kConstant, g.internSymbol(name + "_op"));
            g.addResult(op, v);
            g.setAttr(op, "constValue", lit);
            return v;
        };
        auto addCounter = [&](Graph &g, const std::string &name, ValueId clk, ValueId clean, ValueId step,
                              ValueId one, ValueId zero, ValueId mask) {
            const auto reg = g.createOperation(OperationKind::kRegister, g.internSymbol(name));
            g.setAttr(reg, "width", static_cast<int64_t>(64));
            g.setAttr(reg, "isSigned", false);
            const auto q = value(g, name + "_q", 64);
            const auto read = g.createOperation(OperationKind::kRegisterReadPort, g.internSymbol(name + "_r"));
            g.addResult(read, q);
            g.setAttr(read, "regSymbol", name);
            const auto sum = value(g, name + "_sum", 64);
            g.addDeclaredSymbol(g.getValue(sum).symbol());
            const auto add = g.createOperation(OperationKind::kAdd, g.internSymbol(name + "_add"));
            g.addOperand(add, q);
            g.addOperand(add, step);
            g.addResult(add, sum);
            const auto next = value(g, name + "_next", 64);
            const auto mux = g.createOperation(OperationKind::kMux, g.internSymbol(name + "_mux"));
            g.addOperand(mux, clean);
            g.addOperand(mux, zero);
            g.addOperand(mux, sum);
            g.addResult(mux, next);
            const auto write = g.createOperation(OperationKind::kRegisterWritePort, g.internSymbol(name + "_w"));
            g.setAttr(write, "regSymbol", name);
            g.setAttr(write, "eventEdge", std::vector<std::string>{"posedge"});
            g.addOperand(write, one);
            g.addOperand(write, next);
            g.addOperand(write, mask);
            g.addOperand(write, clk);
            return std::pair{q, sum};
        };

        // Part A owns one local print-only counter (eligible for banking) and one
        // cross-partition counter whose value escapes via an output port to Part B.
        auto &partA = design.createGraph("BankPartA");
        const auto aClk = input(partA, "clock", 1);
        const auto aClean = input(partA, "clean", 1);
        const auto aDump = input(partA, "dump", 1);
        const auto aStep0 = input(partA, "step0", 64);
        const auto aStep1 = input(partA, "step1", 64);
        const auto aOne = addConst(partA, "one", 1, "1'b1");
        const auto aZero = addConst(partA, "zero", 64, "64'h0");
        const auto aMask = addConst(partA, "mask", 64, "64'hffffffffffffffff");
        const auto aFmt = partA.createValue(partA.internSymbol("fmt"), 0, false, ValueType::String);
        const auto aFmtOp = partA.createOperation(OperationKind::kConstant, partA.internSymbol("fmt_op"));
        partA.setAttr(aFmtOp, "constValue", std::string("\"T=%0d LOCAL=%0d\""));
        partA.addResult(aFmtOp, aFmt);
        const auto aOne64 = addConst(partA, "one64", 64, "64'h1");
        const auto timerCnt = addCounter(partA, "timer", aClk, aClean, aOne64, aOne, aZero, aMask);
        // Second separate kRegisterReadPort on "timer" feeding cold printA directly: when cold sinks are
        // decoupled, this read must resolve directly to visible state without materializing a value_u64_slot copy.
        const auto timerColdQ = value(partA, "timer_cold_q", 64);
        const auto timerColdRead = partA.createOperation(OperationKind::kRegisterReadPort, partA.internSymbol("timer_cold_r"));
        partA.addResult(timerColdRead, timerColdQ);
        partA.setAttr(timerColdRead, "regSymbol", std::string("timer"));
        (void)timerCnt;
        const auto localCnt = addCounter(partA, "local_cnt", aClk, aClean, aStep0, aOne, aZero, aMask);
        const auto escapedCnt = addCounter(partA, "escaped_cnt", aClk, aClean, aStep1, aOne, aZero, aMask);
        partA.bindOutputPort("escaped_out", escapedCnt.first);
        const auto printA = partA.createOperation(OperationKind::kSystemTask, partA.internSymbol("print_local"));
        partA.setAttr(printA, "name", std::string("display"));
        partA.setAttr(printA, "procKind", std::string("always_ff"));
        partA.setAttr(printA, "hasTiming", false);
        partA.setAttr(printA, "hasSideEffects", true);
        partA.setAttr(printA, "eventEdge", std::vector<std::string>{"posedge"});
        for (ValueId v : {aDump, aFmt, timerColdQ, localCnt.second, aClk}) partA.addOperand(printA, v);

        auto &partB = design.createGraph("BankPartB");
        const auto bClk = input(partB, "clock", 1);
        const auto bDump = input(partB, "dump", 1);
        const auto bEscaped = input(partB, "escaped_in", 64);
        const auto bFmt = partB.createValue(partB.internSymbol("fmt"), 0, false, ValueType::String);
        const auto bFmtOp = partB.createOperation(OperationKind::kConstant, partB.internSymbol("fmt_op"));
        partB.setAttr(bFmtOp, "constValue", std::string("\"ESCAPED=%0d\""));
        partB.addResult(bFmtOp, bFmt);
        const auto printB = partB.createOperation(OperationKind::kSystemTask, partB.internSymbol("print_escaped"));
        partB.setAttr(printB, "name", std::string("display"));
        partB.setAttr(printB, "procKind", std::string("always_ff"));
        partB.setAttr(printB, "hasTiming", false);
        partB.setAttr(printB, "hasSideEffects", true);
        partB.setAttr(printB, "eventEdge", std::vector<std::string>{"posedge"});
        for (ValueId v : {bDump, bFmt, bEscaped, bClk}) partB.addOperand(printB, v);

        auto &top = design.createGraph("BankTop");
        design.markAsTop("BankTop");
        const auto tClk = input(top, "clock", 1);
        const auto tClean = input(top, "clean", 1);
        const auto tDump = input(top, "dump", 1);
        const auto tStep0 = input(top, "step0", 64);
        const auto tStep1 = input(top, "step1", 64);
        const auto wireEsc = value(top, "wire_esc", 64);
        instance(top, "u_a", "BankPartA", {tClk, tClean, tDump, tStep0, tStep1}, {wireEsc},
                 {"clock", "clean", "dump", "step0", "step1"}, {"escaped_out"});
        instance(top, "u_b", "BankPartB", {tClk, tDump, wireEsc}, {},
                 {"clock", "dump", "escaped_in"}, {});

        const auto caseRoot = artifactRoot / "accumulate_bank";
        std::filesystem::create_directories(caseRoot);
        const auto harnessPath = caseRoot / "harness.cpp";
        {
            std::ofstream h(harnessPath);
            h << R"cpp(
#include "grhsim_BankTop.hpp"
int main() {
    GrhSIM_BankTop sim;
    sim.init();
    auto tick = [&](bool clean, bool dump, uint64_t s0, uint64_t s1) {
        sim.clock = false; sim.clean = clean; sim.dump = dump; sim.step0 = s0; sim.step1 = s1;
        sim.eval();
        sim.clock = true;
        sim.eval();
    };
    tick(true, false, 99, 99);
    tick(false, false, 3, 10);
    tick(false, false, 4, 20);
    tick(false, true, 5, 30);
    return 0;
}
)cpp";
        }

        std::string baselineOut;
        for (const int modeIdx : {0, 1, 2})
        {
            const bool enableBank = (modeIdx == 1);
            const bool decoupleCold = (modeIdx == 2);
            const std::string tag = (modeIdx == 0) ? "off" : ((modeIdx == 1) ? "on" : "cold_direct");
            const auto pkg = caseRoot / tag;
            EmitOptions options;
            options.outputDir = pkg.string();
            options.topOverrides = {"BankTop"};
            options.attributes["accumulate_bank"] = enableBank ? "1" : "0";
            if (decoupleCold)
            {
                ::setenv("WOLVRIX_GRHSIM_DECOUPLE_COLD_EVENT_SINKS", "1", 1);
            }
            EmitDiagnostics diagnostics;
            EmitGrhSimRepCutPackage emitter(&diagnostics);
            const auto emitResult = emitter.emit(design, options);
            if (decoupleCold)
            {
                ::unsetenv("WOLVRIX_GRHSIM_DECOUPLE_COLD_EVENT_SINKS");
            }
            if (!emitResult.success || diagnostics.hasError())
                return fail("accumulate_bank " + tag + " emit failed: " + diagnosticsSummary(diagnostics));
            const auto hdrA = readFile(pkg / "grhsim_Gu_a_model.hpp");
            const bool hasBankA = hdrA.find("state_reg_to_mem_grhsim_accumulate_bank_") != std::string::npos;
            if (hasBankA != enableBank)
                return fail("accumulate_bank " + tag + " unexpected bank presence in Gu_a");
            if (readFile(pkg / "grhsim_Gu_b_model.hpp").find("state_reg_to_mem_grhsim_accumulate_bank_") != std::string::npos)
                return fail("accumulate_bank " + tag + " unexpectedly banked Gu_b");
            if (decoupleCold)
            {
                const auto coldCpp = readFile(pkg / "grhsim_Gu_a_model_cold_sinks_0.cpp");
                if (coldCpp.find("state_logic_storage_.") == std::string::npos)
                    return fail("cold_direct did not read timer directly from state_logic_storage_ in cold_sinks_0.cpp");
            }

            const auto log = caseRoot / (tag + ".log");
            const auto out = caseRoot / (tag + ".out");
            const auto exe = caseRoot / (tag + "_exe");
            const auto cmd = "timeout 120s make -C " + shellQuote(pkg.string()) + " -j2 CXX=" + shellQuote(compiler) +
                " CXXFLAGS='-std=c++20 -O2' > " + shellQuote(log.string()) + " 2>&1 && " + shellQuote(compiler) +
                " -std=c++20 -O2 -pthread -I" + shellQuote(pkg.string()) + " " + shellQuote(harnessPath.string()) +
                " " + shellQuote((pkg / "libgrhsim_BankTop.a").string()) + " -o " + shellQuote(exe.string()) +
                " >> " + shellQuote(log.string()) + " 2>&1 && XS_EMU_THREADS=1 " + shellQuote(exe.string()) +
                " > " + shellQuote(out.string()) + " 2>> " + shellQuote(log.string());
            if (std::system(cmd.c_str()) != 0)
                return fail("accumulate_bank " + tag + " build/run failed:\n" + readFile(log));
            const auto text = readFile(out);
            if (text.find("T=2 LOCAL=12") == std::string::npos || text.find("ESCAPED=30") == std::string::npos)
                return fail("accumulate_bank " + tag + " wrong printed values:\n" + text);
            if (modeIdx == 0) baselineOut = text;
            else if (text != baselineOut)
                return fail("accumulate_bank " + tag + " disagrees with off:\n" + text + "\nvs\n" + baselineOut);
        }
        return 0;
    }

    int runMux1HTableReadCase(const std::filesystem::path &artifactRoot, const std::string &compiler)
    {
        Design design;
        auto addConst = [&](Graph &g, const std::string &name, int32_t width, const std::string &lit) {
            const auto v = value(g, name, width);
            const auto op = g.createOperation(OperationKind::kConstant, g.internSymbol(name + "_op"));
            g.setAttr(op, "constValue", lit);
            g.addResult(op, v);
            return v;
        };

        // Unit A builds 24 materialized 1-bit selectors (3 contiguous 8-bool chunks) and
        // reads 4 circular 8-bit outputs sharing those 24 selectors (like StdFreeList),
        // including zero-hot, one-hot, and multi-hot stimulus.
        auto &partA = design.createGraph("Mux1HPartA");
        const auto aClk = input(partA, "clock", 1);
        const auto aSelMask = input(partA, "sel_mask", 24);
        const auto aSeed = input(partA, "seed", 8);
        const auto aOne = addConst(partA, "one", 1, "1'b1");
        const auto aZero8 = addConst(partA, "zero8", 8, "8'h0");
        const auto aMask32 = addConst(partA, "mask32", 32, "32'hffffffff");

        std::vector<ValueId> sels;
        std::vector<ValueId> entries;
        for (int i = 0; i < 24; ++i)
        {
            const auto sel = value(partA, "sel_" + std::to_string(i), 1);
            partA.addDeclaredSymbol(partA.getValue(sel).symbol());
            const auto sl = partA.createOperation(OperationKind::kSliceStatic, partA.internSymbol("sl_" + std::to_string(i)));
            partA.setAttr(sl, "sliceStart", static_cast<int64_t>(i));
            partA.setAttr(sl, "sliceEnd", static_cast<int64_t>(i));
            partA.addOperand(sl, aSelMask);
            partA.addResult(sl, sel);
            sels.push_back(sel);

            const auto cIdx = addConst(partA, "c_" + std::to_string(i), 8, "8'd" + std::to_string(i * 7 + 3));
            const auto ent = value(partA, "ent_" + std::to_string(i), 8);
            partA.addDeclaredSymbol(partA.getValue(ent).symbol());
            const auto addOp = partA.createOperation(OperationKind::kAdd, partA.internSymbol("ent_add_" + std::to_string(i)));
            partA.addOperand(addOp, aSeed);
            partA.addOperand(addOp, cIdx);
            partA.addResult(addOp, ent);
            entries.push_back(ent);
        }

        std::vector<ValueId> roots;
        for (int k = 0; k < 4; ++k)
        {
            ValueId acc = ValueId::invalid();
            // Intentionally reverse leaf order on odd k to verify canonical selector sorting.
            for (int step = 0; step < 24; ++step)
            {
                const int i = (k % 2 == 0) ? step : (23 - step);
                const ValueId data = entries[(i + k) % 24];
                const auto leafVal = value(partA, "leaf_" + std::to_string(k) + "_" + std::to_string(step), 8);
                const auto muxOp = partA.createOperation(OperationKind::kMux,
                    partA.internSymbol("mux_" + std::to_string(k) + "_" + std::to_string(step)));
                partA.addOperand(muxOp, sels[i]);
                partA.addOperand(muxOp, data);
                partA.addOperand(muxOp, aZero8);
                partA.addResult(muxOp, leafVal);

                if (!acc.valid())
                {
                    acc = leafVal;
                }
                else
                {
                    const auto orVal = value(partA, "or_" + std::to_string(k) + "_" + std::to_string(step), 8);
                    const auto orOp = partA.createOperation(OperationKind::kOr,
                        partA.internSymbol("or_op_" + std::to_string(k) + "_" + std::to_string(step)));
                    partA.addOperand(orOp, acc);
                    partA.addOperand(orOp, leafVal);
                    partA.addResult(orOp, orVal);
                    acc = orVal;
                }
            }
            roots.push_back(acc);
        }

        const auto packed = value(partA, "packed_candidates", 32);
        const auto catOp = partA.createOperation(OperationKind::kConcat, partA.internSymbol("cat_candidates"));
        for (int k = 3; k >= 0; --k) partA.addOperand(catOp, roots[k]);
        partA.addResult(catOp, packed);

        const auto regSym = std::string("latched_out");
        const auto regOp = partA.createOperation(OperationKind::kRegister, partA.internSymbol(regSym));
        partA.setAttr(regOp, "width", static_cast<int64_t>(32));
        partA.setAttr(regOp, "isSigned", false);
        const auto regW = partA.createOperation(OperationKind::kRegisterWritePort, partA.internSymbol("latched_w"));
        partA.setAttr(regW, "regSymbol", regSym);
        partA.setAttr(regW, "eventEdge", std::vector<std::string>{"posedge"});
        partA.addOperand(regW, aOne);
        partA.addOperand(regW, packed);
        partA.addOperand(regW, aMask32);
        partA.addOperand(regW, aClk);

        const auto regQ = value(partA, "latched_q", 32);
        const auto regR = partA.createOperation(OperationKind::kRegisterReadPort, partA.internSymbol("latched_r"));
        partA.setAttr(regR, "regSymbol", regSym);
        partA.addResult(regR, regQ);
        partA.bindOutputPort("candidates_out", regQ);

        auto &top = design.createGraph("Mux1HTop");
        design.markAsTop("Mux1HTop");
        const auto tClk = input(top, "clock", 1);
        const auto tSel = input(top, "sel_mask", 24);
        const auto tSeed = input(top, "seed", 8);
        const auto tOut = value(top, "candidates_wire", 32);
        instance(top, "u_mux1h", "Mux1HPartA", {tClk, tSel, tSeed}, {tOut},
                 {"clock", "sel_mask", "seed"}, {"candidates_out"});
        top.bindOutputPort("result", tOut);

        const auto caseRoot = artifactRoot / "mux1h_table_read";
        std::filesystem::create_directories(caseRoot);
        const auto harnessPath = caseRoot / "harness.cpp";
        {
            std::ofstream h(harnessPath);
            h << R"cpp(
#include "grhsim_Mux1HTop.hpp"
#include <cstdint>
#include <iostream>
int main() {
    GrhSIM_Mux1HTop sim;
    sim.init();
    const std::uint32_t masks[] = {
        0u,
        1u << 0, 1u << 7, 1u << 8, 1u << 15, 1u << 16, 1u << 23,
        (1u << 2) | (1u << 5),
        (1u << 0) | (1u << 9) | (1u << 22),
        0xFFFFFFu
    };
    for (unsigned i = 0; i < sizeof(masks) / sizeof(masks[0]); ++i) {
        sim.clock = false;
        sim.sel_mask = masks[i];
        sim.seed = static_cast<std::uint8_t>(i * 13u + 5u);
        sim.eval();
        sim.clock = true;
        sim.eval();
        std::cout << i << ":" << std::hex << sim.result << "\n";
    }
    return 0;
}
)cpp";
        }

        std::string baselineOut;
        for (const bool enableMux1H : {false, true})
        {
            const std::string tag = enableMux1H ? "on" : "off";
            const auto pkg = caseRoot / tag;
            EmitOptions options;
            options.outputDir = pkg.string();
            options.topOverrides = {"Mux1HTop"};
            options.attributes["mux1h_table_read"] = enableMux1H ? "1" : "0";
            EmitDiagnostics diagnostics;
            EmitGrhSimRepCutPackage emitter(&diagnostics);
            if (!emitter.emit(design, options).success || diagnostics.hasError())
            {
                return fail("mux1h_table_read " + tag + " emit failed: " + diagnosticsSummary(diagnostics));
            }

            bool foundFamilyComment = false;
            for (const auto &entry : std::filesystem::directory_iterator(pkg))
            {
                if (entry.path().extension() == ".cpp" &&
                    entry.path().filename().string().find("grhsim_Gu_mux1h_model_sched_") == 0)
                {
                    if (readFile(entry.path()).find("Mux1H table read family: 24 selectors, 4 outputs.") != std::string::npos)
                    {
                        foundFamilyComment = true;
                    }
                }
            }
            if (foundFamilyComment != enableMux1H)
            {
                return fail("mux1h_table_read " + tag + " unexpected family emission state");
            }

            const auto log = caseRoot / (tag + ".log");
            const auto out = caseRoot / (tag + ".out");
            const auto exe = caseRoot / (tag + "_exe");
            const auto cmd = "timeout 120s make -C " + shellQuote(pkg.string()) + " -j2 CXX=" + shellQuote(compiler) +
                " CXXFLAGS='-std=c++20 -O2' > " + shellQuote(log.string()) + " 2>&1 && " +
                shellQuote(compiler) + " -std=c++20 -O2 -pthread -I" + shellQuote(pkg.string()) + " " +
                shellQuote(harnessPath.string()) + " " + shellQuote((pkg / "libgrhsim_Mux1HTop.a").string()) +
                " -o " + shellQuote(exe.string()) + " >> " + shellQuote(log.string()) +
                " 2>&1 && XS_EMU_THREADS=1 " + shellQuote(exe.string()) + " > " + shellQuote(out.string()) +
                " 2>> " + shellQuote(log.string());
            if (std::system(cmd.c_str()) != 0)
            {
                return fail("mux1h_table_read " + tag + " build/run failed:\n" + readFile(log));
            }
            const auto text = readFile(out);
            if (!enableMux1H) baselineOut = text;
            else if (text != baselineOut)
            {
                return fail("mux1h_table_read on disagrees with off:\n" + text + "\nvs\n" + baselineOut);
            }
        }
        return 0;
    }

    int runMux1HTzcntIndexedCase(const std::filesystem::path &artifactRoot, const std::string &compiler)
    {
        Design design;
        auto addConst = [&](Graph &g, const std::string &name, int32_t width, const std::string &lit) {
            const auto v = value(g, name, width);
            const auto op = g.createOperation(OperationKind::kConstant, g.internSymbol(name + "_op"));
            g.setAttr(op, "constValue", lit);
            g.addResult(op, v);
            return v;
        };

        auto &partA = design.createGraph("Mux1HTzcntPart");
        const auto aClk = input(partA, "clock", 1);
        const auto aWe = input(partA, "we", 1);
        const auto aWIdx = input(partA, "w_idx", 8);
        const auto aWData = input(partA, "w_data", 6);
        const auto aWordSel = input(partA, "word_sel64", 64);
        const auto aSeed = input(partA, "seed", 6);
        const auto aOne = addConst(partA, "one", 1, "1'b1");
        const auto aZero6 = addConst(partA, "zero6", 6, "6'h0");
        const auto aMask6 = addConst(partA, "mask6", 6, "6'h3f");
        const auto aMask16 = addConst(partA, "mask16", 16, "16'hffff");

        // 1) 64-entry 6-bit register bank + 1-bit valid bank read via unmaterialized
        //    64-way word-bit slices of an internal 64-bit register (exercising
        //    in-supernode kWordBitSlice + kStateOffsetTable + width==1 kAnd swap).
        const auto aMask64 = addConst(partA, "mask64", 64, "64'hffffffffffffffff");
        const std::string selRegSym = "word_sel64_reg";
        const auto selReg = partA.createOperation(OperationKind::kRegister, partA.internSymbol(selRegSym));
        partA.setAttr(selReg, "width", static_cast<int64_t>(64));
        partA.setAttr(selReg, "isSigned", false);
        const auto selRegW = partA.createOperation(OperationKind::kRegisterWritePort, partA.internSymbol("sel_reg_w"));
        partA.setAttr(selRegW, "regSymbol", selRegSym);
        partA.setAttr(selRegW, "eventEdge", std::vector<std::string>{"posedge"});
        partA.addOperand(selRegW, aOne);
        partA.addOperand(selRegW, aWordSel);
        partA.addOperand(selRegW, aMask64);
        partA.addOperand(selRegW, aClk);
        const auto selRegQ = value(partA, "word_sel64_q", 64);
        const auto selRegR = partA.createOperation(OperationKind::kRegisterReadPort, partA.internSymbol("sel_reg_r"));
        partA.setAttr(selRegR, "regSymbol", selRegSym);
        partA.addResult(selRegR, selRegQ);

        std::vector<ValueId> bankDataQ(64);
        std::vector<ValueId> bankValQ(64);
        std::vector<ValueId> unmatSlices(64);
        for (int i = 0; i < 64; ++i)
        {
            const std::string dSym = "bank_d_" + std::to_string(i);
            const auto dReg = partA.createOperation(OperationKind::kRegister, partA.internSymbol(dSym));
            partA.setAttr(dReg, "width", static_cast<int64_t>(6));
            partA.setAttr(dReg, "isSigned", false);

            const auto idxC = addConst(partA, "idx64_" + std::to_string(i), 8, "8'd" + std::to_string(i));
            const auto eqV = value(partA, "eq64_" + std::to_string(i), 1);
            const auto eqOp = partA.createOperation(OperationKind::kEq, partA.internSymbol("eq64_op_" + std::to_string(i)));
            partA.addOperand(eqOp, aWIdx);
            partA.addOperand(eqOp, idxC);
            partA.addResult(eqOp, eqV);
            const auto enV = value(partA, "en64_" + std::to_string(i), 1);
            const auto enOp = partA.createOperation(OperationKind::kAnd, partA.internSymbol("en64_op_" + std::to_string(i)));
            partA.addOperand(enOp, aWe);
            partA.addOperand(enOp, eqV);
            partA.addResult(enOp, enV);

            const auto dW = partA.createOperation(OperationKind::kRegisterWritePort, partA.internSymbol("dw_" + std::to_string(i)));
            partA.setAttr(dW, "regSymbol", dSym);
            partA.setAttr(dW, "eventEdge", std::vector<std::string>{"posedge"});
            partA.addOperand(dW, enV);
            partA.addOperand(dW, aWData);
            partA.addOperand(dW, aMask6);
            partA.addOperand(dW, aClk);

            const auto dQ = value(partA, "dq_" + std::to_string(i), 6);
            const auto dR = partA.createOperation(OperationKind::kRegisterReadPort, partA.internSymbol("dr_" + std::to_string(i)));
            partA.setAttr(dR, "regSymbol", dSym);
            partA.addResult(dR, dQ);
            bankDataQ[i] = dQ;

            const std::string vSym = "bank_v_" + std::to_string(i);
            const auto vReg = partA.createOperation(OperationKind::kRegister, partA.internSymbol(vSym));
            partA.setAttr(vReg, "width", static_cast<int64_t>(1));
            partA.setAttr(vReg, "isSigned", false);
            const auto vBit = value(partA, "vbit_" + std::to_string(i), 1);
            const auto vSl = partA.createOperation(OperationKind::kSliceStatic, partA.internSymbol("vsl_" + std::to_string(i)));
            partA.setAttr(vSl, "sliceStart", static_cast<int64_t>(0));
            partA.setAttr(vSl, "sliceEnd", static_cast<int64_t>(0));
            partA.addOperand(vSl, aWData);
            partA.addResult(vSl, vBit);
            const auto vW = partA.createOperation(OperationKind::kRegisterWritePort, partA.internSymbol("vw_" + std::to_string(i)));
            partA.setAttr(vW, "regSymbol", vSym);
            partA.setAttr(vW, "eventEdge", std::vector<std::string>{"posedge"});
            partA.addOperand(vW, enV);
            partA.addOperand(vW, vBit);
            partA.addOperand(vW, aOne);
            partA.addOperand(vW, aClk);

            const auto vQ = value(partA, "vq_" + std::to_string(i), 1);
            const auto vR = partA.createOperation(OperationKind::kRegisterReadPort, partA.internSymbol("vr_" + std::to_string(i)));
            partA.setAttr(vR, "regSymbol", vSym);
            partA.addResult(vR, vQ);
            bankValQ[i] = vQ;

            // Unmaterialized 1-bit slice of internal 64-bit register read inside the same supernode.
            const auto slV = value(partA, "wsel_" + std::to_string(i), 1);
            const auto slOp = partA.createOperation(OperationKind::kSliceStatic, partA.internSymbol("wsel_op_" + std::to_string(i)));
            partA.setAttr(slOp, "sliceStart", static_cast<int64_t>(i));
            partA.setAttr(slOp, "sliceEnd", static_cast<int64_t>(i));
            partA.addOperand(slOp, selRegQ);
            partA.addResult(slOp, slV);
            unmatSlices[i] = slV;
        }

        // Build 64-way data Mux1H and 64-way 1-bit valid Mux1H (with state bool as op0 and slice as op1).
        ValueId dataAcc = ValueId::invalid();
        ValueId valAcc = ValueId::invalid();
        for (int i = 0; i < 64; ++i)
        {
            const auto leafD = value(partA, "leaf_d_" + std::to_string(i), 6);
            const auto muxD = partA.createOperation(OperationKind::kMux, partA.internSymbol("mux_d_" + std::to_string(i)));
            partA.addOperand(muxD, unmatSlices[i]);
            partA.addOperand(muxD, bankDataQ[i]);
            partA.addOperand(muxD, aZero6);
            partA.addResult(muxD, leafD);
            if (!dataAcc.valid()) dataAcc = leafD;
            else
            {
                const auto orD = value(partA, "or_d_" + std::to_string(i), 6);
                const auto orOp = partA.createOperation(OperationKind::kOr, partA.internSymbol("or_d_op_" + std::to_string(i)));
                partA.addOperand(orOp, dataAcc);
                partA.addOperand(orOp, leafD);
                partA.addResult(orOp, orD);
                dataAcc = orD;
            }

            const auto leafV = value(partA, "leaf_v_" + std::to_string(i), 1);
            const auto andV = partA.createOperation(OperationKind::kAnd, partA.internSymbol("and_v_" + std::to_string(i)));
            // Put state register bool FIRST and word-slice SECOND to test 1-bit operand swap!
            partA.addOperand(andV, bankValQ[i]);
            partA.addOperand(andV, unmatSlices[i]);
            partA.addResult(andV, leafV);
            if (!valAcc.valid()) valAcc = leafV;
            else
            {
                const auto orV = value(partA, "or_v_" + std::to_string(i), 1);
                const auto orOp = partA.createOperation(OperationKind::kOr, partA.internSymbol("or_v_op_" + std::to_string(i)));
                partA.addOperand(orOp, valAcc);
                partA.addOperand(orOp, leafV);
                partA.addResult(orOp, orV);
                valAcc = orV;
            }
        }

        // 2) 96-way (> 64 multi-word wmask!) materialized bool-slot selectors (sourced from
        //    96 slice supernodes of 64-bit + 32-bit inputs, like StdFreeList/Rob) mixing
        //    state_scalar, materialized value_slot, and constant-0 choices across 2 outputs!
        const auto aBoolSelLo = input(partA, "bool_sel_lo", 64);
        const auto aBoolSelHi = input(partA, "bool_sel_hi", 32);
        std::vector<ValueId> boolSels96(96);
        std::vector<ValueId> choices96(96);
        for (int i = 0; i < 96; ++i)
        {
            const auto bSel = value(partA, "m96_sel_" + std::to_string(i), 1);
            const auto sl96 = partA.createOperation(OperationKind::kSliceStatic, partA.internSymbol("m96_sl_" + std::to_string(i)));
            const int bitPos = (i < 64) ? i : (i - 64);
            partA.setAttr(sl96, "sliceStart", static_cast<int64_t>(bitPos));
            partA.setAttr(sl96, "sliceEnd", static_cast<int64_t>(bitPos));
            partA.addOperand(sl96, (i < 64) ? aBoolSelLo : aBoolSelHi);
            partA.addResult(sl96, bSel);
            boolSels96[i] = bSel;

            if (i % 7 == 0)
            {
                choices96[i] = aZero6; // Zero sentinel test
            }
            else if (i % 2 == 0)
            {
                choices96[i] = bankDataQ[i % 64]; // State storage field
            }
            else
            {
                const auto cAdd = addConst(partA, "m96_k_" + std::to_string(i), 6, "6'd" + std::to_string((i * 5 + 1) & 63));
                const auto matV = value(partA, "m96_val_" + std::to_string(i), 6);
                // Slicing an input forces a separate source supernode so matV is materialized into value_u8_slots_!
                const auto addOp = partA.createOperation(OperationKind::kAdd, partA.internSymbol("m96_add_" + std::to_string(i)));
                partA.addOperand(addOp, aSeed);
                partA.addOperand(addOp, cAdd);
                partA.addResult(addOp, matV);
                choices96[i] = matV;
            }
        }

        ValueId mixAcc0 = ValueId::invalid();
        ValueId mixAcc1 = ValueId::invalid();
        for (int i = 0; i < 96; ++i)
        {
            const auto leaf0 = value(partA, "leaf_m96_0_" + std::to_string(i), 6);
            const auto mux0 = partA.createOperation(OperationKind::kMux, partA.internSymbol("mux_m96_0_" + std::to_string(i)));
            partA.addOperand(mux0, boolSels96[i]);
            partA.addOperand(mux0, choices96[i]);
            partA.addOperand(mux0, aZero6);
            partA.addResult(mux0, leaf0);
            if (!mixAcc0.valid()) mixAcc0 = leaf0;
            else
            {
                const auto orM = value(partA, "or_m96_0_" + std::to_string(i), 6);
                const auto orOp = partA.createOperation(OperationKind::kOr, partA.internSymbol("or_m96_0_op_" + std::to_string(i)));
                partA.addOperand(orOp, mixAcc0);
                partA.addOperand(orOp, leaf0);
                partA.addResult(orOp, orM);
                mixAcc0 = orM;
            }

            const auto leaf1 = value(partA, "leaf_m96_1_" + std::to_string(i), 6);
            const auto mux1 = partA.createOperation(OperationKind::kMux, partA.internSymbol("mux_m96_1_" + std::to_string(i)));
            partA.addOperand(mux1, boolSels96[i]);
            partA.addOperand(mux1, choices96[(i + 1) % 96]);
            partA.addOperand(mux1, aZero6);
            partA.addResult(mux1, leaf1);
            if (!mixAcc1.valid()) mixAcc1 = leaf1;
            else
            {
                const auto orM = value(partA, "or_m96_1_" + std::to_string(i), 6);
                const auto orOp = partA.createOperation(OperationKind::kOr, partA.internSymbol("or_m96_1_op_" + std::to_string(i)));
                partA.addOperand(orOp, mixAcc1);
                partA.addOperand(orOp, leaf1);
                partA.addResult(orOp, orM);
                mixAcc1 = orM;
            }
        }

        const auto mixAcc = value(partA, "mix_xor6", 6);
        const auto mixXor = partA.createOperation(OperationKind::kXor, partA.internSymbol("mix_xor_op"));
        partA.addOperand(mixXor, mixAcc0);
        partA.addOperand(mixXor, mixAcc1);
        partA.addResult(mixXor, mixAcc);

        // 3) Direct word-bit mask folding ((sel & (data_word >> 16)) != 0),
        //    inverted state-bool table lookup (kNot(bankValQ[i])), and
        //    wide-vector static bit-offset table lookup (kWideBitSliceTable).
        const auto aZero1 = addConst(partA, "zero1", 1, "1'b0");
        const auto aZero4 = addConst(partA, "zero4", 4, "4'h0");
        const auto aData64 = input(partA, "data64_in", 64);
        const auto aWide128 = input(partA, "wide128_in", 128);
        ValueId directMaskAcc = ValueId::invalid();
        for (int i = 0; i < 64; ++i)
        {
            const int srcBit = (i < 32) ? (i + 16) : ((i - 32) + 8);
            const auto dBit = value(partA, "dm_bit_" + std::to_string(i), 1);
            const auto dSl = partA.createOperation(OperationKind::kSliceStatic, partA.internSymbol("dm_sl_" + std::to_string(i)));
            partA.setAttr(dSl, "sliceStart", static_cast<int64_t>(srcBit));
            partA.setAttr(dSl, "sliceEnd", static_cast<int64_t>(srcBit));
            partA.addOperand(dSl, aData64);
            partA.addResult(dSl, dBit);

            const auto leafDm = value(partA, "leaf_dm_" + std::to_string(i), 1);
            const auto muxDm = partA.createOperation(OperationKind::kMux, partA.internSymbol("mux_dm_" + std::to_string(i)));
            partA.addOperand(muxDm, (i < 32) ? unmatSlices[i] : boolSels96[i]);
            partA.addOperand(muxDm, dBit);
            partA.addOperand(muxDm, aZero1);
            partA.addResult(muxDm, leafDm);
            if (!directMaskAcc.valid()) directMaskAcc = leafDm;
            else
            {
                const auto orDm = value(partA, "or_dm_" + std::to_string(i), 1);
                const auto orOp = partA.createOperation(OperationKind::kOr, partA.internSymbol("or_dm_op_" + std::to_string(i)));
                partA.addOperand(orOp, directMaskAcc);
                partA.addOperand(orOp, leafDm);
                partA.addResult(orOp, orDm);
                directMaskAcc = orDm;
            }
        }

        ValueId invValAcc = ValueId::invalid();
        for (int i = 0; i < 64; ++i)
        {
            const auto notV = value(partA, "not_vq_" + std::to_string(i), 1);
            const auto notOp = partA.createOperation(OperationKind::kNot, partA.internSymbol("not_vq_op_" + std::to_string(i)));
            partA.addOperand(notOp, bankValQ[i]);
            partA.addResult(notOp, notV);

            const auto leafInv = value(partA, "leaf_inv_" + std::to_string(i), 1);
            const auto andInv = partA.createOperation(OperationKind::kAnd, partA.internSymbol("and_inv_" + std::to_string(i)));
            partA.addOperand(andInv, unmatSlices[i]);
            partA.addOperand(andInv, notV);
            partA.addResult(andInv, leafInv);
            if (!invValAcc.valid()) invValAcc = leafInv;
            else
            {
                const auto orInv = value(partA, "or_inv_" + std::to_string(i), 1);
                const auto orOp = partA.createOperation(OperationKind::kOr, partA.internSymbol("or_inv_op_" + std::to_string(i)));
                partA.addOperand(orOp, invValAcc);
                partA.addOperand(orOp, leafInv);
                partA.addResult(orOp, orInv);
                invValAcc = orInv;
            }
        }

        ValueId wideSliceAcc4 = ValueId::invalid();
        for (int i = 0; i < 16; ++i)
        {
            const int bOff = i * 7 + 3;
            const auto wbVal = value(partA, "wb_val4_" + std::to_string(i), 4);
            const auto wbSl = partA.createOperation(OperationKind::kSliceStatic, partA.internSymbol("wb_sl4_" + std::to_string(i)));
            partA.setAttr(wbSl, "sliceStart", static_cast<int64_t>(bOff));
            partA.setAttr(wbSl, "sliceEnd", static_cast<int64_t>(bOff + 3));
            partA.addOperand(wbSl, aWide128);
            partA.addResult(wbSl, wbVal);

            const auto leafWb = value(partA, "leaf_wb4_" + std::to_string(i), 4);
            const auto muxWb = partA.createOperation(OperationKind::kMux, partA.internSymbol("mux_wb4_" + std::to_string(i)));
            partA.addOperand(muxWb, unmatSlices[i]);
            partA.addOperand(muxWb, wbVal);
            partA.addOperand(muxWb, aZero4);
            partA.addResult(muxWb, leafWb);
            if (!wideSliceAcc4.valid()) wideSliceAcc4 = leafWb;
            else
            {
                const auto orWb = value(partA, "or_wb4_" + std::to_string(i), 4);
                const auto orOp = partA.createOperation(OperationKind::kOr, partA.internSymbol("or_wb4_op_" + std::to_string(i)));
                partA.addOperand(orOp, wideSliceAcc4);
                partA.addOperand(orOp, leafWb);
                partA.addResult(orOp, orWb);
                wideSliceAcc4 = orWb;
            }
        }
        const auto wideBitAcc = value(partA, "wb_any1", 1);
        const auto wbNeOp = partA.createOperation(OperationKind::kNe, partA.internSymbol("wb_ne_op"));
        partA.addOperand(wbNeOp, wideSliceAcc4);
        partA.addOperand(wbNeOp, aZero4);
        partA.addResult(wbNeOp, wideBitAcc);

        // 4) 16-way 1-bit Mux1H mixing 1-bit kMux(..., 0), kSliceStatic without sliceEnd,
        //    kSliceDynamic with signed-MSB=1 constant index ("4'sh8".."4'shf"), and two
        //    in-supernode local uint8_t temporaries (2-group kDirectWordBitMask), PLUS
        //    16-way 1-bit Mux1H with common 1-bit kAnd(bankValQ[i], commonGate) peeling.
        const auto localSel16 = value(partA, "local_sel16", 16);
        {
            const auto sLo = value(partA, "local_sel16_lo", 16);
            const auto sLoOp = partA.createOperation(OperationKind::kSliceStatic, partA.internSymbol("local_sel16_lo_op"));
            partA.setAttr(sLoOp, "sliceStart", static_cast<int64_t>(0));
            partA.setAttr(sLoOp, "sliceEnd", static_cast<int64_t>(15));
            partA.addOperand(sLoOp, selRegQ);
            partA.addResult(sLoOp, sLo);
            const auto dHi = value(partA, "local_sel16_hi", 16);
            const auto dHiOp = partA.createOperation(OperationKind::kSliceStatic, partA.internSymbol("local_sel16_hi_op"));
            partA.setAttr(dHiOp, "sliceStart", static_cast<int64_t>(16));
            partA.setAttr(dHiOp, "sliceEnd", static_cast<int64_t>(31));
            partA.addOperand(dHiOp, aData64);
            partA.addResult(dHiOp, dHi);
            const auto xorOp = partA.createOperation(OperationKind::kXor, partA.internSymbol("local_sel16_xor_op"));
            partA.addOperand(xorOp, sLo);
            partA.addOperand(xorOp, dHi);
            partA.addResult(xorOp, localSel16);
        }
        const auto localData8A = value(partA, "local_data8_a", 8);
        const auto localData8B = value(partA, "local_data8_b", 8);
        {
            const auto dA0 = value(partA, "ld8_a0", 8);
            const auto dA0Op = partA.createOperation(OperationKind::kSliceStatic, partA.internSymbol("ld8_a0_op"));
            partA.setAttr(dA0Op, "sliceStart", static_cast<int64_t>(0));
            partA.setAttr(dA0Op, "sliceEnd", static_cast<int64_t>(7));
            partA.addOperand(dA0Op, aData64);
            partA.addResult(dA0Op, dA0);
            const auto dA1 = value(partA, "ld8_a1", 8);
            const auto dA1Op = partA.createOperation(OperationKind::kSliceStatic, partA.internSymbol("ld8_a1_op"));
            partA.setAttr(dA1Op, "sliceStart", static_cast<int64_t>(8));
            partA.setAttr(dA1Op, "sliceEnd", static_cast<int64_t>(15));
            partA.addOperand(dA1Op, aData64);
            partA.addResult(dA1Op, dA1);
            const auto xorA = partA.createOperation(OperationKind::kXor, partA.internSymbol("ld8_xa_op"));
            partA.addOperand(xorA, dA0);
            partA.addOperand(xorA, dA1);
            partA.addResult(xorA, localData8A);

            const auto dB0 = value(partA, "ld8_b0", 8);
            const auto dB0Op = partA.createOperation(OperationKind::kSliceStatic, partA.internSymbol("ld8_b0_op"));
            partA.setAttr(dB0Op, "sliceStart", static_cast<int64_t>(32));
            partA.setAttr(dB0Op, "sliceEnd", static_cast<int64_t>(39));
            partA.addOperand(dB0Op, aData64);
            partA.addResult(dB0Op, dB0);
            const auto xorB = partA.createOperation(OperationKind::kXor, partA.internSymbol("ld8_xb_op"));
            partA.addOperand(xorB, dB0);
            partA.addOperand(xorB, dA1);
            partA.addResult(xorB, localData8B);
        }
        ValueId localTwoGroupAcc = ValueId::invalid();
        ValueId commonGateAcc = ValueId::invalid();
        const auto commonGateBit = value(partA, "common_gate_bit", 1);
        {
            const auto cgOp = partA.createOperation(OperationKind::kSliceStatic, partA.internSymbol("cg_sl_op"));
            partA.setAttr(cgOp, "sliceStart", static_cast<int64_t>(2));
            partA.setAttr(cgOp, "sliceEnd", static_cast<int64_t>(2));
            partA.addOperand(cgOp, aSeed);
            partA.addResult(cgOp, commonGateBit);
        }
        for (int i = 0; i < 16; ++i)
        {
            const auto selBit = value(partA, "lsel16_b_" + std::to_string(i), 1);
            if (i < 8)
            {
                // kSliceStatic with sliceEnd intentionally omitted!
                const auto slOp = partA.createOperation(OperationKind::kSliceStatic, partA.internSymbol("lsel16_st_" + std::to_string(i)));
                partA.setAttr(slOp, "sliceStart", static_cast<int64_t>(i));
                partA.addOperand(slOp, localSel16);
                partA.addResult(slOp, selBit);
            }
            else
            {
                // kSliceDynamic with signed-MSB=1 constant literal ("4'sh8".."4'shf")!
                static constexpr const char *kHex = "0123456789abcdef";
                const auto idxC = addConst(partA, "lsel16_didx_" + std::to_string(i), 4, std::string("4'sh") + kHex[i]);
                const auto dynOp = partA.createOperation(OperationKind::kSliceDynamic, partA.internSymbol("lsel16_dy_" + std::to_string(i)));
                partA.setAttr(dynOp, "sliceWidth", static_cast<int64_t>(1));
                partA.addOperand(dynOp, localSel16);
                partA.addOperand(dynOp, idxC);
                partA.addResult(dynOp, selBit);
            }
            const auto chBit = value(partA, "lch16_b_" + std::to_string(i), 1);
            const auto chSl = partA.createOperation(OperationKind::kSliceStatic, partA.internSymbol("lch16_sl_" + std::to_string(i)));
            partA.setAttr(chSl, "sliceStart", static_cast<int64_t>(i % 8));
            partA.addOperand(chSl, (i < 8) ? localData8A : localData8B);
            partA.addResult(chSl, chBit);

            const auto leafLg = value(partA, "leaf_lg_" + std::to_string(i), 1);
            if (i % 2 == 0)
            {
                // 1-bit kMux(chBit, selBit, 0) with data FIRST and word-slice SECOND to test 1-bit kMux swap!
                const auto muxLg = partA.createOperation(OperationKind::kMux, partA.internSymbol("mux_lg_" + std::to_string(i)));
                partA.addOperand(muxLg, chBit);
                partA.addOperand(muxLg, selBit);
                partA.addOperand(muxLg, aZero1);
                partA.addResult(muxLg, leafLg);
            }
            else
            {
                const auto andLg = partA.createOperation(OperationKind::kAnd, partA.internSymbol("and_lg_" + std::to_string(i)));
                partA.addOperand(andLg, selBit);
                partA.addOperand(andLg, chBit);
                partA.addResult(andLg, leafLg);
            }
            if (!localTwoGroupAcc.valid()) localTwoGroupAcc = leafLg;
            else
            {
                const auto orLg = value(partA, "or_lg_" + std::to_string(i), 1);
                const auto orOp = partA.createOperation(OperationKind::kOr, partA.internSymbol("or_lg_op_" + std::to_string(i)));
                partA.addOperand(orOp, localTwoGroupAcc);
                partA.addOperand(orOp, leafLg);
                partA.addResult(orOp, orLg);
                localTwoGroupAcc = orLg;
            }

            // Common 1-bit kAnd(bankValQ[i], commonGateBit) choice!
            const auto gatedVal = value(partA, "cg_val_" + std::to_string(i), 1);
            const auto gatedAnd = partA.createOperation(OperationKind::kAnd, partA.internSymbol("cg_and_" + std::to_string(i)));
            partA.addOperand(gatedAnd, (i % 2 == 0) ? bankValQ[i + 16] : commonGateBit);
            partA.addOperand(gatedAnd, (i % 2 == 0) ? commonGateBit : bankValQ[i + 16]);
            partA.addResult(gatedAnd, gatedVal);

            const auto leafCg = value(partA, "leaf_cg_" + std::to_string(i), 1);
            const auto muxCg = partA.createOperation(OperationKind::kMux, partA.internSymbol("mux_cg_" + std::to_string(i)));
            partA.addOperand(muxCg, unmatSlices[i + 16]);
            partA.addOperand(muxCg, gatedVal);
            partA.addOperand(muxCg, aZero1);
            partA.addResult(muxCg, leafCg);
            if (!commonGateAcc.valid()) commonGateAcc = leafCg;
            else
            {
                const auto orCg = value(partA, "or_cg_" + std::to_string(i), 1);
                const auto orOp = partA.createOperation(OperationKind::kOr, partA.internSymbol("or_cg_op_" + std::to_string(i)));
                partA.addOperand(orOp, commonGateAcc);
                partA.addOperand(orOp, leafCg);
                partA.addResult(orOp, orCg);
                commonGateAcc = orCg;
            }
        }

        const auto extraFold0 = value(partA, "wb_any1_fold", 1);
        {
            const auto xOp = partA.createOperation(OperationKind::kXor, partA.internSymbol("wb_fold_op"));
            partA.addOperand(xOp, wideBitAcc);
            partA.addOperand(xOp, localTwoGroupAcc);
            partA.addResult(xOp, extraFold0);
        }
        const auto extraFold1 = value(partA, "inv_fold", 1);
        {
            const auto xOp = partA.createOperation(OperationKind::kXor, partA.internSymbol("inv_fold_op"));
            partA.addOperand(xOp, invValAcc);
            partA.addOperand(xOp, commonGateAcc);
            partA.addResult(xOp, extraFold1);
        }

        const auto packed16 = value(partA, "packed16", 16);
        const auto catOp = partA.createOperation(OperationKind::kConcat, partA.internSymbol("cat16"));
        partA.addOperand(catOp, extraFold0);
        partA.addOperand(catOp, extraFold1);
        partA.addOperand(catOp, directMaskAcc);
        partA.addOperand(catOp, valAcc);
        partA.addOperand(catOp, mixAcc);
        partA.addOperand(catOp, dataAcc);
        partA.addResult(catOp, packed16);

        const std::string outRegSym = "out_reg16";
        const auto outReg = partA.createOperation(OperationKind::kRegister, partA.internSymbol(outRegSym));
        partA.setAttr(outReg, "width", static_cast<int64_t>(16));
        partA.setAttr(outReg, "isSigned", false);
        const auto outW = partA.createOperation(OperationKind::kRegisterWritePort, partA.internSymbol("out_w16"));
        partA.setAttr(outW, "regSymbol", outRegSym);
        partA.setAttr(outW, "eventEdge", std::vector<std::string>{"posedge"});
        partA.addOperand(outW, aOne);
        partA.addOperand(outW, packed16);
        partA.addOperand(outW, aMask16);
        partA.addOperand(outW, aClk);
        const auto outQ = value(partA, "out_q16", 16);
        const auto outR = partA.createOperation(OperationKind::kRegisterReadPort, partA.internSymbol("out_r16"));
        partA.setAttr(outR, "regSymbol", outRegSym);
        partA.addResult(outR, outQ);
        partA.bindOutputPort("res16", outQ);

        auto &top = design.createGraph("Mux1HTzcntTop");
        design.markAsTop("Mux1HTzcntTop");
        const auto tClk = input(top, "clock", 1);
        const auto tWe = input(top, "we", 1);
        const auto tWIdx = input(top, "w_idx", 8);
        const auto tWData = input(top, "w_data", 6);
        const auto tWordSel = input(top, "word_sel64", 64);
        const auto tBoolLo = input(top, "bool_sel_lo", 64);
        const auto tBoolHi = input(top, "bool_sel_hi", 32);
        const auto tSeed = input(top, "seed", 6);
        const auto tData64 = input(top, "data64_in", 64);
        const auto tWide128 = input(top, "wide128_in", 128);
        const auto tOut = value(top, "res16_w", 16);
        instance(top, "u_tz", "Mux1HTzcntPart",
                 {tClk, tWe, tWIdx, tWData, tWordSel, tSeed, tBoolLo, tBoolHi, tData64, tWide128}, {tOut},
                 {"clock", "we", "w_idx", "w_data", "word_sel64", "seed", "bool_sel_lo", "bool_sel_hi", "data64_in", "wide128_in"}, {"res16"});
        top.bindOutputPort("result", tOut);

        const auto caseRoot = artifactRoot / "mux1h_tzcnt_indexed";
        std::filesystem::create_directories(caseRoot);
        const auto harnessPath = caseRoot / "harness.cpp";
        {
            std::ofstream h(harnessPath);
            h << R"cpp(
#include "grhsim_Mux1HTzcntTop.hpp"
#include <cstdint>
#include <iostream>
int main() {
    GrhSIM_Mux1HTzcntTop sim;
    sim.init();
    for (unsigned i = 0; i < 64u; ++i) {
        sim.clock = false;
        sim.we = true;
        sim.w_idx = static_cast<std::uint8_t>(i);
        sim.w_data = static_cast<std::uint8_t>((i * 11u + 3u) & 0x3Fu);
        sim.word_sel64 = 0;
        sim.bool_sel_lo = 0;
        sim.bool_sel_hi = 0;
        sim.seed = 0;
        sim.data64_in = 0;
        sim.wide128_in = {0, 0};
        sim.eval();
        sim.clock = true;
        sim.eval();
    }
    sim.we = false;
    const std::uint64_t masks[] = {
        UINT64_C(0),
        UINT64_C(1) << 0,
        UINT64_C(1) << 1,
        UINT64_C(1) << 31,
        UINT64_C(1) << 32,
        UINT64_C(1) << 63,
        (UINT64_C(1) << 5) | (UINT64_C(1) << 42),
        (UINT64_C(1) << 0) | (UINT64_C(1) << 19) | (UINT64_C(1) << 63),
        ~UINT64_C(0)
    };
    for (unsigned step = 0; step < 192u; ++step) {
        sim.clock = false;
        sim.w_idx = static_cast<std::uint8_t>(step % 100u);
        sim.word_sel64 = masks[step % (sizeof(masks) / sizeof(masks[0]))] ^ (UINT64_C(1) << (step % 64u));
        const unsigned bIdx = step % 100u;
        sim.bool_sel_lo = (bIdx < 64u ? (UINT64_C(1) << bIdx) : UINT64_C(0)) |
                          ((step % 11u == 0u) ? ((UINT64_C(1) << 7) | (UINT64_C(1) << 63)) : UINT64_C(0));
        sim.bool_sel_hi = (bIdx >= 64u && bIdx < 96u ? (UINT32_C(1) << (bIdx - 64u)) : UINT32_C(0)) |
                          ((step % 13u == 0u) ? ((UINT32_C(1) << 0) | (UINT32_C(1) << 31)) : UINT32_C(0));
        // Cover the empty mask, every single bit, and the dense case explicitly.
        if (step == 120u) {
            sim.word_sel64 = 0;
            sim.bool_sel_lo = 0;
            sim.bool_sel_hi = 0;
        } else if (step > 120u && step <= 184u) {
            sim.word_sel64 = UINT64_C(1) << (step - 121u);
        } else if (step == 191u) {
            sim.word_sel64 = ~UINT64_C(0);
            sim.bool_sel_lo = ~UINT64_C(0);
            sim.bool_sel_hi = ~UINT32_C(0);
        }
        sim.seed = static_cast<std::uint8_t>((step * 7u + 9u) & 0x3Fu);
        sim.data64_in = 0x9e3779b97f4a7c15ULL * (step + 1u) ^ (UINT64_C(1) << ((step + 17u) % 64u));
        sim.wide128_in = {
            0xbf58476d1ce4e5b9ULL ^ (0x100000001b3ULL * step),
            0x94d049bb133111ebULL + step * 131u
        };
        sim.eval();
        sim.clock = true;
        sim.eval();
        std::cout << step << ":" << std::hex << sim.result << "\n";
    }
    return 0;
}
)cpp";
        }

        std::string baselineOut;
        for (const bool enableMux1H : {false, true})
        {
            const std::string tag = enableMux1H ? "on" : "off";
            const auto pkg = caseRoot / tag;
            EmitOptions options;
            options.outputDir = pkg.string();
            options.topOverrides = {"Mux1HTzcntTop"};
            options.attributes["emit_pgo_probe_hooks"] = "1";
            options.attributes["mux1h_table_read"] = enableMux1H ? "1" : "0";
            EmitDiagnostics diagnostics;
            EmitGrhSimRepCutPackage emitter(&diagnostics);
            if (!emitter.emit(design, options).success || diagnostics.hasError())
            {
                return fail("mux1h_tzcnt_indexed " + tag + " emit failed: " + diagnosticsSummary(diagnostics));
            }
            if (enableMux1H)
            {
                bool sawCtz = false;
                bool sawOffsetTable = false;
                bool sawMultiWordPack = false;
                bool sawDirectWordMask = false;
                bool sawMultiGroupDirectMask = false;
                bool sawPostGate = false;
                bool sawWideSliceTable = false;
                bool sawAnySwitchFallback = false;
                for (const auto &entry : std::filesystem::directory_iterator(pkg))
                {
                    if (entry.path().extension() != ".cpp" ||
                        entry.path().filename().string().find("grhsim_Gu_tz_model_sched_") != 0)
                    {
                        continue;
                    }
                    const std::string txt = readFile(entry.path());
                    if (txt.find("__builtin_ctzll(") != std::string::npos) sawCtz = true;
                    if (txt.find("offsetof(state_logic_storage_t,") != std::string::npos) sawOffsetTable = true;
                    if (txt.find("grhsim_pack_bool64(") != std::string::npos &&
                        txt.find("__builtin_ctz(") != std::string::npos) sawMultiWordPack = true;
                    if (txt.find("(mux1h_dw_ >> 16u)") != std::string::npos) sawDirectWordMask = true;
                    if (txt.find("(mux1h_dw_ << 8u)") != std::string::npos) sawMultiGroupDirectMask = true;
                    if (txt.find("mux1h_pgate_") != std::string::npos) sawPostGate = true;
                    if (txt.find("mux1h_vsrc_") != std::string::npos) sawWideSliceTable = true;
                    if (txt.find("switch (mux1h_bit_)") != std::string::npos) sawAnySwitchFallback = true;
                }
                if (!sawCtz || !sawOffsetTable || !sawMultiWordPack || !sawDirectWordMask ||
                    !sawMultiGroupDirectMask || !sawPostGate || !sawWideSliceTable || sawAnySwitchFallback)
                {
                    return fail("mux1h_tzcnt_indexed missing expected tzcnt/offsetof/pack64/directMask/multiGroup/postGate/wideSlice codegen or fell back to switch");
                }
            }

            const auto log = caseRoot / (tag + ".log");
            const auto out = caseRoot / (tag + ".out");
            const auto exe = caseRoot / (tag + "_exe");
            const auto cmd = "timeout 120s make -C " + shellQuote(pkg.string()) + " -j2 CXX=" + shellQuote(compiler) +
                " CXXFLAGS='-std=c++20 -O2' > " + shellQuote(log.string()) + " 2>&1 && " +
                shellQuote(compiler) + " -std=c++20 -O2 -pthread -I" + shellQuote(pkg.string()) + " " +
                shellQuote(harnessPath.string()) + " " + shellQuote((pkg / "libgrhsim_Mux1HTzcntTop.a").string()) +
                " -o " + shellQuote(exe.string()) + " >> " + shellQuote(log.string()) +
                " 2>&1 && XS_EMU_THREADS=1 " + shellQuote(exe.string()) + " > " + shellQuote(out.string()) +
                " 2>> " + shellQuote(log.string());
            if (std::system(cmd.c_str()) != 0)
            {
                return fail("mux1h_tzcnt_indexed " + tag + " build/run failed:\n" + readFile(log));
            }
            const auto text = readFile(out);
            if (!enableMux1H) baselineOut = text;
            else if (text != baselineOut)
            {
                return fail("mux1h_tzcnt_indexed on disagrees with off:\n" + text + "\nvs\n" + baselineOut);
            }
        }
        return 0;
    }

    unsigned availableCpuCount()
    {
#if defined(__linux__)
        cpu_set_t cpus;
        CPU_ZERO(&cpus);
        if (sched_getaffinity(0, sizeof(cpus), &cpus) == 0)
        {
            return static_cast<unsigned>(CPU_COUNT(&cpus));
        }
#endif
        return 1;
    }

    int runRuntimeFastpathCase(const std::filesystem::path &artifactRoot,
                               const std::string &compiler,
                               const std::string &referenceTranscript)
    {
        const Design design = buildDesign();
        const auto caseRoot = artifactRoot / "runtime_fastpath";
        const auto pkg = caseRoot / "package";
        std::filesystem::create_directories(pkg);

        EmitOptions options;
        options.outputDir = pkg.string();
        options.topOverrides = {"RepCutTop"};
        options.attributes["input_dirty_tracking"] = "1";
        options.attributes["output_dirty_tracking"] = "1";
        options.attributes["repcut_fuse_load_epoch"] = "1";
        options.attributes["repcut_skip_empty_update"] = "1";
        options.attributes["sparse_batch_dispatch"] = "1";
        options.attributes["repcut_input_summary"] = "1";
        EmitDiagnostics diagnostics;
        EmitGrhSimRepCutPackage emitter(&diagnostics);
        if (!emitter.emit(design, options).success || diagnostics.hasError())
        {
            return fail("runtime_fastpath emit failed: " + diagnosticsSummary(diagnostics));
        }
        if (std::filesystem::exists(pkg / "wolvi_repcut_grhsim_sim_load_0.cpp"))
        {
            return fail("runtime_fastpath should fuse top-input loads into eval and omit load TUs");
        }
        const auto commonSrc = readFile(pkg / "wolvi_repcut_grhsim_sim_common.cpp");
        if (commonSrc.find("broadcast_phase_.epoch") == std::string::npos ||
            commonSrc.find("if (anyFinalUpdate)") == std::string::npos ||
            commonSrc.find("normal_inputs_dirty_") == std::string::npos ||
            commonSrc.find("refresh_final_top_outputs_()") == std::string::npos)
        {
            return fail("runtime_fastpath common runtime missing epoch broadcast, input summary, or empty-update skip");
        }
        const auto part1Hdr = readFile(pkg / "Gpart_1.h");
        if (part1Hdr.find("eval_tracked_repcut(bool anyChanged)") == std::string::npos ||
            part1Hdr.find("mark_input_changed") != std::string::npos ||
            part1Hdr.find("any_output_changed()") == std::string::npos)
        {
            return fail("runtime_fastpath Gpart_1 adapter missing zero-RFO fastpath hooks");
        }

        const auto harnessPath = caseRoot / "harness.cpp";
        {
            std::ofstream h(harnessPath);
            h << kHarness;
            if (!h) return fail("cannot write runtime_fastpath harness");
        }
        const auto buildLog = caseRoot / "build.log";
        const auto exe = caseRoot / "harness";
        const auto cmd = "timeout 180s make -C " + shellQuote(pkg.string()) + " -j2 CXX=" + shellQuote(compiler) +
            " CXXFLAGS='-std=c++20 -O2' > " + shellQuote(buildLog.string()) + " 2>&1 && " + shellQuote(compiler) +
            " -std=c++20 -O2 -pthread -I" + shellQuote(pkg.string()) + " " + shellQuote(harnessPath.string()) +
            " " + shellQuote((pkg / "libgrhsim_RepCutTop.a").string()) + " -o " + shellQuote(exe.string()) +
            " >> " + shellQuote(buildLog.string()) + " 2>&1";
        if (std::system(cmd.c_str()) != 0)
        {
            return fail("runtime_fastpath build failed:\n" + readFile(buildLog));
        }

        std::vector<unsigned> threadCounts{1};
        if (availableCpuCount() >= 2) threadCounts.push_back(2);
        if (availableCpuCount() >= 3) threadCounts.push_back(3);
        for (const unsigned threads : threadCounts)
        {
            const std::vector<bool> waitPolicies = threads == 3 ? std::vector<bool>{false, true}
                                                                : std::vector<bool>{false};
            for (const bool useCv : waitPolicies)
            {
                for (const auto *api : {"wrapper", "facade"})
                {
                    const std::string name = std::string("fast_") + api + "_n" + std::to_string(threads) +
                                             (useCv ? "_cv" : "");
                    const auto out = caseRoot / (name + ".out");
                    const auto log = caseRoot / (name + ".log");
                    const auto jsonl = caseRoot / (name + ".jsonl");
                    const auto run =
                        "timeout 30s env -u WOLVI_REPCUT_PIN_THREADS -u WOLVI_REPCUT_HOST_LANE "
                        "-u WOLVI_REPCUT_HOST_SPIN_US -u WOLVI_REPCUT_WORKER_SPIN_US "
                        "WOLVI_REPCUT_TIMING_JSONL=" + shellQuote(jsonl.string()) + " " +
                        std::string(useCv ? "WOLVI_REPCUT_HOST_SPIN_US=0 WOLVI_REPCUT_WORKER_SPIN_US=0 " : "") +
                        (threads == 3 ? "WOLVI_REPCUT_HOST_LANE=0 " : "") +
                        "XS_EMU_THREADS=" + std::to_string(threads) + " " +
                        shellQuote(exe.string()) + " " + api +
                        " > " + shellQuote(out.string()) + " 2> " + shellQuote(log.string());
                    if (std::system(run.c_str()) != 0)
                    {
                        return fail(name + " failed:\n" + readFile(log));
                    }
                    const auto transcript = readFile(out);
                    if (!referenceTranscript.empty() && transcript != referenceTranscript)
                    {
                        return fail(name + " transcript differs from baseline");
                    }
                    const auto jsonlText = readFile(jsonl);
                    if (jsonlText.find("\"phase\":\"input_load\"") == std::string::npos ||
                        jsonlText.find("\"phase\":\"part_eval\"") == std::string::npos ||
                        jsonlText.find("\"phase\":\"global_update\"") == std::string::npos)
                    {
                        return fail(name + " timing JSONL schema incomplete:\n" + jsonlText);
                    }
                }
            }
        }
        return 0;
    }

    int runDeferNegedgeFusionCase(const std::filesystem::path &artifactRoot,
                                  const std::string &compiler)
    {
        Design design;
        auto unary = [&](Graph &g, const std::string &name, int32_t w, OperationKind kind, ValueId src) {
            const auto res = value(g, name, w);
            const auto op = g.createOperation(kind, g.internSymbol(name + "_op"));
            g.addOperand(op, src);
            g.addResult(op, res);
            return res;
        };
        auto sliceStatic = [&](Graph &g, const std::string &name, ValueId src, int64_t lo, int64_t hi) {
            const auto res = value(g, name, static_cast<int32_t>(hi - lo + 1));
            const auto op = g.createOperation(OperationKind::kSliceStatic, g.internSymbol(name + "_op"));
            g.setAttr(op, "sliceStart", lo);
            g.setAttr(op, "sliceEnd", hi);
            g.addOperand(op, src);
            g.addResult(op, res);
            return res;
        };

        // Part 0: owns posedge register, active-low ClockGate kLatch, negedge register,
        // a 67-bit bundle carrying an async reset, gated clock and ordinary data, and a 130-bit combinational feedthrough.
        auto &p0 = design.createGraph("DeferPart0");
        const auto p0Clk = input(p0, "clock", 1);
        const auto p0Rst = input(p0, "reset", 1);
        const auto p0En = input(p0, "latch_en", 1);
        const auto p0AsyncReq = input(p0, "async_req", 1);
        const auto p0In64 = input(p0, "in64", 64);
        const auto p0WideFromP1 = input(p0, "wide_from_p1", 130);
        const auto p0One1 = constant(p0, "one1", 1, "1'b1");

        const auto p0PosQ = reg(p0, "pos_reg", 64, p0Clk, p0Rst, p0One1, p0In64);
        const auto p0AsyncSyncQ = reg(p0, "async_sync_reg", 1, p0Clk, p0Rst, p0One1, p0AsyncReq);
        const auto p0LowBit = sliceStatic(p0, "pos_low0", p0PosQ, 0, 0);
        const auto ctlLow = binary(p0, "ctl_low", 2, OperationKind::kConcat, p0AsyncSyncQ, p0LowBit);
        const auto ctlMiddle = binary(p0, "ctl_middle", 66, OperationKind::kConcat, p0PosQ, ctlLow);
        const auto gate = binary(p0, "ctl_gate", 1, OperationKind::kAnd, p0Clk, p0En);
        const auto p0CtrlBundle = binary(p0, "ctrl_bundle", 67, OperationKind::kConcat, gate, ctlMiddle);

        // Active-low latch: if (!clock) gate_latch <= latch_en
        {
            const auto latStorage = p0.createOperation(OperationKind::kLatch, p0.internSymbol("gate_latch"));
            p0.setAttr(latStorage, "width", static_cast<int64_t>(1));
            p0.setAttr(latStorage, "isSigned", false);
            p0.setAttr(latStorage, "initValue", std::string("1'h0"));
            const auto notClk = unary(p0, "not_clk", 1, OperationKind::kLogicNot, p0Clk);
            const auto lw = p0.createOperation(OperationKind::kLatchWritePort, p0.internSymbol("gate_latch_w"));
            p0.setAttr(lw, "latchSymbol", std::string("gate_latch"));
            p0.addOperand(lw, notClk);
            p0.addOperand(lw, p0En);
            p0.addOperand(lw, p0One1);
        }
        const auto p0LatchQ = value(p0, "gate_latch_q", 1);
        {
            const auto lr = p0.createOperation(OperationKind::kLatchReadPort, p0.internSymbol("gate_latch_r"));
            p0.setAttr(lr, "latchSymbol", std::string("gate_latch"));
            p0.addResult(lr, p0LatchQ);
        }

        // Negedge register
        const auto p0NegQ = value(p0, "neg_reg_q", 64);
        {
            const auto negStorage = p0.createOperation(OperationKind::kRegister, p0.internSymbol("neg_reg"));
            p0.setAttr(negStorage, "width", static_cast<int64_t>(64));
            p0.setAttr(negStorage, "isSigned", false);
            p0.setAttr(negStorage, "initValue", std::string("64'h0"));
            const auto nr = p0.createOperation(OperationKind::kRegisterReadPort, p0.internSymbol("neg_reg_r"));
            p0.setAttr(nr, "regSymbol", std::string("neg_reg"));
            p0.addResult(nr, p0NegQ);
            const auto nw = p0.createOperation(OperationKind::kRegisterWritePort, p0.internSymbol("neg_reg_w"));
            p0.setAttr(nw, "regSymbol", std::string("neg_reg"));
            p0.setAttr(nw, "eventEdge", std::vector<std::string>{"negedge"});
            p0.addOperand(nw, p0One1);
            p0.addOperand(nw, p0PosQ);
            p0.addOperand(nw, constant(p0, "mask64", 64, "64'hffffffffffffffff"));
            p0.addOperand(nw, p0Clk);
        }

        const auto p0WideSalt = constant(p0, "wide_salt", 130, "130'h2" "fedcba9876543210" "0123456789abcdef");
        const auto p0WideXor = binary(p0, "wide_comb", 130, OperationKind::kXor, p0WideFromP1, p0WideSalt);
        const auto p0SelBit = sliceStatic(p0, "sel_bit0", p0PosQ, 0, 0);
        const auto p0Mask130 = value(p0, "mask130", 130);
        {
            const auto repOp = p0.createOperation(OperationKind::kReplicate, p0.internSymbol("rep_mask130"));
            p0.setAttr(repOp, "rep", static_cast<int64_t>(130));
            p0.addOperand(repOp, p0SelBit);
            p0.addResult(repOp, p0Mask130);
        }
        const auto p0NotMask130 = unary(p0, "not_mask130", 130, OperationKind::kNot, p0Mask130);
        const auto p0WideArmT = binary(p0, "wide_arm_t", 130, OperationKind::kAnd, p0WideXor, p0Mask130);
        const auto p0WideArmF = binary(p0, "wide_arm_f", 130, OperationKind::kAnd, p0WideSalt, p0NotMask130);
        const auto p0WideCombOut = binary(p0, "wide_bitmux_out", 130, OperationKind::kOr, p0WideArmT, p0WideArmF);

        p0.bindOutputPort("pos_out", p0PosQ);
        p0.bindOutputPort("ctrl_bundle", p0CtrlBundle);
        p0.bindOutputPort("latch_out", p0LatchQ);
        p0.bindOutputPort("neg_out", p0NegQ);
        p0.bindOutputPort("wide_comb_out", p0WideCombOut);

        // Part 1: receives latch_out to form gated clock (clock & latch_out),
        // receives ctrl_bundle[1] as posedge async_reset, and drives 130-bit wide posedge reg back to Part 0.
        auto &p1 = design.createGraph("DeferPart1");
        const auto p1Clk = input(p1, "clock", 1);
        const auto p1Rst = input(p1, "reset", 1);
        const auto p1PosIn = input(p1, "pos_in", 64);
        const auto p1CtrlIn = input(p1, "ctrl_in", 67);
        const auto p1LatchIn = input(p1, "latch_in", 1);
        const auto p1WideSeed = input(p1, "wide_seed", 130);
        const auto p1One1 = constant(p1, "one1", 1, "1'b1");
        const auto p1Mask64 = constant(p1, "mask64", 64, "64'hffffffffffffffff");
        const auto p1Zero64 = constant(p1, "zero64", 64, "64'h0");

        // The gated event arrives in the high bit of a mixed data bundle.
        const auto p1Zero1 = constant(p1, "zero1", 1, "1'b0");
        const auto p1GatedClk = value(p1, "gated_clk", 1);
        {
            const auto dftMux = p1.createOperation(OperationKind::kMux, p1.internSymbol("dft_clk_mux"));
            p1.addOperand(dftMux, p1Zero1);
            p1.addOperand(dftMux, p1Zero1);
            p1.addOperand(dftMux, sliceStatic(p1, "packed_clock", p1CtrlIn, 66, 66));
            p1.addResult(dftMux, p1GatedClk);
        }
        const auto p1GatedQ = reg(p1, "gated_reg", 64, p1GatedClk, p1Rst, p1One1, p1PosIn);

        // Async-reset register triggered by (posedge clock, posedge ctrl_in[1])
        const auto p1AsyncRstBit = sliceStatic(p1, "async_rst_bit", p1CtrlIn, 1, 1);
        const auto guardLo = sliceStatic(p1, "guard_low", p1CtrlIn, 4, 4);
        const auto guardHi = sliceStatic(p1, "guard_high", p1CtrlIn, 65, 65);
        const auto p1AsyncQ = value(p1, "async_reg_q", 64);
        {
            const auto st = p1.createOperation(OperationKind::kRegister, p1.internSymbol("async_reg"));
            p1.setAttr(st, "width", static_cast<int64_t>(64));
            p1.setAttr(st, "isSigned", false);
            p1.setAttr(st, "initValue", std::string("64'h0"));
            const auto ar = p1.createOperation(OperationKind::kRegisterReadPort, p1.internSymbol("async_reg_r"));
            p1.setAttr(ar, "regSymbol", std::string("async_reg"));
            p1.addResult(ar, p1AsyncQ);
            const auto sum = binary(p1, "async_sum", 64, OperationKind::kAdd, p1AsyncQ, p1PosIn);
            const auto nxt = value(p1, "async_nxt", 64);
            const auto mx = p1.createOperation(OperationKind::kMux, p1.internSymbol("async_mux"));
            p1.addOperand(mx, p1AsyncRstBit);
            p1.addOperand(mx, p1Zero64);
            p1.addOperand(mx, sum);
            p1.addResult(mx, nxt);
            const auto aw = p1.createOperation(OperationKind::kRegisterWritePort, p1.internSymbol("async_reg_w"));
            p1.setAttr(aw, "regSymbol", std::string("async_reg"));
            p1.setAttr(aw, "eventEdge", std::vector<std::string>{"posedge", "posedge"});
            p1.addOperand(aw, p1One1);
            p1.addOperand(aw, nxt);
            p1.addOperand(aw, p1Mask64);
            p1.addOperand(aw, p1Clk);
            p1.addOperand(aw, p1AsyncRstBit);
        }

        const auto p1WideQ = reg(p1, "wide_reg", 130, p1Clk, p1Rst, p1One1, p1WideSeed);
        const auto p1MixOut = binary(p1, "mix_out", 64, OperationKind::kXor, p1GatedQ, p1AsyncQ);
        p1.bindOutputPort("mix_out", p1MixOut);
        p1.bindOutputPort("wide_out", p1WideQ);
        p1.bindOutputPort("guard_bits", binary(p1, "guard_bits", 2, OperationKind::kConcat, guardHi, guardLo));
        // Keep a posedge $fwrite on Part 1 and Part 2 to verify posedge kSystemTask stays compatible with defer_negedge!
        {
            const auto fd = constant(p1, "p1_stderr_fd", 32, "32'h80000002");
            const auto fmt = p1.createValue(p1.internSymbol("p1_fmt"), 0, false, ValueType::String);
            const auto fmtOp = p1.createOperation(OperationKind::kConstant, p1.internSymbol("p1_fmt_op"));
            p1.setAttr(fmtOp, "constValue", std::string("\"[LOGPERF][P1] v0=%016x v1=%016x\\n\""));
            p1.addResult(fmtOp, fmt);
            const auto task = p1.createOperation(OperationKind::kSystemTask, p1.internSymbol("p1_fwrite"));
            p1.setAttr(task, "name", std::string("fwrite"));
            p1.setAttr(task, "procKind", std::string("always"));
            p1.setAttr(task, "hasTiming", true);
            p1.setAttr(task, "hasSideEffects", true);
            p1.setAttr(task, "eventEdge", std::vector<std::string>{"posedge"});
            p1.addOperand(task, p1One1);
            p1.addOperand(task, fd);
            p1.addOperand(task, fmt);
            p1.addOperand(task, p1GatedQ);
            p1.addOperand(task, p1AsyncQ);
            p1.addOperand(task, p1Clk);
        }

        // Part 2: observes Part 0's neg_out, latch_out, wide_comb_out and Part 1's mix_out into posedge top outputs.
        auto &p2 = design.createGraph("DeferPart2");
        const auto p2Clk = input(p2, "clock", 1);
        const auto p2Rst = input(p2, "reset", 1);
        const auto p2LatchIn = input(p2, "latch_in", 1);
        const auto p2NegIn = input(p2, "neg_in", 64);
        const auto p2MixIn = input(p2, "mix_in", 64);
        const auto p2WideCombIn = input(p2, "wide_comb_in", 130);
        const auto p2One1 = constant(p2, "one1", 1, "1'b1");
        const auto p2LatExt = binary(p2, "lat_ext", 64, OperationKind::kConcat,
                                     constant(p2, "z63", 63, "63'h0"), p2LatchIn);
        const auto p2Xor0 = binary(p2, "xor0", 64, OperationKind::kXor, p2NegIn, p2MixIn);
        const auto p2Xor1 = binary(p2, "xor1", 64, OperationKind::kXor, p2Xor0, p2LatExt);
        const auto p2FinalScalar = reg(p2, "final_scalar_reg", 64, p2Clk, p2Rst, p2One1, p2Xor1);
        const auto p2FinalWide = reg(p2, "final_wide_reg", 130, p2Clk, p2Rst, p2One1, p2WideCombIn);
        p2.bindOutputPort("obs_scalar", p2FinalScalar);
        p2.bindOutputPort("obs_wide", p2FinalWide);
        {
            const auto fd = constant(p2, "p2_stderr_fd", 32, "32'h80000002");
            const auto fmt = p2.createValue(p2.internSymbol("p2_fmt"), 0, false, ValueType::String);
            const auto fmtOp = p2.createOperation(OperationKind::kConstant, p2.internSymbol("p2_fmt_op"));
            p2.setAttr(fmtOp, "constValue", std::string("\"[LOGPERF][P2] v0=%016x v1=%016x\\n\""));
            p2.addResult(fmtOp, fmt);
            const auto task = p2.createOperation(OperationKind::kSystemTask, p2.internSymbol("p2_fwrite"));
            p2.setAttr(task, "name", std::string("fwrite"));
            p2.setAttr(task, "procKind", std::string("always"));
            p2.setAttr(task, "hasTiming", true);
            p2.setAttr(task, "hasSideEffects", true);
            p2.setAttr(task, "eventEdge", std::vector<std::string>{"posedge"});
            p2.addOperand(task, p2One1);
            p2.addOperand(task, fd);
            p2.addOperand(task, fmt);
            p2.addOperand(task, p2FinalScalar);
            p2.addOperand(task, p2Xor1);
            p2.addOperand(task, p2Clk);
        }

        auto &top = design.createGraph("DeferNegTop");
        design.markAsTop("DeferNegTop");
        const auto tClk = input(top, "clock", 1);
        const auto tRst = input(top, "reset", 1);
        const auto tLatEn = input(top, "latch_en", 1);
        const auto tAsyncReq = input(top, "async_req", 1);
        const auto tIn64 = input(top, "in64", 64);
        const auto tWideSeed = input(top, "wide_seed", 130);

        const auto wPos = value(top, "w_pos", 64);
        const auto wCtrl = value(top, "w_ctrl", 67);
        const auto wLatch = value(top, "w_latch", 1);
        const auto wNeg = value(top, "w_neg", 64);
        const auto wWideComb = value(top, "w_wide_comb", 130);
        const auto wMix = value(top, "w_mix", 64);
        const auto wWide = value(top, "w_wide", 130);
        const auto tGuard = value(top, "guard_bits", 2);
        top.bindOutputPort("guard_bits", tGuard);
        const auto tObsScalar = value(top, "obs_scalar", 64);
        const auto tObsWide = value(top, "obs_wide", 130);
        top.bindOutputPort("obs_scalar", tObsScalar);
        top.bindOutputPort("obs_wide", tObsWide);

        instance(top, "part_0", "DeferPart0",
                 {tClk, tRst, tLatEn, tAsyncReq, tIn64, wWide},
                 {wPos, wCtrl, wLatch, wNeg, wWideComb},
                 {"clock", "reset", "latch_en", "async_req", "in64", "wide_from_p1"},
                 {"pos_out", "ctrl_bundle", "latch_out", "neg_out", "wide_comb_out"});
        instance(top, "part_1", "DeferPart1",
                 {tClk, tRst, wPos, wCtrl, wLatch, tWideSeed},
                 {wMix, wWide, tGuard},
                 {"clock", "reset", "pos_in", "ctrl_in", "latch_in", "wide_seed"},
                 {"mix_out", "wide_out", "guard_bits"});
        instance(top, "part_2", "DeferPart2",
                 {tClk, tRst, wLatch, wNeg, wMix, wWideComb},
                 {tObsScalar, tObsWide},
                 {"clock", "reset", "latch_in", "neg_in", "mix_in", "wide_comb_in"},
                 {"obs_scalar", "obs_wide"});

        const auto caseRoot = artifactRoot / "defer_negedge_fusion";
        std::filesystem::create_directories(caseRoot);
        const auto harnessPath = caseRoot / "harness.cpp";
        {
            std::ofstream h(harnessPath);
            h << R"cpp(#include "grhsim_DeferNegTop.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#if defined(__linux__)
#include <sys/wait.h>
#include <unistd.h>
#endif
int main() {
    GrhSIM_DeferNegTop sim;
    const char *forkChildOut = std::getenv("WOLVRIX_TEST_FORK_CHILD_OUT");
    pid_t childPid = -1;
    bool isForkChild = false;
    auto dump = [&](const char* tag, unsigned stepIdx) {
        std::printf("%s:%u:%x:%llx:%llx:%llx:%llx\n",
                    tag, stepIdx, static_cast<unsigned>(sim.guard_bits),
                    (unsigned long long)sim.obs_scalar,
                    (unsigned long long)sim.obs_wide[0],
                    (unsigned long long)sim.obs_wide[1],
                    (unsigned long long)sim.obs_wide[2]);
    };
    for (unsigned epoch = 0; epoch < 2; ++epoch) {
        sim.init();
        unsigned s = 0;
        // Reset sequence
        for (unsigned c = 0; c < 3; ++c) {
            sim.reset = (c < 2);
            sim.latch_en = true;
            sim.async_req = false;
            sim.in64 = 0x100 + c;
            sim.wide_seed = {0x1111ULL + c, 0x2222ULL + c, c & 3ULL};
            sim.clock = true; sim.eval(); dump("rst_hi", s++);
            sim.clock = false; sim.eval(); dump("rst_lo", s++);
        }
        // Main mixed stimulus exercising fused cycles, mid-cycle top-input changes,
        // mid-run async_req slice-guard pulses, and repeated low/high clock steps.
        for (unsigned c = 0; c < 48; ++c) {
            sim.reset = (c == 33);
            sim.latch_en = (c % 3) != 0;
            sim.async_req = (c == 11 || c == 12 || c == 27);
            sim.in64 = 0x9e3779b97f4a7c15ULL ^ (0x100000001b3ULL * (c + epoch * 97u));
            sim.wide_seed = {
                0xdeadbeefcafebabeULL ^ (0x0102030405060708ULL * c),
                0x0123456789abcdefULL + c * 17u,
                (c + epoch) & 3ULL
            };
            sim.clock = true;
            sim.eval();
            dump("pos", s++);
            if (c == 19) {
                // Repeated high-clock eval
                sim.eval();
                dump("pos_hold", s++);
            }
            if (c == 7 || c == 23) {
                // Change non-clock top input BEFORE falling edge -> forces non-deferred fallback
                sim.latch_en = !sim.latch_en;
            }
            sim.clock = false;
            sim.eval();
            dump("neg", s++);
            if (c == 15) {
                // Repeated low-clock eval while previous negedge may be deferred
                sim.eval();
                dump("neg_hold", s++);
            }
            if (c == 31) {
                // Explicit host-boundary flush (snapshot / waveform / teardown hook)
                sim.flush_deferred_step();
            }
            if (c == 39) {
                // Exercise dump_runtime_profile() while a deferred negedge is pending
                sim.dump_runtime_profile();
            }
#if defined(__linux__)
            if (forkChildOut && *forkChildOut && !isForkChild && childPid < 0 && epoch == 1 && c == 20) {
                std::fflush(stdout);
                std::fflush(stderr);
                childPid = ::fork();
                if (childPid < 0) {
                    return 2;
                }
                if (childPid == 0) {
                    isForkChild = true;
                    if (!std::freopen(forkChildOut, "w", stdout)) {
                        std::_Exit(3);
                    }
                    sim.atClone();
                }
            }
#endif
        }
        // On epoch 0, re-init immediately after a falling edge (deferred_negedge_pending_ == true).
        // On epoch 1, flush_deferred_step() and destructor settle trailing negedge cleanly.
    }
    sim.flush_deferred_step();
#if defined(__linux__)
    if (childPid > 0) {
        int status = 0;
        if (::waitpid(childPid, &status, 0) != childPid || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            return 4;
        }
    }
#endif
    return 0;
}
)cpp";
        }

        struct ModeSpec
        {
            const char *name;
            bool deferNegedge;
            bool tscTiming;
            bool receiverPull;
            bool bitmaskBoundary = false;
            bool singleEvalFused = false;
            bool retainBroadcast = false;
        };
        const ModeSpec modes[] = {
            {"baseline", false, false, false},
            {"tsc_only", false, true, false},
            {"defer_only", true, false, false},
            {"defer_tsc", true, true, false},
            {"pull_unfused", false, true, true, false, false, true},
            {"pull_defer_tsc", true, true, true},
            {"bitmask_pull_unfused", false, true, true, true, false},
            {"bitmask_pull_single_fused", true, true, true, true, true},
            {"bitmask_pull_retain", true, true, true, true, true, true},
        };

        std::string referenceOut;
        for (const auto &mode : modes)
        {
            const auto pkg = caseRoot / mode.name;
            std::filesystem::create_directories(pkg);
            EmitOptions options;
            options.outputDir = pkg.string();
            options.topOverrides = {"DeferNegTop"};
            options.attributes["input_dirty_tracking"] = "1";
            options.attributes["output_dirty_tracking"] = "1";
            options.attributes["repcut_fuse_load_epoch"] = "1";
            options.attributes["repcut_skip_empty_update"] = "1";
            options.attributes["sparse_batch_dispatch"] = "1";
            options.attributes["repcut_input_summary"] = "1";
            options.attributes["repcut_defer_negedge"] = mode.deferNegedge ? "1" : "0";
            options.attributes["repcut_tsc_timing"] = mode.tscTiming ? "1" : "0";
            options.attributes["repcut_receiver_pull"] = mode.receiverPull ? "1" : "0";
            if (mode.bitmaskBoundary)
            {
                options.attributes["repcut_bitmask_boundary"] = "1";
            }
            options.attributes["repcut_retain_broadcast"] = mode.retainBroadcast ? "1" : "0";
            if (mode.singleEvalFused)
            {
                options.attributes["repcut_single_eval_fused"] = "1";
            }
            ::setenv("WOLVRIX_GRHSIM_MUX1H_TABLE_READ", "1", 1);

            EmitDiagnostics diagnostics;
            EmitGrhSimRepCutPackage emitter(&diagnostics);
            const bool emitOk = emitter.emit(design, options).success && !diagnostics.hasError();
            ::unsetenv("WOLVRIX_GRHSIM_MUX1H_TABLE_READ");
            if (!emitOk)
            {
                return fail(std::string("defer_negedge ") + mode.name + " emit failed: " + diagnosticsSummary(diagnostics));
            }
            const auto common = readFile(pkg / "wolvi_repcut_grhsim_sim_common.cpp");
            const bool expectRetain = mode.retainBroadcast && mode.bitmaskBoundary;
            const auto publish = common.find("broadcast_phase_.fns = &phaseFns;");
            const auto reset = common.find("broadcast_phase_.fns = nullptr;", publish);
            const auto propagate = common.find("if (hostError)", publish);
            if (publish == std::string::npos || reset == std::string::npos || propagate == std::string::npos ||
                (reset > propagate) != expectRetain ||
                (common.find("phaseFns.size() == workerCount") != std::string::npos) != expectRetain)
            {
                return fail(std::string(mode.name) + " unexpected broadcast dispatch or reset");
            }
            const auto eval0Text = readFile(pkg / "grhsim_Gpart_0_model_eval.cpp");
            if (mode.bitmaskBoundary)
            {
                const auto eval2Text = readFile(pkg / "grhsim_Gpart_2_model_eval.cpp");
                if (eval2Text.find("eval_with_input_change_words") == std::string::npos ||
                    eval2Text.find("external_input_changes") != std::string::npos ||
                    eval2Text.find("if (unlikely(initial_eval))") == std::string::npos)
                {
                    return fail(std::string("defer_negedge ") + mode.name +
                                " missing bitmask input_change_words / init-only prev_in gating in Gpart_2");
                }
            }
            else if (eval0Text.find("if (!external_input_changes)") == std::string::npos)
            {
                return fail(std::string("defer_negedge ") + mode.name + " missing prev_in_ fallback-only gating");
            }
            bool foundWideBitmaskMux = false;
            for (const auto &entry : std::filesystem::recursive_directory_iterator(pkg))
            {
                if (entry.is_regular_file() &&
                    entry.path().filename().string().starts_with("grhsim_Gpart_0_model_sched_") &&
                    entry.path().extension() == ".cpp" &&
                    readFile(entry.path()).find("// Wide priority mux chain:") != std::string::npos)
                {
                    foundWideBitmaskMux = true;
                    break;
                }
            }
            if (!foundWideBitmaskMux)
            {
                return fail(std::string("defer_negedge ") + mode.name + " missing Wide priority mux chain lowering");
            }
            const bool hasFusedTu = std::filesystem::exists(pkg / "wolvi_repcut_grhsim_sim_fused_eval_0.cpp");
            if (hasFusedTu != mode.deferNegedge)
            {
                return fail(std::string("defer_negedge ") + mode.name + " unexpected fused TU presence");
            }
            const bool hasUpdateTu = std::filesystem::exists(pkg / "wolvi_repcut_grhsim_sim_update_0.cpp");
            if (hasUpdateTu == mode.receiverPull)
            {
                return fail(std::string("defer_negedge ") + mode.name + " unexpected update TU presence");
            }
            if (mode.receiverPull)
            {
                const auto diagText = diagnosticsSummary(diagnostics);
                if (diagText.find("GrhSIM RepCut receiver-pull: enabled=1 compact_input_changes=1 units=3") == std::string::npos)
                {
                    return fail(std::string("defer_negedge ") + mode.name + " missing receiver-pull summary: " + diagText);
                }
                const auto gpart2Hdr = readFile(pkg / "Gpart_2.h");
                if (mode.bitmaskBoundary)
                {
                    if (diagText.find("bitmask_boundary=1") == std::string::npos)
                    {
                        return fail(std::string("defer_negedge ") + mode.name + " missing bitmask_boundary=1 summary: " + diagText);
                    }
                    const auto gpart0Hdr = readFile(pkg / "Gpart_0.h");
                    const auto wrapperHdr = readFile(pkg / "wolvi_repcut_grhsim_sim.h");
                    if (gpart2Hdr.find("input_change_words_") == std::string::npos ||
                        gpart2Hdr.find("input_changes_{}") != std::string::npos ||
                        gpart0Hdr.find("output_change_words_") == std::string::npos ||
                        gpart0Hdr.find("> output_changes_;") != std::string::npos ||
                        wrapperHdr.find("active_pull_sender_mask_") == std::string::npos)
                    {
                        return fail(std::string("defer_negedge ") + mode.name +
                                    " expected bitmask boundary fields in Gpart_0.h / Gpart_2.h / wrapper.h");
                    }
                }
                else if (gpart2Hdr.find("input_changes_") == std::string::npos ||
                         gpart2Hdr.find("64>") != std::string::npos ||
                         gpart2Hdr.find("128>") != std::string::npos)
                {
                    return fail(std::string("defer_negedge ") + mode.name + " expected compact 1-byte input_changes_ in Gpart_2.h:\n" + gpart2Hdr);
                }
            }
            if (mode.deferNegedge)
            {
                const auto diagText = diagnosticsSummary(diagnostics);
                if (diagText.find("slice_guards=3 port_guards=0 word_guards=2 guarded_u2u_edges=1") == std::string::npos)
                    return fail(std::string("unexpected packed guard counts: ") + diagText);
                const auto header = readFile(pkg / "wolvi_repcut_grhsim_sim.h");
                if ((header.find("last_pos_slice_guards_") == std::string::npos) != mode.receiverPull)
                    return fail("unexpected guard snapshot storage");
                if (diagText.find("GrhSIM RepCut defer-negedge: enabled=1 clock=clock units=3") == std::string::npos)
                {
                    return fail(std::string("defer_negedge ") + mode.name + " missing expected analyzer summary: " + diagText);
                }
            }

            const auto buildLog = caseRoot / (std::string(mode.name) + "_build.log");
            const auto exe = caseRoot / (std::string(mode.name) + "_exe");
            const auto cmd = "timeout 180s make -C " + shellQuote(pkg.string()) + " -j4 CXX=" + shellQuote(compiler) +
                " CXXFLAGS='-std=c++20 -O2' > " + shellQuote(buildLog.string()) + " 2>&1 && " + shellQuote(compiler) +
                " -std=c++20 -O2 -pthread -I" + shellQuote(pkg.string()) + " " + shellQuote(harnessPath.string()) +
                " " + shellQuote((pkg / "libgrhsim_DeferNegTop.a").string()) + " -o " + shellQuote(exe.string()) +
                " >> " + shellQuote(buildLog.string()) + " 2>&1";
            if (std::system(cmd.c_str()) != 0)
            {
                return fail(std::string("defer_negedge ") + mode.name + " build failed:\n" + readFile(buildLog));
            }

            std::vector<unsigned> threadCounts{1};
            if (availableCpuCount() >= 2) threadCounts.push_back(2);
            if (availableCpuCount() >= 3) threadCounts.push_back(3);
            for (const unsigned threads : threadCounts)
            {
                const std::vector<bool> waitPolicies = threads == 3 ? std::vector<bool>{false, true}
                                                                    : std::vector<bool>{false};
                for (const bool useCv : waitPolicies)
                {
                    const std::string runTag = std::string(mode.name) + "_n" + std::to_string(threads) +
                                               (useCv ? "_cv" : "");
                    const auto out = caseRoot / (runTag + ".out");
                    const auto log = caseRoot / (runTag + ".log");
                    const auto jsonl = caseRoot / (runTag + ".jsonl");
                    const auto run =
                        "timeout 30s env -u WOLVI_REPCUT_PIN_THREADS -u WOLVI_REPCUT_HOST_LANE "
                        "-u WOLVI_REPCUT_HOST_SPIN_US -u WOLVI_REPCUT_WORKER_SPIN_US "
                        "WOLVI_REPCUT_TIMING_JSONL=" + shellQuote(jsonl.string()) + " " +
                        (expectRetain && threads == 3 ? "WOLVI_REPCUT_HOST_LANE=1 " : "") +
                        std::string(useCv ? "WOLVI_REPCUT_HOST_SPIN_US=0 WOLVI_REPCUT_WORKER_SPIN_US=0 " : "") +
                        "XS_EMU_THREADS=" + std::to_string(threads) + " " +
                        shellQuote(exe.string()) + " > " + shellQuote(out.string()) +
                        " 2> " + shellQuote(log.string());
                    if (std::system(run.c_str()) != 0)
                    {
                        return fail(runTag + " execution failed:\n" + readFile(log));
                    }
                    const auto text = readFile(out);
                    if (referenceOut.empty())
                    {
                        referenceOut = text;
                    }
                    else if (text != referenceOut)
                    {
                        return fail(runTag + " output transcript differs from baseline");
                    }
                    // Epoch 1 runs 3*2 + 48*2 + 2 = 104 steps, including trailing deferred negedge flush.
                    const auto jsonlText = readFile(jsonl);
                    if (jsonlText.find("\"record_type\":\"step_timing_summary\",\"schema_version\":1,\"steps\":104,") == std::string::npos ||
                        jsonlText.find("\"part_name\":\"part_0\",\"steps\":104,") == std::string::npos)
                    {
                        return fail(runTag + " unexpected step count or JSONL timing output:\n" + jsonlText);
                    }
                    // Verify concurrent multi-partition stderr $fwrite lines are never interleaved across threads.
                    const auto errText = readFile(log);
                    if (threads >= 2)
                    {
                        const char *expectedUpdateMode =
                            mode.receiverPull ? "\"update_mode\":\"pull\"" : "\"update_mode\":\"push\"";
                        if (errText.find(expectedUpdateMode) == std::string::npos)
                        {
                            return fail(runTag + " missing expected update_mode in runtime-config:\n" + errText);
                        }
                    }
                    std::size_t logperfLines = 0;
                    std::size_t linePos = 0;
                    while (linePos < errText.size())
                    {
                        const std::size_t nl = errText.find('\n', linePos);
                        const std::string_view sv = nl == std::string::npos
                            ? std::string_view(errText).substr(linePos)
                            : std::string_view(errText).substr(linePos, nl - linePos);
                        if (sv.find("[LOGPERF]") != std::string_view::npos)
                        {
                            // Exact length of "[LOGPERF][Px] v0=0123456789abcdef v1=0123456789abcdef" is 53 chars
                            if (sv.size() != 53 || !sv.starts_with("[LOGPERF][P") ||
                                sv.find("] v0=") != 12 || sv.find(" v1=") != 33)
                            {
                                return fail(runTag + " interleaved or malformed concurrent $fwrite line: " + std::string(sv));
                            }
                            ++logperfLines;
                        }
                        if (nl == std::string::npos) break;
                        linePos = nl + 1;
                    }
                    if (logperfLines < 200 || (logperfLines % 2u) != 0u)
                    {
                        return fail(runTag + " unexpected [LOGPERF] line count: " + std::to_string(logperfLines));
                    }
                    if (mode.deferNegedge)
                    {
                        const bool expectFusion = (threads == 3 && !useCv);
                        if (!expectFusion)
                        {
                            if (jsonlText.find("\"barrier_dispatches\":104,\"fused_pairs\":0,") == std::string::npos)
                            {
                                return fail(runTag + " serial/non-all-spin mode should not defer-then-flush:\n" + jsonlText);
                            }
                        }
                        else
                        {
                            if (jsonlText.find("\"fused_pairs\":0,") != std::string::npos)
                            {
                                return fail(runTag + " 3-thread all-spin mode did not fuse any negedge+posedge pairs:\n" + jsonlText);
                            }
#if defined(__linux__)
                            // Also verify LightSSS fork() + atClone() mid-simulation while deferred_negedge_pending_ is active!
                            const auto forkParentOut = caseRoot / (runTag + "_fork_parent.out");
                            const auto forkChildOut = caseRoot / (runTag + "_fork_child.out");
                            const auto forkLog = caseRoot / (runTag + "_fork.log");
                            const auto forkRun =
                                "timeout 30s env -u WOLVI_REPCUT_PIN_THREADS -u WOLVI_REPCUT_HOST_LANE "
                                "-u WOLVI_REPCUT_HOST_SPIN_US -u WOLVI_REPCUT_WORKER_SPIN_US "
                                "-u WOLVI_REPCUT_TIMING_JSONL "
                                "WOLVRIX_TEST_FORK_CHILD_OUT=" + shellQuote(forkChildOut.string()) + " "
                                "XS_EMU_THREADS=3 " +
                                shellQuote(exe.string()) + " > " + shellQuote(forkParentOut.string()) +
                                " 2> " + shellQuote(forkLog.string());
                            if (std::system(forkRun.c_str()) != 0)
                            {
                                return fail(runTag + " fork()+atClone() execution failed:\n" + readFile(forkLog));
                            }
                            const auto parentTranscript = readFile(forkParentOut);
                            const auto childSuffix = readFile(forkChildOut);
                            if (parentTranscript != referenceOut || childSuffix.empty() ||
                                !parentTranscript.ends_with(childSuffix))
                            {
                                return fail(runTag + " fork()+atClone() child transcript diverged from parent");
                            }
#endif
                        }
                    }
                }
            }
        }

        // Verify buildDeferNegedgePlan rejects output-less negedge kSystemTask and output-less negedge void kDpicCall.
        for (int rejectKind = 0; rejectKind < 2; ++rejectKind)
        {
            Design negDesign;
            auto &u0 = negDesign.createGraph("NegHazardPart");
            const auto uClk = input(u0, "clock", 1);
            const auto uRst = input(u0, "reset", 1);
            const auto uIn = input(u0, "in8", 8);
            const auto uOne = constant(u0, "one1", 1, "1'b1");
            u0.bindOutputPort("out8", reg(u0, "r8", 8, uClk, uRst, uOne, uIn));
            if (rejectKind == 0)
            {
                const auto txt = u0.createValue(u0.internSymbol("neg_msg"), 0, false, ValueType::String);
                const auto txtOp = u0.createOperation(OperationKind::kConstant, u0.internSymbol("neg_msg_op"));
                u0.setAttr(txtOp, "constValue", std::string("\"neg-hazard\""));
                u0.addResult(txtOp, txt);
                const auto st = u0.createOperation(OperationKind::kSystemTask, u0.internSymbol("neg_sys_task"));
                u0.setAttr(st, "name", std::string("display"));
                u0.setAttr(st, "procKind", std::string("always"));
                u0.setAttr(st, "hasTiming", true);
                u0.setAttr(st, "hasSideEffects", true);
                u0.setAttr(st, "eventEdge", std::vector<std::string>{"negedge"});
                u0.addOperand(st, uOne);
                u0.addOperand(st, txt);
                u0.addOperand(st, uClk);
            }
            else
            {
                const auto imp = u0.createOperation(OperationKind::kDpicImport, u0.internSymbol("neg_void_dpi"));
                u0.setAttr(imp, "argsDirection", std::vector<std::string>{"input"});
                u0.setAttr(imp, "argsWidth", std::vector<int64_t>{8});
                u0.setAttr(imp, "argsName", std::vector<std::string>{"x"});
                u0.setAttr(imp, "argsSigned", std::vector<bool>{false});
                u0.setAttr(imp, "argsType", std::vector<std::string>{"logic"});
                u0.setAttr(imp, "hasReturn", false);
                const auto call = u0.createOperation(OperationKind::kDpicCall, u0.internSymbol("neg_void_dpi_call"));
                u0.setAttr(call, "targetImportSymbol", std::string("neg_void_dpi"));
                u0.setAttr(call, "eventEdge", std::vector<std::string>{"negedge"});
                u0.setAttr(call, "inArgName", std::vector<std::string>{"x"});
                u0.setAttr(call, "outArgName", std::vector<std::string>{});
                u0.setAttr(call, "hasReturn", false);
                u0.addOperand(call, uOne);
                u0.addOperand(call, uIn);
                u0.addOperand(call, uClk);
            }
            auto &negTop = negDesign.createGraph("NegHazardTop");
            negDesign.markAsTop("NegHazardTop");
            const auto ntClk = input(negTop, "clock", 1);
            const auto ntRst = input(negTop, "reset", 1);
            const auto ntIn = input(negTop, "in8", 8);
            const auto ntOut = value(negTop, "out8", 8);
            negTop.bindOutputPort("out8", ntOut);
            instance(negTop, "u0", "NegHazardPart", {ntClk, ntRst, ntIn}, {ntOut},
                     {"clock", "reset", "in8"}, {"out8"});
            const auto negPkg = caseRoot / ("reject_kind_" + std::to_string(rejectKind));
            std::filesystem::create_directories(negPkg);
            EmitOptions opts;
            opts.outputDir = negPkg.string();
            opts.topOverrides = {"NegHazardTop"};
            opts.attributes["input_dirty_tracking"] = "1";
            opts.attributes["output_dirty_tracking"] = "1";
            opts.attributes["repcut_fuse_load_epoch"] = "1";
            opts.attributes["repcut_skip_empty_update"] = "1";
            opts.attributes["repcut_input_summary"] = "1";
            opts.attributes["repcut_defer_negedge"] = "1";
            EmitDiagnostics diag;
            EmitGrhSimRepCutPackage em(&diag);
            if (!em.emit(negDesign, opts).success || diag.hasError())
            {
                return fail("reject_kind_" + std::to_string(rejectKind) + " emit failed: " + diagnosticsSummary(diag));
            }
            if (std::filesystem::exists(negPkg / "wolvi_repcut_grhsim_sim_fused_eval_0.cpp"))
            {
                return fail("reject_kind_" + std::to_string(rejectKind) +
                            " unexpectedly enabled defer_negedge on output-less negedge side effect!");
            }
        }
        return 0;
    }
}

#ifndef WOLF_SV_EMIT_ARTIFACT_DIR
#error "WOLF_SV_EMIT_ARTIFACT_DIR must be defined"
#endif

int main()
{
    if (std::getenv("WOLVRIX_TEST_DEFER_NEGEDGE"))
    {
        const auto root = std::filesystem::path(WOLF_SV_EMIT_ARTIFACT_DIR) / "defer_negedge_focused";
        std::filesystem::create_directories(root);
        return runDeferNegedgeFusionCase(root, WOLF_TEST_CXX_COMPILER);
    }
    if (std::getenv("WOLVRIX_TEST_ACCUMULATE_BANK"))
    {
        const auto root = std::filesystem::path(WOLF_SV_EMIT_ARTIFACT_DIR) / "accumulate_bank_focused";
        std::filesystem::create_directories(root);
        return runAccumulateBankCase(root, WOLF_TEST_CXX_COMPILER);
    }
    if (std::getenv("WOLVRIX_TEST_OUTPUT_DIRTY_TRACKING"))
    {
        const auto root = std::filesystem::path(WOLF_SV_EMIT_ARTIFACT_DIR) / "sender_dirty_multicast";
        std::filesystem::create_directories(root);
        return runSenderMulticastCase(root, WOLF_TEST_CXX_COMPILER);
    }
    if (std::getenv("WOLVRIX_TEST_INPUT_DIRTY_TRACKING"))
    {
#ifdef WOLF_TEST_CXX_COMPILER
        const std::string compiler = WOLF_TEST_CXX_COMPILER;
#else
        const std::string compiler = "c++";
#endif
        return runInputDirtyTrackingCase(std::filesystem::path(WOLF_SV_EMIT_ARTIFACT_DIR) /
                                          "grhsim_repcut_package_focused", compiler);
    }
    const Design design = buildDesign();
    wolvrix::lib::store::StoreJson store;
    const auto original = store.storeToString(design);
    if (!original) return fail("cannot serialize fixture before emission");
    const std::filesystem::path artifactRoot =
        std::filesystem::path(WOLF_SV_EMIT_ARTIFACT_DIR) / "grhsim_repcut_package";
    const auto packageDir = artifactRoot / "package";
    std::error_code ec;
    std::filesystem::remove_all(artifactRoot, ec);
    if (ec) return fail("cannot clear previous test artifacts: " + ec.message());
    std::filesystem::create_directories(packageDir);

    EmitDiagnostics diagnostics;
    EmitGrhSimRepCutPackage emitter(&diagnostics);
    EmitOptions options;
    options.outputDir = packageDir.string();
    options.topOverrides = {"RepCutTop"};
    const auto result = emitter.emit(design, options);
    if (!result.success || diagnostics.hasError())
    {
        return fail("package emission failed: " + diagnosticsSummary(diagnostics));
    }
    if (store.storeToString(design) != original)
    {
        return fail("package emission changed the source design");
    }
    for (const auto *name : {"wolvi_repcut_grhsim_sim.h", "grhsim_RepCutTop.hpp", "Makefile"})
    {
        if (!std::filesystem::is_regular_file(packageDir / name))
        {
            return fail(std::string("missing package artifact: ") + name);
        }
    }
    for (const auto &entry : std::filesystem::recursive_directory_iterator(packageDir))
    {
        if (!entry.is_regular_file()) continue;
        const auto extension = entry.path().extension();
        if (extension != ".cpp" && extension != ".h" && extension != ".hpp") continue;
        const auto text = readFile(entry.path());
        if (text.find("#include <verilated") != std::string::npos ||
            text.find("#include \"verilated") != std::string::npos)
        {
            return fail("GrhSIM package depends on Verilator: " + entry.path().string());
        }
    }
    const auto commonSource = readFile(packageDir / "wolvi_repcut_grhsim_sim_common.cpp");
    if (commonSource.find("run_phase_workers_(load_step_fns_);") == std::string::npos ||
        commonSource.find("run_host_phase_(load_step_fns_);") != std::string::npos)
    {
        return fail("GrhSIM package should dispatch independent input loads through workers");
    }
    if (commonSource.find("wolvi_repcut_enable_code_hugepages") == std::string::npos ||
        commonSource.find("WOLVI_GRHSIM_CODE_HUGEPAGE") == std::string::npos ||
        commonSource.find("mremap(copy") == std::string::npos)
    {
        return fail("GrhSIM package should include the default code-page huge-page fallback");
    }
    // Re-emission must build only this package's current source manifest, not
    // wildcard unrelated or obsolete C++ files left in an existing directory.
    const auto staleSource = packageDir / "obsolete_partition.cpp";
    {
        std::ofstream stale(staleSource);
        stale << "#error stale source must not enter the generated build\n";
        if (!stale) return fail("cannot write stale-source fixture");
    }
    EmitDiagnostics reemitDiagnostics;
    EmitGrhSimRepCutPackage reemitter(&reemitDiagnostics);
    if (!reemitter.emit(design, options).success || reemitDiagnostics.hasError())
    {
        return fail("package re-emission failed: " + diagnosticsSummary(reemitDiagnostics));
    }
    if (readFile(packageDir / "Makefile").find("obsolete_partition.cpp") != std::string::npos ||
        store.storeToString(design) != original)
    {
        return fail("package re-emission included a stale source or changed the source design");
    }

    // Top names are public C++ API. Unsupported names must fail generation
    // explicitly, rather than produce an uncompilable facade or collisions.
    {
        Design invalid = buildDesign();
        auto *top = invalid.findGraph("RepCutTop");
        const auto data = input(*top, "unsupported_input", 8);
        const auto one = constant(*top, "unsupported_one", 8, "8'd1");
        const auto driven = binary(*top, "unsupported_wrapper_compute", 8, OperationKind::kAdd, data, one);
        for (const auto op : top->operations())
        {
            if (top->opKind(op) == OperationKind::kInstance)
            {
                top->replaceOperand(op, 1, driven);
                break;
            }
        }
        EmitOptions invalidOptions = options;
        invalidOptions.outputDir = (artifactRoot / "invalid_wrapper_compute").string();
        EmitDiagnostics invalidDiagnostics;
        EmitGrhSimRepCutPackage invalidEmitter(&invalidDiagnostics);
        if (invalidEmitter.emit(invalid, invalidOptions).success ||
            diagnosticsSummary(invalidDiagnostics).find("Unsupported top wrapper value") == std::string::npos)
            return fail("a driven unsupported wrapper expression must not be replaced with zero");
    }
    for (const bool collision : {false, true})
    {
        Design invalid = buildDesign();
        auto *top = invalid.findGraph("RepCutTop");
        if (!top) return fail("invalid-name fixture is missing its top graph");
        input(*top, collision ? "name-with-dash" : "class", 1);
        if (collision) input(*top, "name_with_dash", 1);
        const auto invalidOriginal = store.storeToString(invalid);
        EmitOptions invalidOptions = options;
        invalidOptions.outputDir = (artifactRoot / (collision ? "invalid_collision" : "invalid_keyword")).string();
        EmitDiagnostics invalidDiagnostics;
        EmitGrhSimRepCutPackage invalidEmitter(&invalidDiagnostics);
        if (invalidEmitter.emit(invalid, invalidOptions).success || !invalidDiagnostics.hasError())
        {
            return fail(collision ? "colliding public names should be rejected"
                                  : "C++ keyword public name should be rejected");
        }
        if (!invalidOriginal || store.storeToString(invalid) != invalidOriginal)
        {
            return fail("rejected package emission changed the source design");
        }
    }
    // Public ports are emitted into package headers and must not redefine
    // package feature/include guards or shadow the wrapper class. Check these names
    // through the actual emitter's fail-closed path.
    for (const std::string_view reservedPort : {
             std::string_view{"WOLVRIX_GRHSIM_PERF"},
             std::string_view{"WOLVI_REPCUT_GRHSIM_SIM_H"},
             std::string_view{"WolviRepCutGrhSimSim"}})
    {
        Design invalid = buildDesign();
        auto *top = invalid.findGraph("RepCutTop");
        if (!top) return fail("reserved-port fixture is missing its top graph");
        input(*top, std::string(reservedPort), 1);
        const auto invalidOriginal = store.storeToString(invalid);
        EmitOptions invalidOptions = options;
        invalidOptions.outputDir = (artifactRoot / ("invalid_reserved_" + std::string(reservedPort))).string();
        EmitDiagnostics invalidDiagnostics;
        EmitGrhSimRepCutPackage invalidEmitter(&invalidDiagnostics);
        const auto invalidResult = invalidEmitter.emit(invalid, invalidOptions);
        const std::string summary = diagnosticsSummary(invalidDiagnostics);
        if (invalidResult.success || !invalidDiagnostics.hasError() ||
            summary.find(std::string(reservedPort)) == std::string::npos)
        {
            return fail("reserved public port was not rejected: " + std::string(reservedPort) +
                        " diagnostics=" + summary);
        }
        if (!invalidOriginal || store.storeToString(invalid) != invalidOriginal)
        {
            return fail("reserved-port rejection changed the source design: " + std::string(reservedPort));
        }
        if (!invalidResult.artifacts.empty() || containsFiles(*invalidOptions.outputDir))
        {
            return fail("reserved-port rejection left partial package files: " + std::string(reservedPort));
        }
    }

    // Native GrhSIM models currently own separate file-handle maps. Reject
    // these operations before cloning/emitting models, including fflush()
    // without a handle, instead of silently misusing handles across units.
    for (const std::string_view operationName : {"fopen", "ferror", "fdisplay", "fwrite", "fflush", "fclose"})
    {
        Design invalid = buildDesign();
        auto *graph = invalid.findGraph("EarlyDpi");
        if (!graph) return fail("file-handle fixture is missing its reachable unit graph");
        const std::string opName = "file_" + std::string(operationName);
        const bool isFunction = operationName == "fopen" || operationName == "ferror";
        const auto op = graph->createOperation(isFunction ? OperationKind::kSystemFunction
                                                         : OperationKind::kSystemTask,
                                               graph->internSymbol(opName));
        graph->setAttr(op, "name", std::string(operationName));
        graph->setAttr(op, "hasSideEffects", true);
        graph->setAttr(op, "procKind", std::string("initial"));
        graph->setAttr(op, "hasTiming", false);
        auto stringConstant = [&](const std::string &name, const std::string &literal) {
            const auto text = graph->createValue(graph->internSymbol(name), 0, false, ValueType::String);
            const auto textOp = graph->createOperation(OperationKind::kConstant,
                                                      graph->internSymbol(name + "_op"));
            graph->setAttr(textOp, "constValue", literal);
            graph->addResult(textOp, text);
            return text;
        };
        if (operationName == "fopen")
        {
            graph->addOperand(op, stringConstant("filename", "\"never-created.txt\""));
            graph->addOperand(op, stringConstant("filemode", "\"w\""));
        }
        else
        {
            if (!isFunction) graph->addOperand(op, constant(*graph, "file_condition", 1, "1'b1"));
            if (operationName != "fflush")
            {
                graph->addOperand(op, constant(*graph, "file_handle", 32, "32'd3"));
            }
            if (operationName == "fdisplay" || operationName == "fwrite")
            {
                graph->addOperand(op, stringConstant("file_format", "\"test\""));
            }
        }
        if (isFunction) graph->addResult(op, value(*graph, "file_result", 32));

        const auto invalidOriginal = store.storeToString(invalid);
        EmitOptions invalidOptions = options;
        invalidOptions.outputDir = (artifactRoot / ("invalid_file_" + std::string(operationName))).string();
        EmitDiagnostics invalidDiagnostics;
        EmitGrhSimRepCutPackage invalidEmitter(&invalidDiagnostics);
        const auto invalidResult = invalidEmitter.emit(invalid, invalidOptions);
        const std::string summary = diagnosticsSummary(invalidDiagnostics);
        if (invalidResult.success || !invalidDiagnostics.hasError() ||
            summary.find("does not support $" + std::string(operationName)) == std::string::npos ||
            summary.find("file handles are model-local") == std::string::npos ||
            summary.find("no shared package file-handle context") == std::string::npos ||
            summary.find("EarlyDpi." + opName) == std::string::npos)
        {
            return fail("file-handle operation lacks an explicit package diagnostic: " +
                        std::string(operationName) + " diagnostics=" + summary);
        }
        if (!invalidOriginal || store.storeToString(invalid) != invalidOriginal)
        {
            return fail("file-handle rejection changed the source design: " + std::string(operationName));
        }
        if (!invalidResult.artifacts.empty() || containsFiles(*invalidOptions.outputDir))
        {
            return fail("file-handle rejection left partial package files: " + std::string(operationName));
        }
    }
    const auto harnessPath = artifactRoot / "harness.cpp";
    {
        std::ofstream harness(harnessPath);
        harness << kHarness;
        if (!harness) return fail("cannot write behavior harness");
    }
    const auto buildLog = artifactRoot / "build.log";
    const auto executable = artifactRoot / "harness";
#ifdef WOLF_TEST_CXX_COMPILER
    const std::string compiler = WOLF_TEST_CXX_COMPILER;
#else
    const std::string compiler = "c++";
#endif
    const auto compile =
        "timeout 180s make -C " + shellQuote(packageDir.string()) + " -j2 CXX=" + shellQuote(compiler) +
        " CXXFLAGS='-std=c++20 -O0' > " + shellQuote(buildLog.string()) + " 2>&1";
    if (std::system(compile.c_str()) != 0)
    {
        return fail("generated library build failed:\n" + readFile(buildLog));
    }
    const auto link = "timeout 60s " + shellQuote(compiler) + " -std=c++20 -O0 -pthread -I" +
        shellQuote(packageDir.string()) + " " + shellQuote(harnessPath.string()) + " " +
        shellQuote((packageDir / "libgrhsim_RepCutTop.a").string()) + " -o " +
        shellQuote(executable.string()) + " >> " + shellQuote(buildLog.string()) + " 2>&1";
    if (std::system(link.c_str()) != 0)
    {
        return fail("generated harness link failed:\n" + readFile(buildLog));
    }
    std::vector<unsigned> threadCounts{1};
    if (availableCpuCount() >= 2) threadCounts.push_back(2);
    else std::cout << "[emit_grhsim_repcut_package] N=2 run skipped: fewer than 2 allowed CPUs\n";
    if (availableCpuCount() >= 3) threadCounts.push_back(3);
    else std::cout << "[emit_grhsim_repcut_package] N=K run skipped: fewer than 3 allowed CPUs\n";
    std::string reference;
    for (const unsigned threads : threadCounts)
    {
        const std::vector<bool> waitPolicies = threads == 3 ? std::vector<bool>{false, true}
                                                           : std::vector<bool>{false};
        for (const bool useCv : waitPolicies)
        {
            for (const auto *api : {"wrapper", "facade"})
            {
                const std::string name = std::string(api) + "_n" + std::to_string(threads) +
                                         (useCv ? "_cv" : "");
                const auto output = artifactRoot / (name + ".out");
                const auto log = artifactRoot / (name + ".log");
                const auto run =
                    "timeout 30s env -u WOLVI_REPCUT_PIN_THREADS -u WOLVI_REPCUT_HOST_LANE -u WOLVI_REPCUT_HOST_SPIN_US "
                    "-u WOLVI_REPCUT_WORKER_SPIN_US -u WOLVI_REPCUT_TIMING_JSONL "
                    + std::string(useCv ? "WOLVI_REPCUT_HOST_SPIN_US=0 WOLVI_REPCUT_WORKER_SPIN_US=0 " : "")
                    + "XS_EMU_THREADS=" +
                    std::to_string(threads) + " " + shellQuote(executable.string()) + " " + api +
                    " > " + shellQuote(output.string()) + " 2> " + shellQuote(log.string());
                if (std::system(run.c_str()) != 0)
                {
                    return fail(name + " behavior test failed:\n" + readFile(log));
                }
                const auto transcript = readFile(output);
                if (transcript.find("grhsim-repcut-harness-ok") == std::string::npos)
                {
                    return fail(name + " did not complete all behavior checks");
                }
                if (reference.empty()) reference = transcript;
                else if (reference != transcript)
                {
                    return fail(name + " disagrees with the N=1 wrapper transcript");
                }
                const auto runtimeLog = readFile(log);
                if (transcript.find("repcut-standard-stream-0") == std::string::npos ||
                    transcript.find("repcut-standard-stream-1") == std::string::npos ||
                    transcript.find("repcut-standard-stream-2") != std::string::npos ||
                    runtimeLog.find("repcut-standard-stream-2") == std::string::npos)
                {
                    return fail(name + " standard-stream descriptors routed output incorrectly");
                }
                if (runtimeLog.find("requested=" + std::to_string(threads) + " effective=" +
                                    std::to_string(threads)) == std::string::npos)
                {
                    return fail(name + " did not use the requested thread count");
                }
                if (threads >= 2)
                {
                    if (runtimeLog.find("\"thread_pinning\":\"disabled\"") == std::string::npos ||
                        runtimeLog.find("\"worker_cpus\":[]") == std::string::npos)
                    {
                        return fail(name + " enabled thread pinning without the explicit opt-in");
                    }
                    const std::string expectedPolicy = threads == 3 && !useCv ? "all-spin"
                                                                              : "condition-variable";
                    if (runtimeLog.find("\"wait_policy\":\"" + expectedPolicy + "\"") == std::string::npos)
                    {
                        return fail(name + " did not use the expected wait policy");
                    }
                }
                if (threads == 3)
                {
                    const auto alternateOutput = artifactRoot / (name + "_host0.out");
                    const auto alternateLog = artifactRoot / (name + "_host0.log");
                    const auto alternateRun =
                        "timeout 30s env -u WOLVI_REPCUT_PIN_THREADS -u WOLVI_REPCUT_HOST_SPIN_US -u WOLVI_REPCUT_WORKER_SPIN_US "
                        "-u WOLVI_REPCUT_TIMING_JSONL WOLVI_REPCUT_HOST_LANE=0 XS_EMU_THREADS=3 "
                        + std::string(useCv ? "WOLVI_REPCUT_HOST_SPIN_US=0 WOLVI_REPCUT_WORKER_SPIN_US=0 " : "")
                        + shellQuote(executable.string()) + " " + api + " > "
                        + shellQuote(alternateOutput.string()) + " 2> " + shellQuote(alternateLog.string());
                    if (std::system(alternateRun.c_str()) != 0 || readFile(alternateOutput) != reference)
                    {
                        return fail(name + " alternate Host lane / worker exception failed:\n" + readFile(alternateLog));
                    }
                    if (useCv)
                    {
                        const char *mixedEnvironments[] = {
                            "WOLVI_REPCUT_HOST_SPIN_US=infinite WOLVI_REPCUT_WORKER_SPIN_US=0 ",
                            "WOLVI_REPCUT_HOST_SPIN_US=0 WOLVI_REPCUT_WORKER_SPIN_US=infinite ",
                            "WOLVI_REPCUT_HOST_SPIN_US=50 WOLVI_REPCUT_WORKER_SPIN_US=0 ",
                            "WOLVI_REPCUT_HOST_SPIN_US=50 WOLVI_REPCUT_WORKER_SPIN_US=infinite ",
                        };
                        for (unsigned mode = 0; mode < 4; ++mode)
                        {
                            const auto mixedName = name + "_mixed_" + std::to_string(mode);
                            const auto mixedOutput = artifactRoot / (mixedName + ".out");
                            const auto mixedLog = artifactRoot / (mixedName + ".log");
                            const auto mixedRun = "timeout 30s env -u WOLVI_REPCUT_PIN_THREADS -u WOLVI_REPCUT_TIMING_JSONL "
                                "WOLVI_REPCUT_HOST_LANE=0 XS_EMU_THREADS=3 "
                                + std::string(mixedEnvironments[mode]) + shellQuote(executable.string())
                                + " " + api + " > " + shellQuote(mixedOutput.string())
                                + " 2> " + shellQuote(mixedLog.string());
                            if (std::system(mixedRun.c_str()) != 0 || readFile(mixedOutput) != reference)
                            {
                                return fail(mixedName + " mixed wait / exception test failed:\n" + readFile(mixedLog));
                            }
                        }
                    }
                }
            }
        }
    }
    // The first case combines private clone, runtime-header, and model/adapter
    // name collisions. The second isolates a facade/adapter class collision.
    if (runInputDirtyTrackingCase(artifactRoot, compiler) != 0 ||
        runAccumulateBankCase(artifactRoot, compiler) != 0 ||
        runMux1HTableReadCase(artifactRoot, compiler) != 0 ||
        runMux1HTzcntIndexedCase(artifactRoot, compiler) != 0 ||
        runRuntimeFastpathCase(artifactRoot, compiler, reference) != 0 ||
        runDeferNegedgeFusionCase(artifactRoot, compiler) != 0 ||
        runNameCollisionCase(artifactRoot, compiler, "Gpart_0_model_runtime",
                             {"part_0", "foo", "rhSIM_Gfoo_model"}) != 0 ||
        runNameCollisionCase(artifactRoot, compiler, "Top", {"rhSIM_Top"}) != 0)
    {
        return 1;
    }
    std::cout << "[emit_grhsim_repcut_package] package, scalar/wide state, constants, reused models, "
                 "early DPI, reinitialization, and serial/parallel APIs passed\n";
    return 0;
}
