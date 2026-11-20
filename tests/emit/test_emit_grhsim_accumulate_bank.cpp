#include "core/grh.hpp"
#include "core/transform.hpp"
#include "emit/grhsim_cpp.hpp"
#include "transform/accumulate_sink.hpp"
#include "transform/activity_schedule.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

using namespace wolvrix::lib::grh;
using namespace wolvrix::lib::transform;
using namespace wolvrix::lib::emit;

namespace
{
    void require(bool ok, const std::string &message)
    {
        if (!ok)
        {
            throw std::runtime_error(message);
        }
    }

    std::string readFile(const std::filesystem::path &path)
    {
        std::ifstream in(path);
        return {std::istreambuf_iterator<char>(in), {}};
    }

    std::string readSchedule(const std::filesystem::path &dir)
    {
        std::string text;
        for (const auto &entry : std::filesystem::directory_iterator(dir))
        {
            const std::string name = entry.path().filename().string();
            if (name.starts_with("grhsim_top_sched_") && name.ends_with(".cpp"))
            {
                text += readFile(entry.path());
            }
        }
        return text;
    }

    std::size_t countOf(const std::string &text, const std::string &needle)
    {
        std::size_t count = 0;
        for (std::size_t at = text.find(needle); at != std::string::npos; at = text.find(needle, at + needle.size()))
        {
            ++count;
        }
        return count;
    }

    struct Builder
    {
        Graph &g;
        ValueId clk;

        ValueId value(const std::string &name, int32_t width)
        {
            return g.createValue(g.internSymbol(name), width, false, ValueType::Logic);
        }
        ValueId input(const std::string &name, int32_t width)
        {
            const ValueId v = value(name, width);
            g.bindInputPort(name, v);
            return v;
        }
        ValueId constant(const std::string &name, int32_t width, const std::string &literal)
        {
            const ValueId v = value(name, width);
            const OperationId op = g.createOperation(OperationKind::kConstant, g.internSymbol(name + "_op"));
            g.addResult(op, v);
            g.setAttr(op, "constValue", literal);
            return v;
        }
        ValueId op(OperationKind kind, const std::string &name, int32_t width, std::vector<ValueId> operands)
        {
            const ValueId v = value(name, width);
            const OperationId id = g.createOperation(kind, g.internSymbol(name + "_op"));
            for (ValueId operand : operands)
            {
                g.addOperand(id, operand);
            }
            g.addResult(id, v);
            return v;
        }
        ValueId reg(const std::string &symbol, int32_t width)
        {
            const OperationId decl = g.createOperation(OperationKind::kRegister, g.internSymbol(symbol));
            g.setAttr(decl, "width", static_cast<int64_t>(width));
            g.setAttr(decl, "isSigned", false);
            g.setAttr(decl, "initValue", std::to_string(width) + "'d0");
            const ValueId v = value(symbol + "_q", width);
            const OperationId read = g.createOperation(OperationKind::kRegisterReadPort, g.internSymbol(symbol + "_read"));
            g.addResult(read, v);
            g.setAttr(read, "regSymbol", symbol);
            return v;
        }
        void write(const std::string &symbol, ValueId cond, ValueId data, ValueId mask)
        {
            const OperationId id = g.createOperation(OperationKind::kRegisterWritePort, g.internSymbol(symbol + "_write"));
            g.addOperand(id, cond);
            g.addOperand(id, data);
            g.addOperand(id, mask);
            g.addOperand(id, clk);
            g.setAttr(id, "regSymbol", symbol);
            g.setAttr(id, "eventEdge", std::vector<std::string>{"posedge"});
        }
    };

    // Counters in the shapes the accumulate-sink pass meets: always updating
    // with reset and clear, holding, write-enabled, cleared to a non-zero
    // constant; plus registers that must stay ordinary.
    void buildDesign(Design &design)
    {
        Graph &g = design.createGraph("top");
        design.markAsTop("top");
        Builder b{g, {}};
        b.clk = b.input("clk", 1);
        const ValueId rst = b.input("rst", 1);
        const ValueId clean = b.input("clean", 1);
        const ValueId dump = b.input("dump", 1);
        const ValueId e0 = b.input("e0", 3);
        const ValueId e1 = b.input("e1", 1);
        const ValueId e2 = b.input("e2", 5);

        const ValueId one = b.constant("one", 1, "1'b1");
        const ValueId zero = b.constant("zero", 64, "64'h0");
        const ValueId five = b.constant("five", 64, "64'h5");
        const ValueId step = b.constant("step", 64, "64'h1");
        const ValueId mask = b.constant("mask", 64, "64'hffffffffffffffff");
        const ValueId inc0 = b.op(OperationKind::kConcat, "inc0", 64, {b.constant("z61", 61, "61'h0"), e0});
        const ValueId inc1 = b.op(OperationKind::kConcat, "inc1", 64, {b.constant("z63", 63, "63'h0"), e1});
        const ValueId inc2 = b.op(OperationKind::kConcat, "inc2", 64, {b.constant("z59", 59, "59'h0"), e2});

        auto counter = [&](const std::string &symbol, ValueId increment) {
            const ValueId q = b.reg(symbol, 64);
            const ValueId next = b.op(OperationKind::kAdd, symbol + "_next", 64, {q, increment});
            const ValueId kept = b.op(OperationKind::kMux, symbol + "_kept", 64, {clean, zero, next});
            b.write(symbol, one, b.op(OperationKind::kMux, symbol + "_data", 64, {rst, zero, kept}), mask);
            return std::pair<ValueId, ValueId>{q, next};
        };
        const auto c0 = counter("c0", inc0);
        const auto c1 = counter("c1", inc1);
        const auto sum = counter("sum", inc2);
        const auto samples = counter("samples", inc1);
        // Two counters share one increment value.
        const auto c2 = counter("c2", inc0);
        const ValueId mean = b.op(OperationKind::kDiv, "mean", 64, {sum.first, samples.first});
        const ValueId nextMean = b.op(OperationKind::kDiv, "next_mean", 64, {sum.second, samples.second});

        // Holds unless e1.
        const ValueId c3 = b.reg("c3", 64);
        const ValueId c3Next = b.op(OperationKind::kAdd, "c3_next", 64, {c3, inc0});
        const ValueId c3Kept = b.op(OperationKind::kMux, "c3_kept", 64, {e1, c3Next, c3});
        b.write("c3", one, b.op(OperationKind::kMux, "c3_data", 64, {rst, zero, c3Kept}), mask);

        // Write enable `rst || gate`, as left by simplification.
        const ValueId c4 = b.reg("c4", 64);
        const ValueId notRst = b.op(OperationKind::kNot, "not_rst", 1, {rst});
        const ValueId gate = b.op(OperationKind::kAnd, "c4_gate", 1, {e1, notRst});
        const ValueId c4Next = b.op(OperationKind::kAdd, "c4_next", 64, {c4, step});
        b.write("c4", b.op(OperationKind::kOr, "c4_update", 1, {rst, gate}),
                b.op(OperationKind::kMux, "c4_data", 64, {gate, c4Next, zero}), mask);

        // rst excludes gate, but a write on rst can also select a hold.
        const ValueId c8 = b.reg("c8", 64);
        const ValueId c8Next = b.op(OperationKind::kAdd, "c8_next", 64, {c8, step});
        const ValueId c8Held = b.op(OperationKind::kMux, "c8_held", 64, {e1, zero, c8});
        b.write("c8", b.op(OperationKind::kOr, "c8_update", 1, {rst, gate}),
                b.op(OperationKind::kMux, "c8_data", 64, {gate, c8Next, c8Held}), mask);

        // Cleared to a non-zero constant.
        const ValueId c5 = b.reg("c5", 64);
        const ValueId c5Next = b.op(OperationKind::kAdd, "c5_next", 64, {c5, inc2});
        b.write("c5", one, b.op(OperationKind::kMux, "c5_data", 64, {rst, five, c5Next}), mask);

        // Read by ordinary logic: must stay an ordinary register.
        const ValueId c6 = b.reg("c6", 64);
        const ValueId c6Next = b.op(OperationKind::kAdd, "c6_next", 64, {c6, inc0});
        b.write("c6", one, b.op(OperationKind::kMux, "c6_data", 64, {rst, zero, c6Next}), mask);
        const ValueId c6Low = b.value("c6_low", 8);
        const OperationId c6Slice = g.createOperation(OperationKind::kSliceStatic, g.internSymbol("c6_low_op"));
        g.addOperand(c6Slice, c6);
        g.addResult(c6Slice, c6Low);
        g.setAttr(c6Slice, "sliceStart", static_cast<int64_t>(0));
        g.setAttr(c6Slice, "sliceEnd", static_cast<int64_t>(7));
        g.bindOutputPort("c6_low", c6Low);

        // Narrower than the bank word: stays ordinary, still printed.
        const ValueId c7 = b.reg("c7", 20);
        const ValueId c7Next = b.op(OperationKind::kAdd, "c7_next", 20,
                                    {c7, b.op(OperationKind::kConcat, "inc7", 20, {b.constant("z17", 17, "17'h0"), e0})});
        b.write("c7", one, b.op(OperationKind::kMux, "c7_data", 20, {rst, b.constant("zero20", 20, "20'h0"), c7Next}),
                b.constant("mask20", 20, "20'hfffff"));

        const ValueId format = g.createValue(g.internSymbol("fmt"), 0, false, ValueType::String);
        const OperationId formatOp = g.createOperation(OperationKind::kConstant, g.internSymbol("fmt_op"));
        g.addResult(formatOp, format);
        g.setAttr(formatOp, "constValue",
                  std::string("\"c0=%0d n0=%0d c1=%0d c2=%0d sum=%0d samples=%0d mean=%0d nmean=%0d c3=%0d c4=%0d c5=%0d c6=%0d c7=%0d c8=%0d\""));
        const OperationId task = g.createOperation(OperationKind::kSystemTask, g.internSymbol("dump_task"));
        for (ValueId operand : {dump, format, c0.first, c0.second, c1.first, c2.first, sum.first, samples.first, mean,
                                nextMean, c3, c4, c5, c6, c7, c8, b.clk})
        {
            g.addOperand(task, operand);
        }
        g.setAttr(task, "name", std::string("display"));
        g.setAttr(task, "procKind", std::string("always_ff"));
        g.setAttr(task, "hasTiming", false);
        g.setAttr(task, "eventEdge", std::vector<std::string>{"posedge"});
    }

    void runPass(Design &design, SessionStore &session, std::unique_ptr<Pass> pass, const std::string &label)
    {
        PassManager manager;
        manager.options().session = &session;
        manager.addPass(std::move(pass));
        PassDiagnostics diagnostics;
        const PassManagerResult result = manager.run(design, diagnostics);
        for (const auto &d : diagnostics.messages())
        {
            std::cerr << "[accumulate-bank-tests] " << label << ": " << d.message << '\n';
        }
        require(result.success && !diagnostics.hasError(), label + " failed");
    }

    // Emits one variant and returns what its model prints for the stimulus.
    // `production` turns on the scheduler and emitter options of the
    // XiangShan flow: event regions and the conditional-mux and state-view
    // lowerings.
    std::string emitAndRun(const std::filesystem::path &dir, bool bank, std::size_t supernodeOps, bool optimize,
                           bool production)
    {
        Design design;
        buildDesign(design);
        SessionStore session;
        if (bank)
        {
            AccumulateSinkOptions options;
            options.mode = AccumulateSinkOptions::Mode::Bank;
            runPass(design, session, std::make_unique<AccumulateSinkPass>(options), "accumulate-sink");
        }
        ActivityScheduleOptions schedule;
        schedule.path = "top";
        schedule.maxOpInComputeSupernode = supernodeOps;
        schedule.maxOpInComputeNode = supernodeOps;
        if (production)
        {
            schedule.splitOversizeComputeNodes = false;
            schedule.eventRegions = true;
            schedule.eventRegionsShared = true;
            schedule.eventRegionsSharedConnected = true;
        }
        runPass(design, session, std::make_unique<ActivitySchedulePass>(schedule), "activity-schedule");

        std::filesystem::remove_all(dir);
        std::filesystem::create_directories(dir);
        EmitOptions options;
        options.outputDir = dir.string();
        options.session = &session;
        options.sessionPathPrefix = "top";
        options.attributes["sched_batch_max_ops"] = "8";
        options.attributes["sched_batch_max_estimated_lines"] = "96";
        options.attributes["emit_parallelism"] = "2";
        if (production)
        {
            for (const char *name : {"conditional_mux_cones", "shared_equality_families", "conditional_mux_input_cache",
                                     "covered_state_view_notifications", "covered_state_view_inline",
                                     "covered_state_view_composition", "covered_state_view_composition_inline"})
            {
                options.attributes[name] = "true";
            }
        }
        EmitDiagnostics diagnostics;
        const EmitResult result = EmitGrhSimCpp(&diagnostics).emit(design, options);
        for (const auto &d : diagnostics.messages())
        {
            std::cerr << "[accumulate-bank-tests] emit: " << d.message << '\n';
        }
        require(result.success && !diagnostics.hasError(), "emit failed");

        const std::string schedule_text = readSchedule(dir);
        if (bank)
        {
            // c0 through c5, sum, samples and c8 share one section.
            require(schedule_text.find("// Accumulate bank: 9 registers add their increment slots in one pass.") !=
                        std::string::npos,
                    "bank update is missing or has the wrong size");
            require(countOf(schedule_text, "// Accumulate bank:") == 1, "bank update must be emitted once");
            require(readFile(dir / "grhsim_top.hpp").find("state_reg_to_mem_grhsim_accumulate_bank_") != std::string::npos,
                    "bank storage is missing");
            for (const char *symbol : {"reg=c6", "reg=c7"})
            {
                require(schedule_text.find(std::string("[kRegisterWritePort] ") + symbol) != std::string::npos,
                        std::string("ordinary register lost its write: ") + symbol);
            }
        }
        else
        {
            require(schedule_text.find("Accumulate bank") == std::string::npos, "control must not have a bank");
        }

        std::ofstream harness(dir / "harness.cpp");
        harness << "#include \"grhsim_top.hpp\"\n#include <cstdint>\n#include <iostream>\n"
                   "int main(){GrhSIM_top sim; sim.init(); std::uint32_t rng = 20261119u;\n"
                   "auto next = [&]{ rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng; };\n"
                   "for (unsigned cycle = 0; cycle < 3000; ++cycle) {\n"
                   "  const std::uint32_t r = next();\n"
                   "  sim.clk = false; sim.eval();\n"
                   "  sim.rst = cycle < 3 || (r & 0x3ffu) == 7u;\n"
                   "  sim.clean = ((r >> 10) & 0x7fu) == 5u;\n"
                   "  sim.dump = ((r >> 17) & 0x3u) == 1u || cycle + 4 > 3000;\n"
                   "  sim.e0 = (cycle / 64) % 3 == 1 ? 0 : (r >> 19) & 0x7u;\n"
                   "  sim.e1 = (r >> 22) & 0x1u;\n"
                   "  sim.e2 = (cycle / 100) % 2 == 1 ? 0 : (r >> 23) & 0x1fu;\n"
                   "  sim.eval(); sim.clk = true; sim.eval();\n"
                   "  std::cout << \"low=\" << unsigned(sim.c6_low) << '\\n';\n"
                   "}\nreturn 0;}\n";
        harness.close();
        const std::string flags = optimize ? "-std=c++20 -O3 -march=native" : "-std=c++20 -O0";
        const std::string build = "make -C " + dir.string() + " CXX=clang++ CXXFLAGS='" + flags + "' > " +
                                  (dir / "build.log").string() + " 2>&1";
        require(std::system(build.c_str()) == 0, "model failed to compile: " + dir.string());
        const std::string link = "clang++ " + flags + " -I" + dir.string() + " " + (dir / "harness.cpp").string() + " " +
                                 (dir / "libgrhsim_top.a").string() + " -o " + (dir / "harness").string();
        require(std::system(link.c_str()) == 0, "harness failed to compile: " + dir.string());
        const std::string run = (dir / "harness").string() + " > " + (dir / "out.txt").string() + " 2>&1";
        require(std::system(run.c_str()) == 0, "harness failed: " + dir.string());
        return readFile(dir / "out.txt");
    }

} // namespace

int main()
{
    try
    {
        const std::filesystem::path root =
            std::filesystem::path(WOLF_SV_EMIT_ARTIFACT_DIR) / "grhsim_cpp_accumulate_bank";
        struct Config
        {
            std::size_t supernodeOps;
            bool optimize;
            bool production;
        };
        std::string first;
        for (const Config &config : {Config{2, false, false}, Config{64, true, false}, Config{2, true, true},
                                     Config{108, true, true}})
        {
            const std::string tag = std::to_string(config.supernodeOps) + (config.optimize ? "-O3" : "-O0") +
                                    (config.production ? "-production" : "");
            const std::string control = emitAndRun(root / ("control-" + tag), false, config.supernodeOps,
                                                   config.optimize, config.production);
            const std::string bank =
                emitAndRun(root / ("bank-" + tag), true, config.supernodeOps, config.optimize, config.production);
            require(countOf(control, "c0=") > 500 && countOf(control, "low=") == 3000,
                    "control output is incomplete: " + tag);
            require(control == bank, "bank model prints differ from the control model: " + tag);
            // The printed text does not depend on scheduling or optimization.
            require(first.empty() || first == control, "control output changed with the configuration: " + tag);
            first = control;
        }
    }
    catch (const std::exception &error)
    {
        std::cerr << "[accumulate-bank-tests] " << error.what() << '\n';
        return 1;
    }
    return 0;
}
