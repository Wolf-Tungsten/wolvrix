#include "ingest/sv.hpp"
#include "dialect/grh/ops.hpp"

#include <array>
#include <filesystem>
#include <iostream>
#include <memory>
#include <set>
#include <string>

#include "slang/analysis/AnalysisManager.h"
#include "slang/driver/Driver.h"

namespace {

using wolvrix::lib::core::OperationKind;
namespace op = wolvrix::lib::dialect::grh::op;

int fail(const std::string& message) {
    std::cerr << "[ingest-expression-width] " << message << '\n';
    return 1;
}

struct CompilationBundle {
    slang::driver::Driver driver;
    std::unique_ptr<slang::ast::Compilation> compilation;
};

std::unique_ptr<CompilationBundle> compileInput(const std::filesystem::path& sourcePath,
                                                std::string_view top = "expression_width") {
    auto bundle = std::make_unique<CompilationBundle>();
    auto& driver = bundle->driver;
    driver.addStandardArgs();
    driver.languageVersion = slang::LanguageVersion::v1800_2023;
    driver.options.topModules.emplace_back(top);
    const std::string path = sourcePath.string();
    const char* argv[] = {"ingest-expression-width", path.c_str()};
    if (!driver.parseCommandLine(2, argv) || !driver.processOptions() ||
        !driver.parseAllSources()) {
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

int testExpressionWidths(const std::filesystem::path& sourcePath) {
    auto bundle = compileInput(sourcePath);
    if (!bundle) {
        return fail("Failed to compile " + sourcePath.string());
    }
    wolvrix::lib::ingest::ConvertDriver driver;
    const wolvrix::lib::core::Design design = driver.convert(bundle->compilation->getRoot());
    if (!driver.diagnostics().empty()) {
        return fail("Unexpected ingest diagnostics");
    }
    const wolvrix::lib::core::Graph* graph = design.findGraph("expression_width");
    if (!graph) {
        return fail("Missing expression_width graph");
    }

    constexpr std::array booleanKinds = {
        ::wolvrix::lib::dialect::grh::op::eq, ::wolvrix::lib::dialect::grh::op::ne, ::wolvrix::lib::dialect::grh::op::caseEq,
        ::wolvrix::lib::dialect::grh::op::caseNe, ::wolvrix::lib::dialect::grh::op::wildcardEq, ::wolvrix::lib::dialect::grh::op::wildcardNe,
        ::wolvrix::lib::dialect::grh::op::lt, ::wolvrix::lib::dialect::grh::op::le, ::wolvrix::lib::dialect::grh::op::gt, ::wolvrix::lib::dialect::grh::op::ge,
        ::wolvrix::lib::dialect::grh::op::logicAnd, ::wolvrix::lib::dialect::grh::op::logicOr, ::wolvrix::lib::dialect::grh::op::logicNot,
        ::wolvrix::lib::dialect::grh::op::reduceAnd, ::wolvrix::lib::dialect::grh::op::reduceOr, ::wolvrix::lib::dialect::grh::op::reduceXor,
        ::wolvrix::lib::dialect::grh::op::reduceNand, ::wolvrix::lib::dialect::grh::op::reduceNor, ::wolvrix::lib::dialect::grh::op::reduceXnor
    };
    std::array<unsigned, booleanKinds.size()> counts{};
    unsigned targetOrs = 0;
    unsigned targetMuxes = 0;
    unsigned predicateMuxes = 0;
    unsigned products = 0;
    for (const wolvrix::lib::core::OperationId id : graph->operations()) {
        const wolvrix::lib::core::Operation op = graph->getOperation(id);
        if (op.kind() == ::wolvrix::lib::dialect::grh::op::mul) {
            ++products;
            if (op.results().size() != 1 || graph->getValue(op.results()[0]).width() != 22) {
                return fail("Product must wrap at its elaborated 22-bit operand width");
            }
        }
        if (op.kind() == ::wolvrix::lib::dialect::grh::op::bitOr) {
            ++targetOrs;
            if (op.results().size() != 1 || graph->getValue(op.results()[0]).width() != 22) {
                return fail("Target OR must preserve 22 bits before boolean evaluation: " +
                            std::string(op.symbolText()));
            }
            for (const auto operand : op.operands()) {
                if (graph->getValue(operand).width() != 22) {
                    return fail("Target OR operand was truncated");
                }
            }
        }
        if (op.kind() == ::wolvrix::lib::dialect::grh::op::mux) {
            if (op.operands().size() != 3 || op.results().size() != 1 ||
                graph->getValue(op.operands()[0]).width() != 1) {
                return fail("Mux must have a one-bit condition and two value operands");
            }
            const auto width = graph->getValue(op.results()[0]).width();
            if (width == 22) {
                ++targetMuxes;
            } else if (width == 1) {
                ++predicateMuxes;
                const auto predicate = graph->getValue(op.operands()[0]);
                if (!predicate.definingOp().valid() ||
                    graph->getOperation(predicate.definingOp()).kind() != ::wolvrix::lib::dialect::grh::op::reduceOr) {
                    return fail("Wide conditional predicate must test all 22 bits");
                }
            } else {
                return fail("Unexpected target Mux width " + std::to_string(width));
            }
        }
        for (std::size_t i = 0; i < booleanKinds.size(); ++i) {
            if (op.kind() != booleanKinds[i]) {
                continue;
            }
            ++counts[i];
            if (op.results().size() != 1 || graph->getValue(op.results()[0]).width() != 1) {
                return fail("Boolean result must be one bit");
            }
            for (const auto operand : op.operands()) {
                if (graph->getValue(operand).width() != 22) {
                    return fail(std::string(wolvrix::lib::core::toString(op.kind())) +
                                " operand lost target bits");
                }
            }
        }
    }
    if (targetOrs != 23 || targetMuxes != 46 || predicateMuxes != 2 || products != 4) {
        return fail("Missing target selections or conditional predicate coverage");
    }
    for (std::size_t i = 0; i < counts.size(); ++i) {
        if (counts[i] == 0) {
            return fail("Missing coverage for " +
                        std::string(wolvrix::lib::core::toString(booleanKinds[i])));
        }
    }
    return 0;
}

int testMultiplyWidths(const std::filesystem::path& sourcePath) {
    constexpr std::string_view top = "stmt_lowerer_mul_widths";
    auto bundle = compileInput(sourcePath, top);
    if (!bundle) {
        return fail("Failed to compile multiplication fixture");
    }
    wolvrix::lib::ingest::ConvertDriver driver;
    const auto design = driver.convert(bundle->compilation->getRoot());
    const auto* graph = design.findGraph(top);
    if (!graph || driver.diagnostics().hasError()) {
        return fail("Failed to ingest multiplication fixture");
    }
    std::multiset<int32_t> widths;
    for (const auto id : graph->operations()) {
        if (graph->opKind(id) != op::mul) {
            continue;
        }
        const auto width = graph->valueWidth(graph->opResults(id)[0]);
        widths.insert(width);
        for (const auto operand : graph->opOperands(id)) {
            if (graph->valueWidth(operand) != width) {
                return fail("Multiply operands must use the elaborated product width");
            }
        }
    }
    if (widths != std::multiset<int32_t>{53, 106, 128}) {
        return fail("Multiplication must respect the 53-/106-bit concat and 128-bit assignment widths");
    }
    return 0;
}

int testBooleanOperandWidths(const std::filesystem::path& sourcePath) {
    constexpr std::string_view top = "stmt_lowerer_boolean_operand_widths";
    auto bundle = compileInput(sourcePath, top);
    if (!bundle) {
        return fail("Failed to compile comparison fixture");
    }
    wolvrix::lib::ingest::ConvertDriver driver;
    const auto design = driver.convert(bundle->compilation->getRoot());
    const auto* graph = design.findGraph(top);
    if (!graph || driver.diagnostics().hasError()) {
        return fail("Failed to ingest comparison fixture");
    }
    const std::set kinds{op::eq, op::ne, op::caseEq, op::caseNe, op::wildcardEq, op::wildcardNe,
                         op::lt, op::le, op::gt, op::ge, op::logicAnd, op::logicOr};
    std::set<OperationKind> seen;
    for (const auto id : graph->operations()) {
        const auto kind = graph->opKind(id);
        if (!kinds.contains(kind)) {
            continue;
        }
        const auto operands = graph->opOperands(id);
        if (operands.size() != 2 || graph->valueWidth(operands[0]) != 64 ||
            graph->valueWidth(operands[1]) != 64 ||
            graph->valueWidth(graph->opResults(id)[0]) != 1) {
            return fail("Boolean result width leaked into a 64-bit predicate operand");
        }
        seen.insert(kind);
    }
    if (seen != kinds) {
        return fail("Missing comparison/logical width cases");
    }
    return 0;
}

} // namespace

int main() {
    const std::filesystem::path sourcePath = WOLVRIX_INGEST_EXPRESSION_WIDTH_DATA_PATH;
    int status = testExpressionWidths(sourcePath);
    status |= testMultiplyWidths(sourcePath);
    status |= testBooleanOperandWidths(sourcePath);
    return status;
}
