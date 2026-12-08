#include "ingest/sv.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"

#include <array>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include <variant>

#include "slang/analysis/AnalysisManager.h"
#include "slang/ast/symbols/InstanceSymbols.h"
#include "slang/driver/Driver.h"

namespace {

namespace op = wolvrix::lib::dialect::grh::op;

int fail(const std::string& message) {
    std::cerr << "[ingest-graph-assembly-memory] " << message << '\n';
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
    argStorage.emplace_back("ingest-graph-assembly-memory");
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

std::optional<int64_t> getAttrInt(const wolvrix::lib::core::Operation& op, std::string_view key) {
    auto attr = op.attr(key);
    if (!attr) {
        return std::nullopt;
    }
    if (const auto* value = std::get_if<int64_t>(&*attr)) {
        return *value;
    }
    return std::nullopt;
}

std::optional<bool> getAttrBool(const wolvrix::lib::core::Operation& op, std::string_view key) {
    auto attr = op.attr(key);
    if (!attr) {
        return std::nullopt;
    }
    if (const auto* value = std::get_if<bool>(&*attr)) {
        return *value;
    }
    return std::nullopt;
}

std::optional<std::string> getAttrString(const wolvrix::lib::core::Operation& op, std::string_view key) {
    auto attr = op.attr(key);
    if (!attr) {
        return std::nullopt;
    }
    if (const auto* value = std::get_if<std::string>(&*attr)) {
        return *value;
    }
    return std::nullopt;
}

std::optional<std::vector<std::string>> getAttrStrings(const wolvrix::lib::core::Operation& op,
                                                       std::string_view key) {
    auto attr = op.attr(key);
    if (!attr) {
        return std::nullopt;
    }
    if (const auto* value = std::get_if<std::vector<std::string>>(&*attr)) {
        return *value;
    }
    return std::nullopt;
}

std::optional<std::vector<int64_t>> getAttrInts(const wolvrix::lib::core::Operation& op,
                                                std::string_view key) {
    auto attr = op.attr(key);
    if (!attr) {
        return std::nullopt;
    }
    if (const auto* value = std::get_if<std::vector<int64_t>>(&*attr)) {
        return *value;
    }
    return std::nullopt;
}

std::optional<std::vector<bool>> getAttrBools(const wolvrix::lib::core::Operation& op,
                                              std::string_view key) {
    auto attr = op.attr(key);
    if (!attr) {
        return std::nullopt;
    }
    if (const auto* value = std::get_if<std::vector<bool>>(&*attr)) {
        return *value;
    }
    return std::nullopt;
}

int testGraphAssemblyMemory(const std::filesystem::path& sourcePath) {
    auto bundle = compileInput(sourcePath, "graph_assembly_memory");
    if (!bundle || !bundle->compilation) {
        return fail("Failed to compile " + sourcePath.string());
    }

    wolvrix::lib::ingest::ConvertDriver driver;
    wolvrix::lib::core::Design design = driver.convert(bundle->compilation->getRoot());

    if (design.topGraphs().size() != 1) {
        return fail("Expected exactly one top graph");
    }
    if (design.topGraphs().front() != "graph_assembly_memory") {
        return fail("Unexpected top graph name");
    }

    const wolvrix::lib::core::Graph* graph = design.findGraph("graph_assembly_memory");
    if (!graph) {
        return fail("Missing graph_assembly_memory graph");
    }

    int memoryOps = 0;
    int readOps = 0;
    int writeOps = 0;
    bool memoryAttrsOk = false;

    for (wolvrix::lib::core::OperationId opId : graph->operations()) {
        wolvrix::lib::core::Operation op = graph->getOperation(opId);
        switch (op.kind()) {
        case ::wolvrix::lib::dialect::grh::op::registerDecl: {
            if (op.symbolText() != std::string_view("mem")) {
                break;
            }
            ++memoryOps;
            auto width = getAttrInt(op, "width");
            auto shape = getAttrInts(op, "shape");
            auto isSigned = getAttrBool(op, "isSigned");
            if (!width || !shape || !isSigned) {
                return fail("array register missing width/shape/isSigned attributes");
            }
            if (*width != 128 || shape->size() != 1 || (*shape)[0] != 16 || *isSigned) {
                return fail("array register attributes do not match expected width/shape/isSigned");
            }
            using ::wolvrix::lib::dialect::grh::InitKind;
            const ::wolvrix::lib::dialect::grh::InitSpec expected{
                {::wolvrix::lib::dialect::grh::InitKind::Readmem, {}, "mem_init.hex", "hex"},
                {::wolvrix::lib::dialect::grh::InitKind::Readmem, {}, "mem_init.bin", "bin", 2, 6},
            };
            if (::wolvrix::lib::dialect::grh::explicitStateInitSpec(*graph, opId) != expected) {
                return fail("array register readmem initializer order, files or ranges differ");
            }
            memoryAttrsOk = true;
            break;
        }
        case ::wolvrix::lib::dialect::grh::op::registerReadArrayPort: {
            ++readOps;
            auto regSymbol = getAttrString(op, "regSymbol");
            if (!regSymbol || *regSymbol != "mem") {
                return fail("grh.registerReadArrayPort missing or unexpected regSymbol");
            }
            break;
        }
        case ::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort: {
            ++writeOps;
            auto regSymbol = getAttrString(op, "regSymbol");
            if (!regSymbol || *regSymbol != "mem") {
                return fail("grh.registerWriteArrayMaskPort missing or unexpected regSymbol");
            }
            auto edges = getAttrStrings(op, "eventEdge");
            if (!edges || edges->empty() || (*edges)[0] != "posedge") {
                return fail("grh.registerWriteArrayMaskPort missing eventEdge attribute");
            }
            break;
        }
        default:
            break;
        }
    }

    if (!memoryAttrsOk || memoryOps != 1) {
        return fail("Expected exactly one array register op with valid attributes");
    }
    if (readOps < 2) {
        return fail("Expected at least two grh.registerReadArrayPort ops");
    }
    if (writeOps != 1) {
        return fail("Expected exactly one grh.registerWriteArrayMaskPort op");
    }

    return 0;
}

int testGraphAssemblyPackedAggregateReg(const std::filesystem::path& sourcePath) {
    auto bundle = compileInput(sourcePath, "graph_assembly_packed_aggregate_reg");
    if (!bundle || !bundle->compilation) {
        return fail("Failed to compile " + sourcePath.string());
    }

    wolvrix::lib::ingest::ConvertDriver driver;
    wolvrix::lib::core::Design design = driver.convert(bundle->compilation->getRoot());
    const wolvrix::lib::core::Graph* graph =
        design.findGraph("graph_assembly_packed_aggregate_reg");
    if (!graph) {
        return fail("Missing graph_assembly_packed_aggregate_reg graph");
    }

    int memoryOps = 0;
    int r0Regs = 0;
    int r1Regs = 0;
    bool sawWideR0Read = false;
    bool sawWideR1Read = false;
    for (wolvrix::lib::core::OperationId opId : graph->operations()) {
        wolvrix::lib::core::Operation op = graph->getOperation(opId);
        if (op.kind() == ::wolvrix::lib::dialect::grh::op::registerDecl) {
            auto width = getAttrInt(op, "width");
            if (!width) {
                return fail("Packed aggregate register missing width attribute");
            }
            if (getAttrInts(op, "shape")) {
                ++memoryOps;
                continue;
            }
            if (op.symbolText() == std::string_view("r0")) {
                ++r0Regs;
                if (*width != 32) {
                    return fail("Packed aggregate r0 register width should be flattened to 32");
                }
            }
            if (op.symbolText() == std::string_view("r1")) {
                ++r1Regs;
                if (*width != 32) {
                    return fail("Packed aggregate r1 register width should be flattened to 32");
                }
            }
            continue;
        }
        if (op.kind() == ::wolvrix::lib::dialect::grh::op::registerReadPort) {
            auto regSymbol = getAttrString(op, "regSymbol");
            if (!regSymbol || op.results().empty()) {
                continue;
            }
            wolvrix::lib::core::Value value = graph->getValue(op.results().front());
            if (*regSymbol == "r0" && value.width() == 32) {
                sawWideR0Read = true;
            }
            if (*regSymbol == "r1" && value.width() == 32) {
                sawWideR1Read = true;
            }
        }
    }

    if (memoryOps != 0) {
        return fail("Whole packed aggregate registers should stay scalar (no shape attr)");
    }
    if (r0Regs != 1 || r1Regs != 1 || !sawWideR0Read || !sawWideR1Read) {
        return fail("Expected flattened packed aggregate register/read ports for r0/r1");
    }
    return 0;
}

int testGraphAssemblyMemoryReadCoalesce(const std::filesystem::path& sourcePath) {
    auto bundle = compileInput(sourcePath, "graph_assembly_memory_read_coalesce");
    if (!bundle || !bundle->compilation) {
        return fail("Failed to compile " + sourcePath.string());
    }

    wolvrix::lib::ingest::ConvertDriver driver;
    wolvrix::lib::core::Design design = driver.convert(bundle->compilation->getRoot());
    const wolvrix::lib::core::Graph* graph =
        design.findGraph("graph_assembly_memory_read_coalesce");
    if (!graph) {
        return fail("Missing graph_assembly_memory_read_coalesce graph");
    }

    int readOps = 0;
    int sliceOps = 0;
    for (wolvrix::lib::core::OperationId opId : graph->operations()) {
        wolvrix::lib::core::Operation op = graph->getOperation(opId);
        if (op.kind() == ::wolvrix::lib::dialect::grh::op::registerReadArrayPort) {
            ++readOps;
            auto regSymbol = getAttrString(op, "regSymbol");
            if (!regSymbol || *regSymbol != "mem") {
                return fail("Coalesced grh.registerReadArrayPort missing regSymbol");
            }
        }
        if (op.kind() == ::wolvrix::lib::dialect::grh::op::sliceStatic ||
            op.kind() == ::wolvrix::lib::dialect::grh::op::sliceDynamic) {
            ++sliceOps;
        }
    }

    if (readOps != 1) {
        return fail("Expected same-address memory reads to coalesce into one read port");
    }
    if (sliceOps < 2) {
        return fail("Expected bit outputs to be emitted as slices from coalesced read");
    }
    return 0;
}

int testGraphAssemblyPackedAggregateInstanceSink(const std::filesystem::path& sourcePath) {
    auto bundle = compileInput(sourcePath, "graph_assembly_packed_aggregate_instance_sink");
    if (!bundle || !bundle->compilation) {
        return fail("Failed to compile " + sourcePath.string());
    }

    wolvrix::lib::ingest::ConvertDriver driver;
    wolvrix::lib::core::Design design = driver.convert(bundle->compilation->getRoot());
    const wolvrix::lib::core::Graph* graph =
        design.findGraph("graph_assembly_packed_aggregate_instance_sink");
    if (!graph) {
        return fail("Missing graph_assembly_packed_aggregate_instance_sink graph");
    }

    int memoryOps = 0;
    int t1Regs = 0;
    int t2Regs = 0;
    bool sawT1Write = false;
    bool sawT2Write = false;
    bool sawInstanceSink = false;
    int laneSliceOps = 0;
    for (wolvrix::lib::core::OperationId opId : graph->operations()) {
        wolvrix::lib::core::Operation op = graph->getOperation(opId);
        if (op.kind() == ::wolvrix::lib::dialect::grh::op::registerDecl) {
            auto width = getAttrInt(op, "width");
            if (!width) {
                return fail("Packed aggregate instance-sink register missing width");
            }
            if (getAttrInts(op, "shape")) {
                ++memoryOps;
                continue;
            }
            if (op.symbolText() == std::string_view("t1")) {
                ++t1Regs;
                if (*width != 72) {
                    return fail("t1 packed aggregate register should be flattened to 72 bits");
                }
            }
            if (op.symbolText() == std::string_view("t2")) {
                ++t2Regs;
                if (*width != 72) {
                    return fail("t2 packed aggregate register should be flattened to 72 bits");
                }
            }
            continue;
        }
        if (op.kind() == ::wolvrix::lib::dialect::grh::op::registerWritePort ||
            op.kind() == ::wolvrix::lib::dialect::grh::op::registerWriteMaskPort) {
            auto regSymbol = getAttrString(op, "regSymbol");
            if (regSymbol && *regSymbol == "t1") {
                sawT1Write = true;
            }
            if (regSymbol && *regSymbol == "t2") {
                sawT2Write = true;
            }
            continue;
        }
        if (op.kind() == ::wolvrix::lib::dialect::grh::op::sliceStatic ||
            op.kind() == ::wolvrix::lib::dialect::grh::op::sliceArray) {
            const auto& results = op.results();
            if (!results.empty() && graph->getValue(results.front()).width() == 9) {
                ++laneSliceOps;
            }
            continue;
        }
        if (op.kind() == ::wolvrix::lib::dialect::grh::op::instance) {
            auto moduleName = getAttrString(op, "moduleName");
            if (moduleName && *moduleName == "graph_assembly_packed_aggregate_sink") {
                sawInstanceSink = true;
            }
        }
    }

    if (memoryOps != 0) {
        return fail("Packed aggregate instance input slices should not create array registers");
    }
    if (t1Regs != 1 || t2Regs != 1 || !sawT1Write || !sawT2Write) {
        return fail("Expected flattened packed aggregate t1/t2 registers and writes");
    }
    if (!sawInstanceSink || laneSliceOps < 2) {
        return fail("Expected instance sinks driven by packed aggregate lane slices");
    }
    return 0;
}

int testPackedAndUnpackedRows(const std::filesystem::path& sourcePath) {
    constexpr std::string_view top = "graph_assembly_packed_and_unpacked_rows";
    auto bundle = compileInput(sourcePath, top);
    if (!bundle || !bundle->compilation) {
        return fail("Failed to compile packed/unpacked row fixture");
    }
    wolvrix::lib::ingest::ConvertDriver driver;
    wolvrix::lib::core::Design design;
    try {
        design = driver.convert(bundle->compilation->getRoot());
    } catch (const wolvrix::lib::ingest::ConvertAbort&) {
        for (const auto& message : driver.diagnostics().messages()) {
            std::cerr << message.message << '\n';
        }
        return fail("Failed to ingest packed/unpacked row fixture");
    }
    const auto* graph = design.findGraph(top);
    if (!graph || driver.diagnostics().hasError()) {
        return fail("Missing packed/unpacked row graph");
    }
    constexpr std::array memories{"packed_rows", "unpacked_rows"};
    constexpr std::array sinks{"packed_sink", "unpacked_sink"};
    for (std::size_t i = 0; i < memories.size(); ++i) {
        const auto memory = memories[i];
        bool shaped = false;
        std::array<bool, 2> orders{};
        bool sinkUsesBitFromRow = false;
        for (const auto id : graph->operations()) {
            const auto op = graph->getOperation(id);
            if (op.kind() == op::registerDecl && op.symbolText() == memory) {
                shaped = getAttrInts(op, "shape") == std::vector<int64_t>{4} &&
                         getAttrInt(op, "width") == 32;
            }
            if (op.kind() == op::registerWriteArrayPort && getAttrString(op, "regSymbol") == memory) {
                const auto order = getAttrInt(op, "writerOrder");
                if (!order || *order < 0 || *order >= 2 || orders[*order] ||
                    op.operands().size() != 4 || graph->valueWidth(op.operands()[2]) != 8) {
                    return fail("Expected two uniquely ordered 8-bit row writers for " + std::string(memory));
                }
                orders[*order] = true;
            }
            if (op.kind() == op::instance && getAttrString(op, "instanceName") == sinks[i]) {
                const auto bit = graph->valueDef(op.operands()[0]);
                if (!bit.valid() || graph->opKind(bit) != op::sliceDynamic ||
                    graph->valueWidth(op.operands()[0]) != 1) {
                    return fail("Expected instance bit select after a row read");
                }
                const auto rowValue = graph->opOperands(bit)[0];
                const auto row = graph->valueDef(rowValue);
                if (!row.valid() || graph->valueWidth(rowValue) != 8) {
                    return fail("Expected an 8-bit row before the bit select");
                }
                if (memory == std::string_view("packed_rows")) {
                    // The connection keeps its packed value and selects the
                    // lane before the bit. A single whole read supplies it.
                    if (graph->opKind(row) != op::sliceArray || graph->opOperands(row).size() != 2) {
                        return fail("Expected a packed lane selection");
                    }
                    const auto packed = graph->opOperands(row)[0];
                    const auto read = graph->valueDef(packed);
                    sinkUsesBitFromRow = read.valid() && graph->opKind(read) == op::registerReadPort &&
                                        getAttrString(graph->getOperation(read), "regSymbol") == memory &&
                                        graph->valueLogicalType(packed).shape == std::vector<int64_t>{4};
                } else {
                    sinkUsesBitFromRow = graph->opKind(row) == op::registerReadArrayPort &&
                                        getAttrString(graph->getOperation(row), "regSymbol") == memory &&
                                        graph->opOperands(row).size() == 1;
                }
            }
        }
        if (!shaped || !orders[0] || !orders[1] || !sinkUsesBitFromRow) {
            return fail("Expected shaped state and an indexed row before the bit select for " +
                        std::string(memory));
        }
    }
    return 0;
}

} // namespace

int main() {
    const std::filesystem::path sourcePath = WOLF_SV_INGEST_GRAPH_ASSEMBLY_MEMORY_DATA_PATH;
    if (int result = testGraphAssemblyMemory(sourcePath); result != 0) {
        return result;
    }
    if (int result = testGraphAssemblyPackedAggregateReg(sourcePath); result != 0) {
        return result;
    }
    if (int result = testGraphAssemblyMemoryReadCoalesce(sourcePath); result != 0) {
        return result;
    }
    int status = testGraphAssemblyPackedAggregateInstanceSink(sourcePath);
    status |= testPackedAndUnpackedRows(sourcePath);
    return status;
}
