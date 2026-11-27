#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "core/transform.hpp"
#include "transform/dead_code_elim.hpp"
#include "transform/verify.hpp"
#include "grhsim_oracle.hpp"

#include <algorithm>
#include <iostream>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using namespace wolvrix::lib::core;
using namespace wolvrix::lib::transform;
const char *activeCase = "initialization";

void require(bool condition, const char *message) {
    if (!condition) throw std::runtime_error(message);
}

struct Fixture {
    Design design;
    Graph &graph;
    std::vector<std::string> inputNames;
    std::vector<int64_t> inputNodes;
    explicit Fixture(const char *name) : graph(design.createGraph(name)) {
        activeCase = name;
        design.markAsTop(name);
        graph.getOrCreateSemanticTree("unit", "circuit", name);
    }
    SemanticId own(const std::string &name, OperationId op, ValueId value = {}) {
        return graph.addSemanticNode({0, graph.semanticTree()->root(), name, {op},
            value ? std::vector<ValueId>{value} : std::vector<ValueId>{}});
    }
    ValueId constant(const char *name, const char *literal, int32_t width,
                     std::vector<int64_t> shape = {}) {
        const auto value = graph.createValue(graph.internSymbol(name),
            {ValueType::Logic, width, false, LogicDomain::FourState, std::move(shape)});
        const auto op = graph.createOperation(::wolvrix::lib::dialect::grh::op::constant,
            graph.internSymbol(std::string(name) + "_op"));
        graph.setAttr(op, "constValue", std::string(literal));
        graph.addResult(op, value);
        own(name, op, value);
        return value;
    }
    ValueId input(const char *name, int32_t width) {
        const auto value = graph.createValue(graph.internSymbol(name),
            {ValueType::Logic, width, false, LogicDomain::FourState, {}});
        graph.bindInputPort(name, value);
        const auto node = graph.addSemanticNode({0, graph.semanticTree()->root(), name, {}, {value}});
        inputNames.emplace_back(name);
        inputNodes.push_back(node);
        graph.setMetadata("firrtl.semanticPortNames", inputNames);
        graph.setMetadata("firrtl.semanticPortNodes", inputNodes);
        return value;
    }
    ValueId index(const char *literal, int32_t width, bool dynamic) {
        if (dynamic) return input("index", width);
        const auto source = constant("index_literal", literal, width);
        const auto value = graph.createValue(graph.internSymbol("index"), graph.valueLogicalType(source));
        const auto op = graph.createOperation(::wolvrix::lib::dialect::grh::op::assign, graph.internSymbol("index_op"));
        graph.addOperand(op, source);
        graph.addResult(op, value);
        own("index", op, value);
        return value;
    }
    bool optimize() {
        PassManager manager;
        manager.addPass(std::make_unique<DeadCodeElimPass>());
        manager.addPass(std::make_unique<GrhVerifyPass>());
        PassDiagnostics diagnostics;
        const auto result = manager.run(design, diagnostics);
        require(result.success && !diagnostics.hasError(), "DCE or verify failed");
        require(graph.validateUseLists().empty(), "invalid use lists");
        require(graph.validateSemanticTree().empty(), "invalid semantic ownership");
        for (const auto op : graph.operations())
            for (const auto value : graph.opOperands(op))
                require(graph.valueDef(value) || graph.valueIsInput(value), "operand became undriven");
        return result.changed;
    }
};

std::vector<grhsim_test::Observation> observe(const Graph &graph) {
    grhsim_test::Oracle oracle(graph, {}, nullptr, true);
    std::vector<grhsim_test::Observation> result;
    for (const auto sample : {std::map<std::string, uint64_t>{{"clock", 0}, {"data", 0x53}, {"index", 0}},
                             std::map<std::string, uint64_t>{{"clock", 1}, {"data", 0x53}, {"index", 0}},
                             std::map<std::string, uint64_t>{{"clock", 0}, {"data", 0xa6}, {"index", 1}},
                             std::map<std::string, uint64_t>{{"clock", 1}, {"data", 0xa6}, {"index", 1}},
                             std::map<std::string, uint64_t>{{"clock", 0}, {"data", 0x17}, {"index", 0}},
                             std::map<std::string, uint64_t>{{"clock", 1}, {"data", 0x17}, {"index", 0}}})
        result.push_back(oracle.eval(sample));
    return result;
}

enum class Access { Read, Write, MaskedWrite, Slice };

void check(Access access, std::vector<int64_t> shape, const char *literal,
           bool replace, bool dynamic = false, int32_t indexWidth = 1,
           bool freeze = false, bool unknownEnable = false) {
    Fixture f(access == Access::Read ? "singleton_state_read" : access == Access::Write ?
        "singleton_state_write" : access == Access::MaskedWrite ? "singleton_state_mask" : "singleton_slice");
    auto &graph = f.graph;
    const auto index = f.index(literal, indexWidth, dynamic);
    const auto indexNode = graph.valueSemanticIds(index).front();
    const auto indexType = graph.valueLogicalType(index);
    int32_t width = 8;
    for (const auto extent : shape) width *= static_cast<int32_t>(extent);
    std::vector<ValueId> indices{index};
    if (shape.size() == 2) indices.push_back(f.constant("other_index", "1'b1", 1));
    OperationId indexed;
    std::size_t indexSlot;
    if (access == Access::Slice) {
        const auto base = f.constant("base", "16'hab53", width, shape);
        const auto output = graph.createValue(graph.internSymbol("output"), 8, false);
        indexed = graph.createOperation(::wolvrix::lib::dialect::grh::op::sliceArray, graph.internSymbol("slice"));
        graph.addOperand(indexed, base);
        for (const auto i : indices) graph.addOperand(indexed, i);
        graph.addResult(indexed, output);
        f.own("output", indexed, output);
        graph.bindOutputPort("out", output);
        indexSlot = 1;
    } else {
        const auto declaration = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl, graph.internSymbol("mem"));
        ::wolvrix::lib::dialect::grh::setStateLogicalType(graph, declaration, {ValueType::Logic, width, false, LogicDomain::FourState, shape});
        graph.setAttr(declaration, "firrtl.memory", true);
        f.own("memory", declaration);
        const auto output = graph.createValue(graph.internSymbol("output"),
            access == Access::Read ? LogicalType{ValueType::Logic, 8, false, LogicDomain::FourState, {}} :
            LogicalType{ValueType::Logic, width, false, LogicDomain::FourState, shape});
        const auto read = graph.createOperation(access == Access::Read ? ::wolvrix::lib::dialect::grh::op::registerReadArrayPort :
            ::wolvrix::lib::dialect::grh::op::registerReadPort, graph.internSymbol("read"));
        if (access == Access::Read) for (const auto i : indices) graph.addOperand(read, i);
        graph.addResult(read, output);
        graph.setAttr(read, "regSymbol", std::string("mem"));
        f.own("read", read, output);
        graph.bindOutputPort("out", output);
        if (access == Access::Read) {
            indexed = read;
            indexSlot = 0;
        } else {
            indexed = graph.createOperation(access == Access::MaskedWrite ? ::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort :
                ::wolvrix::lib::dialect::grh::op::registerWriteArrayPort, graph.internSymbol("write"));
            graph.addOperand(indexed, f.constant("enable", unknownEnable ? "1'bx" : "1'b1", 1));
            for (const auto i : indices) graph.addOperand(indexed, i);
            graph.addOperand(indexed, f.input("data", 8));
            if (access == Access::MaskedWrite) graph.addOperand(indexed, f.constant("mask", "8'h0f", 8));
            graph.addOperand(indexed, f.input("clock", 1));
            graph.setAttr(indexed, "regSymbol", std::string("mem"));
            graph.setAttr(indexed, "eventEdge", std::vector<std::string>{"posedge"});
            graph.setAttr(indexed, "writerOrder", int64_t{0});
            f.own("next", indexed);
            indexSlot = 1;
        }
    }
    const auto nextNode = graph.semanticTree()->nextNodeId();
    const auto operands = graph.opOperands(indexed).size();
    // The legacy SliceArray oracle requires a known integer selector. For
    // X/Z selectors verify the stronger property that this graph is unchanged.
    const bool canObserve = access != Access::Slice || !slang::SVInt::fromString(literal).hasUnknown();
    const auto expected = canObserve ? observe(graph) : std::vector<grhsim_test::Observation>{};
    if (freeze) graph.freeze();
    const auto changed = f.optimize();
    if (!canObserve) require(!changed, "unknown SliceArray selector changed the graph");
    const auto repaired = graph.opOperands(indexed)[indexSlot];
    require((repaired != index) == replace, "index rewrite decision differs");
    require(graph.semanticTree()->contains(indexNode) != replace, "named index retirement differs");
    require(graph.opOperands(indexed).size() == operands, "index rewrite changed operand layout");
    require(graph.semanticTree()->nextNodeId() == nextNode, "index rewrite introduced a public Node");
    if (replace) {
        require(graph.valueLogicalType(repaired) == indexType, "replacement index type changed");
        require(graph.valueSemanticIds(repaired).empty(), "replacement index gained a named anchor");
        require(graph.opKind(graph.valueDef(repaired)) == ::wolvrix::lib::dialect::grh::op::constant, "replacement index is undefined");
        const auto text = *graph.opAttrRange(graph.valueDef(repaired)).find("constValue")->value().get<std::string>();
        require(slang::SVInt::fromString(text).as<uint64_t>() == 0, "replacement index is not known zero");
    }
    if (canObserve) require(observe(graph) == expected, "indexed read/write four-state observations changed");
    require(!f.optimize(), "singleton index rewrite is not idempotent");
}
} // namespace

int main() {
    try {
        for (const auto access : {Access::Read, Access::Write, Access::MaskedWrite, Access::Slice}) {
            check(access, {1}, "1'b0", true, false, 1, true);
            check(access, {1}, "65'h0", true, false, 65);
            check(access, {1, 2}, "1'b0", true);
            check(access, {1}, "1'bx", false);
            check(access, {1}, "1'bz", false);
            check(access, {1}, "1'b1", false);
            check(access, {2}, "1'b0", false);
            check(access, {1}, "1'b0", false, true);
        }
        check(Access::Write, {1}, "1'b0", true, false, 1, false, true);
        check(Access::MaskedWrite, {1}, "1'b0", true, false, 1, false, true);
    } catch (const std::exception &error) {
        std::cerr << activeCase << ": " << error.what() << '\n';
        return 1;
    }
    return 0;
}
