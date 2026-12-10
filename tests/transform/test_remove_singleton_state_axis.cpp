#include "core/attributes.hpp"
#include "transform/pass_factory.hpp"
#include "../ingest/firrtl_four_state_fixture.hpp"
#include "../ingest/firrtl_test_fixture.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"

#include <map>

namespace {
using namespace firrtl_test;

constexpr std::string_view passName = "remove-singleton-state-axis";

void runPass(::wolvrix::lib::core::Design& design, std::string_view name, bool keepDeclared = false) {
    ::wolvrix::lib::core::PassManager manager;
    manager.options().keepDeclaredSymbols = keepDeclared;
    std::string error;
    auto pass = tx::makePass(name, {}, error);
    require(bool(pass), error);
    manager.addPass(std::move(pass));
    ::wolvrix::lib::core::PassDiagnostics diagnostics;
    const auto result = manager.run(design, diagnostics);
    std::string messages;
    for (const auto& diagnostic : diagnostics.messages()) messages += diagnostic.message + '\n';
    require(result.success && !diagnostics.hasError(), messages);
}

struct WriterSignature {
    std::vector<std::string> events;
    uint32_t sourceLine;
    unsigned clockBoundaries;
    friend bool operator==(const WriterSignature&, const WriterSignature&) = default;
};

std::map<int64_t, WriterSignature> writers(const ::wolvrix::lib::core::Graph& graph) {
    std::map<int64_t, WriterSignature> results;
    for (const auto operation : graph.operations()) {
        const auto kind = graph.opKind(operation);
        if (!::wolvrix::lib::dialect::grh::isRegisterWritePortKind(kind) ||
            ::wolvrix::lib::core::readAttribute<std::string>(graph, operation, "regSymbol") != "r") continue;
        const auto order = ::wolvrix::lib::core::readAttribute<int64_t>(graph, operation, "writerOrder").value();
        const auto events = ::wolvrix::lib::core::readAttribute<std::vector<std::string>>(graph, operation, "eventEdge").value();
        const auto clock = ::wolvrix::lib::core::readAttribute<int64_t>(graph, operation, "firrtl.clockOperand").value();
        const auto operands = graph.opOperands(operation);
        require(clock >= 0 && static_cast<std::size_t>(clock) < operands.size() &&
                operands[clock] == graph.inputPortValue("clk"), "writer clock index does not point to clk");
        unsigned clockBoundaries = 0;
        for (const auto& edge : graph.semanticBoundaryUsesForOperation(operation)) {
            if (edge.kind != "clock") continue;
            ++clockBoundaries;
            require(edge.operandIndex == static_cast<uint32_t>(clock) && edge.value == operands[clock],
                    "writer clock boundary has a stale operand index");
        }
        const WriterSignature signature{events, graph.opSrcLoc(operation).value().line, clockBoundaries};
        require(results.emplace(order, signature).second,
                "duplicate writer order");
    }
    return results;
}

void exerciseBehavior(const wolvrix::lib::core::Graph& before, const wolvrix::lib::core::Graph& after,
                      ingest::FirrtlInvalidPolicy policy) {
    const FourStateFixture reference(before);
    const FourStateFixture candidate(after);
    auto referenceRegisters = reference.initialRegisters();
    auto candidateRegisters = candidate.initialRegisters();
    FourStateFixture::Inputs referenceInputs;
    FourStateFixture::Inputs candidateInputs;
    for (const auto& port : before.inputPorts()) {
        const auto corresponding = after.inputPortValue(port.name);
        require(bool(corresponding), "singleton scalarization lost an input port");
        referenceInputs.emplace(port.value, 0);
        candidateInputs.emplace(corresponding, 0);
    }
    require(before.outputPorts().size() == after.outputPorts().size(),
            "singleton scalarization changed the output count");

    unsigned sample = 0;
    const auto step = [&](std::initializer_list<std::pair<std::string_view, unsigned>> updates,
                          unsigned stored, bool inRange) {
        const auto previousReferenceInputs = referenceInputs;
        const auto previousCandidateInputs = candidateInputs;
        for (const auto& [name, value] : updates) {
            referenceInputs.at(before.inputPortValue(name)) = value;
            candidateInputs.at(after.inputPortValue(name)) = value;
        }
        reference.step(previousReferenceInputs, referenceInputs, referenceRegisters);
        candidate.step(previousCandidateInputs, candidateInputs, candidateRegisters);
        ++sample;
        const auto output = [&](std::string_view name) {
            return candidate.evaluate(after.outputPortValue(name), candidateInputs, candidateRegisters);
        };
        for (const auto& port : before.outputPorts()) {
            require(exactlyEqual(reference.evaluate(port.value, referenceInputs, referenceRegisters), output(port.name)),
                    "singleton scalarization changed " + port.name + " at sample " + std::to_string(sample));
        }

        const slang::SVInt expected(4, stored, false);
        require(exactlyEqual(output("wholeOut"), expected) && exactlyEqual(output("staticOut"), expected),
                "whole and indexed reads did not observe the same register");
        const auto invalid = policy == ingest::FirrtlInvalidPolicy::Unknown ? slang::SVInt::createFillX(4, false)
                                                                            : slang::SVInt(4, 0, false);
        require(exactlyEqual(output("dynamicOut"), inRange ? expected : invalid),
                "dynamic read ignored the index or invalid policy");
    };
    step({{"clk", 0}, {"arst", 1}}, 6, true);
    step({{"arst", 0}, {"wholeEn", 1}, {"wholeData", 3}}, 6, true);
    step({{"clk", 1}}, 3, true);
    step({{"clk", 0}, {"staticEn", 1}, {"dynamicEn", 1}, {"dynamicData", 12}}, 3, true);
    step({{"clk", 1}}, 12, true);
    step({{"clk", 0}, {"idx", 4}}, 12, false);
    step({{"clk", 1}}, 9, false);
    step({{"clk", 0}, {"wholeEn", 0}, {"staticEn", 0}}, 9, false);
    step({{"clk", 1}}, 9, false);
    step({{"arst", 1}, {"idx", 0}}, 6, true);
}

void singletonState(ingest::FirrtlInvalidPolicy policy) {
    auto result = read(WOLVRIX_SINGLETON_STATE_INPUT, true, policy);
    require(result.success(), diagnostics(result));
    auto& design = *result.design;
    runPass(design, "xmr-resolve", true);
    runPass(design, "hier-flatten", true);
    auto original = design.clone();
    const auto& before = *original.findGraph("top");
    const auto state = before.findOperation("r");
    const std::vector<int64_t> singleton{1};
    require(state && ::wolvrix::lib::dialect::grh::stateLogicalType(before, state).shape == singleton, "missing original singleton register");
    const auto originalWriters = writers(before);
    require(originalWriters.size() == 4, "fixture does not contain four ordered writers");

    runPass(design, passName);
    runPass(design, "grh.verify");
    const auto& graph = *design.findGraph("top");
    const auto scalarState = graph.findOperation("r");
    require(bool(scalarState), "singleton rewrite lost the register symbol");
    const auto scalarType = ::wolvrix::lib::dialect::grh::stateLogicalType(graph, scalarState);
    require(scalarType.shape.empty() && scalarType.width == 4 && scalarType.domain == ::wolvrix::lib::core::LogicDomain::FourState,
            "register did not become a four-bit scalar in the original domain");
    require(::wolvrix::lib::dialect::grh::stateInitSpec(graph, scalarState) == ::wolvrix::lib::dialect::grh::stateInitSpec(before, state),
            "singleton rewrite changed initialization");
    require(writers(graph) == originalWriters, "singleton rewrite changed writer order, events or provenance");
    require(graph.valueLogicalType(graph.inputPortValue("wholeData")).shape == singleton &&
            graph.valueLogicalType(graph.outputPortValue("wholeOut")).shape == singleton,
            "singleton rewrite changed a shaped external port");

    unsigned scalarReads = 0;
    unsigned memories = 0;
    for (const auto operation : graph.operations()) {
        if (::wolvrix::lib::core::readAttribute<std::string>(graph, operation, "regSymbol") == "r") {
            const auto kind = graph.opKind(operation);
            require(kind != ::wolvrix::lib::dialect::grh::op::registerReadArrayPort && kind != ::wolvrix::lib::dialect::grh::op::registerWriteArrayPort,
                    "singleton scalarization left an indexed state access");
            if (kind == ::wolvrix::lib::dialect::grh::op::registerReadPort) {
                ++scalarReads;
                require(graph.valueLogicalType(graph.opResults(operation)[0]) == scalarType,
                        "state read retained the removed axis");
            }
            if (kind == ::wolvrix::lib::dialect::grh::op::registerWritePort)
                require(graph.valueLogicalType(graph.opOperands(operation)[1]) == scalarType,
                        "state writer payload retained the removed axis");
        }
        if (graph.opKind(operation) == ::wolvrix::lib::dialect::grh::op::registerDecl &&
            ::wolvrix::lib::core::readAttribute<std::string>(graph, operation, "firrtl.memory") == "m") {
            ++memories;
            require(::wolvrix::lib::dialect::grh::stateLogicalType(graph, operation).shape == singleton,
                    "ordinary-register pass changed depth-one memory storage");
        }
    }
    require(scalarReads > 0 && memories == 1, "fixture did not observe scalar reads and one memory");
    const auto owners = graph.opSemanticIds(scalarState);
    require(owners.size() == 1 && graph.semanticTree()->path(owners[0]) == std::vector<std::string>({"top", "r"}),
            "singleton rewrite changed the register's FIRRTL source path");
    require(graph.validateSemanticTree().empty() && graph.validateSemanticBindings().empty() &&
            graph.validateUseLists().empty(),
            "singleton rewrite corrupted semantic ownership or users");
    exerciseBehavior(before, graph, policy);
}
}

int main() {
    try {
        singletonState(ingest::FirrtlInvalidPolicy::Unknown);
        singletonState(ingest::FirrtlInvalidPolicy::Zero);
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
