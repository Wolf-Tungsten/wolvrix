#include "core/grh.hpp"
#include "core/transform.hpp"
#include "emit/grhsim_cpp.hpp"
#include "transform/activity_schedule.hpp"

#include <algorithm>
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

    // Occurrences in statements that compute a value. Guards of tasks and
    // writes are `if` statements and keep their short circuit.
    std::size_t countInValueStatements(const std::string &text, const std::string &needle)
    {
        std::size_t count = 0;
        for (std::size_t begin = 0; begin < text.size();)
        {
            const std::size_t end = std::min(text.find('\n', begin), text.size());
            const std::string line = text.substr(begin, end - begin);
            if (!line.substr(std::min(line.find_first_not_of(' '), line.size())).starts_with("if ("))
            {
                count += countOf(line, needle);
            }
            begin = end + 1;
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

    // Logical AND/OR over one-bit and multi-bit operands, nested in each
    // other and in other operators, feeding registers, outputs and a print.
    void buildDesign(Design &design)
    {
        Graph &g = design.createGraph("top");
        design.markAsTop("top");
        Builder b{g, {}};
        b.clk = b.input("clk", 1);
        const ValueId rst = b.input("rst", 1);
        const ValueId a = b.input("a", 1);
        const ValueId f = b.input("f", 1);
        const ValueId c = b.input("c", 8);
        const ValueId d = b.input("d", 16);
        const ValueId e = b.input("e", 64);

        const ValueId one = b.constant("one", 1, "1'b1");
        const ValueId mask8 = b.constant("mask8", 8, "8'hff");
        const ValueId zero8 = b.constant("zero8", 8, "8'h0");
        const ValueId three = b.constant("three", 8, "8'h3");

        // A register read as an operand: its value is a storage reference.
        const ValueId hist = b.reg("hist", 8);

        const ValueId andBits = b.op(OperationKind::kLogicAnd, "and_bits", 1, {a, f});
        const ValueId orBits = b.op(OperationKind::kLogicOr, "or_bits", 1, {a, f});
        const ValueId andWide = b.op(OperationKind::kLogicAnd, "and_wide", 1, {c, d});
        const ValueId orWide = b.op(OperationKind::kLogicOr, "or_wide", 1, {c, e});
        const ValueId andState = b.op(OperationKind::kLogicAnd, "and_state", 1, {hist, d});
        const ValueId notOrWide = b.op(OperationKind::kLogicNot, "not_or_wide", 1, {orWide});
        const ValueId nestedAnd = b.op(OperationKind::kLogicAnd, "nested_and", 1, {andBits, notOrWide});
        const ValueId sum = b.op(OperationKind::kAdd, "sum", 8, {c, three});
        const ValueId nestedOr = b.op(OperationKind::kLogicOr, "nested_or", 1,
                                      {b.op(OperationKind::kLogicAnd, "inner_and", 1, {sum, andWide}), andState});
        const ValueId chain = b.op(OperationKind::kLogicAnd, "chain", 1,
                                   {b.op(OperationKind::kLogicOr, "chain_or", 1, {nestedAnd, nestedOr}),
                                    b.op(OperationKind::kXor, "mix", 1, {a, orBits})});

        // The history register shifts in the results, so later cycles depend on them.
        const ValueId histLow = b.value("hist_low", 4);
        const OperationId slice = g.createOperation(OperationKind::kSliceStatic, g.internSymbol("hist_low_op"));
        g.addOperand(slice, hist);
        g.addResult(slice, histLow);
        g.setAttr(slice, "sliceStart", static_cast<int64_t>(0));
        g.setAttr(slice, "sliceEnd", static_cast<int64_t>(3));
        const ValueId shifted = b.op(OperationKind::kConcat, "shifted", 8, {histLow, andWide, nestedOr, chain, orBits});
        b.write("hist", one, b.op(OperationKind::kMux, "hist_data", 8, {rst, zero8, shifted}), mask8);

        g.bindOutputPort("o_chain", chain);
        g.bindOutputPort("o_and_state", andState);
        g.bindOutputPort("o_hist", hist);

        const ValueId format = g.createValue(g.internSymbol("fmt"), 0, false, ValueType::String);
        const OperationId formatOp = g.createOperation(OperationKind::kConstant, g.internSymbol("fmt_op"));
        g.addResult(formatOp, format);
        g.setAttr(formatOp, "constValue",
                  std::string("\"ab=%0d ob=%0d aw=%0d ow=%0d as=%0d na=%0d no=%0d ch=%0d hist=%0d\""));
        const OperationId task = g.createOperation(OperationKind::kSystemTask, g.internSymbol("print_task"));
        for (ValueId operand : {one, format, andBits, orBits, andWide, orWide, andState, nestedAnd, nestedOr, chain, hist,
                                b.clk})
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
            std::cerr << "[eager-logic-tests] " << label << ": " << d.message << '\n';
        }
        require(result.success && !diagnostics.hasError(), label + " failed");
    }

    struct Emitted
    {
        std::string output;
        std::string schedule;
    };

    // Emits one variant and returns its generated schedule text and what the
    // model prints for a fixed random stimulus.
    Emitted emitAndRun(const std::filesystem::path &dir, const std::string &operandChars, std::size_t supernodeOps,
                       bool optimize)
    {
        Design design;
        buildDesign(design);
        SessionStore session;
        ActivityScheduleOptions schedule;
        schedule.path = "top";
        schedule.maxOpInComputeSupernode = supernodeOps;
        schedule.maxOpInComputeNode = supernodeOps;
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
        if (!operandChars.empty())
        {
            options.attributes["logic_eager_operand_chars"] = operandChars;
        }
        EmitDiagnostics diagnostics;
        const EmitResult result = EmitGrhSimCpp(&diagnostics).emit(design, options);
        for (const auto &d : diagnostics.messages())
        {
            std::cerr << "[eager-logic-tests] emit: " << d.message << '\n';
        }
        require(result.success && !diagnostics.hasError(), "emit failed");

        std::ofstream harness(dir / "harness.cpp");
        harness << "#include \"grhsim_top.hpp\"\n#include <cstdint>\n#include <iostream>\n"
                   "int main(){GrhSIM_top sim; sim.init(); std::uint32_t rng = 20261120u;\n"
                   "auto next = [&]{ rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng; };\n"
                   "for (unsigned cycle = 0; cycle < 4000; ++cycle) {\n"
                   "  const std::uint32_t r = next(); const std::uint32_t s = next();\n"
                   "  sim.clk = false; sim.eval();\n"
                   "  sim.rst = cycle < 2 || (r & 0x1ffu) == 3u;\n"
                   "  sim.a = (r >> 9) & 1u; sim.f = (r >> 10) & 1u;\n"
                   // Zero operands must be common for the short-circuit paths to matter.
                   "  sim.c = ((r >> 11) & 3u) == 0u ? 0u : (r >> 13) & 0xffu;\n"
                   "  sim.d = ((r >> 21) & 3u) == 0u ? 0u : s & 0xffffu;\n"
                   "  sim.e = ((s >> 16) & 1u) ? 0u : (static_cast<std::uint64_t>(s) << 31);\n"
                   "  sim.eval(); sim.clk = true; sim.eval();\n"
                   "  std::cout << \"o=\" << unsigned(sim.o_chain) << unsigned(sim.o_and_state) << ' ' << unsigned(sim.o_hist) << '\\n';\n"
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
        return {readFile(dir / "out.txt"), readSchedule(dir)};
    }

} // namespace

int main()
{
    try
    {
        const std::filesystem::path root = std::filesystem::path(WOLF_SV_EMIT_ARTIFACT_DIR) / "grhsim_cpp_eager_logic";
        struct Config
        {
            std::size_t supernodeOps;
            bool optimize;
        };
        std::string first;
        for (const Config &config : {Config{1, false}, Config{64, true}, Config{4, true}})
        {
            const std::string tag = std::to_string(config.supernodeOps) + (config.optimize ? "-O3" : "-O0");
            const Emitted control = emitAndRun(root / ("control-" + tag), "", config.supernodeOps, config.optimize);
            const Emitted off = emitAndRun(root / ("off-" + tag), "0", config.supernodeOps, config.optimize);
            const Emitted eager = emitAndRun(root / ("eager-" + tag), "4096", config.supernodeOps, config.optimize);
            const Emitted narrow = emitAndRun(root / ("narrow-" + tag), "30", config.supernodeOps, config.optimize);

            // Every cycle prints one task line and one line of outputs.
            require(countOf(control.output, "\nab=") + 1 == 4000 && countOf(control.output, "\no=") == 4000,
                    "control output is incomplete: " + tag);
            require(control.schedule == off.schedule, "an explicit zero must leave the sources unchanged: " + tag);
            require(countInValueStatements(control.schedule, ") && (") +
                            countInValueStatements(control.schedule, ") || (") >= 8,
                    "control lost its short-circuit operators: " + tag);
            require(countOf(control.schedule, "!(!(") == 0, "control must not use the eager form: " + tag);
            // Every logical AND/OR of the design fits a 4096-character operand limit.
            require(countInValueStatements(eager.schedule, ") && (") == 0 &&
                        countInValueStatements(eager.schedule, ") || (") == 0,
                    "eager variant kept a short-circuit operator: " + tag);
            require(countOf(eager.schedule, "!(!(") >= 8, "eager variant is missing the eager form: " + tag);
            // The eager form is as long as the parenthesized short-circuit form. Only
            // an operator that is a whole statement differs, by its two outer parentheses.
            require(eager.schedule.size() >= control.schedule.size() &&
                        eager.schedule.size() <= control.schedule.size() + 2u * countOf(eager.schedule, "!(!("),
                    "the eager form must keep the length of nested expressions: " + tag);
            // A small limit converts only the operators with short operands.
            require(countOf(narrow.schedule, "!(!(") > 0 &&
                        countOf(narrow.schedule, "!(!(") < countOf(eager.schedule, "!(!("),
                    "the operand limit did not select a subset: " + tag);
            require(control.output == eager.output, "eager model prints differ from the control model: " + tag);
            require(control.output == narrow.output, "partly eager model prints differ from the control model: " + tag);
            require(first.empty() || first == control.output, "control output changed with the configuration: " + tag);
            first = control.output;
        }
    }
    catch (const std::exception &error)
    {
        std::cerr << "[eager-logic-tests] " << error.what() << '\n';
        return 1;
    }
    return 0;
}
