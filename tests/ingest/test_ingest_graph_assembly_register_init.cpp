#include "ingest/sv.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"

#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "slang/analysis/AnalysisManager.h"
#include "slang/ast/symbols/InstanceSymbols.h"
#include "slang/driver/Driver.h"

namespace {

int fail(const std::string& message) {
    std::cerr << "[ingest-graph-assembly-register-init] " << message << '\n';
    return 1;
}

struct CompilationBundle {
    slang::driver::Driver driver;
    std::unique_ptr<slang::ast::Compilation> compilation;
};

std::unique_ptr<CompilationBundle> compileInput(const std::filesystem::path& sourcePath,
                                                std::string_view topModule) {
    auto bundle = std::make_unique<CompilationBundle>();
    auto& driver = bundle->driver;
    driver.addStandardArgs();
    driver.languageVersion = slang::LanguageVersion::v1800_2023;
    if (!topModule.empty()) {
        driver.options.topModules.emplace_back(topModule);
    }

    std::vector<std::string> argStorage;
    argStorage.emplace_back("ingest-graph-assembly-register-init");
    argStorage.emplace_back(sourcePath.string());
    std::vector<const char*> argv;
    argv.reserve(argStorage.size());
    for (const std::string& arg : argStorage) {
        argv.push_back(arg.c_str());
    }

    if (!driver.parseCommandLine(static_cast<int>(argv.size()), argv.data())) {
        return nullptr;
    }
    if (!driver.processOptions()) {
        return nullptr;
    }
    if (!driver.parseAllSources()) {
        return nullptr;
    }

    bundle->compilation = driver.createCompilation();
    if (!bundle->compilation) {
        return nullptr;
    }
    driver.reportCompilation(*bundle->compilation, /* quiet */ true);
    driver.runAnalysis(*bundle->compilation);
    return bundle;
}

std::optional<std::string> getAttrString(const wolvrix::lib::core::Operation& op,
                                         std::string_view key) {
    auto attr = op.attr(key);
    if (!attr) {
        return std::nullopt;
    }
    if (const auto* value = std::get_if<std::string>(&*attr)) {
        return *value;
    }
    return std::nullopt;
}

int testGraphAssemblyRegisterInit(const std::filesystem::path& sourcePath) {
    auto bundle = compileInput(sourcePath, "graph_assembly_register_init");
    if (!bundle || !bundle->compilation) {
        return fail("Failed to compile " + sourcePath.string());
    }

    wolvrix::lib::ingest::ConvertDriver driver;
    wolvrix::lib::core::Design design = driver.convert(bundle->compilation->getRoot());

    const wolvrix::lib::core::Graph* graph = design.findGraph("graph_assembly_register_init");
    if (!graph) {
        return fail("Missing graph_assembly_register_init graph");
    }

    int regDecls = 0;
    int regReads = 0;
    int regWrites = 0;
    bool foundRandomDecl = false;
    bool foundRandomRead = false;

    for (wolvrix::lib::core::OperationId opId : graph->operations()) {
        wolvrix::lib::core::Operation op = graph->getOperation(opId);
        switch (op.kind()) {
        case ::wolvrix::lib::dialect::grh::op::registerDecl: {
            ++regDecls;
            if (op.symbolText() == "random_bits") {
                const ::wolvrix::lib::dialect::grh::InitSpec expected{{::wolvrix::lib::dialect::grh::InitKind::Random}};
                if (::wolvrix::lib::dialect::grh::explicitStateInitSpec(*graph, opId) != expected) {
                    return fail("grh.registerDecl random_bits missing an unseeded random initializer");
                }
                foundRandomDecl = true;
            }
            break;
        }
        case ::wolvrix::lib::dialect::grh::op::registerReadPort: {
            ++regReads;
            auto regSymbol = getAttrString(op, "regSymbol");
            if (regSymbol && *regSymbol == "random_bits") {
                foundRandomRead = true;
            }
            break;
        }
        case ::wolvrix::lib::dialect::grh::op::registerWritePort:
            ++regWrites;
            break;
        default:
            break;
        }
    }

    if (!foundRandomDecl) {
        return fail("Expected grh.registerDecl declaration for random_bits");
    }
    if (!foundRandomRead) {
        return fail("Expected grh.registerReadPort for random_bits");
    }
    if (regDecls != 1 || regReads != 1) {
        return fail("Unexpected grh.registerDecl/grh.registerReadPort count");
    }
    if (regWrites != 0) {
        return fail("Did not expect grh.registerWritePort for declaration initializer only");
    }
    return 0;
}

} // namespace

#ifndef WOLF_SV_INGEST_GRAPH_ASSEMBLY_REGISTER_INIT_DATA_PATH
#error "WOLF_SV_INGEST_GRAPH_ASSEMBLY_REGISTER_INIT_DATA_PATH must be defined"
#endif

int main() {
    const std::filesystem::path sourcePath =
        WOLF_SV_INGEST_GRAPH_ASSEMBLY_REGISTER_INIT_DATA_PATH;
    return testGraphAssemblyRegisterInit(sourcePath);
}
