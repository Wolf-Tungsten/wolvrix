#include "../../lib/transform/logic_eval.hpp"
#include "../../lib/transform/rewrite.hpp"
#include "dialect/grh/comb_array_update.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "transform/pass_factory.hpp"
#include "transform/semantic_exchange.hpp"
#include "core/store.hpp"
#include "core/transform.hpp"
#include "transform/constant_analysis.hpp"
#include "transform/dead_code_elim.hpp"
#include "transform/verify.hpp"
#include "slang/numeric/SVInt.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <initializer_list>
#include <iostream>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace {
using namespace wolvrix::lib::core;
namespace transform = wolvrix::lib::transform;
const char* activeCase = "initialization";

void require(bool value, const std::string& message)
{
    if (!value) throw std::runtime_error(message);
}

using InputSample = std::initializer_list<std::pair<std::string_view, uint64_t>>;

slang::SVInt evaluateValue(const Graph& graph, ValueId value, InputSample inputs) {
    namespace grh = wolvrix::lib::dialect::grh;
    require(bool(value), "missing observed value");
    if (const auto constant = transform::detail::constantBits(graph, value)) {
        return *constant;
    }
    const auto operation = graph.valueDef(value);
    if (!operation) {
        for (const auto& [name, bits] : inputs) {
            if (graph.inputPortValue(name) == value) {
                return slang::SVInt(graph.valueWidth(value), bits, graph.valueSigned(value));
            }
        }
        throw std::runtime_error("missing input in the sample");
    }

    std::vector<slang::SVInt> operands;
    for (const auto operand : graph.opOperands(operation)) {
        operands.push_back(evaluateValue(graph, operand, inputs));
    }
    const auto kind = graph.opKind(operation);
    if (kind == grh::op::combArrayUpdate) {
        return grh::evaluateCombArrayUpdate(graph, operation, operands);
    }
    const auto result = transform::detail::evaluateLogicOperation(graph, operation, operands, kind);
    require(result.has_value(), "cannot evaluate " + std::string(toString(kind)));
    return *result;
}

void expectOutput(const Graph& graph, std::string_view port, InputSample inputs,
                  const slang::SVInt& expected) {
    const auto actual = evaluateValue(graph, graph.outputPortValue(port), inputs);
    require(actual.getBitWidth() == expected.getBitWidth() && exactlyEqual(actual, expected),
            std::string(port) + " expected " + expected.toString(slang::LiteralBase::Binary) +
                ", got " + actual.toString(slang::LiteralBase::Binary));
}

struct Fixture {
    Design design;
    Graph& graph = design.createGraph("top");
    bool nodes;
    std::map<ValueId, SemanticId, bool(*)(ValueId, ValueId)> owners{
        [](ValueId left, ValueId right) { return left.index < right.index; }};

    explicit Fixture(bool withNodes) : nodes(withNodes) { design.markAsTop("top"); }

    LogicalType type(int32_t width, std::vector<int64_t> shape = {}, bool sign = false,
                     LogicDomain domain = LogicDomain::FourState) const
    {
        return {ValueType::Logic, width, sign, domain, std::move(shape)};
    }

    void own(const std::string& name, ValueId value)
    {
        if (!nodes) return;
        auto& tree = graph.getOrCreateSemanticTree("f33-test", "test", "top");
        const auto producer = graph.valueDef(value);
        const auto id = graph.addSemanticNode({0, tree.root(), name,
            producer ? std::vector<OperationId>{producer} : std::vector<OperationId>{}, {value}});
        owners.emplace(value, id);
        SemanticBinding binding;
        binding.semantic = id;
        binding.value = value;
        binding.sourceWidth = graph.valueLogicalType(value).leafWidth();
        binding.sourceSigned = graph.valueSigned(value);
        binding.shape.assign(graph.valueShape(value).begin(), graph.valueShape(value).end());
        graph.addSemanticBinding(binding);
        if (producer)
            for (uint32_t slot = 0; slot < graph.opOperands(producer).size(); ++slot) {
                const auto arg = graph.opOperands(producer)[slot];
                if (const auto source = owners.find(arg); source != owners.end())
                    graph.addSemanticBoundaryUse({source->second, id, arg, producer, slot, "dependency"});
            }
    }

    ValueId input(const std::string& name, LogicalType logicalType)
    {
        const auto value = graph.createValue(graph.internSymbol(name), logicalType);
        graph.bindInputPort(name, value);
        own(name, value);
        return value;
    }

    ValueId op(const std::string& name, OperationKind kind, LogicalType logicalType,
               std::initializer_list<ValueId> operands)
    {
        const auto operation = graph.createOperation(kind, graph.internSymbol(name + "_op"));
        const auto value = graph.createValue(graph.internSymbol(name), logicalType);
        for (const auto operand : operands) graph.addOperand(operation, operand);
        graph.addResult(operation, value);
        own(name, value);
        return value;
    }

    ValueId constant(const std::string& name, const std::string& literal,
                     std::vector<int64_t> shape = {})
    {
        const auto bits = slang::SVInt::fromString(literal);
        const auto value = op(name, ::wolvrix::lib::dialect::grh::op::constant,
            type(bits.getBitWidth(), std::move(shape), bits.isSigned()), {});
        graph.setAttr(graph.valueDef(value), "constValue", literal);
        return value;
    }

    ValueId array(const std::string& name, std::initializer_list<ValueId> elements)
    {
        const auto value = ::wolvrix::lib::dialect::grh::createArray(graph, std::span(elements.begin(), elements.size()));
        own(name, value);
        return value;
    }

    ValueId update(const std::string& name, ValueId base, std::span<const ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry> entries)
    {
        const auto value = ::wolvrix::lib::dialect::grh::createCombArrayUpdate(graph, base, entries);
        own(name, value);
        return value;
    }

    ValueId select(const std::string& name, ValueId base, std::initializer_list<ValueId> indices)
    {
        auto logicalType = graph.valueLogicalType(base);
        for (std::size_t axis = 0; axis < indices.size(); ++axis) logicalType.width /= logicalType.shape[axis];
        logicalType.shape.erase(logicalType.shape.begin(), logicalType.shape.begin() + indices.size());
        const auto operation = graph.createOperation(::wolvrix::lib::dialect::grh::op::sliceArray);
        const auto value = graph.createValue(logicalType);
        graph.addOperand(operation, base);
        for (const auto index : indices) graph.addOperand(operation, index);
        graph.addResult(operation, value);
        own(name, value);
        return value;
    }

    void run(bool twoState = false)
    {
        const auto opCount = graph.operations().size(), valueCount = graph.values().size();
        std::vector<SemanticNodeState> states;
        for (const auto& [value, id] : owners) states.push_back(graph.semanticNodeState(id));
        const std::vector<SemanticBinding> bindings(graph.semanticBindings().begin(), graph.semanticBindings().end());
        ::wolvrix::lib::core::PassManager manager;
        manager.addPass(std::make_unique<transform::ConstantAnalysisPass>(
            transform::ConstantAnalysisOptions{"", twoState}));
        manager.addPass(std::make_unique<transform::GrhVerifyPass>());
        ::wolvrix::lib::core::PassDiagnostics diagnostics;
        const auto result = manager.run(design, diagnostics);
        if (!result.success)
            for (const auto& message : diagnostics.messages()) std::cerr << message.message << '\n';
        require(result.success, "constant-analysis/verify failed");
        require(graph.operations().size() == opCount && graph.values().size() == valueCount,
                "constant-analysis performed hidden DCE or created replacement identities");
        require(std::ranges::equal(bindings, graph.semanticBindings()), "source bindings changed");
        for (const auto& state : states)
            require(graph.semanticNodeState(state.id) == state, "Node members, anchors or name changed");
        require(graph.validateSemanticTree().empty() && graph.validateSemanticBindings().empty(),
                "invalid semantic tree/bindings");
    }

    slang::SVInt bits(ValueId value) const
    {
        const auto producer = graph.valueDef(value);
        require(graph.opKind(producer) == ::wolvrix::lib::dialect::grh::op::constant, "expected constant result");
        for (const auto entry : graph.opAttrRange(producer))
            if (entry.key() == "constValue") return slang::SVInt::fromString(entry.value().asString());
        throw std::runtime_error("missing constant literal");
    }

    void expect(ValueId value, const std::string& literal) const
    {
        auto expected = slang::SVInt::fromString(literal);
        expected.setSigned(graph.valueSigned(value));
        require(exactlyEqual(bits(value), expected), "wrong independently expected constant " + literal);
    }

    void dynamic(ValueId value) const
    {
        require(graph.opKind(graph.valueDef(value)) != ::wolvrix::lib::dialect::grh::op::constant,
                "dynamic result was made constant");
    }
    void checkJsonRoundTrip() const
    {
        wolvrix::lib::core::StoreJson store;
        const auto json = store.storeToString(design);
        require(json.has_value(), "reference store failed");
        Design::fromJsonString(*json);
    }
};

void arithmeticAndSemantics(bool nodes)
{
    activeCase = "arithmeticAndSemantics";
    for (const bool binary : {false, true}) {
        Fixture f(nodes);
        const auto mixed = f.constant("mixed", "8'b1x0z0011");
        const auto one = f.constant("one", "8'd1");
        const auto sum = f.op("sum", ::wolvrix::lib::dialect::grh::op::add, f.type(8), {mixed, one});
        const auto copied = f.op("copied", ::wolvrix::lib::dialect::grh::op::assign, f.type(8), {mixed});
        const auto inverted = f.op("inverted", ::wolvrix::lib::dialect::grh::op::bitNot, f.type(8), {mixed});
        const auto negative = f.constant("negative", "8'shfe");
        const auto signedOne = f.constant("signedOne", "8'sh01");
        const auto signedSum = f.op("signedSum", ::wolvrix::lib::dialect::grh::op::add, f.type(8, {}, true), {negative, signedOne});
        const auto wide = f.constant("wide", "129'h100000000000000000000000000000001");
        const auto wideSum = f.op("wideSum", ::wolvrix::lib::dialect::grh::op::add, f.type(129), {wide, wide});
        const auto zero = f.constant("zero", "8'h00");
        const auto divideZero = f.op("divideZero", ::wolvrix::lib::dialect::grh::op::div, f.type(8), {one, zero});
        const auto pure = f.op("clog", ::wolvrix::lib::dialect::grh::op::systemFunction, f.type(32), {one});
        f.graph.setAttr(f.graph.valueDef(pure), "name", std::string("clog2"));
        const auto sampled = f.op("sampled", ::wolvrix::lib::dialect::grh::op::systemFunction, f.type(64), {});
        f.graph.setAttr(f.graph.valueDef(sampled), "name", std::string("time"));
        f.run(binary);
        f.expect(copied, binary ? "8'h83" : "8'b1x0z0011");
        f.expect(sum, binary ? "8'h84" : "8'bxxxxxxxx");
        f.expect(inverted, binary ? "8'h7c" : "8'b0x1x1100");
        f.expect(signedSum, "8'shff");
        f.expect(wideSum, "129'h2");
        f.expect(pure, "32'h0");
        f.dynamic(divideZero);
        f.dynamic(sampled);
        require(f.graph.valueDomain(sum) == LogicDomain::FourState, "explicit binary mode changed type metadata");
    }
}

void partialFactsAndSources(bool nodes)
{
    activeCase = "partialFactsAndSources";
    for (const bool binary : {false, true}) {
        Fixture f(nodes);
        const auto x = f.input("x", f.type(8)), y = f.input("y", f.type(8));
        const auto condition = f.input("condition", f.type(1));
        const auto one = f.constant("one", "1'b1"), zero = f.constant("zero", "8'h00");
        const auto ones = f.constant("ones", "8'hff");
        const auto selected = f.op("selected", ::wolvrix::lib::dialect::grh::op::mux, f.type(8), {one, x, y});
        const auto off = f.constant("off", "1'b0");
        const auto selectedRight = f.op("selectedRight", ::wolvrix::lib::dialect::grh::op::mux, f.type(8), {off, x, y});
        const auto constantArm = f.op("constantArm", ::wolvrix::lib::dialect::grh::op::mux, f.type(8), {one, ones, y});
        const auto same = f.op("same", ::wolvrix::lib::dialect::grh::op::mux, f.type(8), {condition, x, x});
        const auto andZero = f.op("andZero", ::wolvrix::lib::dialect::grh::op::bitAnd, f.type(8), {x, zero});
        const auto orOnes = f.op("orOnes", ::wolvrix::lib::dialect::grh::op::bitOr, f.type(8), {ones, x});
        const auto mulZero = f.op("mulZero", ::wolvrix::lib::dialect::grh::op::mul, f.type(8), {x, zero});
        const auto ltZero = f.op("ltZero", ::wolvrix::lib::dialect::grh::op::lt, f.type(1), {x, zero});
        const auto tooWide = f.constant("tooWide", "9'h100");
        const auto impossible = f.op("impossible", ::wolvrix::lib::dialect::grh::op::eq, f.type(1), {x, tooWide});
        const auto wideDynamic = f.input("wideDynamic", f.type(16));
        const auto signedOnes = f.constant("signedOnes", "8'shff");
        const auto partialOnes = f.op("partialOnes", ::wolvrix::lib::dialect::grh::op::bitOr, f.type(16), {wideDynamic, signedOnes});
        const auto signedWideDynamic = f.input("signedWideDynamic", f.type(16, {}, true));
        const auto zeroExtendedOnes = f.op("zeroExtendedOnes", ::wolvrix::lib::dialect::grh::op::bitOr, f.type(32),
            {signedWideDynamic, signedOnes});
        f.graph.bindOutputPort("out", selected);
        f.run(binary);
        const auto selectedOp = f.graph.valueDef(selected);
        require(f.graph.opKind(selectedOp) == ::wolvrix::lib::dialect::grh::op::assign && f.graph.opOperands(selectedOp)[0] == x,
                "constant selector with dynamic arms was not simplified");
        require(f.graph.opKind(f.graph.valueDef(same)) == ::wolvrix::lib::dialect::grh::op::assign,
                "same-arm Mux was not simplified");
        f.expect(andZero, "8'h00"); f.expect(orOnes, "8'hff");
        f.expect(constantArm, "8'hff");
        f.dynamic(partialOnes);
        f.expect(zeroExtendedOnes, "32'h0000ffff");
        if (binary) { f.expect(mulZero, "8'h00"); f.expect(ltZero, "1'b0"); f.expect(impossible, "1'b0"); }
        else { f.dynamic(mulZero); f.dynamic(ltZero); f.dynamic(impossible); }
        if (nodes) {
            const auto uses = f.graph.semanticBoundaryUsesForNode(f.owners.at(selected));
            require(uses.size() == 1 && uses.front().source == f.owners.at(x) &&
                    uses.front().operandIndex == 0 && uses.front().value == x,
                    "selected source slot was not transported exactly");
            const auto rightUses = f.graph.semanticBoundaryUsesForNode(f.owners.at(selectedRight));
            require(rightUses.size() == 1 && rightUses.front().source == f.owners.at(y) &&
                    rightUses.front().operandIndex == 0 && rightUses.front().value == y,
                    "false selector transported the wrong source slot");
            require(f.graph.semanticBoundaryUsesForNode(f.owners.at(andZero)).empty(),
                    "folded result retained inactive input source slots");
            require(f.graph.valueSemanticIds(andZero).size() == 1 &&
                    f.graph.valueSemanticIds(andZero).front() == f.owners.at(andZero),
                    "folded output acquired operand owners");
        }
        for (const uint64_t sample : {0u, 1u, 128u, 255u}) {
            expectOutput(f.graph, "out", {{"x", sample}, {"y", 77}}, slang::SVInt(8, sample, false));
        }
    }
}

void orderedPartialArrays(bool nodes)
{
    activeCase = "orderedPartialArrays";
    Fixture f(nodes);
    const auto base = f.input("base", f.type(48, {2, 3}));
    const auto index = f.input("index", f.type(2));
    const auto maybe = f.input("maybe", f.type(1));
    const auto on = f.constant("on", "1'b1"), off = f.constant("off", "1'b0");
    const auto i0 = f.constant("i0", "2'd0"), i1 = f.constant("i1", "2'd1"), i2 = f.constant("i2", "2'd2");
    const auto seven = f.constant("seven", "8'd7"), nine = f.constant("nine", "8'd9");
    const auto a = f.constant("a", "8'd11"), b = f.constant("b", "8'd22"), c = f.constant("c", "8'd33");
    const auto row = f.array("row", {a, b, c});
    const std::array<ValueId, 1> row0{i0}, row1{i1};
    const std::array<ValueId, 2> cell00{i0, i0}, cell11{i1, i1}, dynamic{i0, index};
    const std::array entries{
        ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{on, row1, row}, ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{on, cell11, seven},
        ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{on, cell11, nine}, ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{off, row1, row},
        ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{on, dynamic, seven}, ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{on, cell00, nine}};
    const auto updated = f.update("updated", base, entries);
    const auto read11 = f.select("read11", updated, {i1, i1});
    const auto read10 = f.select("read10", updated, {i1, i0});
    const auto read12 = f.select("read12", updated, {i1, i2});
    const auto read00 = f.select("read00", updated, {i0, i0});
    const auto read01 = f.select("read01", updated, {i0, i1});
    const auto readRow = f.select("readRow", updated, {i1});
    const std::array possible{::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{maybe, cell11, seven}};
    const auto uncertain = f.update("uncertain", updated, possible);
    const auto uncertain11 = f.select("uncertain11", uncertain, {i1, i1});
    const auto unaffected = f.select("unaffected", uncertain, {i1, i2});
    f.graph.bindOutputPort("updated", updated);
    f.graph.bindOutputPort("uncertain", uncertain);
    f.graph.bindOutputPort("dynamicElement", read01);
    f.checkJsonRoundTrip();
    const auto checkOutputs = [&] {
        for (const uint64_t baseBits : {uint64_t{0x665544332211}, uint64_t{0xff8040201001}}) {
            for (uint64_t dynamicIndex = 0; dynamicIndex < 4; ++dynamicIndex) {
                std::array<uint64_t, 3> firstRow{9, (baseBits >> 8) & 255, (baseBits >> 16) & 255};
                if (dynamicIndex == 1 || dynamicIndex == 2) {
                    firstRow[dynamicIndex] = 7;
                }
                const uint64_t low = firstRow[0] | (firstRow[1] << 8) | (firstRow[2] << 16);
                const uint64_t updatedBits = UINT64_C(0x21090b000000) | low;
                for (const uint64_t enabled : {0u, 1u}) {
                    const InputSample inputs{{"base", baseBits}, {"index", dynamicIndex}, {"maybe", enabled}};
                    const uint64_t uncertainBits =
                        (enabled ? UINT64_C(0x21070b000000) : UINT64_C(0x21090b000000)) | low;
                    expectOutput(f.graph, "updated", inputs, slang::SVInt(48, updatedBits, false));
                    expectOutput(f.graph, "dynamicElement", inputs, slang::SVInt(8, firstRow[1], false));
                    expectOutput(f.graph, "uncertain", inputs, slang::SVInt(48, uncertainBits, false));
                }
            }
        }
    };
    checkOutputs();
    f.run(true);
    f.dynamic(updated); f.dynamic(read01); f.dynamic(uncertain11);
    f.expect(read11, "8'd9"); f.expect(read10, "8'd11"); f.expect(read12, "8'd33");
    f.expect(read00, "8'd9"); f.expect(readRow, "24'h21090b"); f.expect(unaffected, "8'd33");
    checkOutputs();
}

void wholeArraysAndBinaryControls(bool nodes)
{
    activeCase = "wholeArraysAndBinaryControls";
    Fixture f(nodes);
    const auto base = f.constant("base", "32'h04030201", {2, 2});
    const auto on = f.constant("on", "1'b1"), unknownOff = f.constant("unknownOff", "1'bx");
    const auto i1 = f.constant("i1", "2'd1"), mixedIndex = f.constant("mixedIndex", "2'bx0");
    const auto nine = f.constant("nine", "8'd9");
    const std::array<ValueId, 2> cell{i1, mixedIndex};
    const std::array entries{::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{on, cell, nine}, ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{unknownOff, cell, nine}};
    const auto updated = f.update("updated", base, entries);
    f.run(true);
    f.expect(updated, "32'h04090201");
    require(f.graph.valueShape(updated).size() == 2, "whole array folding lost shape");
}

void wholeFourStateArray(bool nodes)
{
    activeCase = "wholeFourStateArray";
    Fixture f(nodes);
    const auto base = f.constant("base", "16'h0201", {2});
    const auto on = f.constant("on", "1'b1"), index = f.constant("index", "1'b1");
    const auto mixed = f.constant("mixed", "8'b1x0z0011");
    const std::array<ValueId, 1> cell{index};
    const std::array entries{::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{on, cell, mixed}};
    const auto updated = f.update("updated", base, entries);
    f.run();
    f.expect(updated, "16'b1x0z001100000001");
}

void partialArrayConstruction(bool nodes)
{
    activeCase = "partialArrayConstruction";
    Fixture f(nodes);
    const auto a = f.constant("a", "8'd17"), c = f.constant("c", "8'd51");
    const auto dynamic = f.input("dynamic", f.type(8));
    const auto array = f.array("array", {a, dynamic, c});
    const auto i0 = f.constant("i0", "2'd0"), i1 = f.constant("i1", "2'd1");
    const auto i2 = f.constant("i2", "2'd2"), outside = f.constant("outside", "2'd3");
    const auto read0 = f.select("read0", array, {i0}), read1 = f.select("read1", array, {i1});
    const auto read2 = f.select("read2", array, {i2}), readOutside = f.select("readOutside", array, {outside});
    f.run(true);
    f.dynamic(array); f.dynamic(read1); f.dynamic(readOutside);
    f.expect(read0, "8'd17"); f.expect(read2, "8'd51");
}

void uniformDynamicArrayRead(bool nodes, bool twoState)
{
    activeCase = "uniformDynamicArrayRead";
    Fixture f(nodes);
    const auto uniform = f.constant("uniform", "4'b1111", {4});
    const auto nonuniform = f.constant("nonuniform", "4'b1110", {4});
    const auto narrow = f.input("narrow", f.type(2));
    const auto wide = f.input("wide", f.type(3));
    const auto bounded = f.select("bounded", uniform, {narrow});
    const auto unbounded = f.select("unbounded", uniform, {wide});
    const auto varying = f.select("varying", nonuniform, {narrow});
    const auto limit = f.constant("limit", "3'd4");
    const auto zero = f.constant("zero", "1'b0"), one = f.constant("one", "1'b1");
    const auto extended = f.op("extended", ::wolvrix::lib::dialect::grh::op::concat, f.type(3), {zero, narrow});
    const auto outside = f.op("outside", ::wolvrix::lib::dialect::grh::op::ge, f.type(1), {extended, limit});
    const auto inside = f.op("inside", ::wolvrix::lib::dialect::grh::op::lt, f.type(1), {extended, limit});
    const auto mux = f.op("mux", ::wolvrix::lib::dialect::grh::op::mux, f.type(1), {inside, bounded, zero});
    const auto result = f.op("result", ::wolvrix::lib::dialect::grh::op::mux, f.type(1), {outside, one, mux});
    f.run(twoState);
    if (twoState) {
        f.expect(bounded, "1'b1");
        f.expect(outside, "1'b0");
        f.expect(inside, "1'b1");
        f.expect(result, "1'b1");
    } else {
        f.dynamic(bounded);
        f.dynamic(outside);
        f.dynamic(result);
    }
    f.dynamic(unbounded);
    f.dynamic(varying);
}

void muxWidthAndSign(bool nodes)
{
    activeCase = "muxWidthAndSign";
    for (const bool binary : {false, true}) {
        Fixture f(nodes);
        const auto yes = f.constant("yes", "1'b1");
        const auto negative = f.constant("negative", "8'sh80");
        const auto signedZero = f.constant("signedZero", "8'sh00");
        const auto unsignedWide = f.input("unsignedWide", f.type(16));
        const auto signedNarrow = f.input("signedNarrow", f.type(8, {}, true));
        const auto signedWide = f.input("signedWide", f.type(16, {}, true));
        const auto allConstant = f.op("allConstant", ::wolvrix::lib::dialect::grh::op::mux, f.type(16), {yes, negative, signedZero});
        const auto sameWidthArms = f.op("sameWidthArms", ::wolvrix::lib::dialect::grh::op::mux, f.type(16), {yes, negative, signedNarrow});
        const auto mixedArms = f.op("mixedArms", ::wolvrix::lib::dialect::grh::op::mux, f.type(16, {}, true), {yes, negative, unsignedWide});
        const auto signedArms = f.op("signedArms", ::wolvrix::lib::dialect::grh::op::mux, f.type(16), {yes, negative, signedWide});
        f.run(binary);
        f.expect(allConstant, "16'h0080");
        f.expect(sameWidthArms, "16'h0080");
        f.expect(mixedArms, "16'sh0080");
        f.expect(signedArms, "16'hff80");
    }
}

void binaryIdentities(bool nodes)
{
    activeCase = "binaryIdentities";
    for (const bool binary : {false, true}) {
        Fixture f(nodes);
        const auto x = f.input("x", f.type(8)), select = f.input("select", f.type(1));
        const auto zero = f.constant("zero", "8'h00"), ones = f.constant("ones", "8'hff");
        const auto shortMask = f.constant("shortMask", "4'hf");
        const auto off = f.constant("off", "1'b0"), on = f.constant("on", "1'b1");
        const auto orLeft = f.op("orLeft", ::wolvrix::lib::dialect::grh::op::bitOr, f.type(8), {zero, x});
        const auto orRight = f.op("orRight", ::wolvrix::lib::dialect::grh::op::bitOr, f.type(8), {x, zero});
        const auto mask = f.op("mask", ::wolvrix::lib::dialect::grh::op::bitAnd, f.type(8), {x, ones});
        const auto mux = f.op("mux", ::wolvrix::lib::dialect::grh::op::mux, f.type(1), {select, on, off});
        const auto widened = f.op("widened", ::wolvrix::lib::dialect::grh::op::bitOr, f.type(16), {x, zero});
        const auto shortAnd = f.op("shortAnd", ::wolvrix::lib::dialect::grh::op::bitAnd, f.type(8), {x, shortMask});
        f.graph.bindOutputPort("left", orLeft);
        f.graph.bindOutputPort("right", orRight);
        f.graph.bindOutputPort("mask", mask);
        f.graph.bindOutputPort("mux", mux);
        f.run(binary);
        for (const auto [value, source, kind] : {
                std::tuple{orLeft, x, ::wolvrix::lib::dialect::grh::op::bitOr}, std::tuple{orRight, x, ::wolvrix::lib::dialect::grh::op::bitOr},
                std::tuple{mask, x, ::wolvrix::lib::dialect::grh::op::bitAnd}, std::tuple{mux, select, ::wolvrix::lib::dialect::grh::op::mux}}) {
            const auto op = f.graph.valueDef(value);
            require(f.graph.opKind(op) == (binary ? ::wolvrix::lib::dialect::grh::op::assign : kind),
                    "binary identity was applied in the wrong mode");
            if (!binary) continue;
            require(f.graph.opOperands(op).size() == 1 && f.graph.opOperands(op).front() == source,
                    "binary identity selected the wrong operand");
            if (nodes) {
                const auto uses = f.graph.semanticBoundaryUsesForOperation(op);
                require(uses.size() == 1 && uses.front().source == f.owners.at(source) &&
                        uses.front().value == source && uses.front().operandIndex == 0,
                        "binary identity lost the surviving operand source slot");
            }
        }
        require(f.graph.opKind(f.graph.valueDef(widened)) == ::wolvrix::lib::dialect::grh::op::bitOr &&
                f.graph.opKind(f.graph.valueDef(shortAnd)) == ::wolvrix::lib::dialect::grh::op::bitAnd,
                "binary identity was applied across different widths");
        for (const uint64_t sample : {0u, 0x81u, 0xffu}) {
            for (const uint64_t condition : {0u, 1u}) {
                const InputSample inputs{{"x", sample}, {"select", condition}};
                for (const auto port : {"left", "right", "mask"}) {
                    expectOutput(f.graph, port, inputs, slang::SVInt(8, sample, false));
                }
                expectOutput(f.graph, "mux", inputs, slang::SVInt(1, condition, false));
            }
        }
    }
}

void loweredBooleanMux(bool nodes)
{
    activeCase = "loweredBooleanMux";
    for (const bool binary : {false, true}) {
        Fixture f(nodes);
        const auto type = f.type(1);
        const auto condition = f.input("condition", type);
        const auto other = f.input("other", type);
        const auto zero = f.constant("zero", "1'b0"), one = f.constant("one", "1'b1");
        const auto found = f.op("found", ::wolvrix::lib::dialect::grh::op::mux, type, {condition, zero, one});
        const auto copy = f.op("copy", ::wolvrix::lib::dialect::grh::op::assign, type, {condition});
        const auto fallback = f.op("fallback", ::wolvrix::lib::dialect::grh::op::assign, type, {copy});
        const auto lowered = f.op("lowered", ::wolvrix::lib::dialect::grh::op::mux, type, {found, zero, fallback});
        const auto different = f.op("different", ::wolvrix::lib::dialect::grh::op::mux, type, {found, zero, other});
        f.graph.bindOutputPort("lowered", lowered);
        f.graph.bindOutputPort("different", different);
        f.checkJsonRoundTrip();
        const auto checkOutputs = [&] {
            for (const uint64_t a : {0u, 1u}) {
                for (const uint64_t b : {0u, 1u}) {
                    const InputSample inputs{{"condition", a}, {"other", b}};
                    expectOutput(f.graph, "lowered", inputs, slang::SVInt(1, a, false));
                    expectOutput(f.graph, "different", inputs, slang::SVInt(1, a & b, false));
                }
            }
        };
        checkOutputs();
        f.run(binary);

        const auto op = f.graph.valueDef(lowered);
        require(f.graph.opKind(op) == (binary ? ::wolvrix::lib::dialect::grh::op::assign : ::wolvrix::lib::dialect::grh::op::mux),
                "lowered Boolean mux was simplified in the wrong mode");
        require(f.graph.opKind(f.graph.valueDef(different)) == ::wolvrix::lib::dialect::grh::op::mux,
                "lowered Boolean mux confused different conditions");
        if (binary) {
            const auto operands = f.graph.opOperands(op);
            require(operands.size() == 1 && operands.front() == fallback,
                    "lowered Boolean mux did not forward the original arm");
            if (nodes) {
                const auto uses = f.graph.semanticBoundaryUsesForOperation(op);
                require(uses.size() == 1 && uses.front().source == f.owners.at(fallback) &&
                        uses.front().value == fallback && uses.front().operandIndex == 0,
                        "lowered Boolean mux lost the forwarded arm's source slot");
            }
        }
        checkOutputs();
    }
}

void equalConstantMuxArms(bool nodes)
{
    activeCase = "equalConstantMuxArms";
    for (const bool binary : {false, true}) {
        Fixture f(nodes);
        const auto selector = f.input("selector", f.type(1));
        const auto left = f.constant("left", "8'b1x0z0011");
        const auto right = f.constant("right", "8'b1x0z0011");
        const auto different = f.constant("different", "8'b1x0z0010");
        const auto equal = f.op("equal", ::wolvrix::lib::dialect::grh::op::mux, f.type(8), {selector, left, right});
        const auto unequal = f.op("unequal", ::wolvrix::lib::dialect::grh::op::mux, f.type(8), {selector, left, different});
        const auto op = f.graph.valueDef(equal);
        f.run(binary);
        f.expect(equal, binary ? "8'h83" : "8'b1x0z0011");
        require(f.graph.valueDef(equal) == op, "equal-arm fold replaced the source operation");
        require(f.graph.opKind(f.graph.valueDef(unequal)) == ::wolvrix::lib::dialect::grh::op::mux,
                "unequal constant arms lost their dynamic selector");
        if (nodes)
            require(f.graph.semanticBoundaryUsesForOperation(op).empty(),
                    "equal-arm fold retained operand source slots");
    }
}

void equalMuxDce()
{
    activeCase = "equalMuxDce";
    Fixture f(true);
    const auto control = f.input("control", f.type(1));
    const auto selector = f.op("selector", ::wolvrix::lib::dialect::grh::op::bitNot, f.type(1), {control});
    const auto left = f.constant("left", "8'd0"), right = f.constant("right", "8'd0");
    const auto kept = f.op("kept", ::wolvrix::lib::dialect::grh::op::mux, f.type(8), {selector, left, right});
    f.graph.bindOutputPort("out", kept);
    f.checkJsonRoundTrip();
    const auto checkOutputs = [&] {
        for (const uint64_t sample : {0u, 1u}) {
            expectOutput(f.graph, "out", {{"control", sample}}, slang::SVInt(8, 0, false));
        }
    };
    checkOutputs();
    f.run(true);
    f.expect(kept, "8'd0");
    const auto keptNode = f.graph.semanticNodeState(f.owners.at(kept));

    ::wolvrix::lib::core::PassManager manager;
    manager.options().keepDeclaredSymbols = false;
    manager.addPass(std::make_unique<transform::DeadCodeElimPass>());
    ::wolvrix::lib::core::PassDiagnostics diagnostics;
    require(manager.run(f.design, diagnostics).success, "third DCE failed");
    for (const auto value : {selector, left, right})
        require(!f.graph.semanticTree()->contains(f.owners.at(value)),
                "third DCE retained a dead mux operand's Node");
    require(f.graph.semanticNodeState(keptNode.id) == keptNode,
            "third DCE changed the live mux result's Node");
    require(f.graph.validateSemanticBindings().empty() && f.graph.validateUseLists().empty(),
            "third DCE left an invalid binding or use");
    checkOutputs();
}

void multipleOwners()
{
    activeCase = "multipleOwners";
    Fixture f(true);
    const auto source = f.op("source", ::wolvrix::lib::dialect::grh::op::bitNot, f.type(8), {f.input("input", f.type(8))});
    const auto other = f.input("other", f.type(8));
    const auto on = f.constant("on", "1'b1");
    const auto selected = f.op("selected", ::wolvrix::lib::dialect::grh::op::mux, f.type(8), {on, source, other});
    const auto extraOwner = [&](const std::string& name, ValueId value) {
        const auto id = f.graph.addSemanticNode({0, f.graph.semanticTree()->root(), name,
            {f.graph.valueDef(value)}, {value}});
        SemanticBinding binding;
        binding.semantic = id; binding.value = value; binding.sourceWidth = 8;
        f.graph.addSemanticBinding(binding);
        return id;
    };
    const auto source2 = extraOwner("source2", source), selected2 = extraOwner("selected2", selected);
    const auto operation = f.graph.valueDef(selected);
    f.graph.addSemanticBoundaryUse({source2, selected2, source, operation, 1, "dependency"});
    const auto sourceState = f.graph.semanticNodeState(source2), resultState = f.graph.semanticNodeState(selected2);
    const std::vector<SemanticId> sourceOwners(f.graph.valueSemanticIds(source).begin(), f.graph.valueSemanticIds(source).end());
    const std::vector<SemanticId> resultOwners(f.graph.valueSemanticIds(selected).begin(), f.graph.valueSemanticIds(selected).end());
    f.run(true);
    require(std::ranges::equal(sourceOwners, f.graph.valueSemanticIds(source)) &&
            std::ranges::equal(resultOwners, f.graph.valueSemanticIds(selected)), "shared owner sets changed");
    require(f.graph.semanticNodeState(source2) == sourceState && f.graph.semanticNodeState(selected2) == resultState,
            "shared producer membership/anchor changed");
    const auto uses = f.graph.semanticBoundaryUsesForOperation(operation);
    require(uses.size() == 2 && std::ranges::all_of(uses, [&](const auto& use) {
        return use.value == source && use.operandIndex == 0;
    }), "multiple real source-owner slots were not preserved");
}

void multiResultProducer(bool nodes)
{
    activeCase = "multiResultProducer";
    Fixture f(nodes);
    const auto producer = f.graph.createOperation(::wolvrix::lib::dialect::grh::op::blackbox);
    const auto a = f.graph.createValue(f.type(8)), b = f.graph.createValue(f.type(8));
    f.graph.addResult(producer, a); f.graph.addResult(producer, b);
    f.own("a", a); f.own("b", b);
    const auto combined = f.op("combined", ::wolvrix::lib::dialect::grh::op::bitAnd, f.type(8), {a, b});
    const auto zero = f.constant("zero", "8'd0");
    const auto killed = f.op("killed", ::wolvrix::lib::dialect::grh::op::bitAnd, f.type(8), {combined, zero});
    const auto repeated = f.op("repeated", ::wolvrix::lib::dialect::grh::op::bitOr, f.type(8), {a, a});
    f.run(true);
    f.expect(killed, "8'd0"); f.dynamic(combined); f.dynamic(repeated);
    require(f.graph.opResults(producer).size() == 2 && f.graph.valueDef(a) == producer &&
            f.graph.valueDef(b) == producer, "multi-result effectful producer changed");
}

void partialFourStateArray(bool nodes)
{
    activeCase = "partialFourStateArray";
    Fixture f(nodes);
    const auto base = f.input("base", f.type(32, {2, 2}));
    const auto on = f.constant("on", "1'b1"), unknown = f.constant("unknown", "1'bx");
    const auto i0 = f.constant("i0", "1'b0"), i1 = f.constant("i1", "1'b1");
    const auto mixed = f.constant("mixed", "8'b1x0z0011"), nine = f.constant("nine", "8'd9");
    const auto seven = f.constant("seven", "8'd7"), row = f.array("row", {mixed, nine});
    const std::array<ValueId, 1> dynamicRow{unknown}, row0{i0};
    const std::array<ValueId, 2> cell01{i0, i1}, cell11{i1, i1};
    const std::array entries{::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{on, dynamicRow, row},
        ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{on, row0, row}, ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{unknown, cell01, seven},
        ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{on, cell01, nine}, ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{unknown, cell11, seven}};
    const auto updated = f.update("updated", base, entries);
    const auto read00 = f.select("read00", updated, {i0, i0});
    const auto read01 = f.select("read01", updated, {i0, i1});
    const auto read10 = f.select("read10", updated, {i1, i0});
    f.graph.bindOutputPort("updated", updated);
    for (int64_t bit = 0; bit < 8; ++bit) {
        const auto probe = f.op("probe" + std::to_string(bit), ::wolvrix::lib::dialect::grh::op::sliceStatic, f.type(1), {read00});
        f.graph.setAttr(f.graph.valueDef(probe), "sliceStart", bit);
        f.graph.setAttr(f.graph.valueDef(probe), "sliceEnd", bit);
        f.graph.bindOutputPort("bit" + std::to_string(bit), probe);
    }
    f.checkJsonRoundTrip();
    const auto checkOutputs = [&] {
        const auto expectedElement = slang::SVInt::fromString("8'b1x0z0011");
        // Row 0 is overwritten. Row 1 merges the old bits with the payloads of the two unknown writes.
        for (const auto& [sample, literal] : std::array{
                 std::pair{0u, "32'b0000xxxx_xx0x00xx_00001001_1x0z0011"},
                 std::pair{0x12345678u, "32'b000xxxxx_xxxx0xxx_00001001_1x0z0011"},
                 std::pair{0xffffffffu, "32'bxxxxxxx1_1xxxxx11_00001001_1x0z0011"}}) {
            const InputSample inputs{{"base", sample}};
            expectOutput(f.graph, "updated", inputs, slang::SVInt::fromString(literal));
            for (int32_t bit = 0; bit < 8; ++bit) {
                expectOutput(f.graph, "bit" + std::to_string(bit), inputs, slang::SVInt(expectedElement[bit]));
            }
        }
    };
    checkOutputs();
    f.run();
    f.expect(read00, "8'b1x0z0011"); f.expect(read01, "8'd9"); f.dynamic(read10); f.dynamic(updated);
    checkOutputs();
}

void deepDagAndFanout()
{
    activeCase = "deepDagAndFanout";
    Fixture f(false);
    auto value = f.constant("seed", "8'd1");
    const auto zero = f.constant("zero", "8'd0");
    for (int index = 0; index < 20000; ++index)
        value = f.op("depth" + std::to_string(index), ::wolvrix::lib::dialect::grh::op::add, f.type(8), {value, zero});
    std::vector<ValueId> fanout;
    for (int index = 0; index < 1000; ++index)
        fanout.push_back(f.op("fanout" + std::to_string(index), ::wolvrix::lib::dialect::grh::op::add, f.type(8), {value, value}));
    f.run(true);
    f.expect(value, "8'd1");
    for (const auto output : fanout) f.expect(output, "8'd2");
}

void constantNamedAssignment()
{
    activeCase = "constantNamedAssignment";
    Fixture f(true);
    auto& graph = f.graph;
    const auto a = f.input("a", f.type(8));
    const auto literal = f.constant("literal", "8'd3");
    const auto one = f.constant("one", "8'd1");
    const auto alias = f.op("alias", ::wolvrix::lib::dialect::grh::op::assign, f.type(8), {literal});
    const auto independent = f.op("independent", ::wolvrix::lib::dialect::grh::op::add, f.type(8), {literal, one});
    const auto folded = f.op("folded", ::wolvrix::lib::dialect::grh::op::add, f.type(8), {alias, one});
    const auto dependent = f.op("dependent", ::wolvrix::lib::dialect::grh::op::bitXor, f.type(8), {alias, a});
    const auto output = f.op("output", ::wolvrix::lib::dialect::grh::op::bitXor, f.type(8), {dependent, independent});
    const auto assignment = graph.valueDef(alias);
    const auto aliasNode = f.owners.at(alias);
    const auto literalNode = f.owners.at(literal);
    const SemanticBoundaryUse source{literalNode, aliasNode, literal, assignment, 0, "data"};
    graph.replaceSemanticBoundaryUsesForNode(aliasNode, std::span(&source, 1));
    graph.bindOutputPort("out", output);
    graph.bindOutputPort("folded", folded);

    f.checkJsonRoundTrip();
    const auto checkOutputs = [&] {
        for (const uint64_t sample : {0u, 53u, 255u}) {
            const InputSample inputs{{"a", sample}};
            expectOutput(graph, "out", inputs, slang::SVInt(8, (sample ^ 3u) ^ 4u, false));
            expectOutput(graph, "folded", inputs, slang::SVInt(8, 4, false));
        }
    };
    checkOutputs();
    f.run(true);
    f.expect(independent, "8'd4");
    f.expect(folded, "8'd4");
    require(graph.opKind(assignment) == ::wolvrix::lib::dialect::grh::op::assign &&
            graph.semanticBoundaryUsesForOperation(assignment) == std::vector{source},
            "constant analysis erased the named assignment RHS");

    ::wolvrix::lib::core::PassManager manager;
    manager.options().keepDeclaredSymbols = false;
    manager.addPass(std::make_unique<transform::DeadCodeElimPass>());
    std::string error;
    auto pass = transform::makePass("alias-analysis", {}, error);
    require(bool(pass), error);
    manager.addPass(std::move(pass));
    manager.addPass(std::make_unique<transform::GrhVerifyPass>());
    ::wolvrix::lib::core::PassDiagnostics diagnostics;
    require(manager.run(f.design, diagnostics).success, "DCE/AliasAnalysis failed");
    require(graph.semanticTree()->contains(aliasNode) &&
            graph.semanticTree()->contains(literalNode) &&
            graph.semanticTree()->contains(f.owners.at(independent)),
            "AliasAnalysis retired a node classified as constant");
    require(graph.validateSemanticTree().empty(), "invalid semantic tree after AliasAnalysis");
    checkOutputs();
}
}

void constantNarrowedSliceReference()
{
    activeCase = "constantNarrowedSliceReference";
    Fixture f(true);
    auto& graph = f.graph;
    const auto source = f.constant("source", "8'd3");
    const auto one = f.constant("one", "8'd1");
    f.nodes = false;
    const auto view = f.op("view", ::wolvrix::lib::dialect::grh::op::assign, f.type(8), {source});
    f.nodes = true;
    const auto tail = f.op("tail", ::wolvrix::lib::dialect::grh::op::assign, f.type(8), {view});
    const auto sum = f.op("sum", ::wolvrix::lib::dialect::grh::op::add, f.type(8), {tail, one});
    const auto output = f.op("output", ::wolvrix::lib::dialect::grh::op::assign, f.type(8), {tail});
    graph.bindOutputPort("out", output);
    graph.setAttr(graph.valueDef(view), ::wolvrix::lib::transform::kNarrowedSliceReference, true);
    const auto tailNode = f.owners.at(tail);
    const auto sourceNode = f.owners.at(source);
    const SemanticBoundaryUse use{.source = sourceNode, .target = tailNode, .value = source, .user = {}};
    graph.addSemanticBoundaryUse(use);

    f.run(true);
    f.expect(sum, "8'd4");
    f.expect(output, "8'd3");
    require(graph.opKind(graph.valueDef(view)) == ::wolvrix::lib::dialect::grh::op::assign &&
            graph.opKind(graph.valueDef(tail)) == ::wolvrix::lib::dialect::grh::op::assign,
            "constant analysis removed the narrowed slice reference");

    ::wolvrix::lib::core::PassManager manager;
    std::string error;
    auto pass = transform::makePass("alias-analysis", {}, error);
    require(bool(pass), error);
    manager.addPass(std::move(pass));
    ::wolvrix::lib::core::PassDiagnostics diagnostics;
    require(manager.run(f.design, diagnostics).success, "AliasAnalysis failed");
    require(!graph.semanticTree()->contains(tailNode) && graph.semanticTree()->contains(sourceNode),
            "AliasAnalysis did not retire the tail in favor of its named source");
}

void constantNamedNarrowedSliceChain()
{
    activeCase = "constantNamedNarrowedSliceChain";
    Fixture f(true);
    auto& graph = f.graph;
    const auto input = f.input("in", f.type(8));
    const auto source = f.op("source", ::wolvrix::lib::dialect::grh::op::add, f.type(8),
                             {f.constant("two", "8'd2"), f.constant("one", "8'd1")});
    const auto slice = f.op("slice", ::wolvrix::lib::dialect::grh::op::assign, f.type(8), {source});
    const auto first = f.op("first", ::wolvrix::lib::dialect::grh::op::assign, f.type(8), {slice});
    const auto second = f.op("second", ::wolvrix::lib::dialect::grh::op::assign, f.type(8), {first});
    const auto other = f.op("other", ::wolvrix::lib::dialect::grh::op::assign, f.type(8), {source});
    const auto output = f.op("output", ::wolvrix::lib::dialect::grh::op::bitXor, f.type(8), {second, input});
    graph.bindOutputPort("out", output);
    graph.setAttr(graph.valueDef(slice), ::wolvrix::lib::transform::kNarrowedSliceReference, true);
    for (const auto& [target, value] : std::array{
             std::pair{slice, source}, std::pair{first, slice},
             std::pair{second, first}, std::pair{other, source}}) {
        const auto sourceId = f.owners.at(value);
        const auto targetId = f.owners.at(target);
        const SemanticBoundaryUse use{sourceId, targetId, value, graph.valueDef(target), 0, "data"};
        graph.replaceSemanticBoundaryUsesForNode(targetId, std::span(&use, 1));
    }
    f.checkJsonRoundTrip();
    const auto checkOutputs = [&] {
        for (const uint64_t sample : {0u, 53u, 255u}) {
            expectOutput(graph, "out", {{"in", sample}}, slang::SVInt(8, sample ^ 3u, false));
        }
    };
    checkOutputs();
    f.run(true);
    f.expect(source, "8'd3");

    ::wolvrix::lib::core::PassManager manager;
    manager.options().keepDeclaredSymbols = false;
    std::string error;
    auto pass = transform::makePass("alias-analysis", {}, error);
    require(bool(pass), error);
    manager.addPass(std::move(pass));
    manager.addPass(std::make_unique<transform::GrhVerifyPass>());
    ::wolvrix::lib::core::PassDiagnostics diagnostics;
    require(manager.run(f.design, diagnostics).success, "AliasAnalysis failed");
    for (const auto value : {slice, first, second})
        require(!graph.semanticTree()->contains(f.owners.at(value)),
                "AliasAnalysis did not retire the narrowed-slice forwarding chain");
    require(graph.semanticTree()->contains(f.owners.at(source)) &&
            graph.semanticTree()->contains(f.owners.at(other)),
            "AliasAnalysis retired a constant outside the narrowed-slice forwarding chain");
    require(graph.opOperands(graph.valueDef(output))[0] == source, "forwarded consumer lost its source");
    checkOutputs();
}

int main()
{
    try {
        for (const bool nodes : {false, true}) {
            arithmeticAndSemantics(nodes);
            partialFactsAndSources(nodes);
            orderedPartialArrays(nodes);
            wholeArraysAndBinaryControls(nodes);
            wholeFourStateArray(nodes);
            partialArrayConstruction(nodes);
            uniformDynamicArrayRead(nodes, true);
            uniformDynamicArrayRead(nodes, false);
            muxWidthAndSign(nodes);
            binaryIdentities(nodes);
            loweredBooleanMux(nodes);
            equalConstantMuxArms(nodes);
            multiResultProducer(nodes);
            partialFourStateArray(nodes);
        }
        multipleOwners();
        equalMuxDce();
        deepDagAndFanout();
        constantNamedAssignment();
        constantNarrowedSliceReference();
        constantNamedNarrowedSliceChain();
    } catch (const std::exception& error) {
        std::cerr << activeCase << ": " << error.what() << '\n';
        return 1;
    }
    return 0;
}
