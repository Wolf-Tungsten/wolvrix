#include "emit/system_verilog.hpp"
#include "dialect/grh/ops.hpp"
#include "core/wolvrix.hpp"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

using namespace wolvrix::lib::emit;
using namespace wolvrix::lib::core;

namespace
{

int fail(const std::string &message)
{
    std::cerr << "[emit_sv_top_reachable] " << message << '\n';
    return 1;
}

std::string readFile(const std::filesystem::path &path)
{
    std::ifstream stream(path);
    if (!stream.is_open())
    {
        return {};
    }
    return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
}

std::size_t countSubstring(std::string_view text, std::string_view needle)
{
    std::size_t count = 0;
    std::size_t pos = 0;
    while ((pos = text.find(needle, pos)) != std::string_view::npos)
    {
        ++count;
        pos += needle.size();
    }
    return count;
}

void addNoPortInstance(Graph &graph, std::string_view instanceSymbol, std::string_view targetModule)
{
    const auto op = graph.createOperation(::wolvrix::lib::dialect::grh::op::instance, graph.internSymbol(std::string(instanceSymbol)));
    graph.setAttr(op, "moduleName", std::string(targetModule));
    graph.setAttr(op, "inputPortName", std::vector<std::string>{});
    graph.setAttr(op, "outputPortName", std::vector<std::string>{});
}

Design buildDesign()
{
    Design design;
    Graph &leaf = design.createGraph("leaf");
    Graph &mid = design.createGraph("mid");
    Graph &topA = design.createGraph("top_a");
    Graph &orphan = design.createGraph("orphan");

    (void)leaf;
    (void)orphan;

    addNoPortInstance(mid, "u_leaf", "leaf");
    addNoPortInstance(topA, "u_mid", "mid");

    design.markAsTop("top_a");
    design.markAsTop("orphan");
    return design;
}

bool verifySingleModuleFile(const std::filesystem::path &path, std::string_view moduleName, std::string &error)
{
    const std::string text = readFile(path);
    if (text.empty())
    {
        error = "failed to read split module file: " + path.string();
        return false;
    }
    if (text.find("module " + std::string(moduleName)) == std::string::npos)
    {
        error = "split module file missing expected module declaration: " + path.string();
        return false;
    }
    if (countSubstring(text, "module ") != 1)
    {
        error = "split module file should contain exactly one module declaration: " + path.string();
        return false;
    }
    if (countSubstring(text, "endmodule") != 1)
    {
        error = "split module file should contain exactly one endmodule: " + path.string();
        return false;
    }
    return true;
}

} // namespace

#ifndef WOLF_SV_EMIT_ARTIFACT_DIR
#error "WOLF_SV_EMIT_ARTIFACT_DIR must be defined"
#endif

int main()
{
    const Design design = buildDesign();

    const std::filesystem::path artifactRoot = std::filesystem::path(WOLF_SV_EMIT_ARTIFACT_DIR);
    const std::filesystem::path singlePath = artifactRoot / "emit_top_reachable.sv";
    const std::filesystem::path orphanPath = artifactRoot / "emit_top_orphan_only.sv";
    const std::filesystem::path splitDir = artifactRoot / "emit_top_split_modules";

    std::error_code ec;
    std::filesystem::remove(singlePath, ec);
    ec.clear();
    std::filesystem::remove(orphanPath, ec);
    ec.clear();
    std::filesystem::remove_all(splitDir, ec);

    EmitDiagnostics diagSingle;
    EmitSystemVerilog emitterSingle(&diagSingle);
    EmitOptions singleOptions;
    singleOptions.outputDir = artifactRoot.string();
    singleOptions.outputFilename = std::string("emit_top_reachable.sv");
    singleOptions.topOverrides = {"top_a"};

    const EmitResult singleResult = emitterSingle.emit(design, singleOptions);
    if (!singleResult.success)
    {
        return fail("single-file emit with top override failed");
    }
    if (diagSingle.hasError())
    {
        return fail("single-file emit with top override reported diagnostics errors");
    }
    if (singleResult.artifacts.size() != 1)
    {
        return fail("single-file emit should report exactly one artifact");
    }

    const std::string singleOutput = readFile(singlePath);
    if (singleOutput.empty())
    {
        return fail("failed to read single-file reachable output");
    }
    if (singleOutput.find("module top_a") == std::string::npos ||
        singleOutput.find("module mid") == std::string::npos ||
        singleOutput.find("module leaf") == std::string::npos)
    {
        return fail("reachable single-file emit is missing expected modules");
    }
    if (singleOutput.find("module orphan") != std::string::npos)
    {
        return fail("reachable single-file emit should not include orphan");
    }

    EmitDiagnostics diagOrphan;
    EmitSystemVerilog emitterOrphan(&diagOrphan);
    EmitOptions orphanOptions;
    orphanOptions.outputDir = artifactRoot.string();
    orphanOptions.outputFilename = std::string("emit_top_orphan_only.sv");
    orphanOptions.topOverrides = {"orphan"};

    const EmitResult orphanResult = emitterOrphan.emit(design, orphanOptions);
    if (!orphanResult.success)
    {
        return fail("single-file orphan-only emit failed");
    }
    if (diagOrphan.hasError())
    {
        return fail("single-file orphan-only emit reported diagnostics errors");
    }

    const std::string orphanOutput = readFile(orphanPath);
    if (orphanOutput.empty())
    {
        return fail("failed to read orphan-only output");
    }
    if (orphanOutput.find("module orphan") == std::string::npos)
    {
        return fail("orphan-only emit is missing orphan module");
    }
    if (orphanOutput.find("module top_a") != std::string::npos ||
        orphanOutput.find("module mid") != std::string::npos ||
        orphanOutput.find("module leaf") != std::string::npos)
    {
        return fail("orphan-only emit should not include other modules");
    }

    EmitDiagnostics diagSplit;
    EmitSystemVerilog emitterSplit(&diagSplit);
    EmitOptions splitOptions;
    splitOptions.outputDir = splitDir.string();
    splitOptions.topOverrides = {"top_a"};
    splitOptions.splitModules = true;

    const EmitResult splitResult = emitterSplit.emit(design, splitOptions);
    if (!splitResult.success)
    {
        return fail("split-modules emit failed");
    }
    if (diagSplit.hasError())
    {
        return fail("split-modules emit reported diagnostics errors");
    }
    if (splitResult.artifacts.size() != 3)
    {
        return fail("split-modules emit should report exactly three artifacts");
    }

    std::set<std::string> artifactNames;
    for (const auto &artifact : splitResult.artifacts)
    {
        const std::filesystem::path path(artifact);
        if (!std::filesystem::exists(path))
        {
            return fail("reported split artifact does not exist");
        }
        artifactNames.insert(path.filename().string());
    }

    const std::set<std::string> expectedArtifacts = {"leaf.sv", "mid.sv", "top_a.sv"};
    if (artifactNames != expectedArtifacts)
    {
        return fail("split-modules artifact names do not match emitted module names");
    }
    if (std::filesystem::exists(splitDir / "orphan.sv"))
    {
        return fail("split-modules emit should not create an orphan module file");
    }

    std::string verifyError;
    if (!verifySingleModuleFile(splitDir / "top_a.sv", "top_a", verifyError))
    {
        return fail(verifyError);
    }
    if (!verifySingleModuleFile(splitDir / "mid.sv", "mid", verifyError))
    {
        return fail(verifyError);
    }
    if (!verifySingleModuleFile(splitDir / "leaf.sv", "leaf", verifyError))
    {
        return fail(verifyError);
    }

    {
        Design hierDesign;
        Graph &g = hierDesign.createGraph("hier_sv");
        hierDesign.markAsTop("hier_sv");
        const auto clk = g.createValue(g.internSymbol("clk"), 1, false);
        const auto en = g.createValue(g.internSymbol("en"), 1, false);
        g.bindInputPort("clk", clk); g.bindInputPort("en", en);
        auto mkStr = [&](std::string s) {
            auto v = g.createTemporaryValue({ValueType::String, 0, false});
            auto c = g.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::constant);
            g.addResult(c, v); g.setAttr(c, "constValue", std::move(s)); return v;
        };
        auto addDisp = [&](std::initializer_list<ValueId> args, const char *scope = "") {
            auto op = g.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::systemTask);
            g.addOperand(op, en); for (auto a : args) g.addOperand(op, a); g.addOperand(op, clk);
            g.setAttr(op, "name", std::string("display")); g.setAttr(op, "eventEdge", std::vector<std::string>{"posedge"});
            g.setAttr(op, "procKind", std::string("always")); g.setAttr(op, "hasTiming", true);
            if (*scope) g.setAttr(op, ::wolvrix::lib::dialect::grh::kHierScope, std::string(scope));
        };
        addDisp({mkStr("%m/%M/%%m/%0m")}, "u0.u1");
        addDisp({mkStr("TOP:%m")});
        const auto sfOut = g.createTemporaryValue({ValueType::String, 0, false});
        const auto sf = g.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::systemFunction);
        g.addOperand(sf, mkStr("SF:%M")); g.addResult(sf, sfOut);
        g.setAttr(sf, "name", std::string("sformatf"));
        g.setAttr(sf, ::wolvrix::lib::dialect::grh::kHierScope, std::string("u0.u1"));
        addDisp({mkStr("%s"), sfOut});

        const auto hierSvPath = artifactRoot / "emit_hier_scope.sv";
        ec.clear(); std::filesystem::remove(hierSvPath, ec);
        EmitDiagnostics diagHier;
        EmitOptions hierOpts{.outputDir = artifactRoot.string(), .outputFilename = std::string("emit_hier_scope.sv")};
        if (!EmitSystemVerilog(&diagHier).emit(hierDesign, hierOpts).success || diagHier.hasError())
            return fail("emit_sv with hierScope failed");
        const std::string emitted = readFile(hierSvPath);
        if (emitted.find("\"%m.u0.u1/%M.u0.u1/%%m/%0m.u0.u1\"") == std::string::npos ||
            emitted.find("\"TOP:%m\"") == std::string::npos ||
            emitted.find("\"SF:%M.u0.u1\"") == std::string::npos)
            return fail("emit_sv did not qualify %m/%M with hierScope:\n" + emitted);
    }

    return 0;
}
