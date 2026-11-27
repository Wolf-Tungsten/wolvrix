#include "../../lib/transform/constant_state.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "transform/pass_factory.hpp"
#include "transform/semantic_exchange.hpp"
#include "core/store.hpp"
#include "core/transform.hpp"
#include "ingest/firrtl.hpp"
#include "grhsim_oracle.hpp"

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using namespace wolvrix::lib;
using ::wolvrix::lib::core::OperationId;
using ::wolvrix::lib::core::OperationKind;

void require(bool condition, const std::string& message)
{
    if (!condition) throw std::runtime_error(message);
}

void run(::wolvrix::lib::core::Design& design, const std::string& name,
         std::vector<std::string_view> arguments = {})
{
    const bool binary = name == "expr-opt" || name == "used-bits" || name == "split-nodes" ||
        name == "constant-analysis";
    if (binary) arguments = {"-semantics=2state"};
    std::string error;
    auto pass = transform::makePass(name, arguments, error);
    require(bool(pass), "F33 native factory rejected " + name + ": " + error);
    ::wolvrix::lib::core::PassManager manager;
    manager.options().keepDeclaredSymbols = false;
    manager.addPass(std::move(pass));
    ::wolvrix::lib::core::PassDiagnostics diagnostics;
    const auto result = manager.run(design, diagnostics);
    if (!result.success) for (const auto& diagnostic : diagnostics.messages()) std::cerr << diagnostic.message << '\n';
    require(result.success, "F33 native pipeline failed at " + name);
}

void validate(const ::wolvrix::lib::core::Graph& graph, const std::string& stage)
{
    require(graph.validateSemanticTree().empty(), stage + " invalid SemanticTree");
    require(graph.validateSemanticBindings().empty(), stage + " invalid source binding");
    require(graph.validateUseLists().empty(), stage + " invalid use lists");
}

void tracedOptimizations()
{
    ::wolvrix::lib::core::Design design;
    auto& graph = design.createGraph("top");
    design.markAsTop("top");
    auto& tree = graph.getOrCreateSemanticTree("trace.fir", "top", "top");
    const auto node = [&](const std::string& name, int32_t width, OperationKind kind,
                          std::initializer_list<::wolvrix::lib::core::ValueId> operands) {
        const auto output = graph.createValue({::wolvrix::lib::core::ValueType::Logic, width, false});
        const auto op = graph.createOperation(kind);
        for (const auto input : operands) graph.addOperand(op, input);
        graph.addResult(op, output);
        graph.addSemanticNode({0, tree.root(), name, {op}, {output}});
        return output;
    };
    const auto input = [&](const std::string& name, int32_t width) {
        const auto value = graph.createValue({::wolvrix::lib::core::ValueType::Logic, width, false});
        graph.bindInputPort(name, value);
        graph.addSemanticNode({0, tree.root(), name, {}, {value}});
        return value;
    };
    const auto select = input("select", 1), data = input("data", 8);
    const auto mux = node("mux", 8, ::wolvrix::lib::dialect::grh::op::mux, {select, data, data});
    graph.bindOutputPort("mux", mux);
    const auto inverted = node("inverted", 8, ::wolvrix::lib::dialect::grh::op::bitNot, {data});
    const auto low = node("low", 3, ::wolvrix::lib::dialect::grh::op::sliceStatic, {inverted});
    const auto slice = graph.valueDef(low);
    graph.setAttr(slice, "sliceStart", int64_t{0});
    graph.setAttr(slice, "sliceEnd", int64_t{2});
    graph.bindOutputPort("low", low);
    const auto zero = node("zero", 8, ::wolvrix::lib::dialect::grh::op::constant, {});
    graph.setAttr(graph.valueDef(zero), "constValue", std::string("8'h00"));
    const auto folded = node("folded", 8, ::wolvrix::lib::dialect::grh::op::bitAnd, {data, zero});
    graph.bindOutputPort("folded", folded);
    auto reference = design.clone();

    for (const auto& [pass, reason] : std::array{
             std::pair{"expr-opt", "identical_mux_arms"},
             std::pair{"used-bits", "narrow_width:8->3"},
             std::pair{"constant-analysis", "fold_constant_result"}}) {
        const auto directory = std::filesystem::path(WOLVRIX_F33_PIPELINE_OUTPUT) / pass;
        ::wolvrix::lib::transform::SemanticExchangeOptions options;
        options.directory = directory;
        options.pass = pass;
        ::wolvrix::lib::transform::SemanticNodeExchange trace(graph, std::move(options));
        run(design, pass);
        trace.finish(pass);
        run(reference, pass);
        ::wolvrix::lib::core::StoreJson writer;
        const auto expected = writer.storeToString(reference), actual = writer.storeToString(design);
        require(expected && expected == actual, std::string(pass) + " trace changed the graph");
        std::ifstream stream(directory / "evolution.tsv");
        const std::string rows{std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
        require(rows.find(reason) != std::string::npos &&
                    (rows.starts_with("mutation\t") || rows.find("\nmutation\t") != std::string::npos) &&
                    rows.find("\"replayComplete\":true") != std::string::npos,
                std::string(pass) + " trace lacks rewrite evidence");
    }
}

void qualifiedWriteAndSignReplication()
{
    using ::wolvrix::lib::core::ValueId;
    ::wolvrix::lib::core::Design design;
    auto& graph = design.createGraph("top");
    ::wolvrix::lib::dialect::grh::WriterOrder writerOrder;
    design.markAsTop("top");
    const ::wolvrix::lib::core::LogicalType bit{::wolvrix::lib::core::ValueType::Logic, 1, false};
    const ::wolvrix::lib::core::LogicalType pair{::wolvrix::lib::core::ValueType::Logic, 2, false};
    const auto input = [&](const char* name) {
        const auto value = graph.createValue(graph.internSymbol(name), bit);
        graph.bindInputPort(name, value);
        return value;
    };
    const auto make = [&](OperationKind kind, const ::wolvrix::lib::core::LogicalType& type,
                          std::initializer_list<ValueId> operands) {
        const auto op = graph.createOperation(kind);
        const auto result = graph.createValue(type);
        for (const auto operand : operands) graph.addOperand(op, operand);
        graph.addResult(op, result);
        return result;
    };
    const auto literal = [&](const ::wolvrix::lib::core::LogicalType& type, const char* text) {
        const auto value = make(::wolvrix::lib::dialect::grh::op::constant, type, {});
        graph.setAttr(graph.valueDef(value), "constValue", std::string(text));
        return value;
    };
    const auto clock = input("clock"), otherClock = input("otherClock"), sample = input("sample");
    const auto zero = literal(bit, "1'b0"), one = literal(bit, "1'b1");
    const auto state = [&](const char* name, ValueId enable, ValueId data, ValueId event) {
        const auto declaration = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl, graph.internSymbol(name));
        ::wolvrix::lib::dialect::grh::setStateLogicalType(graph, declaration, bit);
        ::wolvrix::lib::dialect::grh::InitStep init;
        init.value = "1'bx";
        ::wolvrix::lib::dialect::grh::setStateInitSpec(graph, declaration, {init});
        const auto read = make(::wolvrix::lib::dialect::grh::op::registerReadPort, bit, {});
        graph.setAttr(graph.valueDef(read), "regSymbol", std::string(name));
        const auto writer = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerWritePort);
        for (const auto arg : {enable, data, event}) graph.addOperand(writer, arg);
        graph.setAttr(writer, "regSymbol", std::string(name));
        graph.setAttr(writer, "eventEdge", std::vector<std::string>{"posedge"});
        writerOrder.assign(graph, writer, name);
        return read;
    };
    const auto valid = state("valid", one, sample, clock);
    const auto same = state("same", sample, one, clock);
    const auto other = state("other", sample, one, otherClock);
    const auto selected = make(::wolvrix::lib::dialect::grh::op::mux, bit, {valid, same, zero});
    const auto unproven = make(::wolvrix::lib::dialect::grh::op::mux, bit, {valid, other, zero});
    const auto sign = make(::wolvrix::lib::dialect::grh::op::mux, pair, {sample, literal(pair, "2'b11"), literal(pair, "2'b00")});
    graph.bindOutputPort("selected", selected);
    graph.bindOutputPort("unproven", unproven);
    graph.bindOutputPort("sign", sign);
    const auto before = design.clone();
    run(design, "constant-analysis");
    validate(graph, "qualified writes and repeated signs");
    require(graph.opKind(graph.valueDef(selected)) == ::wolvrix::lib::dialect::grh::op::assign &&
            graph.opOperands(graph.valueDef(selected)).front() == valid,
            "matching data and valid sampling did not fold");
    require(graph.opKind(graph.valueDef(unproven)) == ::wolvrix::lib::dialect::grh::op::mux,
            "different event clocks were treated as simultaneous");
    require(graph.opKind(graph.valueDef(sign)) == ::wolvrix::lib::dialect::grh::op::replicate,
            "wide sign mux did not become bit replication");
    grhsim_test::Oracle original(*before.findGraph("top")), candidate(graph);
    for (const auto [clockLevel, otherLevel, sampleLevel] : std::array<std::array<uint64_t, 3>, 8>{{
             {0, 0, 0}, {1, 0, 0}, {0, 0, 1}, {1, 0, 1},
             {0, 1, 1}, {1, 0, 0}, {0, 0, 0}, {1, 0, 0}}}) {
        const std::map<std::string, uint64_t> inputs{{"clock", clockLevel},
            {"otherClock", otherLevel}, {"sample", sampleLevel}};
        require(original.eval(inputs).outputs == candidate.eval(inputs).outputs,
                "registered-valid or repeated-sign fold changed simulation output");
    }
}

struct RetainedOperation {
    OperationId operation;
    OperationKind kind;
    std::vector<::wolvrix::lib::core::ValueId> operands;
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
    const std::vector<::wolvrix::lib::core::SemanticBinding> bindings(graph.semanticBindings().begin(), graph.semanticBindings().end());
    std::vector<::wolvrix::lib::core::SemanticNodeState> nodes;
    if (graph.semanticTree())
        for (const auto& binding : graph.semanticBindings())
            if (std::none_of(nodes.begin(), nodes.end(), [&](const auto& node) { return node.id == binding.semantic; }))
                nodes.push_back(graph.semanticNodeState(binding.semantic));
    std::vector<RetainedOperation> retained;
    std::size_t states = 0, memories = 0, pipelineStates = 0;
    for (const auto op : graph.operations()) {
        const auto kind = graph.opKind(op);
        if (kind == ::wolvrix::lib::dialect::grh::op::registerDecl) {
            ++states;
            memories += graph.opAttrRange(op).find("firrtl.memory").has_value();
            pipelineStates += graph.opAttrRange(op).find("firrtl.memoryPipeline").has_value();
        }
        if (kind == ::wolvrix::lib::dialect::grh::op::registerDecl || kind == ::wolvrix::lib::dialect::grh::op::latch ||
            ::wolvrix::lib::dialect::grh::isRegisterWritePortKind(kind) || kind == ::wolvrix::lib::dialect::grh::op::latchWritePort ||
            kind == ::wolvrix::lib::dialect::grh::op::systemTask || kind == ::wolvrix::lib::dialect::grh::op::systemFunction || kind == ::wolvrix::lib::dialect::grh::op::dpicCall)
            retained.push_back({op, kind, {graph.opOperands(op).begin(), graph.opOperands(op).end()},
                ::wolvrix::lib::core::readAttribute<std::vector<std::string>>(graph, op, "eventEdge").value_or(std::vector<std::string>{})});
    }
    std::size_t memoryProofs = 0, scalarProofs = 0;
    const auto proofs = transform::detail::findConstantStateReads(graph, true);
    for (const auto& proof : proofs) {
        const auto symbol = ::wolvrix::lib::core::readAttribute<std::string>(graph, proof.operation, "regSymbol");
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
        require(graph.opKind(proof.operation) == ::wolvrix::lib::dialect::grh::op::constant, "F33 initialized-state proof was not rewritten in place");
    for (const auto& saved : retained) {
        require(graph.opKind(saved.operation) == saved.kind, "F33 ConstantAnalysis deleted or retyped state/effect writer");
        require(std::ranges::equal(saved.operands, graph.opOperands(saved.operation)), "F33 ConstantAnalysis changed writer/effect operand identity");
        require(::wolvrix::lib::core::readAttribute<std::vector<std::string>>(graph, saved.operation, "eventEdge").value_or(
            std::vector<std::string>{}) == saved.events, "F33 ConstantAnalysis changed state events");
    }
    const auto findEffect = [&](std::string_view label) {
        for (const auto operation : graph.operations()) {
            if (graph.opKind(operation) != ::wolvrix::lib::dialect::grh::op::systemTask) continue;
            const auto attr = graph.opAttrRange(operation).find("firrtl.effectLabel");
            if (attr && attr->value().get<std::string>() == label) return operation;
        }
        return OperationId::invalid();
    };
    const auto findStatementKind = [&](std::string_view kind) {
        for (const auto operation : graph.operations()) {
            if (graph.opKind(operation) != ::wolvrix::lib::dialect::grh::op::systemTask) continue;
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
        const auto stamp = ::wolvrix::lib::core::DesignStamp::capture(graph);
        std::string error;
        auto pass = transform::makePass("simplify", {}, error);
        require(bool(pass), "missing simplify factory");
        ::wolvrix::lib::core::PassManager manager;
        manager.addPass(std::move(pass));
        ::wolvrix::lib::core::PassDiagnostics diagnostics;
        const auto outcome = manager.run(design, diagnostics);
        require(!outcome.success && !outcome.changed && stamp.matches(graph),
            "F33 opened an unsupported successor or mutated before rejecting it");
    }
}
} // namespace

int main()
{
    try { tracedOptimizations(); qualifiedWriteAndSignReplication(); pipeline(false); pipeline(true); }
    catch (const std::exception& error) { std::cerr << "[f33-pipeline] " << error.what() << '\n'; return 1; }
    return 0;
}
