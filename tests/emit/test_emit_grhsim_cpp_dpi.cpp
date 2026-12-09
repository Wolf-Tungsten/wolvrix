#include "core/transform.hpp"
#include "dialect/grh/ops.hpp"
#include "emit/grhsim_cpp.hpp"
#include "transform/activity_schedule.hpp"

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

using namespace wolvrix::lib::core;
using namespace wolvrix::lib::transform;
namespace ops = wolvrix::lib::dialect::grh::op;

namespace
{
    int fail(const std::string &message, const Diagnostics *diagnostics = nullptr)
    {
        std::cerr << "[emit-grhsim-cpp-dpi] " << message << '\n';
        if (diagnostics != nullptr)
        {
            for (const auto &diagnostic : diagnostics->messages())
            {
                std::cerr << diagnostic.message << '\n';
            }
        }
        return 1;
    }

    std::string quote(const std::string &text)
    {
        std::string quoted = "'";
        for (const char c : text)
        {
            quoted += c == '\'' ? "'\\''" : std::string(1, c);
        }
        return quoted + "'";
    }

    bool schedule(Design &design, SessionStore &session, PassDiagnostics &diagnostics)
    {
        PassManager manager;
        manager.options().session = &session;
        manager.addPass(std::make_unique<ActivitySchedulePass>(
            ActivityScheduleOptions{.path = "top", .maxOpInComputeSupernode = 1, .maxOpInComputeNode = 1}));
        return manager.run(design, diagnostics).success && !diagnostics.hasError();
    }

    void buildDesign(Design &design)
    {
        auto &graph = design.createGraph("top");
        design.markAsTop("top");
        const auto input = [&](const char *name, int32_t width, bool isSigned = false,
                               ValueType type = ValueType::Logic) {
            const auto value = graph.createValue(graph.internSymbol(name), width, isSigned, type);
            graph.bindInputPort(name, value);
            return value;
        };
        const auto clk = input("clk", 1);
        const auto scalar = input("scalar", 8, true);
        const auto wide = input("wide", 130);
        const auto real = input("real_in", 0, false, ValueType::Real);
        const auto label = graph.createValue(graph.internSymbol("label"), 0, false, ValueType::String);
        const auto literal = graph.createOperation(ops::constant, graph.internSymbol("label_literal"));
        graph.addResult(literal, label);
        graph.setAttr(literal, "constValue", std::string("\"tag\""));

        const auto mix = graph.createOperation(ops::dpicImport, graph.internSymbol("dpi_mix"));
        graph.setAttr(mix, "argsDirection",
                      std::vector<std::string>{"input", "input", "input", "input", "output", "output"});
        graph.setAttr(mix, "argsName", std::vector<std::string>{"scalar", "wide", "real", "label", "sum", "text"});
        graph.setAttr(mix, "argsWidth", std::vector<int64_t>{8, 130, 64, 0, 16, 0});
        graph.setAttr(mix, "argsSigned", std::vector<bool>{true, false, false, false, true, false});
        graph.setAttr(mix, "argsType", std::vector<std::string>{"logic", "logic", "real", "string", "logic", "string"});
        graph.setAttr(mix, "hasReturn", true);
        graph.setAttr(mix, "returnWidth", int64_t{32});
        graph.setAttr(mix, "returnSigned", true);
        graph.setAttr(mix, "returnType", std::string("logic"));

        const auto mixCall = graph.createOperation(ops::dpicCall, graph.internSymbol("call_mix"));
        graph.setAttr(mixCall, "targetImportSymbol", std::string("dpi_mix"));
        graph.setAttr(mixCall, "inArgName", std::vector<std::string>{"label", "real", "wide", "scalar"});
        graph.setAttr(mixCall, "outArgName", std::vector<std::string>{"text", "sum"});
        graph.setAttr(mixCall, "hasReturn", true);
        graph.setAttr(mixCall, "eventEdge", std::vector<std::string>{"posedge"});
        // The first operand is the call guard. The arguments and copy-outs
        // are deliberately in a different order from the import.
        for (const auto operand : {scalar, label, real, wide, scalar, clk})
        {
            graph.addOperand(mixCall, operand);
        }
        const auto ret = graph.createValue(graph.internSymbol("ret_y"), 32, true);
        const auto text = graph.createValue(graph.internSymbol("text_y"), 0, false, ValueType::String);
        const auto sum = graph.createValue(graph.internSymbol("sum_y"), 16, true);
        for (const auto result : {ret, text, sum})
        {
            graph.addResult(mixCall, result);
        }
        graph.bindOutputPort("ret_y", ret);
        graph.bindOutputPort("text_y", text);
        graph.bindOutputPort("sum_y", sum);

        const auto packed = graph.createValue(graph.internSymbol("packed_y"), 48, false);
        const auto concat = graph.createOperation(ops::concat, graph.internSymbol("concat_mix"));
        graph.addOperand(concat, ret);
        graph.addOperand(concat, sum);
        graph.addResult(concat, packed);
        graph.bindOutputPort("packed_y", packed);

        const auto echo = graph.createOperation(ops::dpicImport, graph.internSymbol("dpi_wide_echo"));
        graph.setAttr(echo, "argsDirection", std::vector<std::string>{"input", "output"});
        graph.setAttr(echo, "argsName", std::vector<std::string>{"wide", "echoed"});
        graph.setAttr(echo, "argsWidth", std::vector<int64_t>{130, 130});
        graph.setAttr(echo, "argsSigned", std::vector<bool>{false, false});
        graph.setAttr(echo, "argsType", std::vector<std::string>{"logic", "logic"});
        graph.setAttr(echo, "hasReturn", false);
        const auto echoCall = graph.createOperation(ops::dpicCall, graph.internSymbol("call_echo"));
        graph.setAttr(echoCall, "targetImportSymbol", std::string("dpi_wide_echo"));
        graph.setAttr(echoCall, "inArgName", std::vector<std::string>{"wide"});
        graph.setAttr(echoCall, "outArgName", std::vector<std::string>{"echoed"});
        graph.setAttr(echoCall, "hasReturn", false);
        graph.setAttr(echoCall, "eventEdge", std::vector<std::string>{"posedge"});
        for (const auto operand : {wide, wide, clk})
        {
            graph.addOperand(echoCall, operand);
        }
        const auto echoed = graph.createValue(graph.internSymbol("wide_y"), 130, false);
        graph.addResult(echoCall, echoed);
        graph.bindOutputPort("wide_y", echoed);
    }

    void buildInoutDesign(Design &design)
    {
        auto &graph = design.createGraph("top");
        design.markAsTop("top");
        const auto clk = graph.createValue(graph.internSymbol("clk"), 1, false);
        const auto data = graph.createValue(graph.internSymbol("data"), 8, false);
        graph.bindInputPort("clk", clk);
        graph.bindInputPort("data", data);
        const auto enabled = graph.createValue(graph.internSymbol("enabled"), 1, false);
        const auto one = graph.createOperation(ops::constant, graph.internSymbol("one"));
        graph.addResult(one, enabled);
        graph.setAttr(one, "constValue", std::string("1'b1"));

        const auto inout = graph.createOperation(ops::dpicImport, graph.internSymbol("dpi_inout"));
        graph.setAttr(inout, "argsDirection", std::vector<std::string>{"inout"});
        graph.setAttr(inout, "argsName", std::vector<std::string>{"data"});
        graph.setAttr(inout, "argsWidth", std::vector<int64_t>{8});
        graph.setAttr(inout, "argsSigned", std::vector<bool>{false});
        graph.setAttr(inout, "argsType", std::vector<std::string>{"logic"});
        graph.setAttr(inout, "hasReturn", false);
        const auto call = graph.createOperation(ops::dpicCall, graph.internSymbol("call_inout"));
        graph.setAttr(call, "targetImportSymbol", std::string("dpi_inout"));
        graph.setAttr(call, "inArgName", std::vector<std::string>{});
        graph.setAttr(call, "outArgName", std::vector<std::string>{});
        graph.setAttr(call, "inoutArgName", std::vector<std::string>{"data"});
        graph.setAttr(call, "hasReturn", false);
        graph.setAttr(call, "eventEdge", std::vector<std::string>{"posedge"});
        for (const auto operand : {enabled, data, clk})
        {
            graph.addOperand(call, operand);
        }
    }

    constexpr const char *harnessSource = R"cpp(
#include "grhsim_top.hpp"

#include <array>
#include <cstdint>
#include <iostream>
#include <string>

using Words = std::array<std::uint64_t, 3>;

int mixCalls = 0;
int echoCalls = 0;

extern "C" std::int32_t dpi_mix(std::int8_t scalar, const Words &wide, double real,
                                const char *label, std::int16_t *sum, std::string *text)
{
    ++mixCalls;
    *sum = static_cast<std::int16_t>(scalar + static_cast<int>(wide[0] & 0xff) + static_cast<int>(real * 4));
    *text = std::string(label) + ':' + std::to_string(*sum);
    return -2 * static_cast<std::int32_t>(*sum);
}

extern "C" void dpi_wide_echo(const Words &wide, Words *echoed)
{
    ++echoCalls;
    *echoed = wide;
    (*echoed)[0] ^= UINT64_C(0xff);
    (*echoed)[2] ^= UINT64_C(0x1);
}

int main()
{
    GrhSIM_top sim;
    sim.init();
    const auto check = [&](const char *step, int mixes, int echoes, std::int16_t sum,
                           const std::string &text, const Words &wide) {
        sim.eval();
        const auto ret = static_cast<std::uint32_t>(-2 * static_cast<std::int32_t>(sum));
        const auto sumBits = static_cast<std::uint16_t>(sum);
        const auto packed = (static_cast<std::uint64_t>(ret) << 16) | sumBits;
        if (mixCalls == mixes && echoCalls == echoes && sim.ret_y == ret && sim.sum_y == sumBits &&
            sim.text_y == text && sim.wide_y == wide && sim.packed_y == packed)
        {
            return true;
        }
        std::cerr << step << ": calls=" << mixCalls << ',' << echoCalls
                  << ", return=" << sim.ret_y << ", sum=" << sim.sum_y
                  << ", text=" << sim.text_y << ", packed=" << sim.packed_y
                  << ", wide=" << sim.wide_y[0] << ',' << sim.wide_y[1] << ',' << sim.wide_y[2] << '\n';
        return false;
    };

    const Words firstWide{UINT64_C(0x21), UINT64_C(0x123456789abcdef0), UINT64_C(0x2)};
    const Words firstEcho{UINT64_C(0xde), firstWide[1], UINT64_C(0x3)};
    sim.clk = false;
    sim.scalar = 5;
    sim.wide = firstWide;
    sim.real_in = 1.5;
    if (!check("inputs changed with clock low", 0, 0, 0, "", {})) return 1;

    sim.clk = true;
    if (!check("enabled rising edge", 1, 1, 44, "tag:44", firstEcho)) return 1;

    sim.scalar = 0xf8;
    sim.real_in = 0.5;
    if (!check("inputs changed with clock high", 1, 1, 44, "tag:44", firstEcho)) return 1;
    sim.clk = false;
    if (!check("falling edge", 1, 1, 44, "tag:44", firstEcho)) return 1;
    sim.clk = true;
    if (!check("signed scalar", 2, 2, 27, "tag:27", firstEcho)) return 1;

    sim.clk = false;
    sim.scalar = 0;
    sim.wide = {};
    if (!check("guards cleared", 2, 2, 27, "tag:27", firstEcho)) return 1;
    sim.clk = true;
    if (!check("disabled rising edge", 2, 2, 27, "tag:27", firstEcho)) return 1;

    sim.clk = false;
    // The wide guard is true even when only its top word contains a set bit.
    sim.wide = {0, 0, 2};
    if (!check("wide guard changed with clock low", 2, 2, 27, "tag:27", firstEcho)) return 1;
    sim.clk = true;
    if (!check("wide guard on rising edge", 2, 3, 27, "tag:27", {0xff, 0, 3})) return 1;
}
)cpp";

    constexpr const char *harnessMakefile = R"make(
ifeq ($(origin CXX),default)
CXX := clang++
endif
include Makefile

.PHONY: check
check: dpi_check
	./dpi_check

dpi_check: dpi_check.cpp grhsim_top.hpp $(LIB)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(LDFLAGS) -o $@ dpi_check.cpp $(LIB) $(LDLIBS)
)make";
} // namespace

int main()
{
    const auto root = std::filesystem::path(WOLF_SV_EMIT_ARTIFACT_DIR) / "grhsim_cpp_dpi";

    Design design;
    buildDesign(design);
    SessionStore session;
    PassDiagnostics passDiagnostics;
    if (!schedule(design, session, passDiagnostics))
    {
        return fail("activity-schedule failed", &passDiagnostics);
    }
    EmitOptions options;
    const auto modelDir = root / "model";
    options.outputDir = modelDir.string();
    options.session = &session;
    options.attributes = {{"perf", "off"}, {"waveform", "off"}};
    EmitDiagnostics emitDiagnostics;
    if (!wolvrix::lib::emit::EmitGrhSimCpp(&emitDiagnostics).emit(design, options).success ||
        emitDiagnostics.hasError())
    {
        return fail("model emission failed", &emitDiagnostics);
    }

    std::ofstream source(modelDir / "dpi_check.cpp");
    std::ofstream makefile(modelDir / "Harness.mk");
    source << harnessSource;
    makefile << harnessMakefile;
    source.close();
    makefile.close();
    if (!source || !makefile)
    {
        return fail("could not write the generated-model harness");
    }
    const std::string command = "make --no-print-directory -C " + quote(modelDir.string()) + " -f Harness.mk check";
    if (std::system(command.c_str()) != 0)
    {
        return fail("generated-model harness failed");
    }

    Design inoutDesign;
    buildInoutDesign(inoutDesign);
    SessionStore inoutSession;
    PassDiagnostics inoutPassDiagnostics;
    if (!schedule(inoutDesign, inoutSession, inoutPassDiagnostics))
    {
        return fail("could not schedule the inout call", &inoutPassDiagnostics);
    }
    options.outputDir = (root / "inout").string();
    options.session = &inoutSession;
    EmitDiagnostics inoutDiagnostics;
    const auto invalid = wolvrix::lib::emit::EmitGrhSimCpp(&inoutDiagnostics).emit(inoutDesign, options);
    if (invalid.success || !inoutDiagnostics.hasError())
    {
        return fail("emitter accepted unsupported DPI inout arguments", &inoutDiagnostics);
    }
    for (const auto &diagnostic : inoutDiagnostics.messages())
    {
        if (diagnostic.message.find("inout args are not supported") != std::string_view::npos)
        {
            return 0;
        }
    }
    return fail("expected a DPI inout argument diagnostic", &inoutDiagnostics);
}
