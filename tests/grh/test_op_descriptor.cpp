#include "core/op_descriptor.hpp"

#include <array>
#include <iostream>
#include <limits>
#include <stdexcept>

namespace {
using namespace wolvrix::lib::grh;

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
    static const auto descriptors = [] {
        constexpr std::array kinds{kUnconstrained, kMinOperands, kMaxOperands, kMinResults,
            kMaxResults, kRange, kSchema, kPrecedence, kContradictory};
        constexpr std::array<std::string_view, 9> names{"descriptor.unconstrained", "descriptor.min-operands",
            "descriptor.max-operands", "descriptor.min-results", "descriptor.max-results",
            "descriptor.range", "descriptor.schema", "descriptor.precedence", "descriptor.contradictory"};
        std::array<OpDescriptor, 9> result{};
        for (std::size_t i = 0; i < result.size(); ++i)
            result[i] = {kinds[i], names[i], "descriptor-test", 1, OpEffect::Pure, false, false};
        result[0].verify = customVerifier;
        result[1].minOperands = 2;
        result[2].maxOperands = 0;
        result[3].minResults = 2;
        result[4].maxResults = 0;
        result[5].minOperands = result[5].minResults = 1;
        result[5].maxOperands = result[5].maxResults = 2;
        result[6].attributes = schema;
        result[6].verify = customVerifier;
        result[7].minOperands = result[7].maxOperands = 1;
        result[7].minResults = result[7].maxResults = 1;
        result[7].attributes = schema;
        result[7].verify = customVerifier;
        result[8].minOperands = 2;
        result[8].maxOperands = 1;
        return result;
    }();
    registerOpDescriptors(descriptors);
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
    const auto actual = verifyOpDescriptor(graph, operation);
    if (actual != expected)
        throw std::runtime_error("expected '" + std::string(expected) + "', got '" + actual + "'");
}

void independentBounds() {
    Design design;
    auto& graph = design.createGraph("counts");
    expectError(graph, makeOperation(graph, kMinOperands, 2, 7), "");
    expectError(graph, makeOperation(graph, kMinOperands, 1, 7),
        "descriptor.min-operands: invalid operand/result count");
    expectError(graph, makeOperation(graph, kMinOperands, 7, 0), "");
    expectError(graph, makeOperation(graph, kMaxOperands, 0, 7), "");
    expectError(graph, makeOperation(graph, kMaxOperands, 1, 0),
        "descriptor.max-operands: invalid operand/result count");
    expectError(graph, makeOperation(graph, kMinResults, 7, 2), "");
    expectError(graph, makeOperation(graph, kMinResults, 7, 1),
        "descriptor.min-results: invalid operand/result count");
    expectError(graph, makeOperation(graph, kMinResults, 0, 7), "");
    expectError(graph, makeOperation(graph, kMaxResults, 7, 0), "");
    expectError(graph, makeOperation(graph, kMaxResults, 0, 1),
        "descriptor.max-results: invalid operand/result count");
    for (const auto operands : {1u, 2u}) for (const auto results : {1u, 2u})
        expectError(graph, makeOperation(graph, kRange, operands, results), "");
    for (const auto operands : {0u, 3u})
        expectError(graph, makeOperation(graph, kRange, operands, 1),
            "descriptor.range: invalid operand/result count");
    for (const auto results : {0u, 3u})
        expectError(graph, makeOperation(graph, kRange, 1, results),
            "descriptor.range: invalid operand/result count");
    for (const auto operands : {0u, 1u, 2u, 3u})
        expectError(graph, makeOperation(graph, kContradictory, operands, 0),
            "descriptor.contradictory: invalid operand/result count");
}

void schemaAndPrecedence() {
    Design design;
    auto& graph = design.createGraph("schemas");
    const auto operation = makeOperation(graph, kPrecedence, 0, 0);
    callbackCalls = 0;
    callbackResult = CallbackResult::Throw;
    graph.setAttr(operation, "optional", true);
    expectError(graph, operation, "descriptor.precedence: invalid operand/result count");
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
    expectError(graph, operation, "descriptor.precedence: custom exception");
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
    expectError(graph, operation, "descriptor.unconstrained: custom exception");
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
    expectException([&] { verifyOpDescriptor(graph, {}); }, "OperationId is invalid");
    expectException([&] { verifyOpDescriptor(graph, foreign); }, "OperationId used with mismatched GraphId");
    auto invalidGraph = operation;
    invalidGraph.graph = GraphId::invalid();
    expectException([&] { verifyOpDescriptor(graph, invalidGraph); }, "OperationId has invalid GraphId");
    auto outside = operation;
    outside.index = std::numeric_limits<uint32_t>::max();
    expectException([&] { verifyOpDescriptor(graph, outside); }, "OperationId out of range");
    require(graph.eraseOp(operation), "could not erase operation for ID test");
    expectException([&] { verifyOpDescriptor(graph, operation); }, "OperationId refers to erased operation");
    require(callbackCalls == 0, "callback ran before operation ID rejection");
    const auto unknown = makeOperation(graph, static_cast<OperationKind>(0x7fffffff), 0, 0);
    expectError(graph, unknown, "Unknown operation kind");
}

} // namespace

int main() {
    try {
        registerDescriptors();
        independentBounds();
        schemaAndPrecedence();
        unconstrainedCallback();
        invalidIdentities();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "[op-descriptor] " << error.what() << '\n';
        return 1;
    }
}
