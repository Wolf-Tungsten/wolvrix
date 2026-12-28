#pragma once

#include "core/attributes.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "slang/numeric/SVInt.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <ranges>
#include <stdexcept>

namespace grhsim_test {

using namespace wolvrix::lib::core;
namespace grh = wolvrix::lib::dialect::grh;
namespace trace_dialect = wolvrix::lib::dialect::grhsim;

inline void requireTrace(bool condition, std::string_view message) {
    if (!condition) throw std::runtime_error(std::string(message));
}

inline std::string identifier(std::string_view text) {
    std::string result;
    for (const unsigned char ch : text)
        result += std::isalnum(ch) || ch == '_' ? static_cast<char>(ch) : '_';
    if (result.empty() || std::isdigit(static_cast<unsigned char>(result.front()))) result.insert(0, "n_");
    return result;
}

inline std::string bitsHex(std::string_view literal) {
    auto bits = slang::SVInt::fromString(literal);
    bits.setSigned(false);
    bits.flattenUnknowns();
    auto hex = bits.toString(slang::LiteralBase::Hex, false, bits.getBitWidth());
    hex.erase(std::remove(hex.begin(), hex.end(), '_'), hex.end());
    const auto first = hex.find_first_not_of('0');
    return first == std::string::npos ? "0" : hex.substr(first);
}

inline std::string arrayCell(std::string member, std::span<const int64_t> shape, std::size_t flat) {
    std::vector<std::size_t> indices;
    for (const auto extent : std::views::reverse(shape)) {
        indices.push_back(flat % extent);
        flat /= extent;
    }
    for (const auto index : std::views::reverse(indices))
        member += "[" + std::to_string(index) + "]";
    return member;
}

inline void writeHarness(const Graph& graph, const std::filesystem::path& directory, bool observeRounds,
                  bool observeCompute, bool observeWrites, bool expectCountersDisabled, bool reinitialize,
                  bool observeEval = false, std::string_view inspectInternals = {}) {
    const auto model = identifier(graph.symbol());
    std::ofstream out(directory / "driver.cpp");
    if (inspectInternals.empty()) {
        out << "#include \"grhsim_" << model << ".hpp\"\n";
    } else {
        out << "#include <array>\n#include <cstdint>\n#include <cstdio>\n#include <memory>\n#include <string>\n"
            << "#define private public\n#include \"grhsim_" << model << ".hpp\"\n#undef private\n"
            << "#include \"grhsim_" << model << "_internal.hpp\"\n";
    }
    out << "#include <cstdint>\n#include <cstdio>\n#include <exception>\n#include <fstream>\n"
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
        requireTrace(widths == std::vector<int64_t>{8}, "Unexpected differential DPI signature");
        out << "extern \"C\" " << (returned ? "std::uint8_t " : "void ") << name << "(std::uint8_t arg) {\n"
            << "    std::printf(\"DPI " << name << " %u\\n\", static_cast<unsigned>(arg));\n";
        if (returned) out << "    return static_cast<std::uint8_t>(17u * 131u + arg);\n";
        out << "}\n";
    }
    // Compare model effects in interpreter order while leaving C stderr diagnostics separate.
    out << "int main(int argc, char** argv) {\n    std::cerr.rdbuf(std::cout.rdbuf());\n"
        << "    GrhSIM_" << model << "::RuntimeOptions options;\n"
        << "    if (argc == 2) options.counts = {\"counts\", std::stoull(argv[1]), 1};\n"
        << "    GrhSIM_" << model << " sim(options);\n    sim.init();\n"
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
    if (observeRounds || observeCompute || observeWrites || observeEval)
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
    if (observeEval)
        out << "        const auto phase = sim.perf_counters();\n"
            << "        std::printf(\"@eval-counts %llu %llu %llu\\n\",\n"
            << "                    static_cast<unsigned long long>(phase.evalCount - before.evalCount),\n"
            << "                    static_cast<unsigned long long>(phase.round1Count - before.round1Count),\n"
            << "                    static_cast<unsigned long long>(phase.round2Count - before.round2Count));\n";
    if (observeRounds)
        out << "        std::printf(\"@rounds %llu\\n\", static_cast<unsigned long long>(sim.perf_counters().totalRoundCount - before.totalRoundCount));\n";
    if (observeCompute)
        out << "        std::printf(\"@compute %llu\\n\", static_cast<unsigned long long>(sim.perf_counters().computeBatchExecCount - before.computeBatchExecCount));\n";
    out << inspectInternals;
    if (observeWrites)
        out << "        const auto after = sim.perf_counters();\n"
            << "        std::printf(\"@writes %llu %llu\\n\", static_cast<unsigned long long>(after.touchedScalarStateCount - before.touchedScalarStateCount),\n"
            << "                    static_cast<unsigned long long>(after.touchedWriteCount - before.touchedWriteCount));\n";
    auto writeOutput = [&](std::string member, std::string observed, ValueId value) {
        const auto type = graph.valueLogicalType(value);
        requireTrace(type.kind == ValueType::Logic, "Unsupported output in reference harness");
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
    requireTrace(static_cast<bool>(out), "Could not write generated reference harness");
}

inline std::string taskText(std::string_view format, const std::vector<std::string>& arguments) {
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

inline std::string effectsText(const Graph& graph, const std::vector<std::string>& effects, bool renderDefaultArguments = false) {
    std::string output;
    for (const auto& effect : effects) {
        auto args = std::string_view(effect);
        const auto separator = args.find(':');
        const auto label = args.substr(0, separator);
        args.remove_prefix(separator + 1);
        const bool taggedDpi = label.starts_with("@dpi ");
        const auto op = taggedDpi ? OperationId{} : graph.findOperation(label);
        if (taggedDpi || graph.opKind(op) == trace_dialect::op::dpicCall) {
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
        auto format = readAttribute<std::string>(graph, op, trace_dialect::kLiteralFormat).value_or("");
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
        if (renderDefaultArguments && graph.opKind(op) == trace_dialect::op::systemFunction)
            continue; // Sampling is observed through its output and captured state.
        if (renderDefaultArguments && format.empty()) {
            for (std::size_t index = 0; index < arguments.size(); ++index) {
                if (index) output += ' ';
                output += taskText("%d", {arguments[index]});
            }
        } else {
            output += taskText(format, arguments);
        }
        if (taskName != "write" && taskName != "fwrite") output += '\n';
    }
    return output;
}

} // namespace grhsim_test
