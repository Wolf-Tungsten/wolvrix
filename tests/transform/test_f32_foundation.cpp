#include "dialect/grh/comb_array_update.hpp"
#include "dialect/grh/ops.hpp"
#include "transform/pass_factory.hpp"
#include "transform/semantic_exchange.hpp"
#include "core/transform.hpp"
#include "transform/grhsim/expr-opt.hpp"
#include "transform/verify.hpp"
#include "grhsim_oracle.hpp"

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string_view>

namespace {
using namespace wolvrix::lib;
using namespace wolvrix::lib::core;

void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

template<typename Action> void rejects(Action&& action) {
    bool rejected = false;
    try { action(); } catch (const std::exception&) { rejected = true; }
    require(rejected, "invalid semantic replacement accepted");
}

struct Fixture {
    Design design;
    Graph& graph = design.createGraph("top");
    Fixture() { design.markAsTop("top"); }
    LogicalType type(int width, std::vector<int64_t> shape = {}) {
        return {ValueType::Logic, width, false, LogicDomain::TwoState, std::move(shape)};
    }
    ValueId input(std::string name, LogicalType type) {
        auto value = graph.createValue(graph.internSymbol(name), type);
        graph.bindInputPort(name, value);
        return value;
    }
    ValueId op(OperationKind kind, LogicalType type, std::initializer_list<ValueId> inputs) {
        auto operation = graph.createOperation(kind);
        auto value = graph.createValue(type);
        for (auto input : inputs) graph.addOperand(operation, input);
        graph.addResult(operation, value);
        return value;
    }
    SemanticId node(std::string name, ValueId value) {
        auto& tree = graph.getOrCreateSemanticTree("f32.fir", "Circuit", "top");
        auto id = tree.addNode(tree.root(), name);
        graph.setValueSemanticIds(value, std::array{id});
        if (const auto operation = graph.valueDef(value)) graph.setOpSemanticIds(operation, std::array{id});
        SemanticBinding binding;
        binding.semantic = id;
        binding.value = value;
        binding.sourceWidth = graph.valueLogicalType(value).leafWidth();
        binding.shape.assign(graph.valueShape(value).begin(), graph.valueShape(value).end());
        graph.addSemanticBinding(binding);
        return id;
    }
    void run(bool twoState = false, bool factory = false) {
        ::wolvrix::lib::core::PassManager manager;
        if (factory) {
            const std::array<std::string_view, 1> args{twoState ? "-semantics=2state" : "-semantics=4state"};
            std::string error;
            auto pass = transform::makePass("expr-opt", args, error);
            require(pass != nullptr && error.empty(), "ExprOpt semantics factory rejected a valid mode");
            manager.addPass(std::move(pass));
        } else {
            manager.addPass(std::make_unique<transform::grhsim::ExprOptPass>(
                transform::grhsim::ExprOptOptions{"", twoState}));
        }
        manager.addPass(std::make_unique<transform::GrhVerifyPass>());
        ::wolvrix::lib::core::PassDiagnostics diagnostics;
        const auto result = manager.run(design, diagnostics);
        for (const auto& message : diagnostics.messages())
            if (!result.success) std::cerr << message.message << '\n';
        require(result.success, "F32 ExprOpt/verify failed");
    }
};

void originalIdentitiesAndBoundaries() {
    Fixture f;
    const auto input = f.input("input", f.type(8)), condition = f.input("condition", f.type(1));
    const auto left = f.op(::wolvrix::lib::dialect::grh::op::bitNot, f.type(8), {input});
    const auto right = f.op(::wolvrix::lib::dialect::grh::op::bitNot, f.type(8), {input});
    const auto mux = f.op(::wolvrix::lib::dialect::grh::op::mux, f.type(8), {condition, left, right});
    f.graph.bindOutputPort("out", mux);
    const auto conditionNode = f.node("condition", condition), leftNode = f.node("left", left);
    const auto rightNode = f.node("right", right), muxNode = f.node("out", mux);
    const auto muxOp = f.graph.valueDef(mux);
    f.graph.addSemanticBoundaryUse({conditionNode, muxNode, condition, muxOp, 0, "dependency"});
    f.graph.addSemanticBoundaryUse({leftNode, muxNode, left, muxOp, 1, "dependency"});
    f.graph.addSemanticBoundaryUse({rightNode, muxNode, right, muxOp, 2, "dependency"});
    const auto originalBindings = std::vector<SemanticBinding>(f.graph.semanticBindings().begin(), f.graph.semanticBindings().end());
    f.run();
    require(f.graph.opKind(muxOp) == ::wolvrix::lib::dialect::grh::op::assign, "equal arms not folded");
    require(f.graph.semanticTree()->size() == 4, "ExprOpt performed implicit Node DCE");
    require(f.graph.valueSemanticIds(mux).size() == 1 && f.graph.valueSemanticIds(mux).front() == muxNode,
            "mux identity was merged with its arm");
    require(f.graph.valueSemanticIds(left).size() == 1 && f.graph.valueSemanticIds(left).front() == leftNode,
            "equal arms acquired each other's identities");
    require(std::ranges::equal(originalBindings, f.graph.semanticBindings()), "exact source endpoints drifted");
    const auto uses = f.graph.semanticBoundaryUsesForNode(muxNode);
    require(uses.size() == 1 && uses.front().source == leftNode && uses.front().operandIndex == 0 &&
            uses.front().value == left, "surviving operand source/slot mapping is wrong");
}

void distinctInputsAreNotEqual() {
    Fixture f;
    const auto a = f.input("a", f.type(8)), b = f.input("b", f.type(8));
    const auto condition = f.input("condition", f.type(1));
    const auto mux = f.op(::wolvrix::lib::dialect::grh::op::mux, f.type(8), {condition, a, b});
    f.graph.bindOutputPort("out", mux);
    f.node("out", mux);
    const auto operation = f.graph.valueDef(mux);
    f.run();
    require(f.graph.opKind(operation) == ::wolvrix::lib::dialect::grh::op::mux, "different inputs were treated as equal null definitions");
}

void constantLiteralSpelling() {
    struct Case { const char* left; const char* right; bool twoStateEqual; bool fourStateEqual; };
    for (const auto domain : {LogicDomain::TwoState, LogicDomain::FourState})
        for (const bool twoState : {false, true})
        for (const bool factory : {false, true})
        for (const auto item : {Case{"8'h0f", "8'd15", true, true},
                                Case{"8'h0f", "8'd14", false, false},
                                Case{"8'bx0001111", "8'h0f", true, false},
                                Case{"8'bz0001111", "8'h0f", true, false},
                                Case{"8'bx0001111", "8'bz0001111", true, false},
                                Case{"8'bx0001111", "8'bx0001111", true, true},
                                Case{"8'bx0011111", "8'h0f", false, false}}) {
        Fixture f;
        const auto condition = f.input("condition", f.type(1));
        auto type = f.type(8);
        type.domain = domain;
        const auto left = f.op(::wolvrix::lib::dialect::grh::op::constant, type, {});
        const auto right = f.op(::wolvrix::lib::dialect::grh::op::constant, type, {});
        f.graph.setAttr(f.graph.valueDef(left), "constValue", std::string(item.left));
        f.graph.setAttr(f.graph.valueDef(right), "constValue", std::string(item.right));
        const auto mux = f.op(::wolvrix::lib::dialect::grh::op::mux, type, {condition, left, right});
        f.graph.bindOutputPort("out", mux);
        f.node("out", mux);
        const auto operation = f.graph.valueDef(mux);
        const auto reference = f.design.clone();
        f.run(twoState, factory);
        const bool effectiveTwoState = twoState || domain == LogicDomain::TwoState;
        const bool equivalent = effectiveTwoState ? item.twoStateEqual : item.fourStateEqual;
        require(f.graph.opKind(operation) == (equivalent ? ::wolvrix::lib::dialect::grh::op::assign : ::wolvrix::lib::dialect::grh::op::mux),
                "constant equality ignored the selected simulation semantics");
        require(f.graph.valueLogicalType(mux) == type,
                "explicit simulation semantics relabeled the source type");
        grhsim_test::Oracle before(*reference.findGraph("top"), {}, nullptr, !effectiveTwoState);
        grhsim_test::Oracle after(f.graph, {}, nullptr, !effectiveTwoState);
        for (const uint64_t conditionValue : {0, 1}) {
            const std::map<std::string, uint64_t> sample{{"condition", conditionValue}};
            const auto expected = before.eval(sample), actual = after.eval(sample);
            require(expected.outputs == actual.outputs, "ExprOpt changed selected constant payload bits");
        }
    }
}

void invalidSemanticsOptions() {
    for (const auto mode : {"-semantics=", "-semantics=3state", "-semantics=two-state"}) {
        std::string error;
        const std::array<std::string_view, 1> args{mode};
        require(!transform::makePass("expr-opt", args, error) && !error.empty(),
                "ExprOpt accepted an invalid semantics mode");
    }
}

void deepSharedSubtrees() {
    Fixture f;
    const auto input = f.input("input", f.type(8)), condition = f.input("condition", f.type(1));
    auto left = input, right = input;
    // Each subtree is shared twice at every level. Equality must remain
    // bounded in DAG size and avoid the native call stack.
    for (int depth = 0; depth < 4096; ++depth) {
        left = f.op(::wolvrix::lib::dialect::grh::op::bitXor, f.type(8), {left, left});
        right = f.op(::wolvrix::lib::dialect::grh::op::bitXor, f.type(8), {right, right});
    }
    const auto mux = f.op(::wolvrix::lib::dialect::grh::op::mux, f.type(8), {condition, left, right});
    f.graph.bindOutputPort("out", mux);
    f.node("out", mux);
    const auto operation = f.graph.valueDef(mux);
    f.run();
    require(f.graph.opKind(operation) == ::wolvrix::lib::dialect::grh::op::assign,
            "deep shared equivalent subtrees were not folded");
}

void differentSliceGeometry() {
    Fixture f;
    const auto input = f.input("input", f.type(8)), condition = f.input("condition", f.type(1));
    const auto left = f.op(::wolvrix::lib::dialect::grh::op::sliceStatic, f.type(4), {input});
    const auto right = f.op(::wolvrix::lib::dialect::grh::op::sliceStatic, f.type(4), {input});
    for (const auto [value, start] : {std::pair{left, int64_t{0}}, std::pair{right, int64_t{1}}}) {
        f.graph.setAttr(f.graph.valueDef(value), "sliceStart", start);
        f.graph.setAttr(f.graph.valueDef(value), "sliceEnd", start + 3);
    }
    const auto mux = f.op(::wolvrix::lib::dialect::grh::op::mux, f.type(4), {condition, left, right});
    f.graph.bindOutputPort("out", mux);
    f.node("out", mux);
    const auto operation = f.graph.valueDef(mux);
    f.run();
    require(f.graph.opKind(operation) == ::wolvrix::lib::dialect::grh::op::mux,
            "equal-width slices with different source intervals were conflated");
}

void orderedUpdates() {
    for (bool reverse : {false, true}) {
        Fixture f;
        const auto base = f.input("base", f.type(16, {2}));
        const auto enable = f.input("enable", f.type(1)), index = f.input("index", f.type(4));
        const auto a = f.input("a", f.type(8)), b = f.input("b", f.type(8));
        const std::array indices{index};
        const ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry first{enable, indices, a}, second{enable, indices, b};
        const std::array leftEntries{first, second};
        const std::array rightEntries{reverse ? second : first, reverse ? first : second};
        const auto left = ::wolvrix::lib::dialect::grh::createCombArrayUpdate(f.graph, base, leftEntries);
        const auto right = ::wolvrix::lib::dialect::grh::createCombArrayUpdate(f.graph, base, rightEntries);
        const auto mux = f.op(::wolvrix::lib::dialect::grh::op::mux, f.type(16, {2}), {enable, left, right});
        f.graph.bindOutputPort("out", mux);
        f.node("left", left); f.node("right", right); f.node("out", mux);
        const auto operation = f.graph.valueDef(mux);
        f.run();
        require(f.graph.opKind(operation) == (reverse ? ::wolvrix::lib::dialect::grh::op::mux : ::wolvrix::lib::dialect::grh::op::assign),
                "ordered array update equality ignored update order");
    }
}

void bitProjectionAndAtomicReplacement() {
    Fixture f;
    const auto input = f.input("input", f.type(8));
    const auto value = f.op(::wolvrix::lib::dialect::grh::op::assign, f.type(8), {input});
    const auto parent = f.node("parent", value);
    auto original = f.graph.semanticBindingsForValue(value);
    auto invalid = original;
    invalid.front().sourceBitOffset = 7;
    invalid.front().sourceBitWidth = 2;
    rejects([&] { f.graph.replaceSemanticBindingsForValue(value, invalid); });
    require(f.graph.semanticBindingsForNode(parent) == original, "rejected replacement changed endpoints");
    auto narrowed = original;
    narrowed.front().sourceBitOffset = 2;
    narrowed.front().sourceBitWidth = 3;
    auto narrowedType = f.graph.valueLogicalType(value);
    narrowedType.width = 3;
    f.graph.setValueLogicalType(value, narrowedType);
    const auto operation = f.graph.valueDef(value);
    f.graph.setOpKind(operation, ::wolvrix::lib::dialect::grh::op::sliceStatic);
    f.graph.setAttr(operation, "sliceStart", int64_t{2});
    f.graph.setAttr(operation, "sliceEnd", int64_t{4});
    f.graph.replaceSemanticBindingsForValue(value, narrowed);
    require(f.graph.semanticBindingsForNode(parent).front().sourceWidth == 8,
            "bit projection destroyed original source width");
    auto& tree = *f.graph.semanticTree();
    const auto child = tree.addNode(tree.root(), "parent$4_2");
    f.graph.recordSemanticNodeBitSlice(parent, child, 2, 3);
    auto copy = f.design.clone();
    require(copy.findGraph("top")->semanticNodeBitSlices().size() == 1, "clone lost native split geometry");
    rejects([&] { f.graph.recordSemanticNodeBitSlice(parent, child, -1, 3); });
    f.graph.compact();
    require(f.graph.semanticNodeBitSlices().front().low == 2, "compact changed semantic split geometry");
    const auto bindings = f.graph.semanticBindingsForNode(parent);
    require(bindings.size() == 1 && bindings.front().sourceBitOffset == 2 && bindings.front().sourceBitWidth == 3,
            "compact lost source bit geometry");
}

bool bindingProblem(const Graph& graph, std::string_view needle) {
    const auto stamp = ::wolvrix::lib::core::DesignStamp::capture(graph);
    const auto problems = graph.validateSemanticBindings();
    require(stamp.matches(graph), "read-only binding validation changed DesignStamp");
    return std::any_of(problems.begin(), problems.end(), [&](const std::string& problem) {
        return problem.find(needle) != std::string::npos;
    });
}

void readOnlyBindingGeometryValidation() {
    for (const bool explicitInterval : {false, true}) {
        Fixture f;
        const auto value = f.input("source", f.type(8));
        f.node("source", value);
        auto bindings = f.graph.semanticBindingsForValue(value);
        if (explicitInterval) {
            bindings.front().sourceBitWidth = 8;
            f.graph.replaceSemanticBindingsForValue(value, bindings);
        }
        auto physical = f.graph.valueLogicalType(value);
        physical.width = 4;
        f.graph.setValueLogicalType(value, physical);
        require(bindingProblem(f.graph, explicitInterval ? "physical scalar width" : "represented source width"),
                "binding validation missed stale explicit/default scalar width");
        require(f.graph.validateSemanticTree().empty(), "F32 binding validation changed the legacy tree contract");
        const auto stamp = ::wolvrix::lib::core::DesignStamp::capture(f.graph);
        rejects([&] { f.graph.replaceSemanticBindingsForValue(value, bindings); });
        require(stamp.matches(f.graph), "rejected endpoint replacement changed DesignStamp");
    }
    Fixture f;
    const auto value = f.input("selected", f.type(3));
    f.node("selected", value);
    auto selected = f.graph.semanticBindingsForValue(value);
    selected.front().sourceWidth = 8;
    selected.front().shape = {2, 3};
    selected.front().projection = {1, 2};
    selected.front().sourceBitOffset = 2;
    selected.front().sourceBitWidth = 3;
    f.graph.replaceSemanticBindingsForValue(value, selected);
    require(!bindingProblem(f.graph, "width"), "exact selected leaf bit interval was rejected");
    auto wholeLeaf = selected;
    wholeLeaf.front().sourceBitOffset = 0;
    wholeLeaf.front().sourceBitWidth = -1;
    rejects([&] { f.graph.replaceSemanticBindingsForNode(selected.front().semantic, wholeLeaf); });
    // addSemanticBinding retains its legacy default contract. The F32-only
    // read-only validator must still diagnose rows created through that API.
    f.graph.replaceSemanticBindingsForValue(value, {});
    f.graph.addSemanticBinding(wholeLeaf.front());
    require(bindingProblem(f.graph, "represented source width"), "selected whole source leaf used physical width as sourceWidth");
    auto unresolved = wholeLeaf;
    unresolved.front().projection.front() = -1;
    f.graph.replaceSemanticBindingsForValue(value, unresolved);
    require(!bindingProblem(f.graph, "width"), "unresolved multi-cell source geometry was constrained as one leaf");
}

void readOnlyStateEndpointValidation() {
    for (const auto kind : {::wolvrix::lib::dialect::grh::op::registerWritePort, ::wolvrix::lib::dialect::grh::op::registerWriteMaskPort,
            ::wolvrix::lib::dialect::grh::op::registerWriteArrayPort, ::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort,
            ::wolvrix::lib::dialect::grh::op::registerFillPort}) {
        Fixture f;
        const auto enable = f.input("enable", f.type(1)), clock = f.input("clock", f.type(1));
        const auto data = f.input("data", f.type(8)), other = f.input("other", f.type(8));
        const auto index = f.input("index", f.type(8)), mask = f.input("mask", f.type(8));
        const auto writer = f.graph.createOperation(kind);
        f.graph.addOperand(writer, enable);
        const bool array = kind == ::wolvrix::lib::dialect::grh::op::registerWriteArrayPort ||
                           kind == ::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort;
        const bool masked = kind == ::wolvrix::lib::dialect::grh::op::registerWriteMaskPort ||
                            kind == ::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort;
        if (array) f.graph.addOperand(writer, index);
        const std::size_t dataSlot = f.graph.opOperands(writer).size();
        f.graph.addOperand(writer, data);
        if (masked) f.graph.addOperand(writer, mask);
        f.graph.addOperand(writer, clock);
        f.graph.setAttr(writer, "eventEdge", std::vector<std::string>{"posedge"});
        const auto next = f.node("next", data);
        auto bindings = f.graph.semanticBindingsForNode(next);
        bindings.front().role = SemanticBindingRole::RegisterNext;
        bindings.front().operation = writer;
        f.graph.replaceSemanticBindingsForNode(next, bindings);
        require(!bindingProblem(f.graph, "writer data"), "actual writer data slot was rejected");
        f.graph.replaceOperand(writer, dataSlot, other);
        require(bindingProblem(f.graph, "writer data operand"), "stale sampled writer RHS was not diagnosed");
        const auto stamp = ::wolvrix::lib::core::DesignStamp::capture(f.graph);
        rejects([&] { f.graph.replaceSemanticBindingsForOperation(writer, bindings, true); });
        require(stamp.matches(f.graph), "rejected writer endpoint replacement changed DesignStamp");
        bindings.front().value = other;
        f.graph.replaceSemanticBindingsForOperation(writer, bindings, true);
        require(!bindingProblem(f.graph, "writer data"), "rebound sampled writer RHS was rejected");
        // A non-state endpoint may carry an operation context without being
        // an operation result. Do not infer valueDef(value)==operation.
        bindings.front().role = SemanticBindingRole::Value;
        f.graph.replaceSemanticBindingsForOperation(writer, bindings, true);
        require(f.graph.validateSemanticBindings().empty(), "value endpoint context was confused with a definition");
    }
    Fixture f;
    const auto first = f.op(::wolvrix::lib::dialect::grh::op::registerReadPort, f.type(8), {});
    const auto second = f.op(::wolvrix::lib::dialect::grh::op::registerReadPort, f.type(8), {});
    const auto current = f.node("current", first);
    auto binding = f.graph.semanticBindingsForNode(current);
    binding.front().role = SemanticBindingRole::RegisterCurrent;
    binding.front().operation = f.graph.valueDef(second);
    // A legacy-created stale row is checked without changing any graph data.
    f.graph.replaceSemanticBindingsForNode(current, {});
    f.graph.addSemanticBinding(binding.front());
    require(bindingProblem(f.graph, "reader result"), "register-current reader result mismatch was not diagnosed");
    binding.front().operation = f.graph.valueDef(first);
    f.graph.replaceSemanticBindingsForNode(current, binding);
    require(f.graph.validateSemanticBindings().empty(), "actual reader result endpoint was rejected");
}
} // namespace

int main() {
    try {
        originalIdentitiesAndBoundaries();
        distinctInputsAreNotEqual();
        constantLiteralSpelling();
        invalidSemanticsOptions();
        deepSharedSubtrees();
        differentSliceGeometry();
        orderedUpdates();
        bitProjectionAndAtomicReplacement();
        readOnlyBindingGeometryValidation();
        readOnlyStateEndpointValidation();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "[f32-foundation] " << error.what() << '\n';
        return 1;
    }
}
