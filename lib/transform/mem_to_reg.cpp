#include "transform/mem_to_reg.hpp"

#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "input_validation.hpp"

#include <slang/numeric/SVInt.h>

#include <array>
#include <bit>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace wolvrix::lib::transform {
namespace {

using namespace core;
namespace grh = dialect::grh;
namespace op = dialect::grh::op;

std::string validateInputGraph(const Graph& graph)
{
    if (graph.semanticTree()) {
        return "SemanticTree Node membership is not supported";
    }
    return detail::validateRtlInput(graph);
}

slang::SVInt initBits(std::string_view literal, int32_t width)
{
    if (literal == "x" || literal == "'x" || literal == "'X") {
        return slang::SVInt::createFillX(width, false);
    }
    if (literal == "z" || literal == "'z" || literal == "'Z") {
        return slang::SVInt::createFillZ(width, false);
    }
    if (literal == "'1") {
        return ~slang::SVInt(width, 0, false);
    }
    if (literal == "'0") {
        return slang::SVInt(width, 0, false);
    }
    return slang::SVInt::fromString(literal).resize(width);
}

// A scalar has no readmem InitSpec. The legacy pass skipped file initializers
// in both modes, and strict mode also required an explicit literal initializer.
std::vector<grh::InitSpec> projectInit(const Graph& graph, OperationId declaration,
                                       const LogicalType& type, bool strict)
{
    const int64_t rows = type.shape.front();
    const auto init = grh::explicitStateInitSpec(graph, declaration);
    if (strict && init.empty()) {
        throw std::invalid_argument("strict-init requires explicit literal initialization");
    }
    std::vector<grh::InitSpec> projected(static_cast<std::size_t>(rows));
    const int32_t leafWidth = type.leafWidth();
    for (const auto& step : init) {
        if (step.kind == grh::InitKind::Readmem) {
            throw std::invalid_argument("readmem initialization cannot be projected");
        }
        const bool random = step.kind == grh::InitKind::Random || step.random;
        if (strict && random) {
            throw std::invalid_argument("strict-init requires literal initialization");
        }

        const int64_t begin = step.start.value_or(0);
        const int64_t end = begin + step.count.value_or(rows - begin);
        if (step.kind == grh::InitKind::Constant) {
            const auto bits = initBits(step.value, type.width);
            if (strict && bits.hasUnknown()) {
                throw std::invalid_argument("strict-init requires a known literal");
            }
            for (int64_t row = begin; row < end; ++row) {
                const auto offset = static_cast<int32_t>(row * leafWidth);
                auto leaf = bits.slice(offset + leafWidth - 1, offset);
                leaf.setSigned(type.isSigned);
                projected[row].push_back({grh::InitKind::Constant,
                    leaf.toString(slang::LiteralBase::Binary, true, leafWidth)});
            }
        } else {
            if (strict && initBits(step.value, leafWidth).hasUnknown()) {
                throw std::invalid_argument("strict-init requires a known literal");
            }
            const grh::InitStep scalar{
                .kind = random ? grh::InitKind::Random : grh::InitKind::Constant,
                .value = random ? std::string{} : step.value,
                .seed = step.seed,
            };
            for (int64_t row = begin; row < end; ++row) {
                projected[row].push_back(scalar);
            }
        }
    }
    return projected;
}

std::string uniqueRowName(const Graph& graph, std::string_view symbol, int64_t row)
{
    const std::string base = std::string(symbol) + "$row$" + std::to_string(row);
    std::string name = base;
    for (int64_t suffix = 1; graph.findOperation(name) || graph.findValue(name); ++suffix) {
        name = base + "$m2r$" + std::to_string(suffix);
    }
    return name;
}

ValueId makeValueOp(Graph& graph, OperationKind kind, const LogicalType& type,
                    std::span<const ValueId> operands, OperationId source)
{
    const auto operation = graph.createTemporaryOperation(kind);
    const auto value = graph.createTemporaryValue(type);
    graph.replaceOperands(operation, operands);
    graph.addResult(operation, value);
    graph.copyOpSrcLoc(operation, graph, source);
    return value;
}

ValueId makeConstant(Graph& graph, const LogicalType& type, int64_t number, OperationId source)
{
    const auto value = makeValueOp(graph, op::constant, type, {}, source);
    graph.setAttr(graph.valueDef(value), "constValue",
                  std::to_string(type.width) + (type.isSigned ? "'sd" : "'d") + std::to_string(number));
    return value;
}

ValueId rowHit(Graph& graph, ValueId index, int64_t row, OperationId source)
{
    auto indexType = graph.valueLogicalType(index);
    indexType.shape.clear();
    const LogicalType bit{ValueType::Logic, 1, false, indexType.domain};
    // Avoid truncating an unrepresentable row to a different address.
    if (std::bit_width(static_cast<uint64_t>(row)) >
        static_cast<unsigned>(indexType.width - indexType.isSigned)) {
        return makeConstant(graph, bit, 0, source);
    }
    const auto address = makeConstant(graph, indexType, row, source);
    return makeValueOp(graph, op::eq, bit, std::array{index, address}, source);
}

void rewriteRead(Graph& graph, OperationId port, const std::vector<std::string>& symbols)
{
    const auto index = graph.opOperands(port).front();
    const auto result = graph.opResults(port).front();
    const auto type = graph.valueLogicalType(result);
    auto selected = makeConstant(graph, type, 0, port);
    for (std::size_t row = symbols.size(); row-- > 0;) {
        const auto value = makeValueOp(graph, op::registerReadPort, type, {}, port);
        graph.setAttr(graph.valueDef(value), "regSymbol", symbols[row]);
        graph.copyValueSrcLoc(value, graph, result);
        const auto hit = rowHit(graph, index, static_cast<int64_t>(row), port);
        const std::array operands{hit, value, selected};
        if (row == 0) {
            // Reuse the original result so declared symbols and port bindings survive.
            graph.replaceOperands(port, operands);
            graph.eraseAttr(port, "regSymbol");
            graph.setOpKind(port, op::mux);
        } else {
            selected = makeValueOp(graph, op::mux, type, operands, port);
        }
    }
}

void rewriteWrite(Graph& graph, OperationId port, const std::vector<std::string>& symbols)
{
    const auto source = graph.getOperation(port);
    const bool fill = source.kind() == op::registerFillPort;
    const bool masked = source.kind() == op::registerWriteArrayMaskPort;
    const auto kind = masked ? op::registerWriteMaskPort : op::registerWritePort;
    const auto& original = source.operands();
    const std::size_t dataSlot = fill ? 1 : 2;
    std::vector<ValueId> operands{original.front()};
    operands.insert(operands.end(), original.begin() + dataSlot, original.end());
    for (std::size_t row = 0; row < symbols.size(); ++row) {
        if (!fill) {
            const auto enable = original.front();
            const auto hit = rowHit(graph, original[1], static_cast<int64_t>(row), port);
            auto enableType = graph.valueLogicalType(enable);
            enableType.domain = graph.valueDomain(hit) == LogicDomain::FourState
                ? LogicDomain::FourState : enableType.domain;
            operands.front() = makeValueOp(graph, op::bitAnd, enableType, std::array{enable, hit}, port);
        }
        const auto writer = graph.createTemporaryOperation(kind);
        graph.replaceOperands(writer, operands);
        graph.copyOpSrcLoc(writer, graph, port);
        for (const auto& attr : source.attrs()) {
            if (attr.key == "regSymbol") {
                continue;
            }
            if (!fill && (attr.key == "firrtl.clockOperand" || attr.key == "firrtl.asyncResetOperand")) {
                graph.setAttr(writer, attr.key, std::get<int64_t>(attr.value) - 1);
            } else {
                // Keeping the original order value preserves precedence on every row.
                graph.setAttr(writer, attr.key, attr.value);
            }
        }
        graph.setAttr(writer, "regSymbol", symbols[row]);
    }
    graph.eraseOp(port);
}

std::string_view portProblem(const Graph& graph, OperationId port)
{
    const auto kind = graph.opKind(port);
    const auto operands = graph.opOperands(port);
    const auto results = graph.opResults(port);
    if (kind == op::registerReadArrayPort) {
        if (operands.size() != 1 || results.size() != 1 || !graph.valueShape(results.front()).empty()) {
            return "requires a fully indexed scalar read";
        }
        if (graph.valueType(operands.front()) != ValueType::Logic) {
            return "requires a logic index";
        }
        return {};
    }
    if (kind != op::registerWriteArrayPort && kind != op::registerWriteArrayMaskPort &&
        kind != op::registerFillPort) {
        return "requires fully indexed reads and writes or a fill port";
    }
    const auto eventStart = grh::firstEventOperandIndex(graph, port);
    if (!eventStart || !results.empty()) {
        return "invalid write port layout";
    }
    if (kind != op::registerFillPort &&
        (grh::arrayPortIndexCount(graph, port) != 1 || !graph.valueShape(operands[2]).empty())) {
        return "requires a fully indexed scalar write";
    }
    if (kind != op::registerFillPort && graph.valueType(operands[1]) != ValueType::Logic) {
        return "requires a logic index";
    }
    return {};
}

} // namespace

MemToRegPass::MemToRegPass(MemToRegOptions options)
    : core::Pass("mem-to-reg", "mem-to-reg", "Lower small register arrays to scalar rows", validateInputGraph),
      options_(std::move(options))
{
}

core::PassResult MemToRegPass::run()
{
    const std::unordered_set<std::string_view> selection(options_.memorySymbols.begin(),
                                                         options_.memorySymbols.end());
    std::size_t converted = 0;
    std::size_t registers = 0;
    std::size_t reads = 0;
    std::size_t writes = 0;
    for (auto* graph : graphs()) {
        std::vector<OperationId> candidates;
        std::unordered_map<std::string_view, std::vector<OperationId>> ports;
        for (const auto operation : graph->operations()) {
            if (graph->opKind(operation) != op::registerDecl || !graph->opAttrRange(operation).find("shape")) {
                continue;
            }
            const auto name = graph->symbolText(graph->operationSymbol(operation));
            if (selection.empty() || selection.contains(name)) {
                candidates.push_back(operation);
                ports.try_emplace(name);
            }
        }
        if (candidates.empty()) {
            continue;
        }
        for (const auto operation : graph->operations()) {
            const auto ref = graph->opAttrRange(operation).find("regSymbol");
            if (!ref) {
                continue;
            }
            const auto name = ref->value().get<std::string>();
            if (name) {
                if (const auto candidate = ports.find(*name); candidate != ports.end()) {
                    candidate->second.push_back(operation);
                }
            }
        }

        for (const auto declaration : candidates) {
            const auto source = graph->getOperation(declaration);
            const std::string name(source.symbolText());
            const auto& references = ports.at(name);
            LogicalType type;
            std::vector<grh::InitSpec> init;
            std::string problem;
            try {
                type = grh::stateLogicalType(*graph, declaration);
                if (type.shape.empty()) {
                    continue;
                }
                if (type.shape.size() != 1) {
                    problem = "requires a rank-1 register declaration";
                } else if (type.shape.front() > options_.rowLimit) {
                    problem = "row count exceeds -row-limit";
                } else {
                    for (const auto port : references) {
                        problem = portProblem(*graph, port);
                        if (!problem.empty()) {
                            break;
                        }
                    }
                    if (problem.empty()) {
                        init = projectInit(*graph, declaration, type, options_.strictInit);
                    }
                }
            } catch (const std::exception& failure) {
                problem = failure.what();
            }
            if (!problem.empty()) {
                warning(*graph, source, std::move(problem));
                continue;
            }

            const auto rows = type.shape.front();
            std::vector<std::string> symbols;
            symbols.reserve(static_cast<std::size_t>(rows));
            const bool isDeclared = graph->isDeclaredSymbol(graph->operationSymbol(declaration));
            for (int64_t row = 0; row < rows; ++row) {
                symbols.push_back(uniqueRowName(*graph, name, row));
                const auto symbol = graph->internSymbol(symbols.back());
                const auto scalar = graph->createOperation(op::registerDecl, symbol);
                for (const auto& attr : source.attrs()) {
                    if (attr.key != "shape" && attr.key != "width" && !attr.key.starts_with("initSpec")) {
                        graph->setAttr(scalar, attr.key, attr.value);
                    }
                }
                graph->setAttr(scalar, "width", static_cast<int64_t>(type.leafWidth()));
                graph->copyOpSrcLoc(scalar, *graph, declaration);
                if (!init[row].empty()) {
                    grh::setStateInitSpec(*graph, scalar, init[row]);
                }
                if (isDeclared) {
                    graph->addDeclaredSymbol(symbol);
                }
            }
            for (const auto port : references) {
                if (graph->opKind(port) == op::registerReadArrayPort) {
                    rewriteRead(*graph, port, symbols);
                    ++reads;
                } else {
                    rewriteWrite(*graph, port, symbols);
                    ++writes;
                }
            }
            graph->eraseOp(declaration);
            ++converted;
            registers += symbols.size();
        }
    }
    logInfo("mem-to-reg: converted=" + std::to_string(converted) +
            " regs_created=" + std::to_string(registers) +
            " read_rewritten=" + std::to_string(reads) +
            " write_rewritten=" + std::to_string(writes));
    return {.changed = converted != 0};
}

} // namespace wolvrix::lib::transform
