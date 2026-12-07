#include "core/attributes.hpp"
#include "core/load.hpp"
#include "core/store.hpp"
#include "dialect/grh/builders.hpp"
#include "transform/grhsim-simplify/simplify.hpp"
#include "transform/grhsim-partition/local.hpp"
#include "transform/grhsim-partition/shape.hpp"
#include "transform/grhsim-emit/emit.hpp"
#include "transform/grhsim-guide/static-activity.hpp"

#include "grhsim_partition_interpreter.hpp"

#include <array>
#include <bit>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <set>
#include <stdexcept>

namespace {
using namespace wolvrix::lib::core;
using grhsim_test::ScheduleInterpreter;
namespace grh = wolvrix::lib::dialect::grh;
namespace sim = wolvrix::lib::dialect::grhsim;
namespace partition = wolvrix::lib::transform::partition;
namespace emit = wolvrix::lib::transform::emit;
namespace guide = wolvrix::lib::transform::guide;

using Inputs = std::map<std::string, uint64_t>;

void require(bool condition, std::string_view message) {
    if (!condition) throw std::runtime_error(std::string(message));
}

std::string identifier(std::string_view text) {
    std::string result;
    for (const unsigned char ch : text)
        result += std::isalnum(ch) || ch == '_' ? static_cast<char>(ch) : '_';
    if (result.empty() || std::isdigit(static_cast<unsigned char>(result.front()))) result.insert(0, "n_");
    return result;
}

std::string bitsHex(std::string_view literal) {
    auto bits = slang::SVInt::fromString(literal);
    bits.setSigned(false);
    bits.flattenUnknowns();
    auto hex = bits.toString(slang::LiteralBase::Hex, false, bits.getBitWidth());
    hex.erase(std::remove(hex.begin(), hex.end(), '_'), hex.end());
    const auto first = hex.find_first_not_of('0');
    return first == std::string::npos ? "0" : hex.substr(first);
}

std::vector<std::string> stateNames(const Graph& graph) {
    std::vector<std::string> names;
    for (const auto op : graph.operations()) {
        const auto kind = graph.opKind(op);
        if (kind == grh::op::registerDecl || kind == grh::op::latch)
            names.emplace_back(graph.getOperation(op).symbolText());
    }
    return names;
}

std::string arrayCell(std::string member, std::span<const int64_t> shape, std::size_t flat) {
    std::vector<std::size_t> indices;
    for (const auto extent : std::views::reverse(shape)) {
        indices.push_back(flat % extent);
        flat /= extent;
    }
    for (const auto index : std::views::reverse(indices))
        member += "[" + std::to_string(index) + "]";
    return member;
}

void writeHarness(const Graph& graph, const std::filesystem::path& directory, bool observeRounds,
                  bool observeCompute, bool observeWrites, bool expectCountersDisabled, bool reinitialize) {
    const auto model = identifier(graph.symbol());
    std::ofstream out(directory / "driver.cpp");
    out << "#include \"grhsim_" << model << ".hpp\"\n"
        << "#include <cstdint>\n#include <cstdio>\n#include <exception>\n#include <fstream>\n"
        << "#include <iostream>\n#include <stdexcept>\n#include <type_traits>\n"
        << "template<class T> void printBits(T bits, unsigned width) {\n"
        << "    bool seen = false;\n"
        << "    for (unsigned shift = ((width - 1) / 4) * 4;; shift -= 4) {\n"
        << "        const auto digit = static_cast<unsigned>(bits >> shift) & 15u;\n"
        << "        if (digit || seen || shift == 0) { std::putchar(\"0123456789abcdef\"[digit]); seen = true; }\n"
        << "        if (!shift) break;\n    }\n    std::putchar('\\n');\n}\n";
    for (const auto op : graph.operations()) {
        if (graph.opKind(op) != grh::op::dpicImport) continue;
        const auto name = identifier(graph.getOperation(op).symbolText());
        const bool returned = readAttribute<bool>(graph, op, "hasReturn").value_or(false);
        const auto widths = readAttribute<std::vector<int64_t>>(graph, op, "argsWidth").value();
        require(widths == std::vector<int64_t>{8}, "Unexpected differential DPI signature");
        out << "extern \"C\" " << (returned ? "std::uint8_t " : "void ") << name << "(std::uint8_t arg) {\n"
            << "    std::printf(\"DPI " << name << " %u\\n\", static_cast<unsigned>(arg));\n";
        if (returned) out << "    return static_cast<std::uint8_t>(17u * 131u + arg);\n";
        out << "}\n";
    }
    out << "int main() {\n    GrhSIM_" << model << " sim;\n    sim.init();\n"
        << "    std::ifstream input(\"inputs.txt\");\n"
        << "    for (std::size_t step = 0; input >> step;) {\n"
        << "        std::printf(\"@eval %zu\\n\", step);\n";
    if (reinitialize) out << "        if (step == 16) sim.init();\n";
    const auto writeInput = [&](std::string name, ValueId value) {
        const auto type = graph.valueLogicalType(value);
        const auto leaf = type.leafWidth();
        const auto count = type.width / leaf;
        out << "        { std::uint64_t sample{}; input >> sample;\n";
        for (int i = 0; i < count; ++i) {
            const auto cell = arrayCell("sim." + identifier(name), type.shape, i);
            out << "            " << cell << " = static_cast<std::remove_reference_t<decltype(" << cell << ")>>(";
            if (i * leaf >= 64) out << "0";
            else {
                out << "(sample >> " << i * leaf << ")";
                if (leaf < 64) out << " & ((std::uint64_t{1} << " << leaf << ") - 1)";
            }
            out << ");\n";
        }
        out << "        }\n";
    };
    for (const auto& port : graph.inputPorts()) writeInput(port.name, port.value);
    for (const auto& port : graph.inoutPorts()) writeInput(port.name + "_in", port.in);
    out << "        if (!input) return 2;\n";
    if (observeRounds || observeCompute || observeWrites)
        out << "        const auto before = sim.perf_counters();\n";
    out << "        try { sim.eval(); } catch (const std::exception& error) {\n"
        << "            std::printf(\"@error %s\\n\", error.what()); return 0;\n        }\n";
    if (expectCountersDisabled)
        out << "        const auto perf = sim.perf_counters();\n"
            << "        if (perf.evalCount || perf.round1Count || perf.round2Count || perf.totalRoundCount ||\n"
            << "            perf.computeBatchExecCount || perf.commitBatchExecCount || perf.touchedScalarStateCount ||\n"
            << "            perf.touchedWriteCount || perf.commitEnableWordSkips || perf.commitShadowExecCount) {\n"
            << "            std::fputs(\"Default build changed a performance counter\\n\", stderr);\n"
            << "            return 3;\n        }\n";
    if (observeRounds)
        out << "        std::printf(\"@rounds %llu\\n\", static_cast<unsigned long long>(sim.perf_counters().totalRoundCount - before.totalRoundCount));\n";
    if (observeCompute)
        out << "        std::printf(\"@compute %llu\\n\", static_cast<unsigned long long>(sim.perf_counters().computeBatchExecCount - before.computeBatchExecCount));\n";
    if (observeWrites)
        out << "        const auto after = sim.perf_counters();\n"
            << "        std::printf(\"@writes %llu %llu\\n\", static_cast<unsigned long long>(after.touchedScalarStateCount - before.touchedScalarStateCount),\n"
            << "                    static_cast<unsigned long long>(after.touchedWriteCount - before.touchedWriteCount));\n";
    auto writeOutput = [&](std::string member, std::string observed, ValueId value) {
        const auto type = graph.valueLogicalType(value);
        require(type.kind == ValueType::Logic, "Unsupported output in reference harness");
        const auto cast = type.width > 64 ? "unsigned _BitInt(" + std::to_string(type.width) + ")" : "std::uint64_t";
        const auto mask = type.width >= 64 ? "" : " & ((std::uint64_t{1} << " + std::to_string(type.width) + ") - 1)";
        out << "        std::fputs(" << std::quoted("@output " + observed + "=") << ", stdout);\n";
        if (type.shape.empty()) {
            out << "        printBits(static_cast<" << cast << ">(sim." << identifier(member) << ")" << mask
                << ", " << type.width << ");\n";
            return;
        }
        const auto leaf = type.leafWidth();
        out << "        { " << cast << " packed = 0;\n";
        for (int i = 0; i < type.width / leaf; ++i) {
            const auto cell = arrayCell("sim." + identifier(member), type.shape, i);
            out << "            packed |= (static_cast<" << cast << ">(" << cell << ")";
            if (leaf < type.width)
                out << " & ((static_cast<" << cast << ">(1) << " << leaf << ") - 1)";
            out << ") << " << i * leaf << ";\n";
        }
        out << "            printBits(packed, " << type.width << ");\n        }\n";
    };
    for (const auto& port : graph.outputPorts()) writeOutput(port.name, port.name, port.value);
    for (const auto& port : graph.inoutPorts()) {
        writeOutput(port.name + "_out", port.name + ".out", port.out);
        writeOutput(port.name + "_oe", port.name + ".oe", port.oe);
    }
    out << "        std::puts(\"@state\");\n        sim.dumpState(stdout);\n        std::puts(\"@end\");\n    }\n}\n";
    require(static_cast<bool>(out), "Could not write generated reference harness");
}

void store(const Design& design, const std::filesystem::path& path) {
    StoreOptions options;
    options.outputDir = path.parent_path().string();
    options.outputFilename = path.filename().string();
    require(StoreJson().store(design, options).success, "Could not store directed fixture");
}

LogicalType logic(int width = 1, std::vector<int64_t> shape = {}) {
    return {ValueType::Logic, width, false, LogicDomain::TwoState, std::move(shape)};
}

ValueId input(Graph& graph, std::string_view name, const LogicalType& type) {
    const auto id = graph.createValue(graph.internSymbol(name), type);
    graph.bindInputPort(name, id);
    return id;
}

ValueId input(Graph& graph, std::string_view name, int width = 1) {
    return input(graph, name, logic(width));
}

OperationId operation(Graph& graph, OperationKind kind, std::string_view name,
                      std::initializer_list<ValueId> args = {}, std::initializer_list<ValueId> results = {}) {
    const auto op = graph.createOperation(kind, graph.internSymbol(name));
    for (const auto value : args) graph.addOperand(op, value);
    for (const auto value : results) graph.addResult(op, value);
    return op;
}

ValueId constant(Graph& graph, std::string_view name, int width, std::string value) {
    const auto result = graph.createValue(graph.internSymbol(std::string(name) + "_bits"), logic(width));
    graph.setAttr(operation(graph, grh::op::constant, name, {}, {result}), "constValue", std::move(value));
    return result;
}

OperationId state(Graph& graph, std::string_view name, const LogicalType& type, std::string initial, bool latch = false) {
    const auto op = operation(graph, latch ? grh::op::latch : grh::op::registerDecl, name);
    grh::setStateLogicalType(graph, op, type);
    grh::setStateInitSpec(graph, op, {{grh::InitKind::Constant, std::move(initial)}});
    return op;
}

ValueId read(Graph& graph, std::string_view name, const LogicalType& type,
             bool latch = false, std::initializer_list<ValueId> indices = {}) {
    const auto result = graph.createValue(graph.internSymbol(std::string(name) + "_value"), type);
    const auto kind = latch ? grh::op::latchReadPort : indices.size() ? grh::op::registerReadArrayPort : grh::op::registerReadPort;
    const auto op = operation(graph, kind, std::string(name) + "_read", indices, {result});
    graph.setAttr(op, latch ? "latchSymbol" : "regSymbol", std::string(name));
    return result;
}

OperationId write(Graph& graph, std::string_view name, std::string_view target, int64_t priority,
                  std::initializer_list<ValueId> args, OperationKind kind = grh::op::registerWritePort) {
    const auto op = operation(graph, kind, name, args);
    const bool latch = kind == grh::op::latchWritePort;
    graph.setAttr(op, latch ? "latchSymbol" : "regSymbol", std::string(target));
    graph.setAttr(op, "writerOrder", priority);
    if (!latch) graph.setAttr(op, "eventEdge", std::vector<std::string>{"posedge"});
    return op;
}

void addCalls(Graph& graph, ValueId clk, ValueId enable, ValueId data, ValueId settled) {
    const auto eventForeign = operation(graph, grh::op::dpicImport, "foreign");
    const auto combForeign = operation(graph, grh::op::dpicImport, "foreign_void");
    for (const auto imported : {eventForeign, combForeign}) {
        graph.setAttr(imported, "argsName", std::vector<std::string>{"data"});
        graph.setAttr(imported, "argsDirection", std::vector<std::string>{"input"});
        graph.setAttr(imported, "argsWidth", std::vector<int64_t>{8});
        graph.setAttr(imported, "argsSigned", std::vector<bool>{false});
        graph.setAttr(imported, "hasReturn", imported == eventForeign);
    }
    graph.setAttr(eventForeign, "returnWidth", int64_t{8});
    const auto held = graph.createValue(graph.internSymbol("held"), logic(8));
    const auto event = operation(graph, grh::op::dpicCall, "event_dpi", {enable, data, clk}, {held});
    graph.setAttr(event, "targetImportSymbol", std::string("foreign"));
    graph.setAttr(event, "eventEdge", std::vector<std::string>{"posedge"});
    graph.bindOutputPort("held", held);
    const auto comb = operation(graph, grh::op::dpicCall, "comb_dpi", {enable, data});
    graph.setAttr(comb, "targetImportSymbol", std::string("foreign_void"));
    const auto task = [&](std::string_view label, std::string kind, ValueId argument, bool eventDriven) {
        const auto format = graph.createValue(graph.internSymbol(std::string(label) + "_text"), {ValueType::String});
        graph.setAttr(operation(graph, grh::op::constant, std::string(label) + "_fmt", {}, {format}),
                      "constValue", std::string(label) + " %0d");
        const auto op = eventDriven
            ? operation(graph, grh::op::systemTask, label, {enable, format, argument, clk})
            : operation(graph, grh::op::systemTask, label, {enable, format, argument});
        graph.setAttr(op, "name", std::move(kind));
        if (eventDriven) graph.setAttr(op, "eventEdge", std::vector<std::string>{"posedge"});
    };
    task("event_display", "display", data, true);
    task("comb_display", "display", data, false);
    task("late_display", "strobe", settled, true);
}

void writeLargeTaskFixture(const std::filesystem::path& path) {
    Design design;
    auto& graph = design.createGraph("top");
    design.markAsTop("top");
    const auto clk = input(graph, "clk");
    const auto enable = input(graph, "en");
    const auto data = input(graph, "data", 8);
    const auto wide = input(graph, "wide", 64);
    const auto half = input(graph, "half", 13);
    const auto word = input(graph, "word", 31);
    auto signedType = logic(15);
    signedType.isSigned = true;
    const auto signedData = graph.createValue(graph.internSymbol("signed_data"), signedType);
    graph.bindInputPort("signed_data", signedData);
    const auto full = graph.createValue(graph.internSymbol("full_bits"), logic(77));
    operation(graph, grh::op::concat, "full_concat", {wide, half}, {full});
    const auto foreign = operation(graph, grh::op::dpicImport, "large_foreign");
    graph.setAttr(foreign, "argsName", std::vector<std::string>{"data"});
    graph.setAttr(foreign, "argsDirection", std::vector<std::string>{"input"});
    graph.setAttr(foreign, "argsWidth", std::vector<int64_t>{8});
    graph.setAttr(foreign, "argsSigned", std::vector<bool>{false});
    graph.setAttr(foreign, "hasReturn", true);
    graph.setAttr(foreign, "returnWidth", int64_t{8});
    const auto held = graph.createValue(graph.internSymbol("large_held"), logic(8));
    const auto call = operation(graph, grh::op::dpicCall, "large_dpi", {enable, data, clk}, {held});
    graph.setAttr(call, "targetImportSymbol", std::string("large_foreign"));
    graph.setAttr(call, "eventEdge", std::vector<std::string>{"posedge"});
    std::vector<ValueId> values{data, wide, half, word, signedData, full, held};
    for (int i = 1; i <= 64; ++i) {
        const auto suffix = std::to_string(i);
        const auto mask = constant(graph, "mask_" + suffix, 8, "8'd" + suffix);
        const auto next = graph.createTemporaryValue(logic(8));
        operation(graph, grh::op::bitXor, "xor_" + suffix, {data, mask}, {next});
        values.push_back(next);
    }
    std::vector<ValueId> taskArgs;
    std::string format = "large write";
    for (int i = 0; i < 2000; ++i) {
        format += i % 2 ? " %0x" : " %0d";
        taskArgs.push_back(values[static_cast<std::size_t>(i) % values.size()]);
    }
    format += "\n";
    const auto fmt = graph.createValue(graph.internSymbol("large_format"), {ValueType::String});
    graph.setAttr(operation(graph, grh::op::constant, "large_format_const", {}, {fmt}), "constValue", format);
    const auto task = [&](std::string_view name, std::string_view kind, bool literal) {
        const auto op = operation(graph, grh::op::systemTask, name, {enable});
        graph.setAttr(op, "name", std::string(kind));
        graph.setAttr(op, "eventEdge", std::vector<std::string>{"posedge"});
        if (literal) {
            graph.setAttr(op, sim::kLiteralFormat, format);
            graph.setAttr(op, "firrtl.effectKind", std::string("printf"));
        } else graph.addOperand(op, fmt);
        for (const auto arg : taskArgs) graph.addOperand(op, arg);
        graph.addOperand(op, clk);
    };
    task("large_write", "write", false);
    task("large_literal_write", "write", true);
    task("large_strobe", "strobe", false);
    graph.bindOutputPort("echo", full);
    store(design, path);
}

void writeLatchFixture(const std::filesystem::path& path) {
    Design design;
    auto& graph = design.createGraph("top");
    design.markAsTop("top");
    const auto clock = input(graph, "clk");
    const auto enable = input(graph, "en");
    const auto data = input(graph, "data", 8);
    const auto mask = input(graph, "mask", 8);
    const auto force = input(graph, "force");
    const auto one = constant(graph, "one", 1, "1'b1");

    state(graph, "masked_latch", logic(8), "8'ha5", true);
    state(graph, "feedback_latch", logic(), "1'b0", true);
    state(graph, "sampled", logic(8), "8'h0");
    state(graph, "sampled_feedback", logic(), "1'b0");
    const auto masked = read(graph, "masked_latch", logic(8), true);
    const auto feedback = read(graph, "feedback_latch", logic(), true);
    const auto nextFeedback = graph.createTemporaryValue(logic());
    operation(graph, grh::op::bitOr, "feedback_data", {feedback, force}, {nextFeedback});
    write(graph, "latch_masked", "masked_latch", 0, {enable, data, mask}, grh::op::latchWritePort);
    write(graph, "latch_feedback", "feedback_latch", 0, {enable, nextFeedback, one}, grh::op::latchWritePort);
    write(graph, "sample", "sampled", 0, {one, masked, clock});
    write(graph, "sample_feedback", "sampled_feedback", 0, {one, feedback, clock});
    graph.bindOutputPort("masked", masked);
    graph.bindOutputPort("feedback", feedback);
    graph.bindOutputPort("q", read(graph, "sampled", logic(8)));
    graph.bindOutputPort("q_feedback", read(graph, "sampled_feedback", logic()));
    store(design, path);
}

void writeActivityWordFixture(const std::filesystem::path& path) {
    namespace simplify = wolvrix::lib::transform::simplify;
    Design design;
    auto& graph = design.createGraph("top");
    design.markAsTop("top");
    const auto clk = input(graph, "clk");
    const auto other = input(graph, "other_clk");
    const auto enable = input(graph, "en");
    const auto data = input(graph, "data", 8);
    const auto chainMask = input(graph, "chain_mask", 8);
    const auto one = constant(graph, "one", 8, "8'h01");
    auto value = data;
    // A sparse change to data must propagate through many successive
    // activity slots, including two word boundaries, in one Compute pass.
    for (int i = 0; i < 129; ++i) {
        const auto suffix = std::to_string(i);
        const auto next = graph.createTemporaryValue(logic(8));
        operation(graph, grh::op::bitXor, "chain_" + suffix, {value, chainMask}, {next});
        value = next;
        const auto name = "word_reg_" + suffix;
        state(graph, name, logic(8), "8'h00");
        write(graph, "write_" + suffix, name, 0, {enable, value, i % 2 ? clk : other});
        if (i == 0 || i == 63 || i == 64 || i == 128)
            graph.bindOutputPort("out_" + suffix, read(graph, name, logic(8)));
    }
    state(graph, "counter", logic(8), "8'h00");
    const auto count = read(graph, "counter", logic(8));
    const auto incremented = graph.createTemporaryValue(logic(8));
    operation(graph, grh::op::add, "increment", {count, one}, {incremented});
    write(graph, "counter_write", "counter", 0, {enable, incremented, clk});
    graph.bindOutputPort("count", count);
    addCalls(graph, clk, enable, data, count);

    simplify::importGraph(graph, 1);
    simplify::normalizeGraph(graph, 1);
    guide::annotateActivity(graph, 1);
    partition::Schedule schedule;
    schedule.capacity = 1;
    schedule.cones = partition::classifyCones(graph, 1);
    partition::coarsenGraph(graph, schedule, 1);
    partition::partitionGraph(graph, schedule, 1);
    partition::orderGraph(graph, schedule, 1);
    const auto issues = partition::verifySchedule(graph, schedule, 1);
    require(issues.empty(), issues.empty() ? "" : issues.front());
    require(schedule.compute.size() > 128, "Activity fixture does not span multiple activity words");
    partition::publishSchedule(graph, schedule);
    store(design, path);
}

ValueId compute(Graph& graph, OperationKind kind, std::string_view name,
                const LogicalType& type, std::initializer_list<ValueId> args);

constexpr std::size_t dispatchWordNodes = 64;

void writeWordDispatchFixture(const std::filesystem::path& path) {
    namespace simplify = wolvrix::lib::transform::simplify;
    Design design;
    auto& graph = design.createGraph("top");
    design.markAsTop("top");
    const auto clock = input(graph, "clk");
    const auto enable = input(graph, "en");
    const auto mask = input(graph, "mask", 8);
    const auto data = input(graph, "data", 8);
    state(graph, "q", logic(8), "8'h00");
    state(graph, "mirror", logic(8), "8'h00", true);
    const auto q = read(graph, "q", logic(8));
    graph.bindOutputPort("observed_q", q);
    write(graph, "mirror_write", "mirror", 0, {enable, q, mask}, grh::op::latchWritePort);

    // Each publication feeds a separate compute slot. The state write at
    // the end of the word reactivates the reader at the start of the word.
    auto value = compute(graph, grh::op::bitXor, "mix", logic(8), {q, data});
    for (std::size_t i = 0; i < dispatchWordNodes - 4; ++i)
        value = compute(graph, grh::op::bitNot, "invert_" + std::to_string(i), logic(8), {value});
    write(graph, "q_write", "q", 0, {enable, value, clock});

    simplify::importGraph(graph, 1);
    simplify::normalizeGraph(graph, 1);
    guide::annotateActivity(graph, 1);
    partition::Schedule schedule;
    schedule.capacity = 1;
    schedule.cones = partition::classifyCones(graph, 1);
    partition::coarsenGraph(graph, schedule, 1);
    partition::partitionGraph(graph, schedule, 1);
    partition::orderGraph(graph, schedule, 1);
    const auto issues = partition::verifySchedule(graph, schedule, 1);
    require(issues.empty(), issues.empty() ? "" : issues.front());
    require(schedule.compute.size() == dispatchWordNodes, "Dispatch fixture must fill a single activity word");
    require(schedule.nodes.at(schedule.compute.front()).members == std::vector{graph.valueDef(q)} &&
            schedule.nodes.at(schedule.compute.at(1)).members == std::vector{graph.findOperation("mirror_write")} &&
            schedule.nodes.at(schedule.compute.back()).members == std::vector{graph.findOperation("q_write")},
            "Dispatch fixture lost its early state reader or late writer");
    partition::publishSchedule(graph, schedule);
    store(design, path);
}

void writePublishMasksFixture(const std::filesystem::path& path) {
    namespace simplify = wolvrix::lib::transform::simplify;
    Design design;
    auto& graph = design.createGraph("top");
    design.markAsTop("top");
    const auto clk = input(graph, "clk");
    const auto enable = input(graph, "en");
    const auto a = input(graph, "a", 8);
    const auto b = input(graph, "b", 8);
    const auto c = input(graph, "c", 8);
    const auto dataIn = input(graph, "shared_data_in", 8);
    const auto maskIn = input(graph, "shared_mask_in", 8);
    const auto first = compute(graph, grh::op::bitXor, "publish_first", logic(8), {a, b});
    const auto second = compute(graph, grh::op::bitXor, "publish_second", logic(8), {a, c});
    const auto combined = compute(graph, grh::op::add, "publish_combined", logic(8), {first, second});
    const auto data = compute(graph, grh::op::bitNot, "publish_data", logic(8), {dataIn});
    const auto mask = compute(graph, grh::op::bitNot, "publish_mask", logic(8), {maskIn});

    constexpr std::size_t readerCount = 640;
    for (std::size_t i = 0; i < readerCount; ++i) {
        const auto suffix = std::to_string(i);
        const auto stateName = "publish_state_" + suffix;
        state(graph, stateName, logic(8), "8'h00");
        write(graph, "publish_write_" + suffix, stateName, 0, {enable, combined, clk});
        graph.bindOutputPort("publish_out_" + suffix, read(graph, stateName, logic(8)));
        const auto sharedState = "shared_state_" + suffix;
        state(graph, sharedState, logic(8), "8'h00");
        write(graph, "shared_write_" + suffix, sharedState, 0, {enable, data, mask, clk}, grh::op::registerWriteMaskPort);
        graph.bindOutputPort("shared_out_" + suffix, read(graph, sharedState, logic(8)));
    }

    simplify::importGraph(graph, 1);
    simplify::normalizeGraph(graph, 1);
    guide::annotateActivity(graph, 1);
    partition::Schedule schedule;
    schedule.capacity = 64;
    schedule.cones = partition::classifyCones(graph, 1);
    partition::coarsenGraph(graph, schedule, 1);
    partition::partitionGraph(graph, schedule, 1);

    const auto isolate = [&](std::vector<OperationId> members) {
        for (const auto member : members) {
            const auto node = std::ranges::find_if(schedule.nodes, [&](const auto& candidate) {
                return std::ranges::find(candidate.members, member) != candidate.members.end();
            });
            require(node != schedule.nodes.end(), "Could not isolate the publication producer node");
            node->members.erase(std::ranges::find(node->members, member));
        }
        schedule.nodes.push_back({partition::NodeKind::Combinational, {}, std::move(members)});
    };
    isolate({graph.valueDef(combined)});
    // Both publications reach exactly the same high-fanout reader set.
    isolate({graph.valueDef(data), graph.valueDef(mask)});

    partition::orderGraph(graph, schedule, 1);
    const auto issues = partition::verifySchedule(graph, schedule, 1);
    require(issues.empty(), issues.empty() ? "" : issues.front());
    const auto firstNode = std::ranges::find_if(schedule.nodes, [&](const auto& node) {
        return std::ranges::find(node.members, graph.valueDef(first)) != node.members.end();
    });
    const auto secondNode = std::ranges::find_if(schedule.nodes, [&](const auto& node) {
        return std::ranges::find(node.members, graph.valueDef(second)) != node.members.end();
    });
    require(firstNode != schedule.nodes.end() && firstNode == secondNode,
            "Two values published to one reader are not in the same producer node");
    const auto combinedBoundary = std::ranges::find_if(schedule.boundaries, [&](const auto& boundary) {
        return boundary.value == combined;
    });
    require(combinedBoundary != schedule.boundaries.end() && combinedBoundary->consumers.size() == readerCount,
            "High-fanout value does not have one reader node per state writer");
    std::set<std::size_t> readerWords;
    for (const auto node : combinedBoundary->consumers) {
        const auto position = std::ranges::find(schedule.compute, node);
        require(position != schedule.compute.end(), "Publication reader is absent from Compute order");
        readerWords.insert(static_cast<std::size_t>(position - schedule.compute.begin()) / 64);
    }
    require(readerWords.size() > 8, "High-fanout readers do not span more than eight activity words");

    partition::publishSchedule(graph, schedule);
    store(design, path);
}

void writeArrayBatchFixture(const std::filesystem::path& path) {
    Design design;
    auto& graph = design.createGraph("top");
    design.markAsTop("top");
    const auto clk = input(graph, "clk");
    const auto en0 = input(graph, "en0");
    const auto en1 = input(graph, "en1");
    const auto data0 = input(graph, "data0", 8);
    const auto data1 = input(graph, "data1", 8);
    const auto mask = input(graph, "mask", 8);
    const auto row = input(graph, "row", 3);
    const auto column = input(graph, "column", 4);
    std::array<ValueId, 10> columns;
    for (std::size_t i = 0; i < columns.size(); ++i)
        columns[i] = constant(graph, "col_" + std::to_string(i), 4, "4'd" + std::to_string(i));
    state(graph, "mem", logic(256, {4, 8}), "256'h0");
    // The same address can be written several times in one event. Include
    // masked writes, disabled writes, out-of-range indices, and a suffix
    // alternating write kinds to exercise the bounded irregular fallback.
    for (int i = 0; i < 4225; ++i) {
        const auto en = i / 10 % 2 ? en0 : en1;
        const auto data = i / 20 % 2 ? data0 : data1;
        const auto col = columns[i % columns.size()];
        const auto name = "array_write_" + std::to_string(i);
        if ((i >= 3072 && i < 4096) || (i >= 4096 && i % 2))
            write(graph, name, "mem", i, {en, row, col, data, mask, clk}, grh::op::registerWriteArrayMaskPort);
        else
            write(graph, name, "mem", i, {en, row, col, data, clk}, grh::op::registerWriteArrayPort);
    }
    graph.bindOutputPort("value", read(graph, "mem", logic(8), false, {row, column}));
    store(design, path);
}

ValueId compute(Graph& graph, OperationKind kind, std::string_view name,
                const LogicalType& type, std::initializer_list<ValueId> args) {
    const auto result = graph.createValue(graph.internSymbol(std::string(name) + "_value"), type);
    operation(graph, kind, name, args, {result});
    return result;
}

ValueId slice(Graph& graph, std::string_view name, ValueId bits, int64_t low, int width) {
    const auto value = compute(graph, grh::op::sliceStatic, name, logic(width), {bits});
    graph.setAttr(graph.valueDef(value), "sliceStart", low);
    graph.setAttr(graph.valueDef(value), "sliceEnd", low + width - 1);
    return value;
}

void writeScheduleFixture(Design& design, Graph& graph, const std::filesystem::path& path) {
    namespace simplify = wolvrix::lib::transform::simplify;
    simplify::importGraph(graph, 1);
    simplify::normalizeGraph(graph, 1);
    guide::annotateActivity(graph, 1);
    partition::Schedule schedule;
    schedule.cones = partition::classifyCones(graph, 1);
    partition::coarsenGraph(graph, schedule, 1);
    partition::partitionGraph(graph, schedule, 1);
    partition::orderGraph(graph, schedule, 1);
    const auto issues = partition::verifySchedule(graph, schedule, 1);
    require(issues.empty(), issues.empty() ? "" : issues.front());
    partition::publishSchedule(graph, schedule);
    store(design, path);
}

void writeRoundTraceFixture(const std::filesystem::path& path, bool eventClock) {
    Design design;
    auto& graph = design.createGraph("top");
    design.markAsTop("top");
    const auto clock = input(graph, "clk");
    const auto data = input(graph, "data", 8);
    const auto one = constant(graph, "enable", 1, "1'b1");
    const auto transformed = compute(graph, grh::op::bitNot, "transform", logic(8), {data});
    graph.bindOutputPort("transformed", transformed);
    for (const std::string_view name : {"r0", "r1", "r2"})
        state(graph, name, logic(8), "8'h00");
    const auto r0 = read(graph, "r0", logic(8));
    const auto r1 = read(graph, "r1", logic(8));
    graph.bindOutputPort("r0_out", r0);
    graph.bindOutputPort("r1_out", r1);
    graph.bindOutputPort("out", read(graph, "r2", logic(8)));
    write(graph, "write_r0", "r0", 0, {one, transformed, clock});
    if (eventClock) {
        const auto event = slice(graph, "derived_clock", r0, 0, 1);
        const auto seven = constant(graph, "seven", 8, "8'h07");
        write(graph, "write_r1", "r1", 0, {one, seven, event});
        write(graph, "write_r2", "r2", 0, {one, seven, event});
    } else {
        write(graph, "write_r1", "r1", 0, {one, r0, clock});
        write(graph, "write_r2", "r2", 0, {one, r1, clock});
    }

    namespace simplify = wolvrix::lib::transform::simplify;
    simplify::importGraph(graph, 1);
    simplify::normalizeGraph(graph, 1);
    guide::annotateActivity(graph, 1);
    partition::Schedule schedule;
    schedule.capacity = 1;
    schedule.cones = partition::classifyCones(graph, 1);
    partition::coarsenGraph(graph, schedule, 1);
    partition::partitionGraph(graph, schedule, 1);
    partition::orderGraph(graph, schedule, 1);
    const auto issues = partition::verifySchedule(graph, schedule, 1);
    require(issues.empty(), issues.empty() ? "" : issues.front());
    partition::publishSchedule(graph, schedule);
    store(design, path);
}

void writeRoundTripFixture(const std::filesystem::path& dir) {
    Design design;
    auto& graph = design.createGraph("top");
    design.markAsTop("top");
    const auto a = input(graph, "a", 64);
    const auto b = input(graph, "b", 64);
    const auto c = input(graph, "c", 64);
    const auto d = input(graph, "d", 64);
    const auto select = input(graph, "select");
    const auto source = compute(graph, grh::op::concat, "slice_source", logic(192), {a, b, c});
    graph.bindOutputPort("exact", slice(graph, "slice_exact", source, 64, 64));
    graph.bindOutputPort("inside", slice(graph, "slice_inside", source, 80, 13));
    const auto crossing = compute(graph, grh::op::concat, "crossing_source", logic(192), {c, b, a});
    graph.bindOutputPort("crossing", slice(graph, "slice_crossing", crossing, 55, 18));

    const auto array = compute(graph, grh::op::arrayCreate, "array_source", logic(256, {4}), {a, b, c, d});
    const auto arrayIndex = constant(graph, "array_index", 2, "2'd2");
    graph.bindOutputPort("element", compute(graph, grh::op::sliceArray, "array_element", logic(64), {array, arrayIndex}));

    const auto leftWide = input(graph, "left_wide", 256);
    const auto rightWide = input(graph, "right_wide", 256);
    const auto leftArm = compute(graph, grh::op::concat, "mux_left", logic(256), {a, d, b, c});
    const auto rightArm = compute(graph, grh::op::concat, "mux_right", logic(256), {c, a, d, b});
    const auto selected = compute(graph, grh::op::mux, "wide_mux", logic(256), {select, leftArm, rightArm});
    graph.bindOutputPort("selected", slice(graph, "mux_slice", selected, 64, 64));
    const auto visible = compute(graph, grh::op::mux, "shared_wide_mux", logic(256), {select, rightWide, leftWide});
    graph.bindOutputPort("visible", visible);
    graph.bindOutputPort("visible_slice", slice(graph, "shared_mux_slice", visible, 6, 11));

    const auto lhs = compute(graph, grh::op::concat, "cmp_lhs", logic(256), {a, b, c, d});
    const auto rhs = compute(graph, grh::op::concat, "cmp_rhs", logic(256), {a, c, d, d});
    graph.bindOutputPort("equal", compute(graph, grh::op::eq, "wide_equal", logic(), {lhs, rhs}));
    const auto neLhs = compute(graph, grh::op::concat, "ne_lhs", logic(256), {d, c, a, b});
    const auto neRhs = compute(graph, grh::op::concat, "ne_rhs", logic(256), {d, c, c, d});
    graph.bindOutputPort("different", compute(graph, grh::op::ne, "wide_different", logic(), {neLhs, neRhs}));

    store(design, dir / "round-trip.json");
    writeScheduleFixture(design, graph, dir / "round-trip-baseline.json");
}

void writeArrayReadFixture(const std::filesystem::path& dir) {
    Design design;
    auto& graph = design.createGraph("top");
    design.markAsTop("top");
    const auto clock = input(graph, "clk");
    const auto index = input(graph, "index", 2);
    const auto select = input(graph, "select");
    const auto low = input(graph, "low", 56);
    const auto high = input(graph, "high", 56);
    const auto zero = constant(graph, "zero", 2, "2'd0");
    const auto one = constant(graph, "one", 2, "2'd1");
    const auto two = constant(graph, "two", 2, "2'd2");
    const auto three = constant(graph, "three", 2, "2'd3");
    const auto yes = constant(graph, "yes", 1, "1'b1");
    const auto bounded = compute(graph, grh::op::bitAnd, "bounded", logic(2), {index, two});
    const auto word = compute(graph, grh::op::concat, "word", logic(112), {high, low});

    const auto element = [&](std::string_view name, std::string_view storage, const LogicalType& type,
                             std::initializer_list<ValueId> indices) {
        const auto value = compute(graph, grh::op::registerReadArrayPort, name, type, indices);
        graph.setAttr(graph.valueDef(value), "regSymbol", std::string(storage));
        return value;
    };
    state(graph, "words", logic(448, {4}), "448'h0");
    state(graph, "short_words", logic(336, {3}), "336'h0");
    state(graph, "rows", logic(448, {4, 2}), "448'h0");
    write(graph, "words_write", "words", 0, {yes, index, word, clock}, grh::op::registerWriteArrayPort);
    write(graph, "short_write", "short_words", 1, {yes, index, word, clock}, grh::op::registerWriteArrayPort);
    write(graph, "low_write", "rows", 2, {yes, index, zero, low, clock}, grh::op::registerWriteArrayPort);
    write(graph, "high_write", "rows", 3, {yes, index, one, high, clock}, grh::op::registerWriteArrayPort);

    graph.bindOutputPort("power_two", element("word_at_index", "words", logic(112), {index}));
    graph.bindOutputPort("oob", element("short_at_index", "short_words", logic(112), {index}));
    graph.bindOutputPort("known_bits", element("short_at_bounded", "short_words", logic(112), {bounded}));
    graph.bindOutputPort("constant_oob", element("short_at_three", "short_words", logic(112), {three}));
    const auto a = element("word_at_zero", "words", logic(112), {zero});
    const auto b = element("word_at_one", "words", logic(112), {one});
    graph.bindOutputPort("selected", compute(graph, grh::op::mux, "choose_word", logic(112), {select, b, a}));
    const auto row = element("row_at_index", "rows", logic(112, {2}), {index});
    const auto rowLow = compute(graph, grh::op::sliceArray, "row_low", logic(56), {row, zero});
    const auto rowHigh = compute(graph, grh::op::sliceArray, "row_high", logic(56), {row, one});
    graph.bindOutputPort("row_word", compute(graph, grh::op::concat, "row_word", logic(112), {rowHigh, rowLow}));
    const auto otherRow = element("row_at_bounded", "rows", logic(112, {2}), {bounded});
    const auto otherWord = element("word_at_bounded", "words", logic(112), {bounded});
    const auto rowSegment = slice(graph, "row_segment", otherRow, 62, 17);
    const auto wordSegment = slice(graph, "word_segment", otherWord, 47, 23);
    const auto segments = compute(graph, grh::op::concat, "segments", logic(40), {rowSegment, wordSegment});
    state(graph, "sampled_segments", logic(40), "40'h0");
    write(graph, "record_segments", "sampled_segments", 4, {yes, segments, clock});
    graph.bindOutputPort("recorded", read(graph, "sampled_segments", logic(40)));

    store(design, dir / "array-reads.json");
    writeScheduleFixture(design, graph, dir / "array-reads-baseline.json");
}

constexpr std::array decoderDenseKeys{0, 1, 2, 3, 4, 5, 6, 7};
constexpr std::array decoderSparseKeys{0, 2, 5, 7, 11, 16, 24, 31};

void writeDecoderFixture(const std::filesystem::path& dir) {
    Design design;
    auto& graph = design.createGraph("top");
    design.markAsTop("top");
    const auto clk = input(graph, "clk");
    const auto data = input(graph, "data", 8);
    const auto reset = input(graph, "reset");
    const auto dense = input(graph, "dense", 5);
    const auto sparse = input(graph, "sparse", 5);
    const auto makeFamily = [&](std::string_view prefix, ValueId index, std::span<const int> keys) {
        std::vector<ValueId> results;
        for (const auto key : keys) {
            const auto name = std::string(prefix) + "_" + std::to_string(key);
            const auto literal = constant(graph, name + "_key", 5, "5'd" + std::to_string(key));
            const auto match = compute(graph, grh::op::eq, name, logic(),
                                       key % 2 == 0 ? std::initializer_list<ValueId>{index, literal}
                                                    : std::initializer_list<ValueId>{literal, index});
            graph.bindOutputPort(name, match);
            results.push_back(match);
        }
        return results;
    };
    const auto denseMatches = makeFamily("dense", dense, decoderDenseKeys);
    const auto sparseMatches = makeFamily("sparse", sparse, decoderSparseKeys);
    const auto joined = graph.createValue(graph.internSymbol("decoder_mask_value"), logic(16));
    const auto concat = operation(graph, grh::op::concat, "decoder_mask", {}, {joined});
    for (const auto match : denseMatches) graph.addOperand(concat, match);
    for (const auto match : sparseMatches) graph.addOperand(concat, match);
    const auto one = constant(graph, "one", 1, "1'b1");
    state(graph, "seen_mask", logic(16), "16'h0");
    write(graph, "capture_mask", "seen_mask", 0, {one, joined, clk});
    graph.bindOutputPort("seen", read(graph, "seen_mask", logic(16)));
    state(graph, "selected", logic(8), "8'h31");
    write(graph, "capture", "selected", 0, {sparseMatches[1], data, clk});
    graph.bindOutputPort("captured", read(graph, "selected", logic(8)));

    const auto feedback = graph.createValue(graph.internSymbol("decoder_feedback"), logic());
    const auto held = compute(graph, grh::op::bitOr, "feedback_hold", logic(), {denseMatches[1], feedback});
    const auto keep = compute(graph, grh::op::bitNot, "feedback_keep", logic(), {reset});
    operation(graph, grh::op::bitAnd, "feedback_result", {held, keep}, {feedback});
    graph.bindOutputPort("feedback", feedback);
    store(design, dir / "decoder-families.json");
    writeScheduleFixture(design, graph, dir / "decoder-families-baseline.json");
}

void writePartialFlatArrayReadFixture(const std::filesystem::path& path) {
    Design design;
    auto& graph = design.createGraph("top");
    design.markAsTop("top");
    const auto clk = input(graph, "clk");
    const auto row = input(graph, "row", 3);
    const auto projectionRow = input(graph, "projection_row", 3);
    const auto enable = constant(graph, "enable", 1, "1'b1");
    state(graph, "rows", logic(448, {4, 2}),
          "448'h13579bdf2468ac_abcdef01234567_fedcba98765432_123456789abcde_"
          "8899aabbccddee_11223344556677_81828384858687_10203040506070");
    graph.bindOutputPort("packed_row", read(graph, "rows", logic(112), false, {row}));
    const auto projected = compute(graph, grh::op::registerReadArrayPort, "private_row", logic(112), {projectionRow});
    graph.setAttr(graph.valueDef(projected), "regSymbol", std::string("rows"));
    const auto crossLane = slice(graph, "cross_lane_slice", projected, 48, 24);
    state(graph, "sampled_slice", logic(24), "24'h0");
    write(graph, "capture_slice", "sampled_slice", 0, {enable, crossLane, clk});
    graph.bindOutputPort("cross_lane", read(graph, "sampled_slice", logic(24)));
    store(design, path);
}

void writeSignedIndexReadFixture(const std::filesystem::path& path) {
    Design design;
    auto& graph = design.createGraph("top");
    design.markAsTop("top");
    auto indexType = logic(2);
    indexType.isSigned = true;
    const auto index = input(graph, "index", indexType);
    const auto values = input(graph, "values", logic(32, {4}));
    state(graph, "rows", logic(32, {4}), "32'hd4c3b2a1");
    graph.bindOutputPort("state_value", read(graph, "rows", logic(8), false, {index}));
    graph.bindOutputPort("array_value", compute(graph, grh::op::sliceArray, "array_read", logic(8), {values, index}));
    store(design, path);
}

void writeInnerArrayBoundsFixture(const std::filesystem::path& path) {
    Design design;
    auto& graph = design.createGraph("top");
    design.markAsTop("top");
    const auto row = input(graph, "row");
    const auto column = input(graph, "column", 2);
    const auto values = input(graph, "values", logic(32, {2, 2}));
    graph.bindOutputPort("array_value", compute(graph, grh::op::sliceArray, "array_read", logic(8), {values, row, column}));
    store(design, path);
}

void writeActivityOutputsFixture(const std::filesystem::path& path) {
    Design design;
    auto& graph = design.createGraph("top");
    design.markAsTop("top");
    const auto clk = input(graph, "clk");
    const auto reset = input(graph, "reset");
    const auto data = input(graph, "data", 8);
    const auto override = input(graph, "override_write");
    const auto one = constant(graph, "one", 1, "1'b1");
    const auto zero = constant(graph, "zero", 8, "8'h0");
    const auto mask = constant(graph, "mask", 8, "8'ha5");
    const auto upper = constant(graph, "upper", 56, "56'hcafeface012345");
    state(graph, "q", logic(8), "8'h29");
    const auto q = read(graph, "q", logic(8));
    const auto shared = compute(graph, grh::op::bitXor, "shared_value", logic(8), {data, mask});
    // The clock, reset, clock priority order puts the three writes in NBA.
    write(graph, "capture", "q", 0, {one, shared, clk});
    write(graph, "clear", "q", 1, {one, zero, reset});
    write(graph, "override_capture", "q", 2, {override, data, clk});
    const auto settled = compute(graph, grh::op::bitXor, "settled_value", logic(8), {q, mask});
    const auto wide = compute(graph, grh::op::concat, "wide_value", logic(80), {upper, data, q, shared});
    const auto array = compute(graph, grh::op::arrayCreate, "array_value", logic(160, {2}), {wide, wide});
    graph.bindOutputPort("passthrough", data);
    graph.bindOutputPort("clock_level", clk);
    graph.bindOutputPort("shared", shared);
    graph.bindOutputPort("shared_alias", shared);
    graph.bindOutputPort("register_value", q);
    graph.bindOutputPort("settled", settled);
    graph.bindOutputPort("wide", wide);
    graph.bindOutputPort("array", array);
    store(design, path);
}

void writeGuardedConstructionFixture(const std::filesystem::path& path) {
    Design design;
    auto& graph = design.createGraph("top");
    design.markAsTop("top");
    const auto clk = input(graph, "clk");
    const auto enable = input(graph, "en");
    const auto index = input(graph, "index", 3);
    const auto a = input(graph, "a", 64);
    const auto b = input(graph, "b", 64);
    const auto c = input(graph, "c", 64);
    const auto data = input(graph, "data", 8);
    const auto one = constant(graph, "enabled", 1, "1'b1");
    const auto imported = operation(graph, grh::op::dpicImport, "guard_foreign");
    graph.setAttr(imported, "argsName", std::vector<std::string>{"data"});
    graph.setAttr(imported, "argsDirection", std::vector<std::string>{"input"});
    graph.setAttr(imported, "argsWidth", std::vector<int64_t>{8});
    graph.setAttr(imported, "argsSigned", std::vector<bool>{false});
    graph.setAttr(imported, "hasReturn", true);
    graph.setAttr(imported, "returnWidth", int64_t{8});
    const auto foreign = compute(graph, grh::op::dpicCall, "guard_call", logic(8), {one, data});
    graph.setAttr(graph.valueDef(foreign), "targetImportSymbol", std::string("guard_foreign"));

    const auto sources = compute(graph, grh::op::arrayCreate, "wide_sources", logic(256, {4}), {a, b, c, a});
    const auto packed = compute(graph, grh::op::assign, "packed_sources", logic(256), {sources});
    const auto padded = compute(graph, grh::op::concat, "packed_with_tail", logic(320), {packed, b});
    const auto reshaped = compute(graph, grh::op::assign, "reshaped_sources", logic(320, {2, 5}), {padded});
    graph.bindOutputPort("reshape", reshaped);

    const auto visible = compute(graph, grh::op::concat, "visible_payload", logic(128), {b, c});
    const auto visibleArray = compute(graph, grh::op::assign, "visible_array", logic(128, {2}), {visible});
    graph.bindOutputPort("visible_bits", visible);
    graph.bindOutputPort("visible_array", visibleArray);

    const auto payload = compute(graph, grh::op::concat, "guard_payload", logic(256),
                                 {a, b, c, foreign, foreign, foreign, foreign, foreign, foreign, foreign, foreign});
    const auto arrayType = logic(256, {4});
    state(graph, "mem", arrayType, "256'h0");
    write(graph, "guard_write", "mem", 0, {enable, payload, clk});
    graph.bindOutputPort("value", read(graph, "mem", logic(64), false, {index}));
    store(design, path);
}

void writeStateChangeFixture(const std::filesystem::path& path) {
    Design design;
    auto& graph = design.createGraph("top");
    design.markAsTop("top");
    const auto clock0 = input(graph, "clock0");
    const auto clock1 = input(graph, "clock1");
    const auto enable0 = input(graph, "enable0");
    const auto enable1 = input(graph, "enable1");
    const auto index = input(graph, "index");
    const auto low0 = input(graph, "low0", 8);
    const auto low1 = input(graph, "low1", 8);
    const auto high0 = input(graph, "high0", 2);
    const auto high1 = input(graph, "high1", 2);
    const auto lowMask = input(graph, "low_mask", 8);
    const auto highMask = input(graph, "high_mask", 2);
    const auto zero = constant(graph, "middle_zero", 120, "120'h0");
    const auto wide0 = compute(graph, grh::op::concat, "wide_data_0", logic(130), {high0, zero, low0});
    const auto wide1 = compute(graph, grh::op::concat, "wide_data_1", logic(130), {high1, zero, low1});
    const auto wideMask = compute(graph, grh::op::concat, "wide_mask", logic(130), {highMask, zero, lowMask});
    state(graph, "scalar", logic(8), "8'h0");
    state(graph, "array", logic(260, {2}), "260'h0");
    write(graph, "scalar_first", "scalar", 0, {enable0, low0, lowMask, clock0}, grh::op::registerWriteMaskPort);
    write(graph, "scalar_last", "scalar", 1, {enable1, low1, clock1});
    write(graph, "array_first", "array", 0, {enable0, index, wide0, wideMask, clock0}, grh::op::registerWriteArrayMaskPort);
    write(graph, "array_last", "array", 1, {enable1, index, wide1, clock1}, grh::op::registerWriteArrayPort);
    graph.bindOutputPort("scalar_value", read(graph, "scalar", logic(8)));
    graph.bindOutputPort("array_value", read(graph, "array", logic(130), false, {index}));
    store(design, path);
}

constexpr unsigned sharedGuardFillerCount = 11;
constexpr std::size_t sharedGuardSplitCapacity = 8;

void writeSharedGuardFixture(const std::filesystem::path& path, bool segmented = false) {
    Design design;
    auto& graph = design.createGraph("top");
    design.markAsTop("top");
    const auto clk = input(graph, "clk");
    const auto enable = input(graph, "en");
    const auto otherEnable = input(graph, "other_en");
    const auto data = input(graph, "data", 8);
    const auto mask = input(graph, "mask", 8);

    state(graph, "a", logic(8), "8'h12");
    state(graph, "b", logic(8), "8'h34");
    state(graph, "masked", logic(8), "8'ha5");
    const auto oldA = read(graph, "a", logic(8));
    const auto shared = compute(graph, grh::op::bitNot, "shared_data", logic(8), {data});
    const auto privateData = compute(graph, grh::op::bitXor, "private_data", logic(8), {oldA, data});
    write(graph, "a_write", "a", 0, {enable, shared, clk});
    write(graph, "b_write", "b", 0, {enable, privateData, clk});
    write(graph, "masked_write", "masked", 0, {enable, data, mask, clk}, grh::op::registerWriteMaskPort);
    graph.bindOutputPort("shared_data_out", shared);
    graph.bindOutputPort("b_out", read(graph, "b", logic(8)));
    graph.bindOutputPort("masked_out", read(graph, "masked", logic(8)));

    for (unsigned i = 0; i < sharedGuardFillerCount; ++i) {
        const auto name = "filler_" + std::to_string(i);
        state(graph, name, logic(8), "8'd" + std::to_string(i));
        write(graph, name + "_write", name, 0, {enable, data, clk});
        graph.bindOutputPort(name + "_out", read(graph, name, logic(8)));
    }
    for (unsigned i = 0; i < 2; ++i) {
        const auto name = "other_" + std::to_string(i);
        state(graph, name, logic(8), "8'd" + std::to_string(100 + i));
        write(graph, name + "_write", name, 0, {otherEnable, data, clk});
        graph.bindOutputPort(name + "_out", read(graph, name, logic(8)));
    }
    if (segmented) {
        auto sum = compute(graph, grh::op::add, "segment_chain_0", logic(8), {data, mask});
        ValueId segmentTapSource;
        for (unsigned i = 1; i <= 128; ++i) {
            sum = compute(graph, grh::op::add, "segment_chain_" + std::to_string(i), logic(8), {sum, mask});
            if (i == 64)
                segmentTapSource = sum;
        }
        const auto segmentTap = compute(graph, grh::op::bitXor, "segment_tap", logic(8),
                                        {segmentTapSource, data});
        graph.bindOutputPort("segment_sum", sum);
        graph.bindOutputPort("segment_tap", segmentTap);
    }
    store(design, path);
}

void writeLocalRewritesFixture(const std::filesystem::path& path) {
    namespace simplify = wolvrix::lib::transform::simplify;
    Design design;
    auto& graph = design.createGraph("top");
    design.markAsTop("top");
    const auto clock = input(graph, "clk");
    const auto enable = input(graph, "en");
    const auto data = input(graph, "data", 3);
    const auto control = input(graph, "control", 3);
    const auto a = input(graph, "a", 8);
    const auto b = input(graph, "b", 8);
    const auto c = input(graph, "c", 8);
    const auto flag = input(graph, "flag");
    const auto zero = constant(graph, "zero", 1, "1'b0");
    const auto one = constant(graph, "one", 1, "1'b1");
    const auto zeroHigh = constant(graph, "zero_high", 4, "4'b0");

    state(graph, "source", logic(3), "3'h0");
    const auto source = read(graph, "source", logic(3));
    const auto sourceAgain = graph.createTemporaryValue(logic(3));
    graph.setAttr(operation(graph, grh::op::registerReadPort, "source_read_again", {}, {sourceAgain}),
                  "regSymbol", std::string("source"));
    const auto sourceBits = compute(graph, grh::op::bitOr, "source_bits", logic(3), {source, sourceAgain});
    const auto select = compute(graph, grh::op::bitXor, "select_value", logic(3), {sourceBits, control});
    write(graph, "save_source", "source", 0, {enable, data, clock});

    const auto first = compute(graph, grh::op::bitXor, "first_xor", logic(8), {a, c});
    const auto copy = compute(graph, grh::op::assign, "local_copy", logic(8), {first});
    const auto duplicate = compute(graph, grh::op::bitXor, "duplicate_xor", logic(8), {a, c});
    const auto sum = compute(graph, grh::op::add, "truncating_sum", logic(8), {copy, duplicate});
    const auto comparison = compute(graph, grh::op::eq, "comparison", logic(), {a, b});
    const auto narrowAnd = compute(graph, grh::op::bitAnd, "narrow_and", logic(), {comparison, flag});
    const auto widened = compute(graph, grh::op::concat, "zero_extended", logic(5), {zeroHigh, narrowAnd});
    const auto redundantSlice = slice(graph, "redundant_slice", widened, 0, 2);
    const auto requiredSlice = slice(graph, "required_slice", a, 0, 3);
    const auto highSlice = slice(graph, "high_slice", a, 5, 3);
    const auto selectorXor = compute(graph, grh::op::bitXor, "selector_xor", logic(3), {select, control});
    const auto selectorOr = compute(graph, grh::op::bitOr, "selector_or", logic(3), {select, control});
    const auto inner = compute(graph, grh::op::mux, "inner_select", logic(8), {select, a, b});
    const auto chain = compute(graph, grh::op::mux, "select_chain", logic(8), {select, inner, c});
    const auto other = compute(graph, grh::op::mux, "other_select", logic(8), {select, c, b});
    const auto andSelect = compute(graph, grh::op::mux, "and_select", logic(), {flag, comparison, zero});
    const auto orSelect = compute(graph, grh::op::mux, "or_select", logic(), {flag, one, comparison});
    compute(graph, grh::op::bitNot, "dead_local", logic(8), {c});
    auto signedByte = logic(8);
    signedByte.isSigned = true;
    const auto signedA = compute(graph, grh::op::assign, "signed_a", signedByte, {a});
    const auto signedC = compute(graph, grh::op::assign, "signed_c", signedByte, {c});
    const auto signedLess = compute(graph, grh::op::lt, "signed_less", logic(), {signedA, signedC});
    const auto unsignedLess = compute(graph, grh::op::lt, "unsigned_less", logic(), {a, c});
    const auto packed = compute(graph, grh::op::concat, "packed", logic(42),
                                {sum, redundantSlice, requiredSlice, highSlice, selectorXor, selectorOr,
                                 chain, other, andSelect, orSelect, signedLess, unsignedLess});
    state(graph, "sink", logic(42), "42'h0");
    write(graph, "save_sink", "sink", 0, {enable, packed, clock});
    graph.bindOutputPort("result", read(graph, "sink", logic(42)));

    simplify::importGraph(graph, 1);
    simplify::normalizeGraph(graph, 1);
    guide::annotateActivity(graph, 1);
    partition::Schedule schedule;
    schedule.cones = partition::classifyCones(graph, 1);
    partition::coarsenGraph(graph, schedule, 1);
    partition::partitionGraph(graph, schedule, 1);

    // Replay a fixed partition that exposes the same stored value to several
    // selects in one supernode, with the resulting bits consumed by a writer.
    std::vector producer{graph.valueDef(source), graph.valueDef(sourceAgain),
                         graph.valueDef(sourceBits), graph.valueDef(select)};
    std::vector<OperationId> locals;
    for (auto& node : schedule.nodes) {
        std::erase_if(node.members, [&](OperationId op) {
            if (std::ranges::find(producer, op) != producer.end()) return true;
            if (partition::isWrite(graph.opKind(op))) return false;
            locals.push_back(op);
            return true;
        });
    }
    std::erase_if(schedule.nodes, [](const auto& node) { return node.members.empty(); });
    schedule.nodes.push_back({partition::NodeKind::Combinational, {}, std::move(producer)});
    schedule.nodes.push_back({partition::NodeKind::Combinational, {}, std::move(locals)});
    partition::orderGraph(graph, schedule, 1);
    const auto issues = partition::verifySchedule(graph, schedule, 1);
    require(issues.empty(), issues.empty() ? "" : issues.front());
    partition::publishSchedule(graph, schedule);
    store(design, path);
}

void writeLocalCoverageFixture(const std::filesystem::path& path) {
    namespace simplify = wolvrix::lib::transform::simplify;
    Design design;
    auto& graph = design.createGraph("top");
    design.markAsTop("top");
    const auto clock = input(graph, "clk");
    const auto enable = input(graph, "en");
    const auto otherEnable = input(graph, "other_en");
    const auto data = input(graph, "data", 8);
    const auto salt = input(graph, "salt", 8);
    const auto index = input(graph, "index", 2);
    const auto left = input(graph, "left", 130);
    const auto right = input(graph, "right", 130);
    const auto high = input(graph, "high", 64);
    const auto low = input(graph, "low", 64);
    const auto one = constant(graph, "one", 1, "1'b1");

    std::vector<OperationId> writes;
    const auto writeValue = [&](ValueId value) {
        writes.push_back(graph.valueDef(value));
        return value;
    };
    for (const std::string_view name : {"source", "first_sample", "second_sample", "guarded", "outside"}) {
        state(graph, name, logic(8), name == "source" ? "8'h12" : "8'h0");
        if (name != "source")
            graph.bindOutputPort(std::string(name) + "_out", read(graph, name, logic(8)));
    }
    const auto earlyRead = writeValue(read(graph, "source", logic(8)));
    const auto lateRead = graph.createTemporaryValue(logic(8));
    const auto lateReadOp = operation(graph, grh::op::registerReadPort, "source_read_late", {}, {lateRead});
    graph.setAttr(lateReadOp, "regSymbol", std::string("source"));
    writeValue(lateRead);
    const auto outside = writeValue(compute(graph, grh::op::bitXor, "outside_xor", logic(8), {data, salt}));
    const auto guarded = writeValue(compute(graph, grh::op::bitXor, "guarded_xor", logic(8), {data, salt}));
    const auto duplicate = writeValue(compute(graph, grh::op::bitXor, "guarded_duplicate", logic(8), {data, salt}));
    const auto late = writeValue(compute(graph, grh::op::add, "late_sum", logic(8), {lateRead, duplicate}));
    const auto firstWrite = write(graph, "source_write", "source", 0, {enable, outside, clock});
    const auto firstSample = write(graph, "first_sample_write", "first_sample", 1, {enable, earlyRead, clock});
    const auto secondSample = write(graph, "second_sample_write", "second_sample", 2, {otherEnable, late, clock});
    const auto guardedWrite = write(graph, "guarded_write", "guarded", 3, {otherEnable, guarded, clock});
    const auto outsideWrite = write(graph, "outside_write", "outside", 4, {one, outside, clock});
    writes.insert(writes.end(), {firstWrite, firstSample, secondSample, guardedWrite, outsideWrite});

    const auto call = [&](std::string_view name, ValueId condition, ValueId argument) {
        const auto imported = operation(graph, grh::op::dpicImport, name);
        graph.setAttr(imported, "argsName", std::vector<std::string>{"data"});
        graph.setAttr(imported, "argsDirection", std::vector<std::string>{"input"});
        graph.setAttr(imported, "argsWidth", std::vector<int64_t>{8});
        graph.setAttr(imported, "argsSigned", std::vector<bool>{false});
        graph.setAttr(imported, "hasReturn", true);
        graph.setAttr(imported, "returnWidth", int64_t{8});
        const auto held = compute(graph, grh::op::dpicCall, std::string(name) + "_call", logic(8),
                                  {condition, argument, clock});
        const auto op = graph.valueDef(held);
        graph.setAttr(op, "targetImportSymbol", std::string(name));
        graph.setAttr(op, "eventEdge", std::vector<std::string>{"posedge"});
        graph.bindOutputPort(std::string(name) + "_held", held);
        return held;
    };
    const auto firstBase = compute(graph, grh::op::bitXor, "first_base", logic(8), {data, salt});
    const auto secondBase = compute(graph, grh::op::bitXor, "second_base", logic(8), {data, salt});
    const auto firstArg = compute(graph, grh::op::add, "first_arg", logic(8), {firstBase, secondBase});
    const auto firstHeld = call("first_dpi", enable, firstArg);
    const auto secondArg = compute(graph, grh::op::add, "second_arg", logic(8), {secondBase, firstHeld});
    const auto secondHeld = call("second_dpi", otherEnable, secondArg);
    std::vector calls{graph.valueDef(firstBase), graph.valueDef(secondBase), graph.valueDef(firstArg),
                      graph.valueDef(firstHeld), graph.valueDef(secondArg), graph.valueDef(secondHeld)};

    std::vector<OperationId> combination;
    const auto local = [&](ValueId value) {
        combination.push_back(graph.valueDef(value));
        return value;
    };
    const auto xorWide = local(compute(graph, grh::op::bitXor, "wide_xor", logic(130), {left, right}));
    const auto xorPart = local(slice(graph, "wide_xor_part", xorWide, 0, 17));
    const auto muxWide = local(compute(graph, grh::op::mux, "wide_select", logic(130), {enable, left, right}));
    const auto muxPart = local(slice(graph, "wide_select_part", muxWide, 0, 11));
    const auto assembled = local(compute(graph, grh::op::concat, "wide_assembled", logic(136), {salt, high, low}));
    const auto assembledPart = local(slice(graph, "wide_assembled_part", assembled, 70, 8));
    const auto inverted = local(compute(graph, grh::op::bitNot, "wide_inverted", logic(130), {left}));
    const auto invertedPart = local(slice(graph, "wide_inverted_part", inverted, 29, 8));

    const auto mask = local(constant(graph, "and_mask", 8, "8'h3c"));
    const auto superset = local(constant(graph, "superset", 8, "8'h7d"));
    const auto ones = local(constant(graph, "or_mask", 8, "8'h81"));
    const auto highOne = local(constant(graph, "high_one", 8, "8'h80"));
    const auto zeroByte = local(constant(graph, "zero_byte", 8, "8'h0"));
    const auto two = local(constant(graph, "two", 2, "2'b10"));
    const auto zeroPair = local(constant(graph, "zero_pair", 2, "2'b00"));
    const auto leftMask = local(constant(graph, "left_mask", 8, "8'h5f"));
    const auto rightMask = local(constant(graph, "right_mask", 8, "8'haf"));
    const auto maskedData = local(compute(graph, grh::op::bitAnd, "masked_data", logic(8), {data, leftMask}));
    const auto maskedSalt = local(compute(graph, grh::op::bitAnd, "masked_salt", logic(8), {salt, rightMask}));
    const auto nibble = local(compute(graph, grh::op::bitAnd, "known_high_zero", logic(4), {maskedData, maskedSalt}));
    const auto masked = local(compute(graph, grh::op::bitAnd, "masked", logic(8), {data, mask}));
    const auto narrowed = local(compute(graph, grh::op::bitAnd, "redundant_and", logic(8), {masked, superset}));
    const auto set = local(compute(graph, grh::op::bitOr, "set_bits", logic(8), {narrowed, ones}));
    const auto redundantOr = local(compute(graph, grh::op::bitOr, "redundant_or", logic(8), {set, highOne}));
    const auto alwaysFalse = local(compute(graph, grh::op::eq, "known_false", logic(), {redundantOr, zeroByte}));
    const auto shifted = local(compute(graph, grh::op::shl, "shift_known", logic(8), {redundantOr, two}));
    const auto bottom = local(slice(graph, "shifted_bottom", shifted, 0, 2));
    const auto shiftZero = local(compute(graph, grh::op::eq, "shift_zero", logic(), {bottom, zeroPair}));
    auto signedByte = logic(8);
    signedByte.isSigned = true;
    const auto negative = local(compute(graph, grh::op::assign, "known_negative", signedByte, {redundantOr}));
    const auto signShift = local(compute(graph, grh::op::aShr, "sign_shift", signedByte, {negative, two}));
    const auto signBits = local(slice(graph, "sign_bits", signShift, 6, 2));
    const auto allOnes = local(constant(graph, "all_ones", 2, "2'b11"));
    const auto signOnes = local(compute(graph, grh::op::eq, "sign_ones", logic(), {signBits, allOnes}));
    const auto alwaysTrue = local(compute(graph, grh::op::bitAnd, "known_true", logic(), {shiftZero, signOnes}));
    const auto selectFalse = local(compute(graph, grh::op::mux, "choose_false", logic(8), {alwaysFalse, data, salt}));
    const auto selectTrue = local(compute(graph, grh::op::mux, "choose_true", logic(8), {alwaysTrue, data, salt}));
    const auto array = local(compute(graph, grh::op::arrayCreate, "private_array", logic(32, {4}),
                                     {data, salt, selectTrue, redundantOr}));
    const auto element = local(compute(graph, grh::op::sliceArray, "private_array_element", logic(8), {array, two}));
    const auto payload = local(compute(graph, grh::op::concat, "local_payload", logic(64),
                                       {xorPart, muxPart, assembledPart, invertedPart, selectFalse, element, nibble}));
    state(graph, "payloads", logic(192, {3}), "192'h0");
    write(graph, "payload_write", "payloads", 0, {one, index, payload, clock}, grh::op::registerWriteArrayPort);
    graph.bindOutputPort("payload_out", read(graph, "payloads", logic(64), false, {index}));

    simplify::importGraph(graph, 1);
    simplify::normalizeGraph(graph, 1);
    graph.setAttr(firstWrite, simplify::writeGroupAttr, int64_t{1});
    graph.setAttr(firstSample, simplify::writeGroupAttr, int64_t{1});
    graph.setAttr(secondSample, simplify::writeGroupAttr, int64_t{2});
    graph.setAttr(guardedWrite, simplify::writeGroupAttr, int64_t{2});
    guide::annotateActivity(graph, 1);
    partition::Schedule schedule;
    schedule.cones = partition::classifyCones(graph, 1);
    partition::coarsenGraph(graph, schedule, 1);
    partition::partitionGraph(graph, schedule, 1);
    // Isolate the relevant cases from partition scoring and private sinking.
    for (auto& node : schedule.nodes) {
        std::erase_if(node.members, [&](OperationId op) {
            return std::ranges::find(writes, op) != writes.end() ||
                   std::ranges::find(calls, op) != calls.end() ||
                   std::ranges::find(combination, op) != combination.end();
        });
    }
    std::erase_if(schedule.nodes, [](const auto& node) { return node.members.empty(); });
    schedule.nodes.push_back({partition::NodeKind::Write, partition::eventGate(graph, firstWrite), std::move(writes)});
    schedule.nodes.push_back({partition::NodeKind::Call, partition::eventGate(graph, graph.valueDef(firstHeld)), std::move(calls)});
    schedule.nodes.push_back({partition::NodeKind::Combinational, {}, std::move(combination)});
    partition::orderGraph(graph, schedule, 1);
    const auto issues = partition::verifySchedule(graph, schedule, 1);
    require(issues.empty(), issues.empty() ? "" : issues.front());
    partition::publishSchedule(graph, schedule);
    store(design, path);
}

void writeFixtures(const std::filesystem::path& dir) {
    std::filesystem::create_directories(dir);
    writeLargeTaskFixture(dir / "large-task.json");
    writeLatchFixture(dir / "latch-transparent.json");
    writeActivityWordFixture(dir / "activity-words.json");
    writeWordDispatchFixture(dir / "word-dispatch.json");
    writePublishMasksFixture(dir / "publish-masks.json");
    writeArrayBatchFixture(dir / "array-write-batch.json");
    writeRoundTripFixture(dir);
    writeArrayReadFixture(dir);
    writeDecoderFixture(dir);
    writePartialFlatArrayReadFixture(dir / "partial-flat-array-read.json");
    writeSignedIndexReadFixture(dir / "signed-index-read.json");
    writeInnerArrayBoundsFixture(dir / "inner-array-bounds.json");
    writeActivityOutputsFixture(dir / "activity-outputs.json");
    writeGuardedConstructionFixture(dir / "guarded-construction.json");
    writeStateChangeFixture(dir / "state-write-change.json");
    writeRoundTraceFixture(dir / "round-register-chain.json", false);
    writeRoundTraceFixture(dir / "round-event-chain.json", true);
    writeSharedGuardFixture(dir / "shared-write-guards.json");
    writeSharedGuardFixture(dir / "segmented-nodes.json", true);
    writeLocalRewritesFixture(dir / "local-rewrites.json");
    writeLocalCoverageFixture(dir / "local-coverage.json");
    {
        Design design;
        auto& graph = design.createGraph("top");
        design.markAsTop("top");
        const auto clk = input(graph, "clk");
        const auto other = input(graph, "other_clk");
        const auto reset = input(graph, "reset");
        const auto enable = input(graph, "en");
        const auto data = input(graph, "data", 8);
        const auto mask = input(graph, "mask", 8);
        const auto index = input(graph, "index", 2);
        const auto one = constant(graph, "one", 1, "1'b1");
        const auto zero = constant(graph, "zero", 8, "8'h0");
        const auto all = constant(graph, "all", 8, "8'hff");
        state(graph, "reg_q", logic(8), "8'h34");
        state(graph, "reg_l", logic(8), "8'h0", true);
        state(graph, "reg_segmented", logic(8), "8'h0");
        state(graph, "reg_a", logic(8), "8'h12");
        state(graph, "reg_b", logic(8), "8'h89");
        state(graph, "mem", logic(16, {2}), "16'habcd");
        const auto q = read(graph, "reg_q", logic(8));
        const auto l = read(graph, "reg_l", logic(8), true);
        const auto segmented = read(graph, "reg_segmented", logic(8));
        const auto a = read(graph, "reg_a", logic(8));
        const auto b = read(graph, "reg_b", logic(8));
        const auto m = read(graph, "mem", logic(8), false, {index});
        write(graph, "q_write_early", "reg_q", 0, {one, data, clk});
        write(graph, "q_reset", "reg_q", 1, {one, zero, reset});
        write(graph, "q_write_late", "reg_q", 2, {enable, l, mask, clk}, grh::op::registerWriteMaskPort);
        write(graph, "latch", "reg_l", 0, {enable, data, all}, grh::op::latchWritePort);
        write(graph, "first_segment", "reg_segmented", 0, {one, data, clk});
        write(graph, "first_override", "reg_segmented", 1, {enable, zero, clk});
        write(graph, "second_segment", "reg_segmented", 2, {one, data, other});
        write(graph, "exchange_a", "reg_a", 0, {one, b, clk});
        write(graph, "exchange_b", "reg_b", 0, {one, a, clk});
        write(graph, "mem_fill", "mem", 0, {one, zero, reset}, grh::op::registerFillPort);
        write(graph, "mem_data", "mem", 1, {one, index, data, clk}, grh::op::registerWriteArrayPort);
        write(graph, "mem_mask", "mem", 2, {enable, index, q, mask, other}, grh::op::registerWriteArrayMaskPort);
        for (const auto& [name, value] : {std::pair{"q", q}, {"latched", l}, {"segmented", segmented},
                                          {"a", a}, {"b", b}, {"memory", m}}) graph.bindOutputPort(name, value);
        addCalls(graph, clk, enable, data, q);
        store(design, dir / "schedule.json");
    }
    {
        namespace simplify = wolvrix::lib::transform::simplify;
        Design design;
        auto& graph = design.createGraph("top");
        design.markAsTop("top");
        const auto clk = input(graph, "clk");
        const auto enable = input(graph, "en");
        state(graph, "reg_a", logic(8), "8'h12");
        state(graph, "reg_b", logic(8), "8'h89");
        const auto a = read(graph, "reg_a", logic(8));
        const auto b = read(graph, "reg_b", logic(8));
        const auto first = write(graph, "exchange_a", "reg_a", 0, {enable, b, clk});
        const auto second = write(graph, "exchange_b", "reg_b", 0, {enable, a, clk});
        simplify::importGraph(graph, 1);
        simplify::normalizeGraph(graph, 1);
        guide::annotateActivity(graph, 1);
        auto schedule = partition::Schedule{};
        schedule.cones = partition::classifyCones(graph, 1);
        partition::coarsenGraph(graph, schedule, 1);
        partition::partitionGraph(graph, schedule, 1);
        // Each writer reads the other state inside its own node. The induced
        // anti-dependencies form a cycle and force one state into NBA.
        for (auto& node : schedule.nodes) {
            std::erase(node.members, graph.valueDef(a));
            std::erase(node.members, graph.valueDef(b));
            if (std::ranges::find(node.members, first) != node.members.end())
                node.members.insert(node.members.begin(), graph.valueDef(b));
            if (std::ranges::find(node.members, second) != node.members.end())
                node.members.insert(node.members.begin(), graph.valueDef(a));
        }
        std::erase_if(schedule.nodes, [](const auto& node) { return node.members.empty(); });
        partition::orderGraph(graph, schedule, 1);
        const auto issues = partition::verifySchedule(graph, schedule, 1);
        require(issues.empty(), issues.empty() ? "" : issues.front());
        partition::publishSchedule(graph, schedule);
        store(design, dir / "exchange.json");
    }
    for (const bool oscillates : {false, true}) {
        Design design;
        auto& graph = design.createGraph("top");
        design.markAsTop("top");
        const auto enable = input(graph, "en");
        const auto out = graph.createValue(graph.internSymbol("result"), logic());
        graph.bindOutputPort("result", out);
        if (oscillates) operation(graph, grh::op::bitNot, "invert", {out}, {out});
        else {
            const auto local = graph.createValue(graph.internSymbol("feedback"), logic());
            operation(graph, grh::op::bitAnd, "feedback_and", {enable, out}, {local});
            operation(graph, grh::op::bitOr, "feedback_or", {enable, local}, {out});
        }
        store(design, dir / (oscillates ? "oscillating.json" : "fixed-point.json"));
    }
    {
        Design design;
        auto& graph = design.createGraph("top");
        design.markAsTop("top");
        const auto in = input(graph, "data", 96);
        const auto offset = input(graph, "offset", 7);
        const auto big = constant(graph, "wide_constant", 96, "96'hf100_0000_0000_0000_0000_0002");
        const auto total = graph.createValue(graph.internSymbol("total"), logic(96));
        const auto out = graph.createValue(graph.internSymbol("result"), logic(96));
        operation(graph, grh::op::add, "wide_add", {in, big}, {total});
        operation(graph, grh::op::shl, "wide_shift", {total, offset}, {out});
        graph.bindOutputPort("sum", total);
        graph.bindOutputPort("result", out);
        store(design, dir / "wide.json");
    }
    {
        Design design;
        auto& graph = design.createGraph("top");
        design.markAsTop("top");
        std::vector<ValueId> parts;
        for (int i = 0; i < 237; ++i) {
            parts.push_back(input(graph, "part_" + std::to_string(i), 17));
        }
        parts.push_back(input(graph, "cross_word", 64));
        parts.push_back(input(graph, "low_bits", 3));
        const auto appendConcat = [&](std::string_view name, int width, std::span<const ValueId> operands) {
            const auto result = graph.createValue(graph.internSymbol(name), logic(width));
            const auto concat = operation(graph, grh::op::concat, std::string(name) + "_concat", {}, {result});
            for (const auto operand : operands) {
                graph.addOperand(concat, operand);
            }
            graph.bindOutputPort(name, result);
        };
        appendConcat("full", 4096, parts);
        appendConcat("partial", 4079, std::span(parts).subspan(1));
        store(design, dir / "native-wide-concat.json");
    }
    for (const auto width : {79263, 8388609}) {
        Design design;
        auto& graph = design.createGraph("top");
        design.markAsTop("top");
        const auto low = input(graph, "data", 64);
        const auto offset = input(graph, "offset", 7);
        const auto index = input(graph, "index", 24);
        const auto high = constant(graph, "high_bits", width - 64, std::to_string(width - 64) + "'h1005");
        const auto source = graph.createValue(graph.internSymbol("source"), logic(width));
        const auto sum = graph.createValue(graph.internSymbol("sum"), logic(width));
        const auto shifted = graph.createValue(graph.internSymbol("shifted"), logic(width));
        const auto staticSlice = graph.createValue(graph.internSymbol("static_slice"), logic(96));
        const auto dynamicSlice = graph.createValue(graph.internSymbol("dynamic_slice"), logic(32));
        operation(graph, grh::op::concat, "wide_concat", {high, low}, {source});
        operation(graph, grh::op::add, "wide_add", {source, source}, {sum});
        operation(graph, grh::op::shl, "wide_left", {sum, offset}, {shifted});
        const auto slice = operation(graph, grh::op::sliceStatic, "wide_static", {shifted}, {staticSlice});
        graph.setAttr(slice, "sliceStart", int64_t(32));
        graph.setAttr(slice, "sliceEnd", int64_t(127));
        const auto dynamic = operation(graph, grh::op::sliceDynamic, "wide_dynamic", {shifted, index}, {dynamicSlice});
        graph.setAttr(dynamic, "sliceWidth", int64_t(32));
        graph.bindOutputPort("static_slice", staticSlice);
        graph.bindOutputPort("dynamic_slice", dynamicSlice);
        if (width == 79263) graph.bindOutputPort("shifted", shifted);
        store(design, dir / (width == 79263 ? "very-wide.json" : "over-bitint-limit.json"));
    }
}

std::string taskText(std::string_view format, const std::vector<std::string>& arguments) {
    std::string result;
    std::size_t next = 0;
    for (std::size_t i = 0; i < format.size(); ++i) {
        if (format[i] != '%' || i + 1 == format.size()) {
            result += format[i];
            continue;
        }
        if (format[i + 1] == '%') {
            result += '%';
            ++i;
            continue;
        }
        const bool compact = format[i + 1] == '0';
        if (compact) ++i;
        auto bits = slang::SVInt::fromString(arguments.at(next++));
        switch (format[++i]) {
        case 'd': result += bits.toString(slang::LiteralBase::Decimal, false, bits.getBitWidth()); break;
        case 'c': result += static_cast<char>(bits.as<uint64_t>().value()); break;
        case 'x': case 'h': result += bitsHex(arguments[next - 1]); break;
        case 'b': {
            for (int bit = bits.getBitWidth() - 1; bit >= 0; --bit)
                result += static_cast<bool>(bits[bit]) ? '1' : '0';
            break;
        }
        default: throw std::invalid_argument("Unexpected format in differential fixture");
        }
    }
    return result;
}

std::string effectsText(const Graph& graph, const std::vector<std::string>& effects) {
    std::string output;
    for (const auto& effect : effects) {
        auto args = std::string_view(effect);
        const auto separator = args.find(':');
        const auto label = args.substr(0, separator);
        args.remove_prefix(separator + 1);
        const bool taggedDpi = label.starts_with("@dpi ");
        const auto op = taggedDpi ? OperationId{} : graph.findOperation(label);
        if (taggedDpi || graph.opKind(op) == sim::op::dpicCall) {
            const auto imported = taggedDpi ? std::string(label.substr(5)) :
                readAttribute<std::string>(graph, op, "targetImportSymbol").value();
            output += "DPI " + identifier(imported);
            if (!args.empty()) {
                auto bits = slang::SVInt::fromString(args.substr(0, args.find(',')));
                bits.setSigned(false);
                output += " " + std::to_string(bits.as<uint64_t>().value());
            }
            output += '\n';
            continue;
        }
        auto taskName = readAttribute<std::string>(graph, op, "name").value_or("");
        if (taskName.starts_with('$')) taskName.erase(0, 1);
        auto format = readAttribute<std::string>(graph, op, sim::kLiteralFormat).value_or("");
        if (const auto stringTag = args.find("'s"); stringTag < args.find(',')) {
            const auto length = std::stoul(std::string(args.substr(0, stringTag)));
            format = args.substr(stringTag + 2, length);
            args.remove_prefix(stringTag + 2 + length + 1);
        }
        std::vector<std::string> arguments;
        while (!args.empty()) {
            const auto end = args.find(',');
            arguments.emplace_back(args.substr(0, end));
            if (end == std::string_view::npos) break;
            args.remove_prefix(end + 1);
        }
        output += taskText(format, arguments);
        if (taskName != "write" && taskName != "fwrite") output += '\n';
    }
    return output;
}

void writeTerminationReference(const Design& design, const Graph& graph, const partition::Schedule& schedule,
                               const std::filesystem::path& output) {
    for (const auto name : {"stop", "assert"}) {
        ScheduleInterpreter oracle(design, graph, schedule, {"q"}, false);
        oracle.eval({{"clk", 0}, {"data", 33}});
        const auto published = oracle.eval({{"clk", 1}});
        oracle.eval({{"clk", 0}, {"data", 91}});
        const auto terminal = oracle.eval({{"clk", 1}, {"en", 1}, {"stop_now", 1},
                                           {"fail", std::string_view(name) == "assert"}});
        require(oracle.exitStatus().has_value(), "Termination fixture did not stop");
        require(terminal.outputs.empty(), "Termination fixture published new outputs");
        std::ofstream expected(output / (std::string(name) + ".reference"));
        expected << *oracle.exitStatus() << '\n' << bitsHex(published.outputs.at("y")) << '\n'
                 << bitsHex(terminal.states.at("q")) << '\n' << effectsText(graph, terminal.effects);
        require(static_cast<bool>(expected), "Could not write termination reference");
    }
}

struct StateWriteCase {
    unsigned low0, high0, low1, high1, lowMask, highMask;
    bool enable0, enable1;
    unsigned index, scalar, low, high, rounds;
};

constexpr std::array<StateWriteCase, 11> stateWriteCases{{
    {0x00, 0, 0x00, 0, 0xff, 3, true, false, 0, 0x00, 0x00, 0, 1}, // Same value.
    {0xf1, 3, 0x00, 0, 0x00, 0, true, false, 0, 0x00, 0x00, 0, 1}, // Empty mask.
    {0xa5, 2, 0x00, 0, 0xff, 3, true, false, 0, 0xa5, 0xa5, 2, 2},
    {0xf5, 1, 0x00, 0, 0x0f, 0, true, false, 0, 0xa5, 0xa5, 2, 1}, // Only unmasked bits differ.
    {0x37, 1, 0xa5, 2, 0xff, 3, true, true,  0, 0xa5, 0xa5, 2, 2}, // Change and restore.
    {0x37, 1, 0xa5, 2, 0xff, 3, true, true,  0, 0xa5, 0xa5, 2, 2}, // Other writer reactivated.
    {0x37, 1, 0x11, 3, 0xff, 3, true, true,  0, 0x11, 0x11, 3, 2}, // Last writer wins.
    {0x37, 1, 0x11, 3, 0xff, 3, false, false, 1, 0x11, 0x00, 0, 1},
    {0x11, 3, 0x11, 3, 0xff, 3, true, false, 1, 0x11, 0x11, 3, 2},
    {0x11, 3, 0x11, 3, 0xff, 3, false, true, 1, 0x11, 0x11, 3, 1}, // Unmasked same value.
    {0x11, 1, 0x11, 3, 0x00, 3, true, false, 1, 0x11, 0x11, 1, 2}, // Only the final word changes.
}};

struct ActivityOutputCase {
    bool clock, reset, overrideWrite;
    unsigned data, stored;
};

constexpr std::array<ActivityOutputCase, 16> activityOutputCases{{
    {false, false, false, 0x17, 0x29},
    {false, false, false, 0x17, 0x29}, // Unchanged after initial evaluation.
    {true,  false, false, 0x17, 0xb2}, // Clock is the only input that changes.
    {true,  false, false, 0x17, 0xb2},
    {false, false, false, 0x17, 0xb2},
    {false, false, false, 0x5e, 0xb2}, // Combinational outputs only.
    {true,  false, false, 0x5e, 0xfb},
    {true,  true,  false, 0x5e, 0x00}, // Reset NBA is visible on return.
    {true,  true,  false, 0x5e, 0x00},
    {false, true,  false, 0x5e, 0x00},
    {true,  true,  false, 0x5e, 0xfb},
    {false, false, true,  0x83, 0xfb},
    {true,  true,  true,  0x83, 0x83}, // Three NBA writes fire in priority order.
    {true,  true,  true,  0x04, 0x83},
    {false, false, false, 0x04, 0x83},
    {true,  false, false, 0x04, 0xa1},
}};

struct SharedGuardCase {
    bool clock, enable, otherEnable;
    unsigned data, mask;
};

constexpr std::array<SharedGuardCase, 9> sharedGuardCases{{
    {false, false, false, 0x51, 0x0f},
    {true,  false, true,  0x62, 0x0f}, // Only the other enable is true.
    {true,  true,  false, 0x73, 0xf0}, // Enable changes without a rising edge.
    {false, true,  true,  0x84, 0xf0},
    {true,  true,  false, 0x96, 0x0f}, // Uses a's initial value and preserves unmasked bits.
    {false, true,  false, 0x27, 0x00},
    {true,  true,  true,  0x38, 0x00}, // Uses a's previous value and exercises an empty mask.
    {false, false, false, 0x49, 0xf0},
    {true,  true,  true,  0x5a, 0xf0},
}};

void checkSharedGuardSchedule(const Graph& graph, const partition::Schedule& schedule,
                              const emit::Shape& shape, bool split) {
    namespace simplify = wolvrix::lib::transform::simplify;
    const auto first = graph.findOperation("a_write");
    const auto second = graph.findOperation("b_write");
    const auto masked = graph.findOperation("masked_write");
    const auto other = graph.findOperation("other_0_write");
    const auto annotation = [&](OperationId op) { return readAttribute<int64_t>(graph, op, simplify::writeGroupAttr); };
    const auto group = annotation(first);
    require(group && group == annotation(second) && group == annotation(masked) && annotation(other) &&
            group != annotation(other), "Stage one did not annotate the two write enables independently");
    const auto owner = [&](OperationId operation) {
        const auto node = std::ranges::find_if(schedule.nodes, [&](const auto& candidate) {
            return std::ranges::find(candidate.members, operation) != candidate.members.end();
        });
        return static_cast<partition::NodeId>(node - schedule.nodes.begin());
    };
    const auto mainNode = owner(first);
    require(mainNode < schedule.nodes.size(), "The first group member is absent from Compute");
    const auto privateRead = graph.findOperation("a_read");
    const auto privateData = graph.findOperation("private_data");
    const auto sharedDataNode = owner(graph.findOperation("shared_data"));
    require(sharedDataNode < schedule.nodes.size() && sharedDataNode != mainNode &&
            schedule.nodes[sharedDataNode].kind == partition::NodeKind::Combinational,
            "An output-visible producer moved inside the write supernode");
    require(std::ranges::none_of(schedule.states, [](const auto& state) { return !state.nba.empty(); }),
            "Shared guard fixture unexpectedly deferred a state write");

    std::set<partition::NodeId> mainNodes{mainNode};
    for (unsigned i = 0; i < sharedGuardFillerCount; ++i) {
        const auto writer = graph.findOperation("filler_" + std::to_string(i) + "_write");
        const auto node = owner(writer);
        require(node < schedule.nodes.size() && annotation(writer) == group, "A group member was lost");
        mainNodes.insert(node);
    }
    if (split) {
        require(schedule.capacity == sharedGuardSplitCapacity && mainNodes.size() > 1,
                "The oversized write group was not split at the requested capacity");
        for (const auto node : mainNodes) {
            require(schedule.nodes[node].members.size() <= schedule.capacity &&
                    std::ranges::all_of(schedule.nodes[node].members, [&](OperationId member) {
                        return !partition::isWrite(graph.opKind(member)) || annotation(member) == group;
                    }), "A capacity-split supernode is oversized or contains a different write group");
        }
    } else {
        require(mainNodes.size() == 1, "The write group was not kept together despite sufficient capacity");
        require(mainNode == owner(second) && mainNode == owner(masked),
                "Dependent and masked writes did not enter the same write supernode");
        require(owner(privateRead) == mainNode && owner(privateData) == mainNode,
                "The old-value read and private data did not sink into the shared write supernode");
        const auto& statements = shape.nodes.at(mainNode);
        const auto firstWrite = std::ranges::find_if(statements, [&](const auto& statement) {
            return statement.operation && annotation(statement.operation) == group;
        });
        require(firstWrite != statements.end() && firstWrite->code.starts_with("if (") &&
                shape.rewrites.guardedValues >= 2, "The private data cone is outside the shared guard");
        for (const auto op : {privateRead, privateData}) {
            require(std::ranges::any_of(statements, [&](const auto& statement) {
                return statement.operation == op && statement.code.find_first_not_of(" \t\r\n") == std::string::npos;
            }), "Private data is also evaluated before the shared guard");
        }
    }
    require(shape.rewrites.writeGroups == 2 &&
            shape.rewrites.writeGroupRuns == mainNodes.size() + 1 &&
            shape.rewrites.groupedWrites == sharedGuardFillerCount + 5,
            "Stage three did not emit one shared guard per group chunk");
}

struct MemoryWriteCase {
    unsigned address, data0, data1;
    bool enable0, enable1;
    unsigned before, after, rounds;
};

constexpr std::array<MemoryWriteCase, 7> memoryWriteCases{{
    {0, 0x00, 0x00, true, true,  0x00, 0x00, 1},
    {0, 0x3a, 0x5b, true, true,  0x00, 0x5b, 2},
    {0, 0x42, 0x5b, true, true,  0x5b, 0x5b, 2},
    {0, 0x42, 0x5b, true, true,  0x5b, 0x5b, 2},
    {0, 0x5b, 0x5b, true, true,  0x5b, 0x5b, 1},
    {1, 0x64, 0x29, true, true,  0x00, 0x29, 2},
    {0, 0x64, 0x29, false, false, 0x5b, 0x5b, 1},
}};

struct PublishMaskCase {
    unsigned a, b, c;
    bool enable, evaluates;
    unsigned stored, data, mask, sharedStored;
};

constexpr std::array<PublishMaskCase, 12> publishMaskCases{{
    {0, 0x10, 0x20, true,  true,  0x00, 0x35, 0xf0, 0x00},
    {0, 0x10, 0x20, true,  false, 0x30, 0x35, 0xf0, 0x30},
    {0, 0x11, 0x1f, true,  true,  0x30, 0x35, 0xf0, 0x30}, // Both addends change; the sum stays put.
    {0, 0x12, 0x1e, true,  true,  0x30, 0x45, 0xf0, 0x40}, // Only the data for the shared row changes.
    {0, 0x20, 0x20, true,  true,  0x30, 0x45, 0xf0, 0x40},
    {0, 0x22, 0x20, true,  true,  0x42, 0x45, 0x0f, 0x45}, // Only the mask for the shared row changes.
    {1, 0x23, 0x21, true,  false, 0x42, 0x45, 0x0f, 0x45}, // Both XOR results stay put.
    {0, 0x00, 0x42, true,  true,  0x42, 0xa0, 0xfc, 0xa1}, // Both values for the shared row change.
    {0, 0xf0, 0x20, true,  true,  0x42, 0xa0, 0xfc, 0xa1},
    {0, 0xe0, 0x30, false, true,  0x42, 0xa0, 0xfc, 0xa1}, // The unchanged 8-bit sum wraps to 0x10.
    {0, 0x90, 0xf0, false, true,  0x42, 0x80, 0xff, 0xa1},
    {0, 0x90, 0xf0, true,  false, 0x80, 0x80, 0xff, 0x80},
}};

struct WordDispatchCase {
    unsigned clock, data;
    std::size_t stateChangeRounds, publicationRounds, executions, writes;
};

constexpr std::array<WordDispatchCase, 6> wordDispatchCases{{
    {0, 0x00, 1, 1, dispatchWordNodes - 1, 0},  // Many bits are active at entry.
    {1, 0x00, 1, 1, 1, 0},
    {1, 0x00, 1, 1, 0, 0},  // The activity word is empty after initialization.
    {1, 0x5a, 1, 1, dispatchWordNodes - 3, 0},  // One changed input traverses the chain in this round.
    {0, 0x5a, 1, 1, 0, 0},
    {1, 0xc3, 3, 2, 2 * dispatchWordNodes - 3, 2},  // The writer sees the new data on the same rising edge.
}};

struct RoundChainCase {
    unsigned clock, data, output;
    std::size_t stateChangeRounds, publicationRounds;
};

constexpr std::array<RoundChainCase, 9> registerChainCases{{
    {0, 0xff, 0x00, 1, 1},
    {1, 0xff, 0x00, 1, 1},
    {0, 0xff, 0x00, 1, 1},
    {1, 0xc2, 0x00, 2, 2},
    {0, 0xc2, 0x00, 1, 1},
    {1, 0xc2, 0x00, 2, 2},
    {0, 0xc2, 0x00, 1, 1},
    {1, 0xc2, 0x3d, 2, 1},
    {0, 0xc2, 0x3d, 1, 1},
}};

constexpr std::array<RoundChainCase, 5> eventChainCases{{
    {0, 0xff, 0x00, 1, 1},
    {1, 0xff, 0x00, 1, 1},
    {0, 0xff, 0x00, 1, 1},
    {1, 0xc2, 0x07, 3, 2},
    {0, 0xc2, 0x07, 1, 1},
}};

void writeRoundActivity(std::ostream& out, std::string_view policy, std::size_t step,
                        std::string_view edge, const ScheduleInterpreter& interpreter) {
    const auto& rounds = interpreter.roundActivity();
    for (std::size_t i = 0; i < rounds.size(); ++i) {
        const auto& row = rounds[i];
        out << policy << '\t' << step << '\t' << edge << '\t' << i + 1 << '\t' << row.executions << '\t'
            << row.forwardStateReaders << '\t' << row.forwardStateWriters << '\t' << row.forwardCombinationalToWrite << '\t'
            << row.backwardStateReaders << '\t' << row.backwardStateWriters << '\t'
            << row.backwardCombinationalToWrite << '\t' << row.backwardOther << '\t'
            << row.stateChanged << '\t' << row.eventResample << '\t' << row.nbaChanged << '\n';
    }
}

void checkLocalRewrites(const Graph& graph, const partition::Schedule& schedule) {
    auto optimized = partition::buildLocalPlan(graph, schedule, {}, 4);
    const auto serial = partition::buildLocalPlan(graph, schedule, {}, 1);
    require(optimized.nodes == serial.nodes && optimized.stats == serial.stats,
            "Thread count changed the local rewrite plan");
    const auto& stats = optimized.stats;
    require(stats.maskElisions > 0, "Local fixture did not eliminate redundant masks");
    require(stats.cse > 0 && stats.copy > 0, "Local fixture did not merge expressions and propagate copies");
    require(stats.dead > 0, "Local fixture did not eliminate dead local values");
    require(stats.loadElisions > 0, "Local fixture did not reuse a persistent load");
    require(stats.conditionElisions > 0 && stats.selectChains > 0 && stats.selectLogic >= 2,
            "Local fixture did not share conditions, simplify select chains and lower one-bit selects");
    require(emit::verifyLocalPlan(graph, schedule, optimized, 4).empty(), "Valid local rewrite plan rejected");
    const auto selector = graph.findValue("select_value_value");
    require(std::ranges::any_of(optimized.nodes, [&](const auto& node) {
        return std::ranges::count(node.loads, selector, &partition::LocalCache::value) == 1;
    }), "Local fixture did not share its published selector load");

    using Counter = std::size_t partition::LocalStats::*;
    const auto checkDisabled = [&](bool partition::LocalOptions::*option, std::initializer_list<Counter> counters) {
        partition::LocalOptions options;
        options.*option = false;
        const auto plan = partition::buildLocalPlan(graph, schedule, options, 4);
        for (const auto counter : counters)
            require(plan.stats.*counter == 0, "Disabled local rewrite was still applied");
    };
    checkDisabled(&partition::LocalOptions::widths, {&partition::LocalStats::maskElisions});
    checkDisabled(&partition::LocalOptions::cse, {&partition::LocalStats::cse, &partition::LocalStats::copy});
    checkDisabled(&partition::LocalOptions::dead, {&partition::LocalStats::dead});
    checkDisabled(&partition::LocalOptions::loads, {&partition::LocalStats::loadElisions});
    checkDisabled(&partition::LocalOptions::selects, {&partition::LocalStats::conditionElisions,
                                                &partition::LocalStats::selectChains, &partition::LocalStats::selectLogic});

    const auto packed = graph.findOperation("packed");
    for (partition::NodeId id = 0; id < schedule.nodes.size(); ++id) {
        const auto& members = schedule.nodes[id].members;
        const auto member = std::ranges::find(members, packed);
        if (member == members.end()) continue;
        optimized.nodes[id].members[member - members.begin()].omit = true;
        require(!emit::verifyLocalPlan(graph, schedule, optimized, 4).empty(),
                "Verifier accepted omission of a published value");
        return;
    }
    throw std::runtime_error("Local fixture has no producer for the published result");
}

void checkLocalCoverage(const Design& design, const Graph& graph, const partition::Schedule& schedule) {
    const auto plan = partition::buildLocalPlan(graph, schedule, {}, 4);
    require(emit::verifyLocalPlan(graph, schedule, plan, 4).empty(), "Valid local coverage plan rejected");
    const auto serial = partition::buildLocalPlan(graph, schedule, {}, 1);
    require(plan.nodes == serial.nodes && plan.byKind == serial.byKind,
            "Thread count changed the extended local rewrite plan");
    const auto stats = [&](partition::NodeKind kind) -> const partition::LocalStats& {
        return plan.byKind.at(static_cast<std::size_t>(kind));
    };
    const auto& comb = stats(partition::NodeKind::Combinational);
    require(comb.knownConstants > 0 && comb.knownMasks > 0 && comb.knownIdentities > 0 && comb.knownSelects > 0,
            "Known zeros and ones did not simplify the directed expressions");
    require(comb.wideSlices >= 4, "Wide bitwise, select, or concat slice was not projected");
    require(comb.aggregateReads > 0, "Array element was not projected from its private constructor");
    require(stats(partition::NodeKind::Write).aggregateWrites > 0, "Array element write did not use direct storage");
    require(stats(partition::NodeKind::Write).cse > 0, "Local fixture did not merge expressions inside the write guard");
    require(stats(partition::NodeKind::Call).cse > 0, "Local fixture did not merge duplicate call argument expressions");

    const auto write = graph.findOperation("source_write");
    const auto position = std::ranges::find_if(schedule.nodes, [&](const partition::Node& node) {
        return std::ranges::find(node.members, write) != node.members.end();
    });
    require(position != schedule.nodes.end(), "Directed write node is missing");
    const auto id = static_cast<partition::NodeId>(position - schedule.nodes.begin());
    const auto& node = plan.nodes[id];
    const auto value = [&](std::string_view op) { return graph.opResults(graph.findOperation(op)).front(); };
    require(node.canonical(value("outside_xor")) != node.canonical(value("guarded_xor")),
            "Common-subexpression elimination crossed the shared write guard");
    require(node.guards && node.guards->runs.size() == 2 && node.guards->deferred.contains(value("guarded_xor")),
            "Private expression no longer belongs to the second write guard");
    require(node.guards->deferred.contains(value("late_sum")) &&
            !node.guards->deferred.contains(value("source_read_late")),
            "The second guard did not separate its calculation from its round-entry state read");

    const auto shape = partition::planShape(design, graph, schedule, 4, 64, false, &plan);
    require(emit::verifyShape(graph, schedule, shape, 4, &plan).empty(), "Valid local coverage shape rejected");
    require(shape.rewrites.writeGroupRuns == 2, "Both shared write guards are required in the emitted fixture");
    const auto& statements = shape.nodes.at(id);
    const auto firstWrite = std::ranges::find(statements, write, &emit::Statement::operation);
    const auto secondWrite = std::ranges::find(statements, graph.findOperation("second_sample_write"),
                                               &emit::Statement::operation);
    const auto savedRead = std::ranges::find(statements, graph.findOperation("source_read_late"),
                                             &emit::Statement::operation);
    require(savedRead < firstWrite && firstWrite < secondWrite && secondWrite != statements.end() &&
            savedRead->code.find_first_not_of(" \r\n\t") != std::string::npos,
            "The second write must use the state captured before the first write in emitted order");

    partition::LocalOptions off;
    off.knownBits = off.wideSlices = off.aggregates = off.effectNodes = false;
    const auto disabled = partition::buildLocalPlan(graph, schedule, off, 4);
    require(disabled.stats.knownConstants == 0 && disabled.stats.knownMasks == 0 &&
            disabled.stats.knownIdentities == 0 && disabled.stats.knownSelects == 0 &&
            disabled.stats.wideSlices == 0 && disabled.stats.aggregateReads == 0 && disabled.stats.aggregateWrites == 0,
            "Disabled known-bit, slice or aggregate rewrite was applied");
    for (const auto kind : {partition::NodeKind::Write, partition::NodeKind::Call})
        require(disabled.byKind.at(static_cast<std::size_t>(kind)).cse == 0,
                "Disabled effect-node rewrite was applied");
}

struct PartialFlatArrayReadCase {
    unsigned row;
    std::string_view packed;
    std::string_view crossLane;
};

constexpr std::array partialFlatArrayReadCases{
    PartialFlatArrayReadCase{1, "8899aabbccddee11223344556677", "ddee11"},
    PartialFlatArrayReadCase{3, "13579bdf2468acabcdef01234567", "68acab"},
    PartialFlatArrayReadCase{4, "0", "0"},
    PartialFlatArrayReadCase{0, "8182838485868710203040506070", "868710"},
    PartialFlatArrayReadCase{2, "fedcba98765432123456789abcde", "543212"},
};

constexpr std::array<std::string_view, 4> arrayReadLanes{"a1", "b2", "c3", "d4"};

struct InnerArrayBoundsCase {
    unsigned row;
    unsigned column;
    std::string_view expected;
};

constexpr std::array innerArrayBoundsCases{
    InnerArrayBoundsCase{0, 0, "a1"},
    InnerArrayBoundsCase{0, 2, "0"},
    InnerArrayBoundsCase{1, 0, "c3"},
    InnerArrayBoundsCase{0, 3, "0"},
    InnerArrayBoundsCase{1, 1, "d4"},
};

void writeReference(const std::filesystem::path& checkpoint, const std::filesystem::path& output,
                    std::string_view name, bool preciseRounds, bool observeNodeCounters) {
    const auto design = LoadJson().loadFile(checkpoint);
    require(design.topGraphs().size() == 1, "Expected one top graph");
    const auto& graph = *design.findGraph(design.topGraphs().front());
    const auto schedule = partition::readSchedule(graph);
    if (name == "r05-termination") {
        writeTerminationReference(design, graph, schedule, output);
        return;
    }
    auto shape = partition::planShape(design, graph, schedule, 4);
    require(emit::verifyShape(graph, schedule, shape, 4).empty(), "Valid shape rejected");
    const bool activityOutputs = name == "activity-outputs";
    const bool activityOutputsBaseline = name == "activity-outputs-baseline";
    const bool checkActivityOutputs = activityOutputs || activityOutputsBaseline;
    if (checkActivityOutputs) {
        require(schedule.cones.activityDrivenOutputs == activityOutputs, "Unexpected output scheduling mode");
        const auto q = graph.findOperation("q");
        require(std::ranges::any_of(schedule.states, [&](const auto& state) {
            return state.declaration == q && state.nba.size() == 3;
        }), "Output fixture did not place all three writes in NBA");
    }
    const bool partialFlatArrayRead = name == "partial-flat-array-read";
    const bool signedIndexRead = name == "signed-index-read";
    const bool innerArrayBounds = name == "inner-array-bounds";
    if (partialFlatArrayRead) {
        const auto plan = partition::buildLocalPlan(graph, schedule, {}, 4);
        require(plan.stats.rowReadsElided == 1 && plan.stats.projectedReads == 1,
                "Cross-lane slice did not project its private flat array read");
    }
    if (signedIndexRead) {
        using wolvrix::lib::transform::simplify::readInBoundsAttr;
        const auto stateBounds = readAttribute<std::vector<int64_t>>(graph, graph.findOperation("rows_read"), readInBoundsAttr);
        const auto arrayBounds = readAttribute<std::vector<int64_t>>(graph, graph.findOperation("array_read"), readInBoundsAttr);
        require(!stateBounds || *stateBounds == std::vector<int64_t>{0}, "Possibly negative state index lost its bounds check");
        require(arrayBounds == std::vector<int64_t>{1}, "Raw sliceArray index lost its in-bounds proof");
    }
    if (name == "local-rewrites") checkLocalRewrites(graph, schedule);
    if (name == "local-coverage") checkLocalCoverage(design, graph, schedule);
    const bool segmentedNodes = name == "segmented-nodes";
    if (segmentedNodes) {
        const auto guardedWrite = graph.findOperation("b_write");
        const auto sum = graph.findOperation("segment_chain_128");
        const auto owner = [&](OperationId op) {
            const auto node = std::ranges::find_if(schedule.nodes, [&](const auto& candidate) {
                return std::ranges::find(candidate.members, op) != candidate.members.end();
            });
            require(node != schedule.nodes.end(), "Expected segmented fixture operation in Compute");
            return static_cast<std::size_t>(node - schedule.nodes.begin());
        };
        const auto compute = owner(sum), write = owner(guardedWrite);
        require(schedule.nodes[compute].members.size() >= 129 &&
                schedule.nodes[write].members.size() > 4, "Fixture did not form both large nodes");
        const auto split = partition::planShape(design, graph, schedule, 4, 4, false, nullptr, false,
                                             emit::defaultActivityWordRegisters,
                                             emit::defaultElidePerfCounters, true);
        require(emit::verifyShape(graph, schedule, split, 4).empty(), "Segmented shape rejected");
        require(split.nodeSegments[compute].ends.size() >= 32 &&
                std::ranges::any_of(split.nodeSegments[compute].fields, [](const auto& field) {
                    return field.find("f54_l_") != std::string::npos;
                }), "Segmented Compute did not carry local values across segments");
        require(split.nodeSegments[write].ends.size() > 1 &&
                std::ranges::any_of(split.nodeSegments[write].fields, [](const auto& field) {
                    return field.find("f54_write_enabled_") != std::string::npos;
                }), "Segmented write did not retain its guard across segments");
    }
    const bool sharedGuards = name == "shared-write-guards" || name == "shared-write-guards-split" ||
                              segmentedNodes;
    if (sharedGuards && !segmentedNodes)
        checkSharedGuardSchedule(graph, schedule, shape, name == "shared-write-guards-split");
    if (name == "large-task") {
        std::size_t tables = 0;
        for (const auto& node : shape.nodes)
            for (const auto& statement : node)
                if (statement.code.find("static constexpr f54_runtime::ArgumentSource") != std::string::npos &&
                    statement.code.find("collectArguments(task_values, task_bases, task_sources, 2001)") != std::string::npos)
                    ++tables;
        require(tables == 3, "Large task fixture did not use three 2001-row static tables");
    }
    if (name == "array-write-batch") {
        std::size_t tableWrites = 0;
        std::size_t irregularWrites = 0;
        for (const auto& node : shape.nodes) {
            for (const auto& statement : node) {
                if (statement.additionalOperations.empty()) continue;
                if (statement.code.find("static constexpr std::size_t write_rows") != std::string::npos)
                    tableWrites += 1 + statement.additionalOperations.size();
                else {
                    require(statement.code.find("__attribute__((noinline))") != std::string::npos &&
                            statement.additionalOperations.size() < 64,
                            "Irregular array-write batch exceeds the function limit");
                    irregularWrites += 1 + statement.additionalOperations.size();
                }
            }
        }
        require(tableWrites >= 4096 && irregularWrites >= 64,
                "Array write fixture did not exercise both regular and irregular paths");
        const auto serial = partition::planShape(design, graph, schedule, 1);
        require(serial.nodes.size() == shape.nodes.size(), "Thread count changed array-write partition");
        for (std::size_t i = 0; i < shape.nodes.size(); ++i) {
            const auto& expected = serial.nodes[i];
            const auto& actual = shape.nodes[i];
            require(expected.size() == actual.size(), "Thread count changed array-write shapes");
            for (std::size_t j = 0; j < actual.size(); ++j)
                require(expected[j].code == actual[j].code && expected[j].operation == actual[j].operation &&
                            expected[j].additionalOperations == actual[j].additionalOperations,
                        "Thread count changed array-write shape code or order");
        }
    }
    if (name == "round-trip") {
        const auto output = [&](std::string_view port) { return graph.valueDef(graph.outputPortValue(port)); };
        const auto expectCopy = [&](std::string_view port, std::string_view inputPort) {
            const auto source = graph.inputPortValue(inputPort);
            const auto value = graph.outputPortValue(port);
            if (value == source) return;
            const auto definition = output(port);
            require(definition && graph.opKind(definition) == grh::op::assign &&
                    graph.opOperands(definition).front() == source, "Projection did not select the original field");
        };
        expectCopy("exact", "b");
        expectCopy("element", "c");
        const auto inside = output("inside");
        require(graph.opKind(inside) == grh::op::sliceStatic &&
                graph.opOperands(inside).front() == graph.inputPortValue("b") &&
                readAttribute<int64_t>(graph, inside, "sliceStart") == 16, "Concat slice did not use a field-relative offset");
        require(!graph.findOperation("slice_source") && !graph.findOperation("array_source"),
                "Projection-only assembly survived");
        require(graph.opKind(output("selected")) == grh::op::mux && !graph.findOperation("wide_mux"),
                "The narrow mux did not replace its private wide source");
        require(graph.opKind(output("visible")) == grh::op::mux && graph.opKind(output("visible_slice")) == grh::op::sliceStatic,
                "The visible wide mux and its slice were not retained");
        require(graph.opKind(output("equal")) == grh::op::bitAnd && graph.opKind(output("different")) == grh::op::bitOr,
                "Whole-value comparisons did not reduce over corresponding fields");
    }
    if (name == "guarded-construction") {
        require(shape.rewrites.elementConcats == 1 && shape.rewrites.elementConversions == 1,
                "Packed array views did not receive element storage");
        require(shape.rewrites.guardedValues == 1, "Private wide payload was not moved into the write guard");
        const auto write = graph.findOperation("guard_write");
        const auto payload = graph.findOperation("guard_payload");
        require(std::ranges::any_of(shape.nodes, [&](const auto& node) {
            return std::ranges::any_of(node, [&](const auto& statement) {
                const auto guard = statement.code.find("{\n");
                const auto construction = statement.code.find("unsigned _BitInt(256)");
                const auto loop = statement.code.find("for (");
                return statement.operation == write &&
                       statement.code.starts_with("if (") &&
                       loop != std::string::npos && guard < construction && construction < loop;
            });
        }), "Wide payload construction is outside the write guard");
        require(std::ranges::none_of(shape.nodes, [&](const auto& node) {
            return std::ranges::any_of(node, [&](const auto& statement) {
                return statement.operation == payload && statement.code.find_first_not_of(" \t\r\n") != std::string::npos;
            });
        }), "Wide payload is also constructed before the write guard");
    }
    if (!shape.nodes.empty()) {
        shape.nodeGates.front().clear();
        require(!emit::verifyShape(graph, schedule, shape, 4).empty(), "Missing event gate accepted");
    }
    if (name == "schedule") {
        const auto q = graph.findOperation("reg_q");
        require(std::ranges::any_of(schedule.states, [&](const auto& state) {
            return state.declaration == q && state.nba.size() == 3;
        }), "Interleaved writes did not enter NBA");
    }
    if (name == "exchange")
        require(std::ranges::count_if(schedule.states, [](const auto& state) { return !state.nba.empty(); }) == 1,
                "Exchange did not peel exactly one state into NBA");
    const bool publishMasks = name == "publish-masks";
    auto publicationNode = partition::noNode;
    if (publishMasks) {
        const auto combined = graph.findValue("publish_combined_value");
        require(static_cast<bool>(combined), "Missing combined publication value");
        const auto first = graph.findValue("publish_first_value");
        const auto second = graph.findValue("publish_second_value");
        const auto combinedNode = graph.valueDef(combined);
        const auto firstNode = graph.valueDef(first);
        const auto secondNode = graph.valueDef(second);
        const auto owner = [&](OperationId operation) {
            const auto found = std::ranges::find_if(schedule.nodes, [&](const auto& node) {
                return std::ranges::find(node.members, operation) != node.members.end();
            });
            return found == schedule.nodes.end() ? partition::noNode :
                static_cast<partition::NodeId>(found - schedule.nodes.begin());
        };
        require(owner(firstNode) == owner(secondNode) && owner(firstNode) != owner(combinedNode),
                "Two values are not published by one node to the same downstream node");
        publicationNode = owner(combinedNode);
        require(publicationNode != partition::noNode, "Publication producer is absent from the schedule");
        const auto published = std::ranges::find_if(schedule.boundaries, [&](const auto& boundary) {
            return boundary.value == combined;
        });
        require(published != schedule.boundaries.end() && published->consumers.size() == 640,
                "High-fanout publication does not have 640 reader nodes");
        std::set<std::size_t> words;
        for (const auto consumer : published->consumers) {
            const auto position = std::ranges::find(schedule.compute, consumer);
            require(position != schedule.compute.end(), "Reader node is absent from Compute order");
            words.insert(static_cast<std::size_t>(position - schedule.compute.begin()) / 64);
        }
        require(words.size() > 8, "High-fanout readers span fewer than nine activity words");
        const auto& publications = shape.nodes.at(publicationNode);
        require(std::ranges::any_of(publications, [&](const auto& statement) {
            return statement.operation == combinedNode &&
                   statement.code.find("if (change_mask != 0) {\nactivateValue(") != std::string::npos;
        }), "High-fanout value table is not guarded by its change mask");
        const auto inlineNode = owner(firstNode);
        const auto& inlinePublications = shape.nodes.at(inlineNode);
        require(std::ranges::count_if(inlinePublications, [&](const auto& statement) {
            return (statement.operation == firstNode || statement.operation == secondNode) &&
                   statement.code.find(" |= change_mask & ") != std::string::npos &&
                   statement.code.find("if (change_mask") == std::string::npos;
        }) == 2, "Low-fanout value publications are not branchless");
        const auto data = graph.findValue("publish_data_value");
        const auto mask = graph.findValue("publish_mask_value");
        const auto dataOp = graph.valueDef(data);
        const auto maskOp = graph.valueDef(mask);
        const auto sharedNode = owner(dataOp);
        require(sharedNode != partition::noNode && sharedNode == owner(maskOp),
                "Shared-row values are not published by one producer");
        const auto fallback = [&](ValueId value) {
            const auto position = std::ranges::find(schedule.boundaries, value, &partition::Boundary::value);
            require(position != schedule.boundaries.end() && position->consumers.size() == 640,
                    "Shared-row value does not have 640 reader nodes");
            return shape.activity.values.at(position - schedule.boundaries.begin()).fallback;
        };
        const auto row = fallback(data);
        require(row != partition::noNode && row == fallback(mask), "Identical activity tables have different indexes");
        const auto flag = "f54_value_changed_" + std::to_string(row);
        const auto& sharedPublications = shape.nodes.at(sharedNode);
        require(std::ranges::count_if(sharedPublications, [&](const auto& statement) {
            return (statement.operation == dataOp || statement.operation == maskOp) &&
                   statement.code.find(flag + " |= change_mask != 0;") != std::string::npos &&
                   statement.code.find("activateValue(") == std::string::npos;
        }) == 2, "Shared-row publications do not accumulate both masks");
        const auto& epilogue = shape.nodeEpilogues.at(sharedNode);
        const auto activation = epilogue.find("activateValue(");
        require(activation != std::string::npos && epilogue.find("activateValue(", activation + 1) == std::string::npos &&
                epilogue.find("if (" + flag + ") {\nactivateValue(") != std::string::npos,
                "Shared-row activity is not published once under its combined mask");
    }
    const bool clocksAndSd = name == "r05-clocks-sd";
    const bool memory = name == "r05-memory";
    const bool stateChange = name == "state-write-change";
    const bool memoryChange = name == "state-write-memory";
    const bool wordDispatch = name == "word-dispatch";
    const bool registerChain = name == "round-register-chain";
    const bool eventChain = name == "round-event-chain";
    const bool fixedPoint = name == "fixed-point";
    const bool decoder = name == "decoder-families" || name == "decoder-families-baseline";
    const bool directedRounds = stateChange || memoryChange || wordDispatch || registerChain || eventChain;
    const bool observeRounds = directedRounds || fixedPoint;
    const bool observeCompute = observeNodeCounters &&
        (wordDispatch || registerChain || eventChain || fixedPoint || activityOutputs);
    const bool observeWrites = observeNodeCounters && wordDispatch;
    const auto probes = clocksAndSd || memory ? std::vector<std::string>{} : stateNames(graph);
    using RepeatPolicy = ScheduleInterpreter::RepeatPolicy;
    const auto primaryPolicy = preciseRounds ? RepeatPolicy::Publications : RepeatPolicy::StateChanges;
    const auto comparisonPolicy = preciseRounds ? RepeatPolicy::StateChanges : RepeatPolicy::Publications;
    ScheduleInterpreter oracle(design, graph, schedule, probes, false, 256, primaryPolicy);
    std::optional<ScheduleInterpreter> comparison;
    std::ofstream roundTrace;
    if (observeRounds) {
        comparison.emplace(design, graph, schedule, probes, false, 256, comparisonPolicy);
        roundTrace.open(output / "round-activity.tsv");
        roundTrace << "policy\teval\tedge\tround\texecutions\tforward_state_reader\tforward_state_writer\t"
                      "forward_comb_to_write\tbackward_state_reader\tbackward_state_writer\tbackward_comb_to_write\t"
                      "backward_other\tstate_changed\tevent_resample\tnba_changed\n";
    }
    grhsim_test::Oracle graphOracle(graph, probes, nullptr, false, &design);
    std::uint32_t sdAddress = 0;
    if (clocksAndSd) {
        oracle.setDpiCallback([&](std::string_view symbol, std::span<const slang::SVInt> args) {
            if (symbol == "sd_setaddr") {
                sdAddress = static_cast<std::uint32_t>(args[0].getRawPtr()[0]);
                return std::vector<slang::SVInt>{};
            }
            require(symbol == "sd_read", "Unexpected ClockGate/SD DPI callback");
            const auto data = std::uint32_t{0x81abcde0} + sdAddress;
            sdAddress += 4;
            return std::vector{slang::SVInt(32, data, false)};
        });
    }
    if (name == "latch-transparent") {
        const auto operations = graph.operations();
        require(std::ranges::count_if(operations, [&](OperationId operation) {
            return graph.opKind(operation) == wolvrix::lib::transform::simplify::fixedPoint;
        }) == 1, "Latch feedback did not form one fixed-point unit");
    }
    if (fixedPoint || decoder) {
        require(std::ranges::any_of(graph.operations(), [&](OperationId operation) {
            return graph.opKind(operation) == wolvrix::lib::transform::simplify::fixedPoint;
        }), "Expected a fixed-point unit in the directed fixture");
    }
    const bool reinitialize = decoder || checkActivityOutputs;
    if (!clocksAndSd && !memory)
        writeHarness(graph, output, observeRounds && observeNodeCounters, observeCompute, observeWrites,
                     !observeNodeCounters, reinitialize);
    std::ofstream inputs(output / "inputs.txt");
    std::ofstream expected(output / "expected.txt", std::ios::binary);
    uint64_t random = 417;
    const auto next = [&] { random ^= random << 13; random ^= random >> 7; random ^= random << 17; return random; };
    const std::size_t steps = stateChange ? 2 * stateWriteCases.size() : memoryChange ? 2 * memoryWriteCases.size() :
                              publishMasks ? publishMaskCases.size() : wordDispatch ? wordDispatchCases.size() :
                              registerChain ? registerChainCases.size() : eventChain ? eventChainCases.size() :
                              sharedGuards ? sharedGuardCases.size() : partialFlatArrayRead ? 2 * partialFlatArrayReadCases.size() :
                              signedIndexRead ? arrayReadLanes.size() : innerArrayBounds ? innerArrayBoundsCases.size() :
                              checkActivityOutputs ? 2 * activityOutputCases.size() : 32;
    const auto computeExecutions = [&](const ScheduleInterpreter& interpreter) {
        std::size_t count = 0;
        for (const auto node : schedule.compute) count += interpreter.executions(node);
        return count;
    };
    unsigned sharedA = 0x12, sharedB = 0x34, sharedMasked = 0xa5, other0 = 100, other1 = 101;
    std::array<unsigned, sharedGuardFillerCount> sharedFillers{};
    for (unsigned i = 0; i < sharedFillers.size(); ++i) sharedFillers[i] = i;
    unsigned localSource = 0x12, firstSample = 0, secondSample = 0, guarded = 0, outside = 0;
    unsigned firstHeld = 0, secondHeld = 0;
    bool previousClock = false;
    std::optional<ScheduleInterpreter> resetOracle;
    for (std::size_t step = 0; step < steps; ++step) {
        if (reinitialize && step == 16)
            resetOracle.emplace(design, graph, schedule, probes, false, 256, primaryPolicy);
        auto& evaluationOracle = resetOracle ? *resetOracle : oracle;
        Inputs directedInputs;
        if (stateChange) {
            const auto& row = stateWriteCases[step / 2];
            directedInputs = {{"clock0", step % 2}, {"clock1", step % 2},
                              {"enable0", row.enable0}, {"enable1", row.enable1}, {"index", row.index},
                              {"low0", row.low0}, {"low1", row.low1}, {"high0", row.high0}, {"high1", row.high1},
                              {"low_mask", row.lowMask}, {"high_mask", row.highMask}};
        } else if (memoryChange) {
            const auto& row = memoryWriteCases[step / 2];
            directedInputs = {{"c0", step % 2}, {"c1", step % 2},
                              {"a0", row.address}, {"a1", row.address}, {"readAddr", row.address},
                              {"d0", row.data0}, {"d1", row.data1}, {"e0", row.enable0}, {"e1", row.enable1}};
        } else if (wordDispatch) {
            const auto& row = wordDispatchCases[step];
            directedInputs = {{"clk", row.clock}, {"data", row.data}, {"en", 1}, {"mask", 0xff}};
        } else if (registerChain || eventChain) {
            const auto& row = registerChain ? registerChainCases[step] : eventChainCases[step];
            directedInputs = {{"clk", row.clock}, {"data", row.data}};
        } else if (sharedGuards) {
            const auto& row = sharedGuardCases[step];
            directedInputs = {{"clk", row.clock}, {"en", row.enable}, {"other_en", row.otherEnable},
                              {"data", row.data}, {"mask", row.mask}};
        } else if (partialFlatArrayRead) {
            const auto row = partialFlatArrayReadCases[step / 2].row;
            directedInputs = {{"clk", step % 2}, {"row", row}, {"projection_row", row}};
        } else if (signedIndexRead) {
            directedInputs = {{"index", step}, {"values", 0xd4c3b2a1}};
        } else if (innerArrayBounds) {
            const auto& row = innerArrayBoundsCases[step];
            directedInputs = {{"row", row.row}, {"column", row.column}, {"values", 0xd4c3b2a1}};
        } else if (checkActivityOutputs) {
            const auto& row = activityOutputCases[step % activityOutputCases.size()];
            directedInputs = {{"clk", row.clock}, {"reset", row.reset}, {"data", row.data},
                              {"override_write", row.overrideWrite}};
        }
        Inputs stimulus;
        inputs << step;
        const auto sample = [&](const std::string& port, ValueId value) {
            const auto width = graph.valueWidth(value);
            uint64_t sample = 0;
            if (!directedInputs.empty()) {
                sample = directedInputs.at(port);
            } else if (name == "exchange") {
                sample = port == "clk" ? step % 2 : 1;
            } else if (name == "large-task") {
                if (port == "clk") sample = step % 2;
                else if (port == "en") sample = step < 12 || step >= 20;
                else sample = next();
            } else if (name == "array-write-batch") {
                if (port == "clk") sample = step % 2;
                else if (port == "en0") sample = step < 16;
                else if (port == "en1") sample = step % 8 < 4;
                else if (port == "data0") sample = step * 13 + 1;
                else if (port == "data1") sample = step * 17 + 2;
                else if (port == "row") sample = step / 2 % 8;
                else if (port == "column") sample = step / 2 % 10;
                else if (port == "mask") sample = step / 4 % 3 == 0 ? 0 : step / 4 % 3 == 1 ? 0x0f : 0xf0;
            } else if (name == "round-trip" || name == "round-trip-baseline") {
                if (port == "select") sample = step % 2;
                else if (step % 3 == 0) sample = step * 0x1000101;
                else sample = next();
            } else if (name == "array-reads" || name == "array-reads-baseline") {
                if (port == "clk") sample = step % 2;
                else if (port == "index") sample = step / 2 % 4;
                else if (port == "select") sample = (step / 4) % 2;
                else sample = next();
            } else if (decoder) {
                constexpr std::array denseValues{0, 1, 2, 8, 31, 7, 1, 0};
                constexpr std::array sparseValues{0, 2, 5, 3, 8, 24, 2, 31};
                const auto phase = (step / 2) % denseValues.size();
                if (port == "clk") sample = step % 2;
                else if (port == "reset") sample = phase == 4;
                else if (port == "dense") sample = denseValues[phase];
                else if (port == "sparse") sample = sparseValues[phase];
                else sample = 0x40 + step;
            } else if (name == "guarded-construction") {
                if (port == "clk") sample = step % 2;
                else if (port == "en") sample = step / 2 % 3 != 0;
                else if (port == "index") sample = step / 2 % 5;
                else sample = next();
            } else if (name == "local-rewrites") {
                const auto pattern = step / 2;
                if (port == "clk") sample = step % 2;
                else if (port == "en") sample = 1;
                else if (port == "data") sample = pattern % 8;
                else if (port == "control") sample = pattern % 4 < 2 ? (pattern + 7) % 8 : (pattern + 3) % 8;
                else if (port == "flag") sample = (pattern / 2) % 2;
                else if (port == "a") sample = 0xf8 + pattern;
                else if (port == "b") sample = pattern % 2 ? 0xf8 + pattern : 0xa4;
                else if (port == "c") sample = 0x87;
                else throw std::invalid_argument("Unexpected local rewrite input " + port);
            } else if (name == "local-coverage") {
                const auto cycle = step / 2;
                if (port == "clk") sample = step % 2;
                else if (port == "en") sample = cycle % 4 != 1;
                else if (port == "other_en") sample = cycle % 4 != 2;
                else if (port == "index") sample = cycle % 4;
                else sample = next();
            } else if (name == "schedule") {
                if (port == "clk") sample = step % 2;
                else if (port == "other_clk") sample = step % 4 >= 3;
                else if (port == "reset") sample = step == 3 || step == 9 || step == 20;
                else if (port == "en") sample = step < 12 || step >= 16;
                else if (port == "data") sample = step < 16 ? 17 : 51;
                else if (port == "mask") sample = step < 16 ? 0xf0 : 0x0f;
                else if (port == "index") sample = step / 4 % 4;
            } else if (name == "activity-words") {
                if (port == "clk") sample = step % 4 >= 2;
                else if (port == "other_clk") sample = step % 6 >= 4;
                else if (port == "en") sample = step < 16 || step >= 20;
                else if (port == "data") sample = step < 7 ? 0x3c : step < 13 ? 0xa5 : 0x91;
                else if (port == "chain_mask") sample = step < 9 ? 0x01 : 0x80;
            } else if (publishMasks) {
                const auto& row = publishMaskCases[step];
                if (port == "clk") sample = step % 2;
                else if (port == "en") sample = row.enable;
                else if (port == "a") sample = row.a;
                else if (port == "b") sample = row.b;
                else if (port == "c") sample = row.c;
                else if (port == "shared_data_in") sample = row.data ^ 0xffu;
                else if (port == "shared_mask_in") sample = row.mask ^ 0xffu;
            } else if (name == "latch-transparent") {
                if (port == "clk") sample = step % 2;
                else if (port == "en") sample = step == 1 || step == 5;
                else if (port == "data") sample = step == 1 ? 0x3c : step == 5 ? 0xd2 : 0x4e;
                else if (port == "mask") sample = step == 1 ? 0x0f : 0xf0;
                else if (port == "force") sample = step == 1;
            } else if (clocksAndSd) {
                if (port == "clk") sample = step % 4 == 1 || step % 4 == 2;
                else if (port == "enable") sample = step >= 1 && step < 7;
                else if (port == "enable_next") sample = step >= 4 && step < 14;
                else if (port == "test_enable") sample = step >= 10 && step < 17;
                else if (port == "reset") sample = step == 2 || step == 3 || step == 18 || step == 19;
                else if (port == "sd_set") sample = step < 10 || step >= 15;
                else if (port == "sd_read_enable") sample = step % 8 < 5;
                else if (port == "sd_addr") sample = 0x80000000u + static_cast<std::uint32_t>(step) * 4u;
                else throw std::invalid_argument("Unexpected ClockGate/SD input " + port);
            } else if (memory) {
                const auto cycle = step / 2;
                if (port == "clk") sample = step % 2;
                else if (port == "en0") sample = cycle < 6 || cycle >= 9;
                else if (port == "en1") sample = cycle < 6 || cycle >= 12;
                else if (port == "a0" || port == "read0") sample = cycle % 4;
                else if (port == "a1") sample = cycle % 4 < 2 ? cycle % 4 : (cycle + 1) % 4;
                else if (port == "read1") sample = (cycle + 1) % 4;
                else if (port == "mask0") sample = cycle % 4 == 0 ? 7 : 5;
                else if (port == "mask1") sample = cycle % 4 == 0 ? 6 : 3;
                else if (port.size() == 3 && port[0] == 'd')
                    sample = 0x81000000u + 0x00100000u * static_cast<unsigned>(port[1] - '0') +
                        0x00010000u * static_cast<unsigned>(port[2] - '0') + cycle * 3 + 1;
                else throw std::invalid_argument("Unexpected memory input " + port);
            } else if (name == "very-wide" || name == "over-bitint-limit") {
                if (port == "index") sample = step * 11;
                else if (port == "offset") sample = step * 3;
                else sample = step % 2 ? UINT64_MAX : next();
            } else if (width == 1) sample = (next() >> (step % 63)) & 1u;
            else if (step % 8 == 1) sample = UINT64_MAX;
            else if (step % 8 != 0) sample = next();
            if (width < 64) sample &= (uint64_t{1} << width) - 1;
            inputs << ' ' << sample;
            stimulus.emplace(port, sample);
        };
        for (const auto& port : graph.inputPorts()) sample(port.name, port.value);
        for (const auto& port : graph.inoutPorts()) sample(port.name, port.in);
        inputs << '\n';
        expected << "@eval " << step << '\n';
        const auto before = publishMasks ? oracle.executions(publicationNode) : 0;
        const auto computeBefore = observeCompute || wordDispatch ? computeExecutions(evaluationOracle) : 0;
        grhsim_test::Observation result;
        try {
            result = evaluationOracle.eval(stimulus);
        } catch (const std::runtime_error& error) {
            if (name != "oscillating" || std::string_view(error.what()).find("fixed-point unit did not converge") == std::string_view::npos) throw;
            expected << "@error fixed-point unit did not converge\n";
            return;
        }
        require(name != "oscillating", "Oscillating fixture unexpectedly converged");
        if (comparison) {
            const auto other = comparison->eval(stimulus);
            const auto& stateChangeResult = preciseRounds ? other : result;
            const auto& publicationResult = preciseRounds ? result : other;
            const auto& stateChangeOracle = preciseRounds ? *comparison : oracle;
            const auto& publicationOracle = preciseRounds ? oracle : *comparison;
            const auto clockPort = stateChange ? "clock0" : memoryChange ? "c0" : "clk";
            const bool clock = !fixedPoint && stimulus.at(clockPort) != 0;
            const auto edge = fixedPoint || clock == previousClock ? "steady" : clock ? "rising" : "falling";
            writeRoundActivity(roundTrace, "state", step, edge, stateChangeOracle);
            writeRoundActivity(roundTrace, "publication", step, edge, publicationOracle);
            require(other.outputs == result.outputs && other.states == result.states &&
                    other.effects == result.effects, "Observable round behavior changed at step " + std::to_string(step));
            previousClock = clock;

            if (registerChain || eventChain) {
                const auto& row = registerChain ? registerChainCases[step] : eventChainCases[step];
                require(stateChangeResult.rounds.size() == row.stateChangeRounds &&
                        publicationResult.rounds.size() == row.publicationRounds,
                        "Unexpected register-chain rounds at step " + std::to_string(step));
                require(exactlyEqual(slang::SVInt::fromString(result.outputs.at("out")), slang::SVInt(8, row.output, false)),
                        "Register chain did not sample the round-entry value at step " + std::to_string(step));
                const auto& first = publicationOracle.roundActivity().front();
                if (step == 3) {
                    require(first.forwardCombinationalToWrite == 1 &&
                            (registerChain ? first.backwardStateReaders == 1 : first.eventResample),
                            "Register chain lost the expected publication direction");
                } else if (edge == std::string_view("falling")) {
                    require(first.executions == 0, "Falling edge executed a supernode");
                }
            } else if (stateChange || memoryChange) {
                const auto rounds = stateChange ? stateWriteCases[step / 2].rounds : memoryWriteCases[step / 2].rounds;
                require(stateChangeResult.rounds.size() == (step % 2 ? rounds : 1), "Unexpected baseline schedule rounds");
            } else if (fixedPoint) {
                require(result.rounds.size() == 1 && other.rounds.size() == 1,
                        "A fixed-point unit extended outer evaluation");
            }
        }
        if (name == "local-coverage") {
            std::string expectedCalls;
            if (step % 2 != 0) {
                const auto bits = static_cast<unsigned>(stimulus.at("data") ^ stimulus.at("salt"));
                const auto old = localSource;
                outside = bits;
                if (stimulus.at("en")) {
                    localSource = bits;
                    firstSample = old;
                    const auto argument = (bits + bits) & 0xff;
                    firstHeld = (17 * 131 + argument) & 0xff;
                    expectedCalls += "DPI first_dpi " + std::to_string(argument) + '\n';
                }
                if (stimulus.at("other_en")) {
                    guarded = bits;
                    secondSample = (old + bits) & 0xff;
                    const auto argument = (firstHeld + bits) & 0xff;
                    secondHeld = (17 * 131 + argument) & 0xff;
                    expectedCalls += "DPI second_dpi " + std::to_string(argument) + '\n';
                }
            }
            require(effectsText(graph, result.effects) == expectedCalls,
                    "Unexpected arguments, count or order in local calls");
            const auto checkByte = [&](std::string_view name, unsigned byte) {
                require(exactlyEqual(slang::SVInt::fromString(result.outputs.at(std::string(name))),
                                     slang::SVInt(8, byte, false)),
                        "Unexpected local output " + std::string(name) + " at step " + std::to_string(step));
            };
            checkByte("first_sample_out", firstSample);
            checkByte("second_sample_out", secondSample);
            checkByte("guarded_out", guarded);
            checkByte("outside_out", outside);
            checkByte("first_dpi_held", firstHeld);
            checkByte("second_dpi_held", secondHeld);
        }
        if (sharedGuards) {
            const auto& row = sharedGuardCases[step];
            const auto rising = row.clock && (step == 0 || !sharedGuardCases[step - 1].clock);
            if (rising && row.enable) {
                sharedB = sharedA ^ row.data;
                sharedA = row.data ^ 0xffu;
                sharedMasked = (sharedMasked & ~row.mask) | (row.data & row.mask);
                sharedFillers.fill(row.data);
            }
            if (rising && row.otherEnable) other0 = other1 = row.data;
            const auto outputEquals = [&](const std::string& port, unsigned value) {
                require(exactlyEqual(slang::SVInt::fromString(result.outputs.at(port)), slang::SVInt(8, value, false)),
                        "Unexpected " + port + " in shared guard step " + std::to_string(step));
            };
            outputEquals("b_out", sharedB);
            outputEquals("masked_out", sharedMasked);
            outputEquals("shared_data_out", row.data ^ 0xffu);
            outputEquals("other_0_out", other0);
            outputEquals("other_1_out", other1);
            for (unsigned i = 0; i < sharedFillers.size(); ++i)
                outputEquals("filler_" + std::to_string(i) + "_out", sharedFillers[i]);
        }
        if (publishMasks) {
            const auto& row = publishMaskCases[step];
            require(oracle.executions(publicationNode) - before == row.evaluates,
                    "Unexpected high-fanout producer execution");
            require(std::ranges::all_of(result.outputs, [&](const auto& port) {
                const auto expectedValue = slang::SVInt(8,
                    port.first.starts_with("shared_out_") ? row.sharedStored : row.stored, false);
                return exactlyEqual(slang::SVInt::fromString(port.second), expectedValue);
            }), "Unexpected sampled high-fanout value");
        }
        if (name == "latch-transparent") {
            const auto graphResult = graphOracle.eval(stimulus);
            require(graphResult.outputs == result.outputs && graphResult.states == result.states &&
                    graphResult.effects == result.effects, "Latch graph and schedule interpreters disagree");
            const auto masked = step == 0 ? "a5" : step < 5 ? "ac" : "dc";
            const auto sampled = step == 0 ? "0" : masked;
            const auto feedback = step == 0 ? "0" : "1";
            require(bitsHex(result.outputs.at("masked")) == masked && bitsHex(result.outputs.at("q")) == sampled,
                    "Masked latch or same-posedge register sample differs from expected value");
            require(bitsHex(result.outputs.at("feedback")) == feedback && bitsHex(result.outputs.at("q_feedback")) == feedback,
                    "Self-dependent latch or same-posedge register sample differs from expected value");
        }
        const auto effects = effectsText(graph, result.effects);
        if (name == "activity-words" && (step == 2 || step == 6)) {
            // Between these rising edges the DPI enable and argument stay constant.
            // The second call depends on the first call reactivating its own slot.
            require(effects.find("DPI foreign 60\n") != std::string::npos,
                    "Event-gated DPI call did not rearm itself");
        }
        expected << effects;
        if (wordDispatch) {
            const auto& row = wordDispatchCases[step];
            const auto rounds = preciseRounds ? row.publicationRounds : row.stateChangeRounds;
            const auto executions = computeExecutions(evaluationOracle) - computeBefore;
            require(result.rounds.size() == rounds && executions == row.executions,
                    "Unexpected rounds or Compute executions in word-dispatch step " + std::to_string(step));
            if (step + 1 == wordDispatchCases.size()) {
                require(bitsHex(result.rounds[0].at("mirror")) == "0" &&
                        bitsHex(result.rounds[0].at("q")) == "c3" &&
                        bitsHex(result.rounds[1].at("mirror")) == "c3",
                        "Backward activity did not update the mirror in the following round");
            }
        }
        if (observeRounds && observeNodeCounters) expected << "@rounds " << result.rounds.size() << '\n';
        if (observeCompute) {
            const auto executions = computeExecutions(evaluationOracle) - computeBefore;
            const auto activityStep = step % activityOutputCases.size();
            if (activityOutputs && (activityStep == 1 || activityStep == 3 || activityStep == 8))
                require(executions == 0, "An unchanged evaluation reran Compute in the output fixture");
            expected << "@compute " << executions << '\n';
        }
        if (observeWrites) {
            const auto writes = wordDispatchCases[step].writes;
            expected << "@writes " << writes << ' ' << writes << '\n';
        }
        if (stateChange && step % 2) {
            const auto& row = stateWriteCases[step / 2];
            auto expectedArray = slang::SVInt(130, row.low, false);
            expectedArray.set(129, 128, slang::SVInt(2, row.high, false));
            require(exactlyEqual(slang::SVInt::fromString(result.outputs.at("array_value")), expectedArray),
                    "Unexpected array element after ordered writes");
            require(exactlyEqual(slang::SVInt::fromString(result.outputs.at("scalar_value")), slang::SVInt(8, row.scalar, false)),
                    "Unexpected scalar after ordered writes");
        }
        if (memoryChange) {
            const auto& row = memoryWriteCases[step / 2];
            const auto data = step % 2 ? row.after : row.before;
            require(exactlyEqual(slang::SVInt::fromString(result.outputs.at("y")), slang::SVInt(8, data, false)),
                    "Unexpected memory element after ordered writes");
        }
        const auto expectRead = [&](const std::string& port, std::string_view bits) {
            require(bitsHex(result.outputs.at(port)) == bits,
                    std::string(name) + " has unexpected " + port + " at step " + std::to_string(step));
        };
        if (partialFlatArrayRead) {
            const auto& row = partialFlatArrayReadCases[step / 2];
            expectRead("packed_row", row.packed);
            expectRead("cross_lane", step % 2 ? row.crossLane :
                       step ? partialFlatArrayReadCases[step / 2 - 1].crossLane : "0");
        } else if (signedIndexRead) {
            expectRead("state_value", step < 2 ? arrayReadLanes[step] : "0");
            expectRead("array_value", arrayReadLanes[step]);
        } else if (innerArrayBounds) {
            expectRead("array_value", innerArrayBoundsCases[step].expected);
        } else if (checkActivityOutputs) {
            const auto& row = activityOutputCases[step % activityOutputCases.size()];
            const auto shared = row.data ^ 0xa5u;
            const auto check = [&](const std::string& port, const slang::SVInt& bits) {
                require(exactlyEqual(slang::SVInt::fromString(result.outputs.at(port)), bits),
                        "Unexpected " + port + " at output activity step " + std::to_string(step));
            };
            check("passthrough", slang::SVInt(8, row.data, false));
            check("clock_level", slang::SVInt(1, row.clock, false));
            check("shared", slang::SVInt(8, shared, false));
            check("shared_alias", slang::SVInt(8, shared, false));
            check("register_value", slang::SVInt(8, row.stored, false));
            check("settled", slang::SVInt(8, row.stored ^ 0xa5u, false));
            auto wide = slang::SVInt::fromString("80'hcafeface012345000000");
            wide.set(23, 0, slang::SVInt(24, (row.data << 16u) | (row.stored << 8u) | shared, false));
            check("wide", wide);
            auto array = slang::SVInt(160, 0, false);
            array.set(79, 0, wide);
            array.set(159, 80, wide);
            check("array", array);
        } else if (decoder) {
            for (const auto key : decoderDenseKeys)
                expectRead("dense_" + std::to_string(key), stimulus.at("dense") == key ? "1" : "0");
            for (const auto key : decoderSparseKeys)
                expectRead("sparse_" + std::to_string(key), stimulus.at("sparse") == key ? "1" : "0");
        }
        for (const auto& [port, bits] : result.outputs) expected << "@output " << port << '=' << bitsHex(bits) << '\n';
        expected << "@state\n";
        for (const auto& [state, bits] : result.states) expected << state << '=' << bitsHex(bits) << '\n';
        expected << "@end\n";
    }
    if (observeWrites || (decoder && observeNodeCounters)) {
        std::ofstream executions(output / "node-executions.txt");
        for (std::size_t node = 0; node < schedule.nodes.size(); ++node)
            executions << (resetOracle ? resetOracle->executions(node) : oracle.executions(node)) << '\n';
        require(static_cast<bool>(executions), "Could not write expected per-node execution counts");
    }
}

} // namespace

int main(int argc, char** argv) {
    try {
        if (argc == 3 && std::string_view(argv[1]) == "fixtures") writeFixtures(argv[2]);
        else if (argc >= 5 && argc <= 7 && std::string_view(argv[1]) == "compare") {
            const std::string_view continuation = argc >= 6 ? argv[5] : "legacy";
            require(continuation == "legacy" || continuation == "precise", "Unknown round continuation");
            const std::string_view counters = argc == 7 ? argv[6] : "counters";
            require(counters == "counters" || counters == "no-counters", "Unknown counter observation mode");
            writeReference(argv[2], argv[3], argv[4], continuation == "precise", counters == "counters");
        } else {
            throw std::invalid_argument("Usage: grhsim-emit-reference fixtures DIR | "
                                        "compare CHECKPOINT OUTPUT CASE [legacy|precise] [counters|no-counters]");
        }
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
