#include "../../lib/transform/constant_state.hpp"
#include "core/state.hpp"
#include "core/transform.hpp"
#include "ingest/firrtl.hpp"
#include "grhsim_oracle.hpp"

#include <algorithm>
#include <array>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using namespace wolvrix::lib;
using grh::OperationId;
using grh::OperationKind;

void require(bool condition, const std::string& message)
{
    if (!condition) throw std::runtime_error(message);
}

void run(grh::Design& design, const std::string& name,
         std::vector<std::string_view> arguments = {})
{
    const bool binary = name == "expr-opt" || name == "used-bits" || name == "split-nodes" ||
        name == "constant-analysis";
    if (binary) arguments = {"-semantics=2state"};
    std::string error;
    auto pass = transform::makePass(name, arguments, error);
    require(bool(pass), "F33 native factory rejected " + name + ": " + error);
    transform::PassManager manager;
    manager.options().keepDeclaredSymbols = false;
    manager.addPass(std::move(pass));
    transform::PassDiagnostics diagnostics;
    const auto result = manager.run(design, diagnostics);
    if (!result.success) for (const auto& diagnostic : diagnostics.messages()) std::cerr << diagnostic.message << '\n';
    require(result.success, "F33 native pipeline failed at " + name);
}

void validate(const grh::Graph& graph, const std::string& stage)
{
    require(graph.validateSemanticTree().empty(), stage + " invalid SemanticTree");
    require(graph.validateSemanticBindings().empty(), stage + " invalid source binding");
    require(graph.validateUseLists().empty(), stage + " invalid use lists");
}

struct RetainedOperation {
    OperationId operation;
    OperationKind kind;
    std::vector<grh::ValueId> operands;
    std::vector<std::string> events;
};

void pipeline(bool annotations)
{
    ingest::IngestRequest request;
    request.sources.push_back({ingest::SourceLanguage::Firrtl, WOLVRIX_F33_PIPELINE_INPUT, "f33-state-memory"});
    request.firrtl.nodeAnnotations = annotations;
    request.firrtl.initPolicy = ingest::FirrtlInitPolicy::Zero;
    request.firrtl.invalidPolicy = ingest::FirrtlInvalidPolicy::Zero;
    auto ingested = ingest::readSources(request);
    if (!ingested.success()) for (const auto& diagnostic : ingested.diagnostics) std::cerr << diagnostic.message << '\n';
    require(ingested.success(), "F33 state/memory FIRRTL ingest failed");
    auto& design = *ingested.design;
    for (const std::string name : {"xmr-resolve", "hier-flatten", "comb-loop-elim", "split-static-array",
            "dead-code-elim", "expr-opt", "used-bits", "split-nodes", "dead-code-elim"})
        run(design, name);
    auto* selected = design.findGraph("F33StateMemory");
    require(selected != nullptr, "F33 native top disappeared");
    auto& graph = *selected;
    validate(graph, "Q0");
    auto before = design.clone();
    const auto opCount = graph.operations().size(), valueCount = graph.values().size();
    const std::vector<grh::SemanticBinding> bindings(graph.semanticBindings().begin(), graph.semanticBindings().end());
    std::vector<grh::SemanticNodeState> nodes;
    if (graph.semanticTree())
        for (const auto& binding : graph.semanticBindings())
            if (std::none_of(nodes.begin(), nodes.end(), [&](const auto& node) { return node.id == binding.semantic; }))
                nodes.push_back(graph.semanticNodeState(binding.semantic));
    std::vector<RetainedOperation> retained;
    std::size_t states = 0, memories = 0, pipelineStates = 0;
    for (const auto op : graph.operations()) {
        const auto kind = graph.opKind(op);
        if (kind == OperationKind::kRegister) {
            ++states;
            memories += graph.opAttrRange(op).find("firrtl.memory").has_value();
            pipelineStates += graph.opAttrRange(op).find("firrtl.memoryPipeline").has_value();
        }
        if (kind == OperationKind::kRegister || kind == OperationKind::kLatch ||
            grh::isRegisterWritePortKind(kind) || kind == OperationKind::kLatchWritePort ||
            kind == OperationKind::kSystemTask || kind == OperationKind::kSystemFunction || kind == OperationKind::kDpicCall)
            retained.push_back({op, kind, {graph.opOperands(op).begin(), graph.opOperands(op).end()},
                transform::grhsim::attribute<std::vector<std::string>>(graph, op, "eventEdge").value_or(std::vector<std::string>{})});
    }
    std::size_t memoryProofs = 0, scalarProofs = 0;
    const auto proofs = transform::detail::findConstantStateReads(graph, true);
    for (const auto& proof : proofs) {
        const auto symbol = transform::grhsim::attribute<std::string>(graph, proof.operation, "regSymbol");
        require(symbol.has_value(), "F33 proof has no register reference");
        const auto declaration = graph.findOperation(*symbol);
        if (graph.opAttrRange(declaration).find("firrtl.memory")) ++memoryProofs;
        else ++scalarProofs;
        require(!proof.bits.hasUnknown() && static_cast<bool>(proof.bits == 0),
            "F33 zero-initialized positive fixture proved a nonzero state");
    }
    require(states >= 5 && memories >= 2 && pipelineStates > 0,
        "F33 accepted prefix did not preserve scalar/array/memory/pipeline state candidates");
    require(memoryProofs >= 2 && scalarProofs > 0,
        "F33 Q0 did not exercise both memory and ordinary initialized-state proofs");
    std::cout << "F33 Q0 " << (annotations ? "nodes" : "plain") << " states=" << states << " memories=" << memories <<
        " pipeline=" << pipelineStates << " memory_proofs=" << memoryProofs << " other_proofs=" << scalarProofs << '\n';
    run(design, "constant-analysis");
    validate(graph, "Q1");
    require(graph.operations().size() == opCount && graph.values().size() == valueCount,
        "F33 ConstantAnalysis performed implicit DCE or created replacement identities");
    require(std::ranges::equal(bindings, graph.semanticBindings()), "F33 ConstantAnalysis changed source endpoint identities");
    for (const auto& node : nodes) require(graph.semanticNodeState(node.id) == node, "F33 ConstantAnalysis changed Node identity/anchors");
    for (const auto& proof : proofs)
        require(graph.opKind(proof.operation) == OperationKind::kConstant, "F33 initialized-state proof was not rewritten in place");
    for (const auto& saved : retained) {
        require(graph.opKind(saved.operation) == saved.kind, "F33 ConstantAnalysis deleted or retyped state/effect writer");
        require(std::ranges::equal(saved.operands, graph.opOperands(saved.operation)), "F33 ConstantAnalysis changed writer/effect operand identity");
        require(transform::grhsim::attribute<std::vector<std::string>>(graph, saved.operation, "eventEdge").value_or(
            std::vector<std::string>{}) == saved.events, "F33 ConstantAnalysis changed state events");
    }
    const auto findEffect = [&](std::string_view label) {
        for (const auto operation : graph.operations()) {
            if (graph.opKind(operation) != OperationKind::kSystemTask) continue;
            const auto attr = graph.opAttrRange(operation).find("firrtl.effectLabel");
            if (attr && attr->value().get<std::string>() == label) return operation;
        }
        return OperationId::invalid();
    };
    const auto findStatementKind = [&](std::string_view kind) {
        for (const auto operation : graph.operations()) {
            if (graph.opKind(operation) != OperationKind::kSystemTask) continue;
            const auto attr = graph.opAttrRange(operation).find("firrtl.statementKind");
            if (attr && attr->value().get<std::string>() == kind) return operation;
        }
        return OperationId::invalid();
    };
    const auto disabledAssertion = findEffect("disabledAssertion");
    const auto dynamicAssertion = findEffect("dynamicAssertion");
    const auto disabledAssumption = findEffect("disabledAssumption");
    const auto intrinsic = findStatementKind("intrinsic");
    require(disabledAssertion.valid() && dynamicAssertion.valid() && disabledAssumption.valid() && intrinsic.valid(),
        "F33 effects fixture lost an assertion or assumption before DCE");
    const auto effectKind = [&](OperationId operation) {
        const auto attr = graph.opAttrRange(operation).find("firrtl.effectKind");
        return attr ? attr->value().get<std::string>().value_or("") : std::string{};
    };
    require(effectKind(disabledAssertion) == "assert" && effectKind(dynamicAssertion) == "assert" &&
        effectKind(disabledAssumption) == "assume", "FIRRTL assertion and assumption kinds were conflated");
    const auto statementKind = [&](OperationId operation) {
        const auto attr = graph.opAttrRange(operation).find("firrtl.statementKind");
        return attr ? attr->value().get<std::string>().value_or("") : std::string{};
    };
    require(statementKind(disabledAssertion) == "assert" && statementKind(disabledAssumption) == "assume" &&
        statementKind(intrinsic) == "intrinsic", "FIRRTL source statement kinds were not retained");
    run(design, "dead-code-elim");
    require(findEffect("disabledAssertion").valid() && findEffect("dynamicAssertion").valid() &&
        findEffect("disabledAssumption").valid() && findStatementKind("intrinsic").valid(),
        "default DCE changed FIRRTL assertion effects");
    run(design, "dead-code-elim", {"-drop-disabled-firrtl-assertions"});
    validate(graph, "Q2");
    const bool disabledRetained = findEffect("disabledAssertion").valid();
    const bool dynamicRetained = findEffect("dynamicAssertion").valid();
    const bool assumptionRetained = findEffect("disabledAssumption").valid();
    const bool intrinsicRetained = findStatementKind("intrinsic").valid();
    require(!disabledRetained && dynamicRetained && assumptionRetained && intrinsicRetained,
        "F33 DCE assertion pruning result disabled=" + std::to_string(disabledRetained) +
        " dynamic=" + std::to_string(dynamicRetained) + " assume=" + std::to_string(assumptionRetained) +
        " intrinsic=" + std::to_string(intrinsicRetained));
    struct Step { uint64_t clock, reset, enable, address, data, expected; };
    const std::array trace{
        Step{0, 0, 0, 0, 3, 0}, Step{1, 0, 0, 1, 7, 0},
        Step{0, 0, 1, 1, 5, 0}, Step{1, 0, 1, 1, 5, 5},
        Step{0, 1, 1, 0, 9, 5}, Step{1, 1, 1, 0, 9, 9},
        Step{0, 0, 0, 1, 44, 9}, Step{1, 0, 0, 1, 44, 9},
        Step{0, 0, 1, 0, 255, 9}, Step{1, 0, 1, 0, 255, 255}};
    grhsim_test::Oracle original(*before.findGraph("F33StateMemory")), candidate(graph);
    for (const auto& step : trace) {
        const std::map<std::string, uint64_t> inputs{{"clock", step.clock}, {"reset", step.reset},
            {"enable", step.enable}, {"assertionPredicate", 1}, {"address", step.address}, {"data", step.data}};
        const auto expected = original.eval(inputs), actual = candidate.eval(inputs);
        require(expected.outputs == actual.outputs && expected.effects == actual.effects,
            "F33 FIRRTL ConstantAnalysis changed observable event behavior");
        for (const auto name : {"scalar", "arrayValue", "asyncValue", "delayedValue"}) {
            const auto value = slang::SVInt::fromString(actual.outputs.at(name));
            require(!value.hasUnknown() && value.as<uint64_t>() == 0,
                std::string("F33 FIRRTL positive state/memory output must remain zero: ") + name);
        }
        const auto changed = slang::SVInt::fromString(actual.outputs.at("changingValue"));
        require(!changed.hasUnknown() && changed.as<uint64_t>() == step.expected,
            "F33 FIRRTL changing state lost initial value, enable or event timing");
    }
    if (annotations) {
        const auto stamp = transform::DesignStamp::capture(graph);
        std::string error;
        auto pass = transform::makePass("alias-analysis", {}, error);
        require(bool(pass), "missing alias-analysis factory");
        transform::PassManager manager;
        manager.addPass(std::move(pass));
        transform::PassDiagnostics diagnostics;
        const auto outcome = manager.run(design, diagnostics);
        require(!outcome.success && !outcome.changed && stamp.matches(graph),
            "F33 opened an unsupported successor or mutated before rejecting it");
    }
}
} // namespace

int main()
{
    try { pipeline(false); pipeline(true); }
    catch (const std::exception& error) { std::cerr << "[f33-pipeline] " << error.what() << '\n'; return 1; }
    return 0;
}
