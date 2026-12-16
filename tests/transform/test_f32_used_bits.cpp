#include "dialect/grh/comb_array_update.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "transform/pass_factory.hpp"
#include "transform/semantic_exchange.hpp"
#include "core/store.hpp"
#include "core/transform.hpp"
#include "transform/grhsim/used-bits.hpp"
#include "transform/verify.hpp"
#include "grhsim_oracle.hpp"

#include <algorithm>
#include <array>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>

namespace {
using namespace wolvrix::lib::core;
namespace transform = wolvrix::lib::transform;
namespace sim = transform::grhsim;
const char* activeCase = "initialization";
bool activeNodes = false;

void require(bool condition, const std::string& message)
{
    if (!condition) throw std::runtime_error(message);
}

struct Fixture {
    Design design;
    Graph& graph;
    ::wolvrix::lib::dialect::grh::WriterOrder writerOrder;
    bool nodes;
    std::map<std::string, SemanticId> identities;

    explicit Fixture(bool semantic) : graph(design.createGraph("top")), nodes(semantic)
    {
        design.markAsTop("top");
    }

    LogicalType type(int32_t width, std::vector<int64_t> shape = {}, bool sign = false) const
    {
        return {ValueType::Logic, width, sign, LogicDomain::FourState, std::move(shape)};
    }

    SemanticId own(const std::string& name, ValueId value)
    {
        if (!nodes) return 0;
        auto& tree = graph.getOrCreateSemanticTree("f32-test", "test", "top");
        const auto producer = graph.valueDef(value);
        const auto id = graph.addSemanticNode({0, tree.root(), name,
            producer ? std::vector<OperationId>{producer} : std::vector<OperationId>{}, {value}});
        SemanticBinding binding;
        binding.semantic = id;
        binding.value = value;
        binding.sourceWidth = graph.valueLogicalType(value).leafWidth();
        binding.sourceSigned = graph.valueSigned(value);
        binding.shape.assign(graph.valueShape(value).begin(), graph.valueShape(value).end());
        graph.addSemanticBinding(binding);
        identities.emplace(name, id);
        return id;
    }

    ValueId input(const std::string& name, int32_t width = 8, bool sign = false)
    {
        const auto value = graph.createValue(graph.internSymbol(name), type(width, {}, sign));
        graph.bindInputPort(name, value);
        own(name, value);
        return value;
    }

    ValueId compute(const std::string& name, OperationKind kind, LogicalType resultType,
                    std::initializer_list<ValueId> inputs)
    {
        const auto operation = graph.createOperation(kind, graph.internSymbol(name + "_op"));
        const auto value = graph.createValue(graph.internSymbol(name), resultType);
        for (const auto input : inputs) graph.addOperand(operation, input);
        graph.addResult(operation, value);
        own(name, value);
        return value;
    }

    ValueId constant(const std::string& name, const std::string& literal,
                     std::vector<int64_t> shape = {})
    {
        const auto bits = slang::SVInt::fromString(literal);
        const auto value = compute(name, ::wolvrix::lib::dialect::grh::op::constant,
            type(bits.getBitWidth(), std::move(shape), bits.isSigned()), {});
        graph.setAttr(graph.valueDef(value), "constValue", literal);
        return value;
    }

    ValueId invert(const std::string& name, ValueId source)
    {
        return compute(name, ::wolvrix::lib::dialect::grh::op::bitNot, graph.valueLogicalType(source), {source});
    }

    ValueId array(const std::string& name, std::initializer_list<ValueId> elements)
    {
        const auto value = ::wolvrix::lib::dialect::grh::createArray(graph, std::span<const ValueId>(elements.begin(), elements.size()));
        own(name, value);
        return value;
    }

    ValueId update(const std::string& name, ValueId base, std::span<const ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry> entries)
    {
        const auto value = ::wolvrix::lib::dialect::grh::createCombArrayUpdate(graph, base, entries);
        own(name, value);
        return value;
    }

    ValueId select(const std::string& name, ValueId array, std::initializer_list<ValueId> indices)
    {
        auto resultType = graph.valueLogicalType(array);
        for (std::size_t i = 0; i < indices.size(); ++i) resultType.width /= resultType.shape[i];
        resultType.shape.erase(resultType.shape.begin(), resultType.shape.begin() + indices.size());
        const auto operation = graph.createOperation(::wolvrix::lib::dialect::grh::op::sliceArray);
        const auto value = graph.createValue(resultType);
        graph.addOperand(operation, array);
        for (const auto index : indices) graph.addOperand(operation, index);
        graph.addResult(operation, value);
        own(name, value);
        return value;
    }

    ValueId low(const std::string& name, ValueId source, int32_t width, bool output = true)
    {
        auto resultType = graph.valueLogicalType(source);
        resultType.width = width;
        resultType.shape.clear();
        const auto value = compute(name, ::wolvrix::lib::dialect::grh::op::sliceStatic, resultType, {source});
        graph.setAttr(graph.valueDef(value), "sliceStart", int64_t{0});
        graph.setAttr(graph.valueDef(value), "sliceEnd", int64_t{width - 1});
        if (output) graph.bindOutputPort(name, value);
        return value;
    }

    void observeBits(ValueId source, int32_t width)
    {
        // Hex renders a partially unknown nibble as X/Z and loses its known
        // bit pattern. One-bit probes make four-state oracle checks exact.
        for (int32_t bit = 0; bit < width; ++bit) {
            const auto name = "bit" + std::to_string(bit);
            const auto value = compute(name, ::wolvrix::lib::dialect::grh::op::sliceStatic, type(1), {source});
            graph.setAttr(graph.valueDef(value), "sliceStart", static_cast<int64_t>(bit));
            graph.setAttr(graph.valueDef(value), "sliceEnd", static_cast<int64_t>(bit));
            graph.bindOutputPort(name, value);
        }
    }

    Design reference() const
    {
        wolvrix::lib::core::StoreJson store;
        const auto json = store.storeToString(design);
        require(json.has_value(), "reference store failed");
        return Design::fromJsonString(*json);
    }

    void run(bool twoState = false)
    {
        std::vector<std::pair<SemanticId, std::vector<ValueId>>> anchors;
        for (const auto& [name, node] : identities)
            anchors.emplace_back(node, graph.semanticNodeAnchors(node));
        const std::vector<OperationId> operations(graph.operations().begin(), graph.operations().end());
        ::wolvrix::lib::core::PassManager manager;
        manager.options().keepDeclaredSymbols = false;
        manager.addPass(std::make_unique<sim::UsedBitsPass>(sim::UsedBitsOptions{"", twoState}));
        manager.addPass(std::make_unique<transform::GrhVerifyPass>());
        ::wolvrix::lib::core::PassDiagnostics diagnostics;
        const auto result = manager.run(design, diagnostics);
        if (!result.success)
            for (const auto& message : diagnostics.messages()) std::cerr << message.message << '\n';
        require(result.success, "UsedBits/verify failed");
        require(graph.validateSemanticTree().empty(), "UsedBits left invalid semantic state");
        for (const auto& [name, id] : identities) {
            require(graph.semanticTree()->contains(id), "UsedBits retired a Node");
            require(graph.semanticNodeState(id).name == name, "UsedBits renamed a Node");
        }
        for (const auto& [node, values] : anchors)
            require(graph.semanticNodeAnchors(node) == values,
                    "UsedBits operand helper changed complete result anchors");
        for (const auto operation : graph.operations())
            if (std::find(operations.begin(), operations.end(), operation) == operations.end())
                for (const auto value : graph.opResults(operation))
                    require(graph.valueSemanticIds(value).empty(),
                            "UsedBits auxiliary result copied logical Node anchors");
    }

    void checkWidth(ValueId value, int32_t width) const
    {
        require(graph.valueWidth(value) == width, "unexpected demand width for " + graph.valueDisplayName(value));
        if (nodes && width != 8) {
            for (const auto& binding : graph.semanticBindingsForValue(value)) {
                if (binding.sourceWidth == 8) {
                    require(binding.sourceBitOffset == 0 && binding.sourceBitWidth == width,
                            "narrowed source endpoint lost bit geometry");
                }
            }
        }
    }

    void checkLeaf(ValueId value, int32_t width, std::vector<int64_t> shape, int32_t sourceWidth = 8) const
    {
        const auto actual = graph.valueLogicalType(value);
        require(actual.leafWidth() == width && actual.shape == shape,
                "unexpected array leaf width/shape for " + graph.valueDisplayName(value));
        if (!nodes) return;
        bool found = false;
        for (const auto& binding : graph.semanticBindingsForValue(value)) {
            if (binding.sourceWidth != sourceWidth || binding.shape != shape) continue;
            found = true;
            require(binding.sourceBitOffset == 0 && (binding.sourceBitWidth == width ||
                    (width == 8 && binding.sourceBitWidth == -1)),
                    "narrowed array endpoint lost per-cell source geometry");
        }
        require(found, "array endpoint lost original source width/shape");
    }
};

void compare(const Design& reference, const Fixture& fixture,
             const std::vector<std::map<std::string, uint64_t>>& samples)
{
    grhsim_test::Oracle before(*reference.findGraph("top"), {}, nullptr, true);
    grhsim_test::Oracle after(fixture.graph, {}, nullptr, true);
    for (const auto& sample : samples) {
        const auto expected = before.eval(sample), actual = after.eval(sample);
        if (expected.outputs != actual.outputs) {
            for (const auto& [name, value] : expected.outputs) std::cerr << "expected " << name << '=' << value << '\n';
            for (const auto& [name, value] : actual.outputs) std::cerr << "actual " << name << '=' << value << '\n';
        }
        require(expected.outputs == actual.outputs && expected.effects == actual.effects,
                "UsedBits changed observable four-state behavior");
    }
}

void scalarGeometry(bool nodes)
{
    activeCase = "scalarGeometry";
    Fixture f(nodes);
    const auto source = f.input("source");
    const auto value = f.invert("wide", source);
    if (nodes) {
        auto bindings = f.graph.semanticBindingsForValue(value);
        bindings.front().sourceWidth = 16;
        bindings.front().sourceBitOffset = 4;
        bindings.front().sourceBitWidth = 8;
        bindings.front().shape = {2, 3};
        bindings.front().projection = {1, 2};
        f.graph.replaceSemanticBindingsForValue(value, bindings);
    }
    f.low("result", value, 3);
    const auto reference = f.reference();
    const auto operations = f.graph.operations().size();
    f.run();
    f.checkWidth(value, 3);
    if (nodes) {
        const auto bindings = f.graph.semanticBindingsForValue(value);
        require(bindings.size() == 1 && bindings[0].sourceWidth == 16 &&
                bindings[0].sourceBitOffset == 4 && bindings[0].sourceBitWidth == 3 &&
                bindings[0].shape == std::vector<int64_t>{2, 3} &&
                bindings[0].projection == std::vector<int64_t>{1, 2},
                "UsedBits lost preexisting source coordinates/bit offset");
    }
    require(f.graph.operations().size() >= operations, "UsedBits performed hidden DCE");
    compare(reference, f, {{{"source", 0}}, {{"source", 7}}, {{"source", 0xa5}}, {{"source", 255}}});
}

void droppedCarry(bool nodes)
{
    activeCase = "droppedCarry";
    Fixture f(nodes);
    const auto source = f.input("source");
    const auto one = f.constant("one", "1'd1");
    const auto add = f.compute("add", ::wolvrix::lib::dialect::grh::op::add, f.type(9), {source, one});
    const auto sum = f.compute("sum", ::wolvrix::lib::dialect::grh::op::assign, f.type(9), {add});
    const auto low = f.low("low", sum, 8);
    const auto lowOp = f.graph.valueDef(low);
    if (nodes)
        f.graph.addSemanticBoundaryUse({f.identities.at("sum"), f.identities.at("low"), sum, lowOp, 0, "data"});

    const auto full = f.compute("full", ::wolvrix::lib::dialect::grh::op::add, f.type(9), {source, one});
    f.graph.bindOutputPort("full", full);
    const auto stillSlice = f.low("still_slice", full, 8);
    const auto wide = f.compute("wide", ::wolvrix::lib::dialect::grh::op::add, f.type(9), {source, one});
    const auto dropsTwo = f.low("drops_two", wide, 7);
    const auto wideInput = f.input("wide_input", 9);
    const auto copy = f.compute("copy", ::wolvrix::lib::dialect::grh::op::assign, f.type(9), {wideInput});
    if (nodes)
        f.graph.addSemanticBoundaryUse({f.identities.at("wide_input"), f.identities.at("copy"),
                                        wideInput, f.graph.valueDef(copy), 0, "data"});
    const auto dropsInputBit = f.low("drops_input_bit", copy, 8);

    const auto reference = f.reference();
    f.run(true);
    require(f.graph.valueWidth(sum) == 8 && f.graph.opKind(lowOp) == ::wolvrix::lib::dialect::grh::op::assign &&
                f.graph.opOperands(lowOp)[0] == sum,
            "UsedBits left a slice after removing the carry bit");
    require(f.graph.opKind(f.graph.valueDef(stillSlice)) == ::wolvrix::lib::dialect::grh::op::sliceStatic,
            "UsedBits forwarded a partial slice of the observable full sum");
    require(f.graph.valueWidth(wide) == 7 &&
                f.graph.opKind(f.graph.valueDef(dropsTwo)) == ::wolvrix::lib::dialect::grh::op::assign &&
                f.graph.opOperands(f.graph.valueDef(dropsTwo))[0] == wide,
            "UsedBits kept a redundant slice after dropping two sum bits");
    const auto inputSlice = f.graph.opOperands(f.graph.valueDef(copy))[0];
    require(f.graph.valueWidth(copy) == 8 &&
                f.graph.opKind(f.graph.valueDef(inputSlice)) == ::wolvrix::lib::dialect::grh::op::sliceStatic &&
                f.graph.opOperands(f.graph.valueDef(inputSlice))[0] == wideInput &&
                f.graph.opKind(f.graph.valueDef(dropsInputBit)) == ::wolvrix::lib::dialect::grh::op::assign &&
                f.graph.opOperands(f.graph.valueDef(dropsInputBit))[0] == copy,
            "UsedBits failed to preserve the input truncation through the named copy");
    if (nodes) {
        const auto uses = f.graph.semanticBoundaryUsesForNode(f.identities.at("low"));
        require(uses == std::vector<SemanticBoundaryUse>{{f.identities.at("sum"), f.identities.at("low"),
                                                          sum, lowOp, 0, "data"}},
                "UsedBits lost the named source of the carry slice");
        const auto copyUses = f.graph.semanticBoundaryUsesForNode(f.identities.at("copy"));
        require(copyUses == std::vector<SemanticBoundaryUse>{{f.identities.at("wide_input"), f.identities.at("copy"),
                                                               wideInput, f.graph.valueDef(inputSlice), 0, "data"}},
                "UsedBits left the named source in front of the inserted truncation");
    }
    compare(reference, f, {{{"source", 0}, {"wide_input", 0}},
                           {{"source", 127}, {"wide_input", 384}},
                           {{"source", 255}, {"wide_input", 511}}});
}

void narrowedConcat(bool nodes)
{
    activeCase = "narrowedConcat";
    Fixture f(nodes);
    const auto flag = f.input("flag", 1);
    const auto value = f.input("value", 6);
    const auto narrow = f.compute("narrow", ::wolvrix::lib::dialect::grh::op::concat, f.type(7), {flag, value});
    const auto narrowOp = f.graph.valueDef(narrow);
    const auto partial = f.compute("partial", ::wolvrix::lib::dialect::grh::op::concat, f.type(7), {flag, value});
    const auto wide = f.compute("wide", ::wolvrix::lib::dialect::grh::op::concat, f.type(7), {flag, value});
    f.low("low", narrow, 6);
    f.low("partial_out", partial, 5);
    f.graph.bindOutputPort("wide", wide);
    if (nodes) {
        const auto target = f.identities.at("narrow");
        f.graph.addSemanticBoundaryUse({f.identities.at("flag"), target, flag, narrowOp, 0, "data"});
        f.graph.addSemanticBoundaryUse({f.identities.at("value"), target, value, narrowOp, 1, "data"});
    }

    const auto reference = f.reference();
    f.run();
    const auto operands = f.graph.opOperands(narrowOp);
    require(f.graph.valueWidth(narrow) == 6 && f.graph.opKind(narrowOp) == ::wolvrix::lib::dialect::grh::op::assign &&
                operands.size() == 1 && operands.front() == value,
            "UsedBits left a concat over its sole retained input");
    if (nodes) {
        const auto target = f.identities.at("narrow");
        require(f.graph.semanticBoundaryUsesForNode(target) ==
                    std::vector<SemanticBoundaryUse>{{f.identities.at("value"), target, value, narrowOp, 0, "data"}},
                "UsedBits did not move the retained named input to slot zero");
    }
    const auto partialOperands = f.graph.opOperands(f.graph.valueDef(partial));
    require(f.graph.valueWidth(partial) == 5 && partialOperands.size() == 1 &&
                f.graph.opKind(f.graph.valueDef(partialOperands.front())) == ::wolvrix::lib::dialect::grh::op::sliceStatic,
            "UsedBits lost the truncation of a partially retained input");
    require(f.graph.opKind(f.graph.valueDef(wide)) == ::wolvrix::lib::dialect::grh::op::concat && f.graph.valueWidth(wide) == 7,
            "UsedBits dropped the observed high bit of a concat");
    compare(reference, f, {{{"flag", 0}, {"value", 0}}, {{"flag", 1}, {"value", 32}},
                           {{"flag", 1}, {"value", 63}}});
}

void unusedConsumersAfterNarrowing(bool nodes)
{
    activeCase = "unusedConsumersAfterNarrowing";
    Fixture f(nodes);
    const auto input = f.input("input", 2);
    const auto flag = f.input("flag", 1);
    const auto source = f.invert("source", input);
    const auto concat = f.compute("concat", ::wolvrix::lib::dialect::grh::op::concat, f.type(3), {flag, source});
    const auto assign = f.compute("assign", ::wolvrix::lib::dialect::grh::op::assign, f.type(2), {source});
    const auto replicate = f.compute("replicate", ::wolvrix::lib::dialect::grh::op::replicate, f.type(4), {source});
    f.graph.setAttr(f.graph.valueDef(replicate), "rep", int64_t{2});
    f.low("output", source, 1);

    const auto reference = f.reference();
    f.run();
    f.checkWidth(source, 1);
    const auto operands = f.graph.opOperands(f.graph.valueDef(concat));
    require(operands.size() == 2 && f.graph.valueWidth(operands[0]) == 1 &&
                f.graph.valueWidth(operands[1]) == 2 && f.graph.valueWidth(concat) == 3,
            "UsedBits did not retain the original operand layout of the unused concat");
    for (const auto consumer : {assign, replicate}) {
        const auto inputs = f.graph.opOperands(f.graph.valueDef(consumer));
        require(inputs.size() == 1 && f.graph.valueWidth(inputs.front()) == 2,
                "UsedBits did not preserve the operand width of an unused consumer");
    }
    compare(reference, f, {{{"input", 0}, {"flag", 1}}, {{"input", 3}, {"flag", 0}}});
}

void narrowedLeftShift(bool nodes)
{
    activeCase = "narrowedLeftShift";
    Fixture f(nodes);
    const auto source = f.input("source", 2);
    const auto amount = f.constant("amount", "32'd1");
    const auto dynamicAmount = f.input("dynamic_amount", 2);
    const auto shift = f.compute("shift", ::wolvrix::lib::dialect::grh::op::shl, f.type(3), {source, amount});
    const auto named = f.compute("named", ::wolvrix::lib::dialect::grh::op::assign, f.type(3), {shift});
    const auto low = f.low("low", named, 2);
    const auto lowOp = f.graph.valueDef(low);
    if (nodes)
        f.graph.addSemanticBoundaryUse({f.identities.at("named"), f.identities.at("low"), named, lowOp, 0, "data"});

    const auto full = f.compute("full", ::wolvrix::lib::dialect::grh::op::shl, f.type(3), {source, amount});
    f.graph.bindOutputPort("full", full);
    const auto stillSlice = f.low("still_slice", full, 2);
    const auto dynamic = f.compute("dynamic", ::wolvrix::lib::dialect::grh::op::shl, f.type(3), {source, dynamicAmount});
    const auto dynamicSlice = f.low("dynamic_slice", dynamic, 2);

    const auto reference = f.reference();
    f.run();
    require(f.graph.valueWidth(named) == 2 && f.graph.opKind(lowOp) == ::wolvrix::lib::dialect::grh::op::assign &&
                f.graph.opOperands(lowOp)[0] == named,
            "UsedBits left a full-width slice over a narrowed left shift");
    require(f.graph.opKind(f.graph.valueDef(stillSlice)) == ::wolvrix::lib::dialect::grh::op::sliceStatic,
            "UsedBits forwarded a partial slice of the observable full shift");
    require(f.graph.valueWidth(dynamic) == 2 &&
                f.graph.opKind(f.graph.valueDef(dynamicSlice)) == ::wolvrix::lib::dialect::grh::op::assign &&
                f.graph.opOperands(f.graph.valueDef(dynamicSlice))[0] == dynamic,
            "UsedBits kept a redundant slice after narrowing a dynamic shift");
    if (nodes) {
        const auto uses = f.graph.semanticBoundaryUsesForNode(f.identities.at("low"));
        require(uses == std::vector<SemanticBoundaryUse>{{f.identities.at("named"), f.identities.at("low"),
                                                          named, lowOp, 0, "data"}},
                "UsedBits lost the named source of the shift slice");
    }
    compare(reference, f, {{{"source", 0}, {"dynamic_amount", 0}},
                           {{"source", 1}, {"dynamic_amount", 1}},
                           {{"source", 2}, {"dynamic_amount", 2}},
                           {{"source", 3}, {"dynamic_amount", 3}}});
}

void constantLeftShiftDemand(bool nodes)
{
    activeCase = "constantLeftShiftDemand";
    Fixture f(nodes);
    const auto input = f.input("shift_input", 4, true);
    const auto dynamicAmount = f.input("shift_amount", 3);
    const auto one = f.constant("shift_one", "32'd1");
    const auto largeAmount = f.constant("shift_large", "32'd7");
    const auto unknownAmount = f.constant("shift_unknown", "3'bx");
    const auto shifted = [&](const std::string& name, ValueId data, ValueId amount) {
        return f.compute(name, ::wolvrix::lib::dialect::grh::op::shl, f.type(4, {}, true), {data, amount});
    };
    const auto staticSource = f.invert("static_source", input);
    const auto staticShift = shifted("static_shift", staticSource, one);
    f.low("static_low", staticShift, 3);

    const auto fullSource = f.invert("full_source", input);
    f.graph.bindOutputPort("full_shift", shifted("full_shift_value", fullSource, one));

    const auto dynamicSource = f.invert("dynamic_source", input);
    f.low("dynamic_low", shifted("dynamic_shift", dynamicSource, dynamicAmount), 3);

    const auto zeroSource = f.invert("zero_source", input);
    f.low("zero_low", shifted("zero_shift", zeroSource, largeAmount), 3);
    f.low("observed_source_low", zeroSource, 1);

    const auto unknownSource = f.invert("unknown_source", input);
    f.low("unknown_low", shifted("unknown_shift", unknownSource, unknownAmount), 3);

    const auto reference = f.reference();
    f.run();
    f.checkWidth(staticSource, 2);
    f.checkWidth(fullSource, 3);
    f.checkWidth(dynamicSource, 3);
    f.checkWidth(zeroSource, 1);
    f.checkWidth(unknownSource, 3);
    require(f.graph.opOperands(f.graph.valueDef(staticShift))[1] == one,
            "UsedBits changed a left shift's amount");
    std::vector<std::map<std::string, uint64_t>> samples;
    for (uint64_t bits = 0; bits < 16; ++bits)
        for (uint64_t amount = 0; amount < 8; ++amount)
            samples.push_back({{"shift_input", bits}, {"shift_amount", amount}});
    compare(reference, f, samples);
}

void narrowedSignedTail(bool nodes)
{
    activeCase = "narrowedSignedTail";
    Fixture f(nodes);
    const auto input = f.input("input", 10, true);
    const auto offset = f.constant("offset", "10'sd72");
    const auto difference = f.compute("difference", ::wolvrix::lib::dialect::grh::op::sub, f.type(10, {}, true), {input, offset});
    const auto tail = f.compute("tail", ::wolvrix::lib::dialect::grh::op::sliceStatic, f.type(9), {difference});
    const auto tailOp = f.graph.valueDef(tail);
    f.graph.setAttr(tailOp, "sliceStart", int64_t{0});
    f.graph.setAttr(tailOp, "sliceEnd", int64_t{8});
    if (nodes)
        f.graph.addSemanticBoundaryUse({f.identities.at("difference"), f.identities.at("tail"),
                                        difference, tailOp, 0, "data"});
    f.graph.bindOutputPort("out", f.invert("result", tail));
    const auto reference = f.reference();

    f.run(true);
    const auto narrowed = f.graph.opAttrRange(tailOp).find(::wolvrix::lib::transform::kNarrowedSliceReference);
    require(f.graph.valueWidth(difference) == 9 && f.graph.valueSigned(difference) &&
                !f.graph.valueSigned(tail) && f.graph.opKind(tailOp) == ::wolvrix::lib::dialect::grh::op::assign &&
                narrowed && narrowed->value().get<bool>().value_or(false),
            "UsedBits did not preserve the unsigned type of the narrowed tail reference");
    if (nodes) {
        std::string error;
        ::wolvrix::lib::core::PassManager manager;
        manager.addPass(transform::makePass("alias-analysis", {}, error));
        ::wolvrix::lib::core::PassDiagnostics diagnostics;
        require(manager.run(f.design, diagnostics).success && f.graph.validateSemanticTree().empty(),
                "AliasAnalysis failed on the narrowed tail reference");
        require(!f.graph.semanticTree()->contains(f.identities.at("tail")) &&
                    f.graph.semanticTree()->contains(f.identities.at("difference")),
                "AliasAnalysis retained the narrowed tail or retired its source");
    }
    compare(reference, f, {{{"input", 0}}, {{"input", 73}}, {{"input", 1023}}});
}

void overwrittenGroups(bool nodes)
{
    activeCase = "overwrittenGroups";
    Fixture f(nodes);
    const auto raw = f.input("raw"), newRaw = f.input("newRaw");
    const auto base0 = f.invert("base0", raw), base1 = f.invert("base1", raw);
    const auto old = f.invert("old", raw), last = f.invert("last", newRaw);
    const auto base = f.array("base", {base0, base1});
    const auto one = f.constant("one", "1'b1"), zero = f.constant("zero", "2'b00");
    const std::array indices{zero};
    const std::array groups{::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{one, indices, old}, ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{one, indices, last}};
    const auto updated = f.update("updated", base, groups);
    f.low("selected", f.select("element", updated, {zero}), 3);
    f.low("baseObserved", base0, 1);
    f.low("oldObserved", old, 1);
    const auto reference = f.reference();
    f.run();
    f.checkWidth(base0, 1);
    f.checkWidth(old, 1);
    f.checkWidth(last, 3);
    f.checkLeaf(updated, 3, {2});
    require(f.graph.opKind(f.graph.valueDef(updated)) == ::wolvrix::lib::dialect::grh::op::combArrayUpdate,
            "UsedBits lowered array updates to packed arithmetic");
    compare(reference, f, {{{"raw", 0}, {"newRaw", 0}}, {{"raw", 0xa5}, {"newRaw", 0x5a}},
                           {{"raw", 255}, {"newRaw", 255}}});
}

void conditionalAndUnknown(bool nodes, bool unknown)
{
    activeCase = unknown ? "unknown" : "conditional";
    Fixture f(nodes);
    const auto input = f.input("input"), previous = f.invert("previous", input);
    const auto data = f.compute("data", ::wolvrix::lib::dialect::grh::op::assign, f.type(8),
        {f.constant("xData", "8'bxz101z01")});
    const auto base = f.array("base", {previous, previous});
    const auto enable = unknown ? f.constant("enable", "1'bx") : f.input("enable", 1);
    const auto zero = f.constant("zero", "2'b00");
    const std::array indices{zero};
    const std::array groups{::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{enable, indices, data}};
    const auto updated = f.update("updated", base, groups);
    const auto element = f.select("element", updated, {zero});
    f.low("selected", element, 3);
    f.observeBits(element, 3);
    const auto reference = f.reference();
    f.run();
    f.checkWidth(previous, 3);
    f.checkWidth(data, 3);
    f.checkLeaf(base, 3, {2});
    f.checkLeaf(updated, 3, {2});
    compare(reference, f, {{{"input", 0}, {"enable", 0}}, {{"input", 0x5a}, {"enable", 1}},
                           {{"input", 255}, {"enable", 0}}});
}

void dynamicAddress(bool nodes)
{
    activeCase = "dynamicAddress";
    Fixture f(nodes);
    const auto raw = f.input("raw"), address = f.input("address", 4);
    const auto index = f.invert("index", address);
    const auto data = f.invert("data", raw);
    const auto previous = f.compute("previous", ::wolvrix::lib::dialect::grh::op::assign, f.type(8), {raw});
    const auto base = f.array("base", {previous, previous});
    const auto one = f.constant("one", "1'b1"), zero = f.constant("zero", "2'b00");
    const std::array indices{index};
    const std::array groups{::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{one, indices, data}};
    const auto updated = f.update("updated", base, groups);
    f.low("selected", f.select("element", updated, {zero}), 3);
    f.low("addressLow", index, 1);
    const auto reference = f.reference();
    f.run();
    f.checkWidth(data, 3);
    f.checkWidth(previous, 3);
    f.checkWidth(index, 4);
    f.checkLeaf(base, 3, {2});
    f.checkLeaf(updated, 3, {2});
    compare(reference, f, {{{"raw", 0x5a}, {"address", 15}}, {{"raw", 0xa5}, {"address", 14}},
                           {{"raw", 0x99}, {"address", 0}}});
}

void partialAndWholeWrites(bool nodes)
{
    activeCase = "partialAndWholeWrites";
    Fixture f(nodes);
    const auto raw = f.input("raw"), leaf0 = f.invert("leaf0", raw), leaf1 = f.invert("leaf1", raw);
    const auto row = f.array("row", {leaf0, leaf1});
    const auto base = f.array("base", {row, row});
    const auto first = f.array("first", {row, row});
    const auto one = f.constant("one", "1'b1"), zero = f.constant("zero", "2'b00");
    const std::array rowIndices{one};
    const std::array groups{::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{one, {}, first}, ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{one, rowIndices, row}};
    const auto updated = f.update("updated", base, groups);
    f.low("selected", f.select("element", updated, {one, zero}), 3);
    f.low("otherObserved", leaf1, 1);
    const auto reference = f.reference();
    f.run();
    f.checkWidth(leaf0, 3);
    f.checkWidth(leaf1, 1);
    f.checkLeaf(updated, 3, {2, 2});
    compare(reference, f, {{{"raw", 0}}, {{"raw", 0xa5}}, {{"raw", 255}}});
}

void dynamicRead(bool nodes)
{
    activeCase = "dynamicRead";
    Fixture f(nodes);
    const auto raw = f.input("raw"), address = f.input("address", 4);
    const auto index = f.invert("index", address);
    const auto first = f.invert("first", raw);
    const auto second = f.compute("second", ::wolvrix::lib::dialect::grh::op::assign, f.type(8), {raw});
    const auto base = f.array("base", {first, second});
    f.low("selected", f.select("element", base, {index}), 3);
    f.low("addressLow", index, 1);
    const auto reference = f.reference();
    f.run();
    f.checkWidth(first, 3);
    f.checkWidth(second, 3);
    f.checkWidth(index, 4);
    f.checkLeaf(base, 3, {2});
    std::vector<std::map<std::string, uint64_t>> samples;
    for (uint64_t addressValue = 0; addressValue < 16; ++addressValue)
        samples.push_back({{"raw", addressValue * 17}, {"address", addressValue}});
    compare(reference, f, samples);
}

void disabledOrOutOfBounds(bool nodes, bool disabled)
{
    activeCase = disabled ? "disabled" : "outOfBounds";
    Fixture f(nodes);
    const auto raw = f.input("raw"), data = f.invert("data", raw);
    const auto base = f.constant("base", "16'h1234", {2});
    const auto enable = f.constant("enable", disabled ? "1'b0" : "1'b1");
    const auto index = f.constant("index", disabled ? "2'b00" : "65'h10000000000000000");
    const auto zero = f.constant("zero", "2'b00");
    const std::array indices{index};
    const std::array groups{::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{enable, indices, data}};
    const auto updated = f.update("updated", base, groups);
    f.low("selected", f.select("element", updated, {zero}), 3);
    f.low("dataObserved", data, 1);
    const auto reference = f.reference();
    f.run();
    f.checkWidth(data, 1);
    f.checkLeaf(updated, 3, {2});
    compare(reference, f, {{{"raw", 0}}, {{"raw", 0xa5}}, {{"raw", 255}}});
}

void unknownAddressLeafGeometry(bool nodes, bool knownOutOfBounds)
{
    activeCase = knownOutOfBounds ? "unknownAddressKnownOutOfBounds" : "unknownAddressLeafGeometry";
    Fixture f(nodes);
    const auto raw = f.input("raw");
    const auto first = f.compute("first", ::wolvrix::lib::dialect::grh::op::assign, f.type(8), {raw});
    const auto second = f.invert("second", raw);
    const auto base = f.array("base", {first, second});
    const auto data = f.compute("data", ::wolvrix::lib::dialect::grh::op::assign, f.type(8),
        {f.constant("xzData", "8'b1z0xxz01")});
    const auto index = f.constant("index", knownOutOfBounds ? "3'b1z0" : "3'b0x1");
    const auto one = f.constant("one", "1'b1");
    const std::array indices{index};
    const std::array groups{::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{one, indices, data}};
    const auto updated = f.update("updated", base, groups);
    const auto zero = f.constant("zero", "1'b0");
    const auto element = f.select("element", updated, {one});
    f.low("selectedFirst", f.select("firstElement", updated, {zero}), 3);
    f.low("selectedSecond", element, 3);
    f.observeBits(element, 3);
    const auto reference = f.reference();
    f.run();
    f.checkLeaf(base, 3, {2});
    f.checkLeaf(updated, 3, {2});
    f.checkWidth(index, 3);
    compare(reference, f, {{{"raw", 0}}, {{"raw", 0x5a}}, {{"raw", 255}}});
}

void nestedOrderedLeafGeometry(bool nodes)
{
    activeCase = "nestedOrderedLeafGeometry";
    Fixture f(nodes);
    const auto raw = f.input("raw"), enable = f.input("enable", 1);
    const auto a = f.compute("a", ::wolvrix::lib::dialect::grh::op::assign, f.type(8), {raw});
    const auto b = f.invert("b", raw);
    const auto c = f.compute("c", ::wolvrix::lib::dialect::grh::op::assign, f.type(8),
        {f.constant("cBits", "8'h32")});
    const auto d = f.compute("d", ::wolvrix::lib::dialect::grh::op::assign, f.type(8),
        {f.constant("dBits", "8'h5d")});
    const auto firstRow = f.array("firstRow", {a, b});
    const auto secondRow = f.array("secondRow", {c, d});
    const auto base = f.array("base", {secondRow, firstRow});
    const auto whole = f.array("whole", {firstRow, secondRow});
    const auto suffix = f.array("suffix", {d, c});
    const auto last = f.compute("last", ::wolvrix::lib::dialect::grh::op::assign, f.type(8),
        {f.constant("lastBits", "8'hc7")});
    const auto one = f.constant("one", "1'b1"), zero = f.constant("zero", "1'b0");
    const std::array rowIndices{one};
    const std::array leafIndices{one, zero};
    const std::array groups{::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{one, {}, whole},
        ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{one, rowIndices, suffix}, ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{enable, leafIndices, last}};
    const auto updated = f.update("updated", base, groups);
    const auto row = f.select("selectedRow", updated, {one});
    f.low("result00", f.select("element00", updated, {zero, zero}), 3);
    f.low("result01", f.select("element01", updated, {zero, one}), 3);
    f.low("result10", f.select("element10", row, {zero}), 3);
    f.low("result11", f.select("element11", row, {one}), 3);
    const auto reference = f.reference();
    f.run();
    for (const auto value : {whole, updated}) f.checkLeaf(value, 3, {2, 2});
    for (const auto value : {firstRow, suffix, row}) f.checkLeaf(value, 3, {2});
    require(f.graph.opKind(f.graph.valueDef(updated)) == ::wolvrix::lib::dialect::grh::op::combArrayUpdate &&
            ::wolvrix::lib::core::readAttribute<std::vector<int64_t>>(f.graph, f.graph.valueDef(updated), "indexCounts").value() ==
                std::vector<int64_t>{0, 1, 2}, "UsedBits changed ordered whole/suffix/leaf update groups");
    compare(reference, f, {{{"raw", 0x12}, {"enable", 0}}, {{"raw", 0xa5}, {"enable", 1}},
                           {{"raw", 0xe7}, {"enable", 0}}, {{"raw", 0x34}, {"enable", 1}}});
}

void shapedAssignAndMux(bool nodes, bool unknownSelector)
{
    activeCase = unknownSelector ? "shapedAssignAndUnknownMux" : "shapedAssignAndMux";
    Fixture f(nodes);
    const auto raw = f.input("raw", 16);
    const auto packed = f.compute("packed", ::wolvrix::lib::dialect::grh::op::assign, f.type(16), {raw});
    const auto assigned = f.compute("assigned", ::wolvrix::lib::dialect::grh::op::assign, f.type(16, {2}), {packed});
    const auto alternative = f.constant("alternative", "16'b1010xz01000110z1", {2});
    const auto selector = unknownSelector ? f.constant("selector", "1'bx") : f.input("selector", 1);
    const auto selected = f.compute("selected", ::wolvrix::lib::dialect::grh::op::mux, f.type(16, {2}),
        {selector, assigned, alternative});
    const auto zero = f.constant("zero", "1'b0"), one = f.constant("one", "1'b1");
    const auto highElement = f.select("highElement", selected, {one});
    f.low("lowResult", f.select("lowElement", selected, {zero}), 3);
    f.low("highResult", highElement, 3);
    f.observeBits(highElement, 3);
    const auto reference = f.reference();
    f.run();
    for (const auto value : {assigned, selected, alternative}) f.checkLeaf(value, 3, {2});
    compare(reference, f, {{{"raw", 0x1234}, {"selector", 0}}, {{"raw", 0x1234}, {"selector", 1}},
                           {{"raw", 0xa9e6}, {"selector", 1}}, {{"raw", 0x07f8}, {"selector", 0}}});
}

void sharedWholeArrayConsumer(bool nodes)
{
    activeCase = "sharedWholeArrayConsumer";
    Fixture f(nodes);
    const auto raw = f.input("raw");
    const auto a = f.invert("a", raw);
    const auto b = f.compute("b", ::wolvrix::lib::dialect::grh::op::assign, f.type(8), {raw});
    const auto base = f.array("base", {a, b});
    const auto assigned = f.compute("assigned", ::wolvrix::lib::dialect::grh::op::assign, f.type(16, {2}), {base});
    const auto zero = f.constant("zero", "1'b0");
    f.low("selected", f.select("element", assigned, {zero}), 3);
    f.graph.bindOutputPort("whole", assigned);
    const auto reference = f.reference();
    f.run();
    f.checkLeaf(base, 8, {2});
    f.checkLeaf(assigned, 8, {2});
    f.checkWidth(a, 8);
    f.checkWidth(b, 8);
    compare(reference, f, {{{"raw", 0}}, {{"raw", 0x5a}}, {{"raw", 0xe7}}, {{"raw", 255}}});
}

void signedPackedArrayRepacking(bool nodes)
{
    activeCase = "signedPackedArrayRepacking";
    Fixture f(nodes);
    const auto raw = f.input("raw", 16);
    const auto packed = f.compute("packed", ::wolvrix::lib::dialect::grh::op::assign, f.type(16, {}, true), {raw});
    const auto assigned = f.compute("assigned", ::wolvrix::lib::dialect::grh::op::assign, f.type(16, {2}), {packed});
    const auto zero = f.constant("zero", "1'b0"), one = f.constant("one", "1'b1");
    f.low("lowResult", f.select("lowElement", assigned, {zero}), 3);
    f.low("highResult", f.select("highElement", assigned, {one}), 3);
    const auto reference = f.reference();
    f.run();
    f.checkLeaf(assigned, 3, {2});
    compare(reference, f, {{{"raw", 0}}, {{"raw", 0x100}}, {{"raw", 0x8000}},
                           {{"raw", 0x8707}}, {{"raw", 0xffff}}});
}

void signedExtensionArrayRepacking(bool nodes, char unknownSign = '\0', bool unknownSelector = false)
{
    activeCase = unknownSign == '\0' ? "signedExtensionArrayRepacking" :
        unknownSelector ? "signedExtensionUnknownMux" : "signedExtensionUnknownSign";
    Fixture f(nodes);
    const auto source = unknownSign == '\0' ? f.input("source", 10, true) :
        f.constant("source", std::string("10'sb") + unknownSign + "101001011");
    const auto sign = f.compute("sign", ::wolvrix::lib::dialect::grh::op::sliceStatic, f.type(1), {source});
    f.graph.setAttr(f.graph.valueDef(sign), "sliceStart", int64_t{9});
    f.graph.setAttr(f.graph.valueDef(sign), "sliceEnd", int64_t{9});
    const auto fill = f.compute("fill", ::wolvrix::lib::dialect::grh::op::replicate, f.type(6), {sign});
    f.graph.setAttr(f.graph.valueDef(fill), "rep", int64_t{6});
    // Extension is explicit in legal GRH: Assign only changes equal-width views.
    const auto extended = f.compute("extended", ::wolvrix::lib::dialect::grh::op::concat,
        f.type(16, {}, true), {fill, source});
    const auto alternative = f.constant("alternative", "16'sh5a56");
    const auto selector = unknownSign == '\0' ? f.input("selector", 1) :
        f.constant("selector", unknownSelector ? "1'bx" : "1'b1");
    const auto selected = f.compute("selected", ::wolvrix::lib::dialect::grh::op::mux,
        f.type(16, {}, true), {selector, extended, alternative});
    const auto view = f.compute("view", ::wolvrix::lib::dialect::grh::op::assign,
        f.type(16, {2}, true), {selected});
    const auto zero = f.constant("zero", "1'b0"), one = f.constant("one", "1'b1");
    const auto low = f.low("lowResult", f.select("lowElement", view, {zero}), 5);
    const auto high = f.low("highResult", f.select("highElement", view, {one}), 5);
    const auto retained = f.compute("retained", ::wolvrix::lib::dialect::grh::op::concat, f.type(10), {high, low});
    f.observeBits(retained, 10);
    const auto reference = f.reference();
    const auto operations = f.graph.operations().size();
    f.run();
    f.checkWidth(source, 10);
    f.checkWidth(extended, 13);
    f.checkWidth(selected, 13);
    f.checkLeaf(view, 5, {2});
    require(f.graph.valueSigned(source) && f.graph.valueSigned(extended) &&
            f.graph.valueSigned(selected) && f.graph.valueSigned(view),
            "signed extension/repacking lost its declared signedness");
    require(f.graph.operations().size() >= operations, "signed extension performed hidden DCE");
    if (nodes) {
        const auto bindings = f.graph.semanticBindingsForValue(extended);
        require(bindings.size() == 1 && bindings[0].sourceWidth == 16 &&
                bindings[0].sourceSigned && bindings[0].sourceBitOffset == 0 &&
                bindings[0].sourceBitWidth == 13,
                "signed extension lost its original width or retained source prefix");
    }
    const auto used = f.reference();
    std::vector<Design> snapshots;
    for (const auto* passName : {"split-nodes", "dead-code-elim"}) {
        std::string error;
        auto pass = transform::makePass(passName, {}, error);
        require(bool(pass), error);
        ::wolvrix::lib::core::PassManager manager;
        manager.options().keepDeclaredSymbols = false;
        manager.addPass(std::move(pass));
        manager.addPass(std::make_unique<transform::GrhVerifyPass>());
        ::wolvrix::lib::core::PassDiagnostics diagnostics;
        const auto result = manager.run(f.design, diagnostics);
        if (!result.success)
            for (const auto& message : diagnostics.messages()) std::cerr << message.message << '\n';
        require(result.success, std::string("signed extension failed at ") + passName);
        require(f.graph.validateSemanticTree().empty() && f.graph.validateSemanticBindings().empty() &&
                f.graph.validateUseLists().empty(), "signed extension left invalid graph state");
        snapshots.push_back(f.reference());
    }
    grhsim_test::Oracle before(*reference.findGraph("top"), {}, nullptr, true);
    grhsim_test::Oracle narrowed(*used.findGraph("top"), {}, nullptr, true);
    grhsim_test::Oracle projected(*snapshots.front().findGraph("top"), {}, nullptr, true);
    grhsim_test::Oracle after(f.graph, {}, nullptr, true);
    const auto check = [&](uint64_t raw, char control) {
        const std::map<std::string, uint64_t> inputs{{"source", raw}, {"selector", control == '1'}};
        const auto expected = before.eval(inputs), middle = narrowed.eval(inputs), actual = after.eval(inputs);
        const auto split = projected.eval(inputs);
        require(expected.outputs == middle.outputs && expected.effects == middle.effects &&
                expected.outputs == split.outputs && expected.effects == split.effects &&
                expected.outputs == actual.outputs && expected.effects == actual.effects,
                "UsedBits/SplitNodes/DCE changed signed extension/repacking behavior");
        // Independent bit model: extend bit 9 through bit 15, select a branch,
        // then retain [4:0] and [12:8]. Unknown control merges each bit exactly.
        for (uint32_t bit = 0; bit < 10; ++bit) {
            const auto original = bit < 5 ? bit : bit - 5 + 8;
            char left = original >= 9 && unknownSign != '\0' ? unknownSign :
                ((raw >> std::min(original, 9u)) & 1) ? '1' : '0';
            const char right = (0x5a56u >> original) & 1 ? '1' : '0';
            const char result = control == '1' ? left : control == '0' ? right :
                left == right ? left : 'x';
            const auto wanted = slang::SVInt::fromString(std::string("1'b") + result);
            const auto name = "bit" + std::to_string(bit);
            const bool correct = exactlyEqual(slang::SVInt::fromString(expected.outputs.at(name)), wanted) &&
                exactlyEqual(slang::SVInt::fromString(middle.outputs.at(name)), wanted) &&
                exactlyEqual(slang::SVInt::fromString(split.outputs.at(name)), wanted) &&
                exactlyEqual(slang::SVInt::fromString(actual.outputs.at(name)), wanted);
            if (!correct) std::cerr << name << " sign=" << (unknownSign ? unknownSign : '-') << " control=" << control <<
                " expected=" << result << " P0=" << expected.outputs.at(name) <<
                " P2=" << middle.outputs.at(name) << " P3=" << split.outputs.at(name) <<
                " P4=" << actual.outputs.at(name) << '\n';
            require(correct, "signed extension disagrees with independent retained-bit model at " + name);
        }
    };
    if (unknownSign != '\0') check(0x14b, unknownSelector ? 'x' : '1');
    else for (uint64_t raw = 0; raw < 1024; ++raw)
        for (const char control : {'0', '1'}) check(raw, control);
}

void reshapedArrayLeafGeometry(bool nodes, bool reverse)
{
    activeCase = reverse ? "arrayViewFourToTwoCells" : "arrayViewTwoToFourCells";
    Fixture f(nodes);
    const auto raw = f.input("raw", 16);
    const auto packed = f.compute("packed", ::wolvrix::lib::dialect::grh::op::assign, f.type(16), {raw});
    const auto source = f.compute("source", ::wolvrix::lib::dialect::grh::op::assign,
                                  f.type(16, {reverse ? 4 : 2}), {packed});
    const auto view = f.compute("view", ::wolvrix::lib::dialect::grh::op::assign,
                                f.type(16, {reverse ? 2 : 4}), {source});
    const auto index = f.constant("index", reverse ? "2'd1" : "2'd2");
    f.low("result", f.select("element", view, {index}), reverse ? 3 : 1);
    const auto reference = f.reference();
    f.run();
    f.checkLeaf(view, reverse ? 3 : 1, {reverse ? 2 : 4}, reverse ? 8 : 4);
    grhsim_test::Oracle before(*reference.findGraph("top"), {}, nullptr, true);
    grhsim_test::Oracle after(f.graph, {}, nullptr, true);
    const int32_t width = reverse ? 3 : 1;
    for (uint64_t raw = 0; raw < 65536; ++raw) {
        const auto expected = before.eval({{"raw", raw}}), actual = after.eval({{"raw", raw}});
        const auto bits = slang::SVInt(width, (raw >> 8) & ((uint64_t{1} << width) - 1), false);
        require(expected.outputs == actual.outputs && expected.effects == actual.effects &&
                exactlyEqual(slang::SVInt::fromString(expected.outputs.at("result")), bits) &&
                exactlyEqual(slang::SVInt::fromString(actual.outputs.at("result")), bits),
                "array shape view changed its original packed bit positions");
    }
}

void largeArrayTypeView(bool nodes)
{
    activeCase = "largeArrayTypeView";
    Fixture f(nodes);
    constexpr int32_t cells = 65536;
    const auto raw = f.input("rawArray", cells * 8);
    const auto packed = f.compute("packed", ::wolvrix::lib::dialect::grh::op::assign,
                                  f.type(cells * 8, {}, true), {raw});
    const auto assigned = f.compute("assigned", ::wolvrix::lib::dialect::grh::op::assign,
                                    f.type(cells * 8, {cells}), {packed});
    f.graph.bindOutputPort("whole", assigned);
    // Exercise operand reconstruction even though the array itself retains
    // its full width: this independent scalar has a real narrowing change.
    const auto scalar = f.input("scalar");
    f.low("low", f.invert("inverted", scalar), 3);
    const auto before = f.graph.operations().size();
    f.run();
    require(f.graph.operations().size() <= before + 8,
            "type-only large array view generated per-cell helper operations");
    f.checkLeaf(assigned, 8, {cells});
}

void signedFourStateArithmetic(bool nodes)
{
    activeCase = "signedFourStateArithmetic";
    Fixture f(nodes);
    const auto left = f.constant("left", "8'sbx0000011");
    const auto right = f.constant("right", "8'sb00000001");
    const auto value = f.compute("sum", ::wolvrix::lib::dialect::grh::op::add, f.type(8, {}, true), {left, right});
    f.low("result", value, 3);
    const auto reference = f.reference();
    f.run();
    f.checkWidth(value, 8);
    compare(reference, f, {{}});
}

void explicitTwoStateArithmetic(bool nodes)
{
    activeCase = "explicitTwoStateArithmetic";
    for (const auto kind : {::wolvrix::lib::dialect::grh::op::add, ::wolvrix::lib::dialect::grh::op::sub, ::wolvrix::lib::dialect::grh::op::mul}) {
        Fixture f(nodes);
        const auto left = f.input("left"), right = f.input("right");
        const auto value = f.compute("arithmetic", kind, f.type(8), {left, right});
        f.low("result", value, 3);
        const auto reference = f.reference();
        f.run(true);
        f.checkWidth(value, 3);
        grhsim_test::Oracle before(*reference.findGraph("top")), after(f.graph);
        for (uint64_t a = 0; a < 256; ++a) for (uint64_t b = 0; b < 256; ++b) {
            const std::map<std::string, uint64_t> sample{{"left", a}, {"right", b}};
            const auto expected = kind == ::wolvrix::lib::dialect::grh::op::add ? a + b :
                kind == ::wolvrix::lib::dialect::grh::op::sub ? a - b : a * b;
            const auto original = before.eval(sample), narrowed = after.eval(sample);
            require(original.outputs == narrowed.outputs, "two-state arithmetic changed its output");
            require(slang::SVInt::fromString(narrowed.outputs.at("result")).as<uint64_t>().value() == (expected & 7),
                    "two-state arithmetic disagrees with independent modular oracle");
        }
    }
}

void explicitTwoStateArrayControls(bool nodes)
{
    activeCase = "explicitTwoStateArrayControls";
    Fixture f(nodes);
    const auto input = f.input("input");
    const auto base = f.array("base", {input, input});
    const auto disabled = f.constant("disabled", "1'bx");
    const auto enabled = f.constant("enabled", "1'b1");
    const auto zero = f.constant("zero", "2'b00");
    const auto one = f.constant("one", "2'b01");
    const auto mixedIndex = f.constant("mixedIndex", "2'bx1");
    const auto payload = f.constant("payload", "8'bxz10z101");
    const std::array firstIndex{zero}, secondIndex{mixedIndex};
    const std::array groups{::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{disabled, firstIndex, payload},
                            ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{enabled, secondIndex, payload}};
    const auto updated = f.update("updated", base, groups);
    f.low("low0", f.select("cell0", updated, {zero}), 3);
    f.low("low1", f.select("cell1", updated, {one}), 3);
    const auto reference = f.reference();
    f.run(true);
    const auto check = [&] {
        grhsim_test::Oracle before(*reference.findGraph("top")), after(f.graph);
        for (uint64_t inputBits = 0; inputBits < 256; ++inputBits) {
            const std::map<std::string, uint64_t> sample{{"input", inputBits}};
            const auto original = before.eval(sample), transformed = after.eval(sample);
            require(original.outputs == transformed.outputs, "two-state array control changed outputs");
            require(slang::SVInt::fromString(transformed.outputs.at("low0")).as<uint64_t>().value() == (inputBits & 7) &&
                    slang::SVInt::fromString(transformed.outputs.at("low1")).as<uint64_t>().value() == 5,
                    "X/Z controls or payload did not use per-bit binary projection");
        }
    };
    check();
    ::wolvrix::lib::core::PassManager manager;
    manager.options().keepDeclaredSymbols = false;
    std::string error;
    const std::array<std::string_view, 1> arguments{"-semantics=2state"};
    manager.addPass(transform::makePass("split-nodes", arguments, error));
    manager.addPass(transform::makePass("dead-code-elim", {}, error));
    ::wolvrix::lib::core::PassDiagnostics diagnostics;
    require(manager.run(f.design, diagnostics).success, "two-state array integration failed");
    require(f.graph.validateSemanticTree().empty() && f.graph.validateUseLists().empty(),
            "two-state array integration broke semantic/use links");
    check();
}

void stateEndpoints(bool nodes)
{
    activeCase = "stateEndpoints";
    Fixture f(nodes);
    const auto clock = f.input("clock", 1), enable = f.input("enable", 1), data = f.input("data");
    const auto state = f.graph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl, f.graph.internSymbol("state"));
    ::wolvrix::lib::dialect::grh::setStateLogicalType(f.graph, state, f.type(8));
    ::wolvrix::lib::dialect::grh::setStateInitSpec(f.graph, state, {{::wolvrix::lib::dialect::grh::InitKind::Constant, "8'h00"}});
    const auto current = f.compute("current", ::wolvrix::lib::dialect::grh::op::registerReadPort, f.type(8), {});
    f.graph.setAttr(f.graph.valueDef(current), "regSymbol", std::string("state"));
    const auto writer = f.graph.createOperation(::wolvrix::lib::dialect::grh::op::registerWritePort);
    for (const auto input : {enable, data, clock}) f.graph.addOperand(writer, input);
    f.graph.setAttr(writer, "regSymbol", std::string("state"));
    f.graph.setAttr(writer, "eventEdge", std::vector<std::string>{"posedge"});
    f.writerOrder.assign(f.graph, writer, "state");
    SemanticId next = 0;
    if (nodes) {
        next = f.graph.addSemanticNode({0, f.graph.semanticTree()->root(), "next", {writer}, {}});
        SemanticBinding binding;
        binding.semantic = next;
        binding.role = SemanticBindingRole::RegisterNext;
        binding.value = data;
        binding.operation = writer;
        binding.sourceWidth = 8;
        f.graph.addSemanticBinding(binding);
        f.graph.addSemanticBoundaryUse({f.identities.at("enable"), next, enable, writer, 0, "dependency"});
        f.graph.addSemanticBoundaryUse({f.identities.at("data"), next, data, writer, 1, "dependency"});
        f.graph.addSemanticBoundaryUse({f.identities.at("clock"), next, clock, writer, 2, "clock"});
    }
    f.low("result", current, 3);
    const auto reference = f.reference();
    f.run();
    require(::wolvrix::lib::dialect::grh::stateLogicalType(f.graph, state).width == 3, "scalar state did not narrow");
    f.checkWidth(current, 3);
    if (nodes) {
        bool found = false;
        for (const auto& binding : f.graph.semanticBindings())
            if (binding.role == SemanticBindingRole::RegisterNext && binding.operation == writer) {
                found = true;
                require(binding.value == f.graph.opOperands(writer)[1] && binding.sourceWidth == 8 &&
                        binding.sourceBitWidth == 3 && f.graph.valueWidth(binding.value) == 3,
                        "writer source endpoint was not rebound to its narrowed sampled RHS");
            }
        require(found, "writer endpoint disappeared");
        const auto uses = f.graph.semanticBoundaryUsesForNode(next);
        require(uses.size() == 3, "writer endpoint replacement erased semantic operand boundaries");
        for (const auto& use : uses) {
            require(use.user == writer && use.operandIndex < 3 &&
                    use.value == f.graph.opOperands(writer)[use.operandIndex],
                    "writer boundary no longer refers to its rewritten operand");
            const auto name = use.operandIndex == 0 ? "enable" : use.operandIndex == 1 ? "data" : "clock";
            require(use.source == f.identities.at(name), "writer operand source identity changed");
        }
    }
    compare(reference, f, {{{"clock", 0}, {"enable", 1}, {"data", 0xa5}},
                           {{"clock", 1}, {"enable", 1}, {"data", 0xa5}},
                           {{"clock", 0}, {"enable", 0}, {"data", 0x5a}},
                           {{"clock", 1}, {"enable", 0}, {"data", 0x5a}}});
}

void stateReferenceDiagnostics(bool nodes)
{
    const auto check = [&](const char* name, std::optional<AttributeValue> reg,
                           std::optional<AttributeValue> latch, const char* expected) {
        activeCase = name;
        Fixture f(nodes);
        const auto source = f.input("source");
        const auto state = f.graph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl, f.graph.internSymbol("state"));
        ::wolvrix::lib::dialect::grh::setStateLogicalType(f.graph, state, f.type(8));
        ::wolvrix::lib::dialect::grh::setStateInitSpec(f.graph, state, {{::wolvrix::lib::dialect::grh::InitKind::Constant, "8'h00"}});
        const auto carrier = f.invert("carrier", source);
        const auto operation = f.graph.valueDef(carrier);
        if (reg) f.graph.setAttr(operation, "regSymbol", *reg);
        if (latch) f.graph.setAttr(operation, "latchSymbol", *latch);
        const auto stamp = ::wolvrix::lib::core::DesignStamp::capture(f.graph);
        ::wolvrix::lib::core::PassManager manager;
        manager.options().keepDeclaredSymbols = false;
        manager.addPass(std::make_unique<sim::UsedBitsPass>());
        ::wolvrix::lib::core::PassDiagnostics diagnostics;
        const auto result = manager.run(f.design, diagnostics);
        require(!result.success && !result.changed && diagnostics.hasError() && stamp.matches(f.graph),
                "invalid state reference was accepted or changed the graph");
        require(std::any_of(diagnostics.messages().begin(), diagnostics.messages().end(), [&](const auto& message) {
                    return message.message.find(expected) != std::string::npos;
                }), "invalid state reference lost its lookup diagnostic");
    };
    check("wrongRegReference", AttributeValue{int64_t{7}}, AttributeValue{std::string("state")},
          "Wrong attribute type: regSymbol");
    check("wrongLatchReference", std::nullopt, AttributeValue{int64_t{7}},
          "Wrong attribute type: latchSymbol");
    check("emptyRegReference", AttributeValue{std::string{}}, AttributeValue{std::string("state")},
          "State port target does not resolve");
    check("emptyLatchReference", std::nullopt, AttributeValue{std::string{}},
          "State port target does not resolve");
    check("unknownRegReference", AttributeValue{std::string("missing")}, AttributeValue{std::string("state")},
          "State port target does not resolve");
    check("unknownLatchReference", std::nullopt, AttributeValue{std::string("missing")},
          "State port target does not resolve");
    check("nonStateReference", AttributeValue{std::string("carrier_op")}, std::nullopt,
          "State port target does not resolve");
}

void stateReferenceEligibility(bool nodes)
{
    for (unsigned variant = 0; variant != 5; ++variant) {
        activeCase = "stateReferenceEligibility";
        Fixture f(nodes);
        const auto source = f.input("source");
        const auto makeState = [&](const std::string& name) {
            const auto state = f.graph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl, f.graph.internSymbol(name));
            ::wolvrix::lib::dialect::grh::setStateLogicalType(f.graph, state, f.type(8));
            ::wolvrix::lib::dialect::grh::setStateInitSpec(f.graph, state, {{::wolvrix::lib::dialect::grh::InitKind::Constant, "8'had"}});
            const auto current = f.compute(name + "Current", ::wolvrix::lib::dialect::grh::op::registerReadPort, f.type(8), {});
            f.graph.setAttr(f.graph.valueDef(current), "regSymbol", name);
            f.low(name + "Result", current, 3);
            return std::pair{state, current};
        };
        const auto [state, current] = makeState("state");
        const auto [otherState, otherCurrent] = makeState("otherState");
        const auto carrier = f.invert("carrier", source);
        f.low("carrierResult", carrier, 3);
        const auto operation = f.graph.valueDef(carrier);
        if (variant == 2) f.graph.setAttr(operation, "latchSymbol", std::string("state"));
        else if (variant) f.graph.setAttr(operation, "regSymbol", std::string("state"));
        if (variant == 3) f.graph.setAttr(operation, "latchSymbol", int64_t{7});
        if (variant == 4) f.graph.setAttr(operation, "latchSymbol", std::string("otherState"));
        const auto reference = f.reference();
        f.run();
        const auto expected = variant ? 8 : 3;
        require(::wolvrix::lib::dialect::grh::stateLogicalType(f.graph, state).width == expected,
                "unexpected state reference changed eligibility for variant " + std::to_string(variant));
        f.checkWidth(current, expected);
        require(::wolvrix::lib::dialect::grh::stateLogicalType(f.graph, otherState).width == 3,
                "secondary reference overrode regSymbol precedence");
        f.checkWidth(otherCurrent, 3);
        f.checkWidth(carrier, 3);
        compare(reference, f, {{{"source", 0}}, {{"source", 0xa5}}, {{"source", 0xff}}});
    }
}

void latchReferenceResolution(bool nodes)
{
    activeCase = "latchReferenceResolution";
    Fixture f(nodes);
    const auto state = f.graph.createOperation(::wolvrix::lib::dialect::grh::op::latch, f.graph.internSymbol("state"));
    ::wolvrix::lib::dialect::grh::setStateLogicalType(f.graph, state, f.type(8));
    ::wolvrix::lib::dialect::grh::setStateInitSpec(f.graph, state, {{::wolvrix::lib::dialect::grh::InitKind::Constant, "8'had"}});
    const auto current = f.compute("current", ::wolvrix::lib::dialect::grh::op::latchReadPort, f.type(8), {});
    f.graph.setAttr(f.graph.valueDef(current), "latchSymbol", std::string("state"));
    f.low("result", current, 3);
    const auto reference = f.reference();
    f.run();
    require(::wolvrix::lib::dialect::grh::stateLogicalType(f.graph, state).width == 3, "latch reference did not resolve for narrowing");
    f.checkWidth(current, 3);
    compare(reference, f, {std::map<std::string, uint64_t>{}});
}

void selectedLeafBindingValidation()
{
    activeCase = "selectedLeafBindingValidation";
    Fixture f(true);
    const auto value = f.input("selected", 3);
    auto bindings = f.graph.semanticBindingsForValue(value);
    bindings.front().sourceWidth = 8;
    bindings.front().shape = {2, 3};
    bindings.front().projection = {1, 2};
    bindings.front().sourceBitOffset = 2;
    bindings.front().sourceBitWidth = 3;
    f.graph.replaceSemanticBindingsForValue(value, bindings);
    require(f.graph.semanticBindingsForValue(value) == bindings,
            "fully-selected source leaf rejected its exact physical interval");
    auto invalid = bindings;
    invalid.front().sourceBitWidth = 2;
    bool rejected = false;
    try { f.graph.replaceSemanticBindingsForValue(value, invalid); }
    catch (const std::invalid_argument&) { rejected = true; }
    require(rejected && f.graph.semanticBindingsForValue(value) == bindings,
            "fully-selected source leaf accepted mismatched physical width or lost prior rows");
    auto unresolved = bindings;
    unresolved.front().projection.front() = -1;
    unresolved.front().sourceBitWidth = 2;
    f.graph.replaceSemanticBindingsForValue(value, unresolved);
    require(f.graph.semanticBindingsForValue(value) == unresolved,
            "single-leaf validation incorrectly constrained unresolved packed source geometry");
}
} // namespace

int main()
{
    try {
        for (const bool nodes : {false, true}) {
            activeNodes = nodes;
            scalarGeometry(nodes);
            droppedCarry(nodes);
            narrowedConcat(nodes);
            unusedConsumersAfterNarrowing(nodes);
            narrowedLeftShift(nodes);
            constantLeftShiftDemand(nodes);
            narrowedSignedTail(nodes);
            overwrittenGroups(nodes);
            conditionalAndUnknown(nodes, false);
            conditionalAndUnknown(nodes, true);
            dynamicAddress(nodes);
            dynamicRead(nodes);
            partialAndWholeWrites(nodes);
            disabledOrOutOfBounds(nodes, false);
            disabledOrOutOfBounds(nodes, true);
            unknownAddressLeafGeometry(nodes, false);
            unknownAddressLeafGeometry(nodes, true);
            nestedOrderedLeafGeometry(nodes);
            shapedAssignAndMux(nodes, false);
            shapedAssignAndMux(nodes, true);
            sharedWholeArrayConsumer(nodes);
            signedPackedArrayRepacking(nodes);
            signedExtensionArrayRepacking(nodes);
            for (const char sign : {'x', 'z'}) {
                signedExtensionArrayRepacking(nodes, sign);
                signedExtensionArrayRepacking(nodes, sign, true);
            }
            reshapedArrayLeafGeometry(nodes, false);
            reshapedArrayLeafGeometry(nodes, true);
            largeArrayTypeView(nodes);
            signedFourStateArithmetic(nodes);
            explicitTwoStateArithmetic(nodes);
            explicitTwoStateArrayControls(nodes);
            stateEndpoints(nodes);
            stateReferenceDiagnostics(nodes);
            stateReferenceEligibility(nodes);
            latchReferenceResolution(nodes);
        }
        selectedLeafBindingValidation();
        std::cout << "F32 UsedBits cases passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "F32 UsedBits " << activeCase << " nodes=" << activeNodes << ": " << error.what() << '\n';
        return 1;
    }
}
