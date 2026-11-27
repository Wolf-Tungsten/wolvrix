#include "core/op_definition.hpp"
#include "core/store.hpp"

#include <array>
#include <iostream>
#include <limits>
#include <stdexcept>

namespace {
using namespace wolvrix::lib::core;

constexpr auto kUnconstrained = static_cast<OperationKind>(0x70000);
constexpr auto kMinOperands = static_cast<OperationKind>(0x70001);
constexpr auto kMaxOperands = static_cast<OperationKind>(0x70002);
constexpr auto kMinResults = static_cast<OperationKind>(0x70003);
constexpr auto kMaxResults = static_cast<OperationKind>(0x70004);
constexpr auto kRange = static_cast<OperationKind>(0x70005);
constexpr auto kSchema = static_cast<OperationKind>(0x70006);
constexpr auto kPrecedence = static_cast<OperationKind>(0x70007);
constexpr auto kContradictory = static_cast<OperationKind>(0x70008);

enum class CallbackResult { Accept, Reject, Throw };
CallbackResult callbackResult = CallbackResult::Accept;
std::size_t callbackCalls = 0;

void require(bool condition, std::string_view message) {
    if (!condition) throw std::runtime_error(std::string(message));
}

std::string customVerifier(const Graph&, OperationId) {
    ++callbackCalls;
    if (callbackResult == CallbackResult::Throw) throw std::runtime_error("custom exception");
    return callbackResult == CallbackResult::Reject ? "custom rejection" : std::string{};
}

void registerDescriptors() {
    static constexpr std::array<AttrSchema, 2> schema{{
        {"required", static_cast<std::size_t>(AttrValueKind::String), true},
        {"optional", static_cast<std::size_t>(AttrValueKind::Int), false}}};
    struct TestDefinition final : OpDefination {
        TestDefinition(OperationKind kind, std::string_view name,
                       std::size_t minOperands = 0, std::size_t maxOperands = unbounded,
                       std::size_t minResults = 0, std::size_t maxResults = unbounded,
                       std::span<const AttrSchema> attrs = {}, bool useCallback = false)
            : OpDefination(kind, name, "definition-test", OpEffect::Pure, false, false,
                           minOperands, maxOperands, minResults, maxResults, attrs),
              useCallback(useCallback) {}
        std::string verify(const Graph& graph, OperationId op) const override {
            return useCallback ? customVerifier(graph, op) : std::string{};
        }
        bool useCallback;
    };
    constexpr auto unlimited = OpDefination::unbounded;
    static const TestDefinition unconstrained{kUnconstrained, "definition.unconstrained",
        0, unlimited, 0, unlimited, {}, true};
    static const TestDefinition minOperands{kMinOperands, "definition.min-operands", 2};
    static const TestDefinition maxOperands{kMaxOperands, "definition.max-operands", 0, 0};
    static const TestDefinition minResults{kMinResults, "definition.min-results", 0, unlimited, 2};
    static const TestDefinition maxResults{kMaxResults, "definition.max-results", 0, unlimited, 0, 0};
    static const TestDefinition range{kRange, "definition.range", 1, 2, 1, 2};
    static const TestDefinition schemaOnly{kSchema, "definition.schema", 0, unlimited, 0, unlimited, schema, true};
    static const TestDefinition precedence{kPrecedence, "definition.precedence", 1, 1, 1, 1, schema, true};
    static const TestDefinition contradictory{kContradictory, "definition.contradictory", 2, 1};
    const std::array<const OpDefination*, 9> definitions{&unconstrained, &minOperands, &maxOperands,
        &minResults, &maxResults, &range, &schemaOnly, &precedence, &contradictory};
    registerOpDefinations(definitions);
}

OperationId makeOperation(Graph& graph, OperationKind kind, std::size_t operands, std::size_t results) {
    const LogicalType bit{ValueType::Logic, 1, false, LogicDomain::TwoState, {}};
    const auto operation = graph.createOperation(kind);
    if (operands) {
        const auto input = graph.createValue(bit);
        for (std::size_t i = 0; i < operands; ++i) graph.addOperand(operation, input);
    }
    for (std::size_t i = 0; i < results; ++i) graph.addResult(operation, graph.createValue(bit));
    return operation;
}

void expectError(const Graph& graph, OperationId operation, std::string_view expected) {
    const auto actual = verifyOpDefinition(graph, operation);
    if (actual != expected)
        throw std::runtime_error("expected '" + std::string(expected) + "', got '" + actual + "'");
}

void independentBounds() {
    Design design;
    auto& graph = design.createGraph("counts");
    expectError(graph, makeOperation(graph, kMinOperands, 2, 7), "");
    expectError(graph, makeOperation(graph, kMinOperands, 1, 7),
        "definition.min-operands: invalid operand/result count");
    expectError(graph, makeOperation(graph, kMinOperands, 7, 0), "");
    expectError(graph, makeOperation(graph, kMaxOperands, 0, 7), "");
    expectError(graph, makeOperation(graph, kMaxOperands, 1, 0),
        "definition.max-operands: invalid operand/result count");
    expectError(graph, makeOperation(graph, kMinResults, 7, 2), "");
    expectError(graph, makeOperation(graph, kMinResults, 7, 1),
        "definition.min-results: invalid operand/result count");
    expectError(graph, makeOperation(graph, kMinResults, 0, 7), "");
    expectError(graph, makeOperation(graph, kMaxResults, 7, 0), "");
    expectError(graph, makeOperation(graph, kMaxResults, 0, 1),
        "definition.max-results: invalid operand/result count");
    for (const auto operands : {1u, 2u}) for (const auto results : {1u, 2u})
        expectError(graph, makeOperation(graph, kRange, operands, results), "");
    for (const auto operands : {0u, 3u})
        expectError(graph, makeOperation(graph, kRange, operands, 1),
            "definition.range: invalid operand/result count");
    for (const auto results : {0u, 3u})
        expectError(graph, makeOperation(graph, kRange, 1, results),
            "definition.range: invalid operand/result count");
    for (const auto operands : {0u, 1u, 2u, 3u})
        expectError(graph, makeOperation(graph, kContradictory, operands, 0),
            "definition.contradictory: invalid operand/result count");
}

void schemaAndPrecedence() {
    Design design;
    auto& graph = design.createGraph("schemas");
    const auto operation = makeOperation(graph, kPrecedence, 0, 0);
    callbackCalls = 0;
    callbackResult = CallbackResult::Throw;
    graph.setAttr(operation, "optional", true);
    expectError(graph, operation, "definition.precedence: invalid operand/result count");
    require(callbackCalls == 0, "callback ran before count rejection");
    const auto input = graph.createValue({ValueType::Logic, 1, false, LogicDomain::TwoState, {}});
    graph.addOperand(operation, input);
    graph.addResult(operation, graph.createValue({ValueType::Logic, 1, false, LogicDomain::TwoState, {}}));
    expectError(graph, operation, "Missing attribute required");
    require(callbackCalls == 0, "callback ran before missing required attribute");
    graph.setAttr(operation, "required", int64_t{1});
    expectError(graph, operation, "Wrong attribute type for required");
    require(callbackCalls == 0, "callback ran before wrong required attribute type");
    graph.setAttr(operation, "required", std::string("ok"));
    expectError(graph, operation, "Wrong attribute type for optional");
    require(callbackCalls == 0, "callback ran before wrong optional attribute type");
    graph.eraseAttr(operation, "optional");
    expectError(graph, operation, "definition.precedence: custom exception");
    require(callbackCalls == 1, "callback exception was not reached exactly once");
    callbackResult = CallbackResult::Reject;
    graph.setAttr(operation, "optional", int64_t{7});
    expectError(graph, operation, "custom rejection");
    require(callbackCalls == 2, "custom rejection callback did not run");
    callbackResult = CallbackResult::Accept;
    expectError(graph, operation, "");
    require(callbackCalls == 3, "custom success callback did not run");

    const auto schemaOnly = makeOperation(graph, kSchema, 7, 7);
    expectError(graph, schemaOnly, "Missing attribute required");
    graph.setAttr(schemaOnly, "required", std::string{});
    expectError(graph, schemaOnly, "");
    require(callbackCalls == 4, "unconstrained schema callback was skipped");
}

void unconstrainedCallback() {
    Design design;
    auto& graph = design.createGraph("callbacks");
    const auto operation = makeOperation(graph, kUnconstrained, 7, 7);
    graph.setAttr(operation, "unlisted", true);
    callbackCalls = 0;
    callbackResult = CallbackResult::Accept;
    expectError(graph, operation, "");
    callbackResult = CallbackResult::Reject;
    expectError(graph, operation, "custom rejection");
    callbackResult = CallbackResult::Throw;
    expectError(graph, operation, "definition.unconstrained: custom exception");
    require(callbackCalls == 3, "empty-schema unconstrained callback was skipped");
    callbackResult = CallbackResult::Accept;
}

template <typename Action>
void expectException(Action action, std::string_view expected) {
    try { action(); }
    catch (const std::runtime_error& error) {
        require(error.what() == expected, "operation ID exception changed");
        return;
    }
    throw std::runtime_error("invalid operation ID accepted");
}

void invalidIdentities() {
    Design design;
    auto& graph = design.createGraph("identities");
    auto& other = design.createGraph("other");
    const auto operation = makeOperation(graph, kUnconstrained, 0, 0);
    const auto foreign = makeOperation(other, kUnconstrained, 0, 0);
    callbackCalls = 0;
    expectException([&] { verifyOpDefinition(graph, {}); }, "OperationId is invalid");
    expectException([&] { verifyOpDefinition(graph, foreign); }, "OperationId used with mismatched GraphId");
    auto invalidGraph = operation;
    invalidGraph.graph = GraphId::invalid();
    expectException([&] { verifyOpDefinition(graph, invalidGraph); }, "OperationId has invalid GraphId");
    auto outside = operation;
    outside.index = std::numeric_limits<uint32_t>::max();
    expectException([&] { verifyOpDefinition(graph, outside); }, "OperationId out of range");
    require(graph.eraseOp(operation), "could not erase operation for ID test");
    expectException([&] { verifyOpDefinition(graph, operation); }, "OperationId refers to erased operation");
    require(callbackCalls == 0, "callback ran before operation ID rejection");
    const auto unknown = makeOperation(graph, static_cast<OperationKind>(0x7fffffff), 0, 0);
    expectError(graph, unknown, "Unknown operation kind");
}

void independentDialectRoundTrip() {
    require(!findDialectOperation("grh.add"), "GRH was linked into the Wolvrix IR core test");
    require(!findDialectOperation("grhsim.edgeDetect"), "GRHSIM was linked into the Wolvrix IR core test");
    struct Collision final : OpDefination {
        Collision() : OpDefination(static_cast<OperationKind>(0x70009), "definition.range", "definition-test") {}
    };
    static const Collision collision;
    const std::array<const OpDefination*, 1> definitions{&collision};
    bool rejected = false;
    try { registerOpDefinations(definitions); }
    catch (const std::logic_error&) { rejected = true; }
    require(rejected, "registered op shadowed another definition");

    Design design;
    auto& graph = design.createGraph("top");
    design.markAsTop("top");
    const auto op = makeOperation(graph, kRange, 1, 1);
    graph.bindInputPort("in", graph.opOperands(op).front());
    graph.bindOutputPort("out", graph.opResults(op).front());
    ::wolvrix::lib::core::StoreJson serializer;
    const auto json = serializer.storeToString(design);
    require(json.has_value(), "core JSON could not store the registered op");
    auto restored = Design::fromJsonString(*json);
    const auto& restoredGraph = *restored.findGraph("top");
    require(restoredGraph.opKind(restoredGraph.operations().front()) == kRange,
            "core JSON lost the registered op");

    expectError(restoredGraph, restoredGraph.operations().front(), "");
}

} // namespace

int main() {
    try {
        registerDescriptors();
        independentBounds();
        schemaAndPrecedence();
        unconstrainedCallback();
        invalidIdentities();
        independentDialectRoundTrip();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "[op-definition] " << error.what() << '\n';
        return 1;
    }
}
