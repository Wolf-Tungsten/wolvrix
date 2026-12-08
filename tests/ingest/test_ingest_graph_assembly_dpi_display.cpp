#include "ingest/sv.hpp"
#include "dialect/grh/ops.hpp"

#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>
#include <variant>

#include "slang/analysis/AnalysisManager.h"
#include "slang/ast/symbols/InstanceSymbols.h"
#include "slang/driver/Driver.h"

namespace {

namespace op = wolvrix::lib::dialect::grh::op;
using wolvrix::lib::core::OperationId;
using wolvrix::lib::core::ValueId;

int fail(const std::string& message) {
    std::cerr << "[ingest-graph-assembly-dpi-display] " << message << '\n';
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
    argStorage.emplace_back("ingest-graph-assembly-dpi-display");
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

std::optional<std::vector<bool>> getAttrBools(const wolvrix::lib::core::Operation& op, std::string_view key) {
    auto attr = op.attr(key);
    if (!attr) {
        return std::nullopt;
    }
    if (const auto* value = std::get_if<std::vector<bool>>(&*attr)) {
        return *value;
    }
    return std::nullopt;
}

std::optional<std::string> getConstLiteral(const wolvrix::lib::core::Graph& graph, wolvrix::lib::core::ValueId valueId) {
    if (!valueId.valid()) {
        return std::nullopt;
    }
    const wolvrix::lib::core::Value value = graph.getValue(valueId);
    const wolvrix::lib::core::OperationId defOpId = value.definingOp();
    if (!defOpId.valid()) {
        return std::nullopt;
    }
    const wolvrix::lib::core::Operation defOp = graph.getOperation(defOpId);
    if (defOp.kind() != ::wolvrix::lib::dialect::grh::op::constant) {
        return std::nullopt;
    }
    return getAttrString(defOp, "constValue");
}

int testGraphAssemblyDpiDisplay(const std::filesystem::path& sourcePath) {
    auto bundle = compileInput(sourcePath, "graph_assembly_dpi_display");
    if (!bundle || !bundle->compilation) {
        return fail("Failed to compile " + sourcePath.string());
    }

    wolvrix::lib::ingest::ConvertDriver driver;
    wolvrix::lib::core::Design design;
    try {
        design = driver.convert(bundle->compilation->getRoot());
    } catch (const wolvrix::lib::ingest::ConvertAbort&) {
        for (const auto& message : driver.diagnostics().messages()) {
            std::cerr << message.message << '\n';
        }
        return fail("Failed to ingest DPI fixture");
    }

    if (design.topGraphs().size() != 1) {
        return fail("Expected exactly one top graph");
    }
    if (design.topGraphs().front() != "graph_assembly_dpi_display") {
        return fail("Unexpected top graph name");
    }

    const wolvrix::lib::core::Graph* graph = design.findGraph("graph_assembly_dpi_display");
    if (!graph) {
        return fail("Missing graph_assembly_dpi_display graph");
    }

    wolvrix::lib::core::OperationId displayOpId = wolvrix::lib::core::OperationId::invalid();
    wolvrix::lib::core::OperationId errorDisplayOpId = wolvrix::lib::core::OperationId::invalid();
    std::unordered_map<std::string, wolvrix::lib::core::OperationId> importOps;
    std::unordered_map<std::string, wolvrix::lib::core::OperationId> callOps;
    std::unordered_map<std::string, ValueId> registerWrites;
    std::vector<OperationId> cellReads, cellWrites;
    bool shapedCells = false;

    for (wolvrix::lib::core::OperationId opId : graph->operations()) {
        wolvrix::lib::core::Operation op = graph->getOperation(opId);
        switch (op.kind()) {
        case op::registerDecl:
            if (op.symbolText() == "cells") {
                shapedCells = getAttrInts(op, "shape") == std::vector<int64_t>{4} &&
                              getAttrInt(op, "width") == 32;
            }
            break;
        case op::registerReadArrayPort:
            if (getAttrString(op, "regSymbol") == "cells") {
                cellReads.push_back(opId);
            }
            break;
        case op::registerWriteArrayPort:
            if (getAttrString(op, "regSymbol") == "cells") {
                cellWrites.push_back(opId);
            }
            break;
        case op::registerWritePort:
            if (auto symbol = getAttrString(op, "regSymbol"); symbol && op.operands().size() >= 2) {
                registerWrites.emplace(*symbol, op.operands()[1]);
            }
            break;
        case ::wolvrix::lib::dialect::grh::op::systemTask:
            if (auto name = getAttrString(op, "name")) {
                if (*name == "display") {
                    displayOpId = opId;
                } else if (*name == "error") {
                    errorDisplayOpId = opId;
                }
            }
            break;
        case ::wolvrix::lib::dialect::grh::op::dpicImport:
            importOps.emplace(std::string(op.symbolText()), opId);
            break;
        case ::wolvrix::lib::dialect::grh::op::dpicCall: {
            auto target = getAttrString(op, "targetImportSymbol");
            if (target) {
                callOps.emplace(*target, opId);
            }
            break;
        }
        default:
            break;
        }
    }

    if (!displayOpId.valid()) {
        return fail("Missing grh.systemTask display op");
    }
    if (!errorDisplayOpId.valid()) {
        return fail("Missing grh.systemTask error op");
    }

    const wolvrix::lib::core::Operation displayOp = graph->getOperation(displayOpId);
    auto displayEdges = getAttrStrings(displayOp, "eventEdge");
    if (!displayEdges || displayEdges->size() != 1 || (*displayEdges)[0] != "posedge") {
        return fail("grh.systemTask display missing eventEdge");
    }
    const auto displayOperands = displayOp.operands();
    if (displayOperands.size() != 4) {
        return fail("grh.systemTask display operand count mismatch");
    }
    auto displayFormat = getConstLiteral(*graph, displayOperands[1]);
    if (!displayFormat || (*displayFormat != "a=%0d" && *displayFormat != "\"a=%0d\"")) {
        return fail("grh.systemTask display format literal mismatch");
    }
    if (graph->getValue(displayOperands[2]).symbolText() != "a") {
        return fail("grh.systemTask display arg operand mismatch");
    }
    if (graph->getValue(displayOperands[3]).symbolText() != "clk") {
        return fail("grh.systemTask display event operand mismatch");
    }

    const wolvrix::lib::core::Operation errorOp = graph->getOperation(errorDisplayOpId);
    auto errorEdges = getAttrStrings(errorOp, "eventEdge");
    if (!errorEdges || errorEdges->size() != 1 || (*errorEdges)[0] != "posedge") {
        return fail("error system task missing eventEdge");
    }
    const auto errorOperands = errorOp.operands();
    if (errorOperands.size() != 3) {
        return fail("error system task operand count mismatch");
    }
    auto errorFormat = getConstLiteral(*graph, errorOperands[1]);
    if (!errorFormat || (*errorFormat != "oops" && *errorFormat != "\"oops\"")) {
        return fail("error system task format literal mismatch");
    }
    if (graph->getValue(errorOperands[2]).symbolText() != "clk") {
        return fail("error system task event operand mismatch");
    }

    auto itCaptureImport = importOps.find("dpi_capture");
    if (itCaptureImport == importOps.end()) {
        return fail("Missing dpi_capture import op");
    }
    auto itAddImport = importOps.find("dpi_add");
    if (itAddImport == importOps.end()) {
        return fail("Missing dpi_add import op");
    }

    const wolvrix::lib::core::Operation captureImport = graph->getOperation(itCaptureImport->second);
    auto capDirs = getAttrStrings(captureImport, "argsDirection");
    auto capWidths = getAttrInts(captureImport, "argsWidth");
    auto capNames = getAttrStrings(captureImport, "argsName");
    auto capSigned = getAttrBools(captureImport, "argsSigned");
    auto capReturn = getAttrBool(captureImport, "hasReturn");
    if (!capDirs || !capWidths || !capNames || !capSigned) {
        return fail("dpi_capture import missing arg metadata");
    }
    if (capDirs->size() != 2 || (*capDirs)[0] != "input" || (*capDirs)[1] != "output") {
        return fail("dpi_capture arg directions mismatch");
    }
    if (capWidths->size() != 2 || (*capWidths)[0] != 8 || (*capWidths)[1] != 8) {
        return fail("dpi_capture arg widths mismatch");
    }
    if (capNames->size() != 2 || (*capNames)[0] != "in_val" || (*capNames)[1] != "out_val") {
        return fail("dpi_capture arg names mismatch");
    }
    if (capSigned->size() != 2 || (*capSigned)[0] || (*capSigned)[1]) {
        return fail("dpi_capture arg signed mismatch");
    }
    if (!capReturn || *capReturn) {
        return fail("dpi_capture hasReturn mismatch");
    }

    const wolvrix::lib::core::Operation addImport = graph->getOperation(itAddImport->second);
    auto addDirs = getAttrStrings(addImport, "argsDirection");
    auto addWidths = getAttrInts(addImport, "argsWidth");
    auto addNames = getAttrStrings(addImport, "argsName");
    auto addSigned = getAttrBools(addImport, "argsSigned");
    auto addReturn = getAttrBool(addImport, "hasReturn");
    auto addReturnWidth = getAttrInt(addImport, "returnWidth");
    auto addReturnSigned = getAttrBool(addImport, "returnSigned");
    if (!addDirs || !addWidths || !addNames || !addSigned || !addReturn || !addReturnWidth || !addReturnSigned) {
        return fail("dpi_add import missing metadata");
    }
    if (addDirs->size() != 2 || (*addDirs)[0] != "input" || (*addDirs)[1] != "input") {
        return fail("dpi_add arg directions mismatch");
    }
    if (addWidths->size() != 2 || (*addWidths)[0] != 32 || (*addWidths)[1] != 32) {
        return fail("dpi_add arg widths mismatch");
    }
    if (addNames->size() != 2 || (*addNames)[0] != "lhs" || (*addNames)[1] != "rhs") {
        return fail("dpi_add arg names mismatch");
    }
    if (addSigned->size() != 2 || !(*addSigned)[0] || !(*addSigned)[1]) {
        return fail("dpi_add arg signed mismatch");
    }
    if (!*addReturn || *addReturnWidth != 32 || !*addReturnSigned) {
        return fail("dpi_add return metadata mismatch");
    }

    auto itCaptureCall = callOps.find("dpi_capture");
    if (itCaptureCall == callOps.end()) {
        return fail("Missing dpi_capture call op");
    }
    auto itAddCall = callOps.find("dpi_add");
    if (itAddCall == callOps.end()) {
        return fail("Missing dpi_add call op");
    }

    const wolvrix::lib::core::Operation captureCall = graph->getOperation(itCaptureCall->second);
    auto capCallEdges = getAttrStrings(captureCall, "eventEdge");
    auto capCallIn = getAttrStrings(captureCall, "inArgName");
    auto capCallOut = getAttrStrings(captureCall, "outArgName");
    auto capCallReturn = getAttrBool(captureCall, "hasReturn");
    if (!capCallEdges || capCallEdges->size() != 1 || (*capCallEdges)[0] != "posedge") {
        return fail("dpi_capture call eventEdge mismatch");
    }
    if (!capCallIn || capCallIn->size() != 1 || (*capCallIn)[0] != "in_val") {
        return fail("dpi_capture call inArgName mismatch");
    }
    if (!capCallOut || capCallOut->size() != 1 || (*capCallOut)[0] != "out_val") {
        return fail("dpi_capture call outArgName mismatch");
    }
    if (!capCallReturn || *capCallReturn) {
        return fail("dpi_capture call hasReturn mismatch");
    }
    const auto capCallOperands = captureCall.operands();
    if (capCallOperands.size() != 3) {
        return fail("dpi_capture call operand count mismatch");
    }
    const auto capInputValue = graph->getValue(capCallOperands[1]);
    if (capInputValue.width() != 8 || capInputValue.isSigned()) {
        return fail("dpi_capture call input operand width/signed mismatch");
    }
    if (graph->getValue(capCallOperands[2]).symbolText() != "clk") {
        return fail("dpi_capture call event operand mismatch");
    }
    const auto capCallResults = captureCall.results();
    if (capCallResults.size() != 1) {
        return fail("dpi_capture call result count mismatch");
    }
    if (graph->getValue(capCallResults[0]).symbolText().find("_val_") != 0) {
        return fail("dpi_capture call result mismatch");
    }

    const wolvrix::lib::core::Operation addCall = graph->getOperation(itAddCall->second);
    auto addCallEdges = getAttrStrings(addCall, "eventEdge");
    auto addCallIn = getAttrStrings(addCall, "inArgName");
    auto addCallOut = getAttrStrings(addCall, "outArgName");
    auto addCallReturn = getAttrBool(addCall, "hasReturn");
    if (!addCallEdges || addCallEdges->size() != 1 || (*addCallEdges)[0] != "posedge") {
        return fail("dpi_add call eventEdge mismatch");
    }
    if (!addCallIn || addCallIn->size() != 2 || (*addCallIn)[0] != "lhs" || (*addCallIn)[1] != "rhs") {
        return fail("dpi_add call inArgName mismatch");
    }
    if (!addCallOut || !addCallOut->empty()) {
        return fail("dpi_add call outArgName mismatch");
    }
    if (!addCallReturn || !*addCallReturn) {
        return fail("dpi_add call hasReturn mismatch");
    }
    const auto addCallOperands = addCall.operands();
    if (addCallOperands.size() != 4) {
        return fail("dpi_add call operand count mismatch");
    }
    const auto addLhsValue = graph->getValue(addCallOperands[1]);
    const auto addRhsValue = graph->getValue(addCallOperands[2]);
    if (addLhsValue.width() != 32 || addRhsValue.width() != 32) {
        return fail("dpi_add call input operands width mismatch");
    }
    if (graph->getValue(addCallOperands[3]).symbolText() != "clk") {
        return fail("dpi_add call event operand mismatch");
    }
    const auto addCallResults = addCall.results();
    if (addCallResults.size() != 1) {
        return fail("dpi_add call result count mismatch");
    }
    if (graph->getValue(addCallResults[0]).symbolText().find("_val_") != 0) {
        return fail("dpi_add call return symbol mismatch");
    }

    auto assignedValue = [&](std::string_view reg) {
        const auto it = registerWrites.find(std::string(reg));
        if (it == registerWrites.end()) {
            return ValueId::invalid();
        }
        ValueId value = it->second;
        while (graph->valueDef(value).valid() && graph->opKind(graph->valueDef(value)) == op::assign) {
            value = graph->opOperands(graph->valueDef(value))[0];
        }
        return value;
    };
    int status = 0;
    if (assignedValue("sampled_y") != capCallResults[0]) {
        status |= fail("subsequent NBA must sample the blocking DPI copy-out");
    }
    if (!callOps.contains("dpi_exchange") || !callOps.contains("dpi_wide") ||
        !callOps.contains("dpi_update")) {
        return status | fail("Missing DPI parity calls");
    }
    const auto exchange = graph->getOperation(callOps.at("dpi_exchange"));
    if (exchange.operands().size() != 3 || exchange.results().size() != 2) {
        return status | fail("Exchange must have an input, a return and a copy-out result");
    }
    const auto prior = graph->valueDef(exchange.operands()[1]);
    if (!prior.valid() || graph->opKind(prior) != op::registerReadPort ||
        getAttrString(graph->getOperation(prior), "regSymbol") != "temp") {
        status |= fail("DPI input must sample temp before the aliased output is copied back");
    }
    if (assignedValue("exchange_result") != exchange.results()[0] ||
        assignedValue("sampled_temp") != exchange.results()[1]) {
        status |= fail("DPI expression and later NBA must use the separate return and output");
    }

    const auto wide = graph->getOperation(callOps.at("dpi_wide"));
    const auto concat = graph->valueDef(assignedValue("zero_extended"));
    if (wide.results().size() != 1 || graph->valueWidth(wide.results()[0]) != 16 ||
        !concat.valid() || graph->opKind(concat) != op::concat || graph->opOperands(concat).size() != 2) {
        status |= fail("Expected a full-width DPI result and a concat for the narrow copy-out");
    } else {
        const ValueId narrow = graph->opOperands(concat)[1];
        const auto slice = graph->valueDef(narrow);
        if (graph->valueWidth(narrow) != 8 || !slice.valid() ||
            graph->opKind(slice) != op::sliceStatic ||
            graph->opOperands(slice)[0] != wide.results()[0] ||
            getAttrInt(graph->getOperation(slice), "sliceStart") != 0) {
            status |= fail("Later reads must observe the low eight bits of the DPI output");
        }
    }

    const auto update = graph->getOperation(callOps.at("dpi_update"));
    if (!shapedCells || cellReads.size() != 1 || update.operands().size() != 3 ||
        graph->valueDef(update.operands()[1]) != cellReads.front() ||
        graph->opOperands(cellReads.front()).size() != 1) {
        status |= fail("DPI input must sample the selected row through a combinational array read");
    }
    if (cellWrites.size() != 1 || update.results().size() != 3) {
        return status | fail("Expected one indexed writer and three DPI update results");
    }
    const auto write = graph->getOperation(cellWrites.front());
    if (write.operands().size() != 4 || update.operands().size() != 3 ||
        write.operands()[1] != update.results()[2] || write.operands()[2] != update.results()[0] ||
        write.operands()[3] != update.operands()[2] ||
        getAttrStrings(write, "eventEdge") != std::vector<std::string>{"posedge"} ||
        getAttrInt(write, "writerOrder") != 0) {
        status |= fail("Current DPI address and return must feed the indexed NBA on the same edge");
    }
    const auto enable = graph->valueDef(write.operands()[0]);
    if (!enable.valid() || graph->opKind(enable) != op::sliceStatic ||
        graph->opOperands(enable)[0] != update.results()[1] ||
        getAttrInt(graph->getOperation(enable), "sliceStart") != 0 ||
        graph->valueWidth(write.operands()[0]) != 1) {
        status |= fail("Array write enable must sample bit zero of the current DPI output");
    }
    return status;
}

int testDpiSampleContext(const std::filesystem::path& sourcePath) {
    constexpr std::string_view top = "graph_assembly_dpi_sample_context";
    auto bundle = compileInput(sourcePath, top);
    if (!bundle || !bundle->compilation) {
        return fail("Failed to compile DPI sample context fixture");
    }
    wolvrix::lib::ingest::ConvertDriver driver;
    wolvrix::lib::core::Design design;
    try {
        design = driver.convert(bundle->compilation->getRoot());
    } catch (const wolvrix::lib::ingest::ConvertAbort&) {
        for (const auto& message : driver.diagnostics().messages()) {
            std::cerr << message.message << '\n';
        }
        return fail("Failed to ingest DPI sample context fixture");
    }
    const auto* graph = design.findGraph(top);
    if (!graph || driver.diagnostics().hasError()) {
        return fail("Missing DPI sample context graph");
    }

    OperationId observer, copyOut, comparison;
    for (const auto id : graph->operations()) {
        const auto op = graph->getOperation(id);
        if (op.kind() == op::dpicCall) {
            const auto target = getAttrString(op, "targetImportSymbol");
            if (target == "dpi_observe") {
                observer = id;
            } else if (target == "dpi_signed_wide") {
                copyOut = id;
            }
        } else if (op.kind() == op::lt) {
            comparison = id;
        }
    }
    if (!observer.valid() || graph->opOperands(observer).size() != 3 ||
        getAttrStrings(graph->getOperation(observer), "eventEdge") !=
            std::vector<std::string>{"posedge"}) {
        return fail("Expected a guarded DPI call with an input and a rising edge");
    }
    constexpr std::string_view sampledArrays[] = {"guards", "inputs", "events"};
    for (std::size_t i = 0; i < 3; ++i) {
        const auto read = graph->valueDef(graph->opOperands(observer)[i]);
        if (!read.valid() || graph->opKind(read) != op::registerReadArrayPort ||
            getAttrString(graph->getOperation(read), "regSymbol") != sampledArrays[i] ||
            graph->opOperands(read).size() != 1) {
            return fail("DPI call must sample the current row of " + std::string(sampledArrays[i]));
        }
    }

    if (!comparison.valid() || !copyOut.valid() || graph->opResults(copyOut).size() != 1) {
        return fail("Expected the signed DPI result and its comparison");
    }
    const auto narrow = graph->opOperands(comparison)[0];
    const auto cast = graph->valueDef(narrow);
    if (graph->valueWidth(narrow) != 8 || !graph->getValue(narrow).isSigned() ||
        !cast.valid() || graph->opKind(cast) != op::assign) {
        return fail("Truncated copy-out must retain the automatic local's signed type");
    }
    const auto bits = graph->valueDef(graph->opOperands(cast)[0]);
    if (!bits.valid() || graph->opKind(bits) != op::sliceStatic ||
        graph->opOperands(bits)[0] != graph->opResults(copyOut)[0] ||
        getAttrInt(graph->getOperation(bits), "sliceStart") != 0) {
        return fail("Signed comparison must use the low eight bits of the current call result");
    }
    return 0;
}

} // namespace

int main() {
    const std::filesystem::path sourcePath = WOLF_SV_INGEST_GRAPH_ASSEMBLY_DPI_DISPLAY_DATA_PATH;
    int status = testGraphAssemblyDpiDisplay(sourcePath);
    status |= testDpiSampleContext(sourcePath);
    return status;
}
