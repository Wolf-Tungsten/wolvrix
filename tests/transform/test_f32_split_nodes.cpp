#include "dialect/grh/comb_array_update.hpp"
#include "dialect/grh/ops.hpp"
#include "core/op_definition.hpp"
#include "transform/pass_factory.hpp"
#include "transform/semantic_exchange.hpp"
#include "dialect/grh/builders.hpp"
#include "core/transform.hpp"
#include "ingest/firrtl.hpp"
#include "transform/alias_analysis.hpp"
#include "transform/dead_code_elim.hpp"
#include "transform/grhsim/used-bits.hpp"
#include "transform/split_nodes.hpp"
#include "transform/verify.hpp"
#include "grhsim_oracle.hpp"

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

namespace {
using namespace wolvrix::lib::core;
using namespace wolvrix::lib::transform;
std::string activeCase;

void require(bool condition, const std::string& message)
{
    if (!condition) throw std::runtime_error(message);
}

struct Fixture {
    Design design;
    Graph& graph = design.createGraph("top");
    bool nodes;
    LogicDomain domain;
    std::size_t staticReaders = 18;
    std::size_t probeIndex = 0;
    explicit Fixture(bool annotated, LogicDomain logicDomain = LogicDomain::FourState)
        : nodes(annotated), domain(logicDomain) { design.markAsTop("top"); }
    LogicalType type(int32_t width, std::vector<int64_t> shape = {}) const
    {
        return {ValueType::Logic, width, false, domain, std::move(shape)};
    }
    SemanticId own(std::string name, ValueId value, std::vector<OperationId> operations = {})
    {
        if (!nodes) return 0;
        auto& tree = graph.getOrCreateSemanticTree("test", "test", "top");
        if (operations.empty()) if (const auto definition = graph.valueDef(value)) operations.push_back(definition);
        return graph.addSemanticNode({0, tree.root(), std::move(name), std::move(operations), {value}});
    }
    ValueId input(const std::string& name, int32_t width, std::vector<int64_t> shape = {})
    {
        const auto value = graph.createValue(graph.internSymbol(name), type(width, std::move(shape)));
        graph.bindInputPort(name, value);
        own(name, value);
        return value;
    }
    ValueId compute(OperationKind kind, LogicalType resultType, std::span<const ValueId> arguments)
    {
        const auto operation = graph.createOperation(kind);
        const auto value = graph.createValue(resultType);
        for (const auto argument : arguments) graph.addOperand(operation, argument);
        graph.addResult(operation, value);
        return value;
    }
    ValueId constant(const char* literal, std::vector<int64_t> shape = {})
    {
        const auto bits = slang::SVInt::fromString(literal);
        const auto value = compute(::wolvrix::lib::dialect::grh::op::constant, type(bits.getBitWidth(), std::move(shape)), {});
        graph.setAttr(graph.valueDef(value), "constValue", std::string(literal));
        return value;
    }
    ValueId slice(const char* name, ValueId source, int32_t low, int32_t width, SemanticId selectedOwner = 0)
    {
        const std::array arguments{source};
        const auto value = compute(::wolvrix::lib::dialect::grh::op::sliceStatic, type(width), arguments);
        graph.setAttr(graph.valueDef(value), "sliceStart", int64_t(low));
        graph.setAttr(graph.valueDef(value), "sliceEnd", int64_t(low + width - 1));
        const auto owner = own(name, value);
        if (nodes) for (const auto parent : graph.valueSemanticIds(source))
            if (!selectedOwner || parent == selectedOwner)
                graph.addSemanticBoundaryUse({parent, owner, source, graph.valueDef(value), 0, "data"});
        // These semantic/behavior fixtures need profitable small-width cuts.
        // Independent readers of each requested range and its complements
        // supply actual static references; the cost-policy fixture uses one.
        for (std::size_t copy = 1; copy < staticReaders; ++copy) {
            const std::array ranges{std::pair{int32_t(0), low}, std::pair{low, low + width},
                std::pair{low + width, graph.valueWidth(source)}};
            for (const auto [begin, end] : ranges) if (begin < end) {
                const auto probe = compute(::wolvrix::lib::dialect::grh::op::sliceStatic, type(end - begin), arguments);
                const auto operation = graph.valueDef(probe);
                graph.setAttr(operation, "sliceStart", int64_t(begin));
                graph.setAttr(operation, "sliceEnd", int64_t(end - 1));
                const auto reader = own("costReader" + std::to_string(probeIndex++), probe);
                if (nodes) for (const auto parent : graph.valueSemanticIds(source))
                    if (!selectedOwner || parent == selectedOwner)
                        graph.addSemanticBoundaryUse({parent, reader, source, operation, 0, "data"});
            }
        }
        graph.bindOutputPort(name, value);
        return value;
    }
    void bind(ValueId value)
    {
        if (!nodes) return;
        const auto type = graph.valueLogicalType(value);
        for (const auto owner : graph.valueSemanticIds(value)) {
            SemanticBinding binding;
            binding.semantic = owner;
            binding.value = value;
            binding.operation = graph.valueDef(value);
            binding.shape = type.shape;
            binding.sourceWidth = type.leafWidth();
            binding.sourceSigned = type.isSigned;
            graph.addSemanticBinding(std::move(binding));
        }
    }
};

void run(Fixture& fixture, bool dce = false, std::string* summary = nullptr, bool twoState = false)
{
    PassManager manager;
    manager.options().keepDeclaredSymbols = false;
    if (dce) manager.addPass(std::make_unique<DeadCodeElimPass>());
    else manager.addPass(std::make_unique<SplitNodesPass>(SplitNodesOptions{"", twoState}));
    manager.addPass(std::make_unique<GrhVerifyPass>());
    PassDiagnostics diagnostics;
    const auto result = manager.run(fixture.design, diagnostics);
    if (!result.success) for (const auto& message : diagnostics.messages()) std::cerr << message.message << '\n';
    require(result.success, "split-nodes/verify failed");
    if (summary) for (const auto& message : diagnostics.messages())
        if (message.message.starts_with("split-slices=")) *summary = message.message;
    require(fixture.graph.validateSemanticTree().empty(), "invalid SemanticTree");
    require(fixture.graph.validateUseLists().empty(), "invalid use lists");
}

void compare(const Graph& original, const Graph& candidate,
             const std::vector<std::map<std::string, uint64_t>>& samples)
{
    grhsim_test::Oracle before(original, {}, nullptr, true), after(candidate, {}, nullptr, true);
    before.init(); after.init();
    for (const auto& sample : samples) {
        const auto expected = before.eval(sample), actual = after.eval(sample);
        if (expected.outputs != actual.outputs || expected.effects != actual.effects) {
            std::cerr << activeCase << '\n';
            for (const auto& [name, value] : sample) std::cerr << "input " << name << '=' << value << '\n';
            for (const auto& [name, value] : expected.outputs) std::cerr << "expected " << name << '=' << value << '\n';
            for (const auto& [name, value] : actual.outputs) std::cerr << "actual " << name << '=' << value << '\n';
        }
        require(expected.outputs == actual.outputs && expected.effects == actual.effects,
            "SplitNodes changed observable four-state behavior");
    }
}

void largeArrayLeafStride(bool nodes, int32_t cells, bool behavior)
{
    Fixture f(nodes);
    const bool materialized = cells <= 65536;
    const auto raw = f.input("raw", 8);
    const auto packed = f.compute(::wolvrix::lib::dialect::grh::op::replicate, f.type(cells * 8), std::array{raw});
    f.graph.setAttr(f.graph.valueDef(packed), "rep", int64_t(cells));
    f.own("packed", packed);
    const auto array = f.compute(::wolvrix::lib::dialect::grh::op::assign, f.type(cells * 8, {cells}), std::array{packed});
    const auto parent = f.own("array", array);
    f.bind(array);
    std::vector<std::pair<ValueId, ValueId>> readers;
    f.staticReaders = 1;
    for (const auto cell : {0, cells / 2, cells - 1}) {
        const auto literal = "64'd" + std::to_string(cell);
        const auto index = f.constant(literal.c_str());
        const auto selected = f.compute(::wolvrix::lib::dialect::grh::op::sliceArray, f.type(8), std::array{array, index});
        f.own("selected" + std::to_string(cell), selected);
        f.bind(selected);
        f.slice(("out" + std::to_string(cell)).c_str(), selected, 0, 3);
        readers.emplace_back(index, selected);
    }
    auto original = behavior ? std::make_unique<Design>(f.design.clone()) : nullptr;
    const auto before = f.graph.operations().size();
    std::cout << "F32 array cells=" << cells << " nodes=" << nodes << " pass=used-bits start" << std::endl;
    PassManager manager;
    manager.options().keepDeclaredSymbols = false;
    manager.addPass(std::make_unique<grhsim::UsedBitsPass>());
    manager.addPass(std::make_unique<GrhVerifyPass>());
    PassDiagnostics diagnostics;
    const auto result = manager.run(f.design, diagnostics);
    if (!result.success) for (const auto& message : diagnostics.messages()) std::cerr << message.message << '\n';
    require(result.success, "large-array UsedBits/verify failed");
    require(f.graph.validateSemanticTree().empty() && f.graph.validateUseLists().empty(),
        "large-array materialization left invalid semantic references");
    const auto type = f.graph.valueLogicalType(array);
    const int32_t leaf = materialized ? 3 : 8;
    require(type.shape == std::vector<int64_t>{cells} && type.leafWidth() == leaf,
        "large-array materialization budget did not preserve the expected leaf geometry");
    for (const auto [index, selected] : readers)
        require(f.graph.valueWidth(index) == 64 && f.graph.opOperands(f.graph.valueDef(selected))[1] == index,
            "large-array narrowing discarded high index bits");
    const auto growth = f.graph.operations().size() - before;
    require(growth <= (materialized ? static_cast<std::size_t>(cells) + 8 : 8),
        "large-array helper growth exceeded the materialization budget");
    if (nodes) {
        require(f.graph.semanticTree()->contains(parent), "UsedBits retired the large-array identity");
        const auto bindings = f.graph.semanticBindingsForValue(array);
        require(bindings.size() == 1 && bindings[0].sourceWidth == 8 &&
            bindings[0].shape == std::vector<int64_t>{cells} &&
            bindings[0].sourceBitWidth == (materialized ? 3 : -1),
            "large-array binding lost its source/retained leaf widths");
    }
    if (materialized) {
        auto view = f.graph.opOperands(f.graph.valueDef(array))[0];
        const auto viewOp = f.graph.valueDef(view);
        if (f.graph.opKind(viewOp) == ::wolvrix::lib::dialect::grh::op::assign) view = f.graph.opOperands(viewOp)[0];
        const auto concat = f.graph.valueDef(view);
        require(f.graph.opKind(concat) == ::wolvrix::lib::dialect::grh::op::concat && f.graph.opOperands(concat).size() ==
            static_cast<std::size_t>(cells), "large-array packing omitted a coordinate");
        const auto parts = f.graph.opOperands(concat);
        // Every coordinate, including the final one, must map old cell*8
        // to new cell*3. Checking only a packed low prefix misses this bug.
        for (int32_t cell = 0; cell < cells; ++cell) {
            const auto slice = f.graph.valueDef(parts[cells - cell - 1]);
            require(f.graph.opKind(slice) == ::wolvrix::lib::dialect::grh::op::sliceStatic &&
                *::wolvrix::lib::core::readAttribute<int64_t>(f.graph, slice, "sliceStart") == int64_t(cell) * 8 &&
                *::wolvrix::lib::core::readAttribute<int64_t>(f.graph, slice, "sliceEnd") == int64_t(cell) * 8 + 2,
                "large-array packing changed a coordinate's original bit range");
        }
    }
    std::cout << "F32 array cells=" << cells << " nodes=" << nodes << " leaf=8->" << leaf
        << " added-ops=" << growth << " pass=used-bits finished" << std::endl;
    if (!behavior) return;
    const std::vector<std::map<std::string, uint64_t>> samples{
        {{"raw", 0xe5}}, {{"raw", 0x93}}, {{"raw", 0xfe}}, {{"raw", 0}}, {{"raw", 0xff}}};
    compare(*original->findGraph("top"), f.graph, samples);
    const auto checkIndependentOutputs = [&]() {
        grhsim_test::Oracle actual(f.graph, {}, nullptr, true);
        for (const auto& sample : samples) {
            const auto expected = slang::SVInt(3, sample.at("raw") & 7, false);
            const auto outputs = actual.eval(sample).outputs;
            require(outputs.size() == 3, "large-array formal output inventory changed");
            for (const auto& [name, output] : outputs)
                require(output == expected.toString(slang::LiteralBase::Hex, true, 3),
                    "large-array output differs from the independent coordinate model");
        }
    };
    checkIndependentOutputs();
    // Keep over-budget negative cases focused on UsedBits. Materialized
    // arrays must also close references and preserve outputs through P4.
    if (!materialized) return;
    for (const bool dce : {false, true}) {
        const auto stage = dce ? "dead-code-elim" : "split-nodes";
        std::cout << "F32 array cells=" << cells << " nodes=" << nodes << " pass=" << stage << " start" << std::endl;
        run(f, dce);
        require(f.graph.validateSemanticBindings().empty(), "large-array pass left invalid legacy bindings");
        checkIndependentOutputs();
        std::cout << "F32 array cells=" << cells << " nodes=" << nodes << " pass=" << stage
            << " finished ops=" << f.graph.operations().size() << std::endl;
    }
}

void anonymousConcatOccurrenceCosts(int32_t copies, int32_t consumers)
{
    Fixture f(false);
    f.staticReaders = 1;
    const auto raw = f.input("raw", 128);
    const auto source = f.compute(::wolvrix::lib::dialect::grh::op::bitNot, f.type(128), std::array{raw});
    std::vector<ValueId> projections;
    for (int32_t copy = 0; copy < 2; ++copy) {
        projections.push_back(f.slice(("low" + std::to_string(copy)).c_str(), source, 0, 64));
        projections.push_back(f.slice(("high" + std::to_string(copy)).c_str(), source, 64, 64));
    }
    const auto zero = f.constant("128'h0");
    std::vector<ValueId> whole;
    for (int32_t consumer = 0; consumer < consumers; ++consumer) {
        std::vector<ValueId> operands(copies, source);
        operands.push_back(zero);
        const auto concat = f.compute(::wolvrix::lib::dialect::grh::op::concat, f.type(128 * (copies + 1)), operands);
        f.graph.bindOutputPort("whole" + std::to_string(consumer), concat);
        whole.push_back(concat);
    }
    auto reference = f.design.clone();
    // At bit64, four projection boundaries compete with one crossing per
    // actual whole-source slot and the 64-bit delta2. One slot permits the
    // cut; four slots reject it, even inside one physical Concat consumer.
    const bool expectedSplit = copies * consumers == 1;
    run(f);
    for (const auto value : projections) {
        const auto operation = f.graph.valueDef(value);
        require(f.graph.opKind(operation) == (expectedSplit ? ::wolvrix::lib::dialect::grh::op::assign : ::wolvrix::lib::dialect::grh::op::sliceStatic),
            "anonymous Concat cut cost lost actual repeated source occurrences");
        require(f.graph.valueWidth(f.graph.opOperands(operation).front()) == (expectedSplit ? 64 : 128),
            "anonymous Concat projected reader has the wrong real endpoint width");
    }
    for (const auto concat : whole) {
        const auto operands = f.graph.opOperands(f.graph.valueDef(concat));
        require(operands.size() == static_cast<std::size_t>(copies + 1),
            "anonymous Concat lost an actual source operand slot");
        for (int32_t slot = 0; slot < copies; ++slot)
            require(expectedSplit ? operands[slot] != source : operands[slot] == source,
                "anonymous Concat whole-source slot was incorrectly reconstructed");
    }
    const std::vector<std::map<std::string, uint64_t>> samples{
        {{"raw", 0}}, {{"raw", 1}}, {{"raw", 0xaaaaaaaa55555555ULL}}, {{"raw", 0xffffffffffffffffULL}}};
    compare(*reference.findGraph("top"), f.graph, samples);
    run(f, true);
    compare(*reference.findGraph("top"), f.graph, samples);
}

void hugeUnchangedArrayReshape(bool nodes)
{
    Fixture f(nodes);
    constexpr int32_t cells = 100000000;
    const auto input = f.input("packed", cells * 8);
    const auto source = f.compute(::wolvrix::lib::dialect::grh::op::assign, f.type(cells * 8, {cells / 2}), std::array{input});
    f.own("source", source);
    f.bind(source);
    const auto target = f.compute(::wolvrix::lib::dialect::grh::op::assign, f.type(cells * 8, {cells}), std::array{source});
    f.own("target", target);
    f.bind(target);
    f.graph.bindOutputPort("whole", target);
    const auto scalar = f.input("scalar", 8);
    const auto inverted = f.compute(::wolvrix::lib::dialect::grh::op::bitNot, f.type(8), std::array{scalar});
    f.own("inverted", inverted);
    f.staticReaders = 1;
    f.slice("low", inverted, 0, 3);
    const auto before = f.graph.operations().size();
    PassManager manager;
    manager.options().keepDeclaredSymbols = false;
    manager.addPass(std::make_unique<grhsim::UsedBitsPass>());
    manager.addPass(std::make_unique<GrhVerifyPass>());
    PassDiagnostics diagnostics;
    const auto result = manager.run(f.design, diagnostics);
    require(result.success, "huge unchanged reshape failed verification");
    require(f.graph.validateSemanticTree().empty() && f.graph.validateUseLists().empty(),
        "huge unchanged reshape left invalid semantic references");
    require(f.graph.valueWidth(inverted) == 3, "huge reshape test did not trigger reconstruction");
    require(f.graph.valueLogicalType(source).leafWidth() == 16 &&
        f.graph.valueLogicalType(target).leafWidth() == 8 &&
        f.graph.opOperands(f.graph.valueDef(target))[0] == source,
        "huge unchanged reshape did not retain its original packed view");
    require(f.graph.operations().size() <= before + 8,
        "unrelated narrowing caused huge unchanged reshape to enumerate cells");
    std::cout << "F32 unchanged-reshape cells=" << cells << " nodes=" << nodes
        << " added-ops=" << f.graph.operations().size() - before << std::endl;
}

void fourStateMuxOracle()
{
    const auto legacy = slang::SVInt::conditional(slang::SVInt::fromString("1'bx"),
        slang::SVInt::fromString("2'bz0"), slang::SVInt::fromString("2'bz1"));
    std::cout << "vendored SVInt conditional(x,z0,z1)="
        << legacy.toString(slang::LiteralBase::Binary, true, 2) << " expected=2'bzx\n";
    struct Case { const char* control; const char* whenTrue; const char* whenFalse; const char* expected; };
    const std::array cases{
        Case{"1'b0", "8'hff", "8'h35", "8'h35"},
        Case{"1'b1", "8'hz5", "8'h00", "8'hz5"},
        Case{"1'bx", "8'ha5", "8'ha5", "8'ha5"},
        Case{"1'bx", "8'bz0000000", "8'bz0000001", "8'bz000000x"},
        Case{"1'bx", "8'hff", "8'h00", "8'hxx"},
        Case{"1'bz", "8'hf0", "8'hff", "8'hfx"}};
    for (const auto& item : cases) {
        Fixture f(false);
        const auto control = f.constant(item.control), left = f.constant(item.whenTrue), right = f.constant(item.whenFalse);
        const auto result = f.compute(::wolvrix::lib::dialect::grh::op::mux, f.type(8), std::array{control, left, right});
        f.graph.bindOutputPort("out", result);
        grhsim_test::Oracle oracle(f.graph, {}, nullptr, true);
        const auto expected = slang::SVInt::fromString(item.expected).toString(slang::LiteralBase::Hex, true, 8);
        require(oracle.eval({}).outputs.at("out") == expected, "four-state Mux oracle truth table failed");
    }
}

void unknownArrayUpdatePreservesEqualZ(bool nodes)
{
    Fixture f(nodes);
    const auto base = f.constant("16'b00000000z0000000", {2});
    const auto data = f.constant("8'bz0000001");
    const auto enable = f.constant("1'bx"), index = f.constant("1'b0");
    const auto update = ::wolvrix::lib::dialect::grh::createCombArrayUpdate(f.graph, base,
        std::array{::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{enable, std::array{index}, data}});
    f.own("updated", update);
    f.bind(update);
    f.staticReaders = 1;
    f.slice("bit0", update, 0, 1);
    f.slice("bit1", update, 1, 1);
    f.slice("bit7", update, 7, 1);
    auto original = f.design.clone();
    const auto check = [&] {
        grhsim_test::Oracle actual(f.graph, {}, nullptr, true);
        const auto outputs = actual.eval({}).outputs;
        for (const auto& [name, literal] : std::array{std::pair{"bit0", "1'bx"},
            std::pair{"bit1", "1'b0"}, std::pair{"bit7", "1'bz"}})
            require(outputs.at(name) == slang::SVInt::fromString(literal).toString(slang::LiteralBase::Hex, true, 1),
                "unknown array update did not preserve an equal Z lane");
    };
    check();
    run(f);
    compare(*original.findGraph("top"), f.graph, {{}});
    check();
    run(f, true);
    compare(*original.findGraph("top"), f.graph, {{}});
    check();
}

void scalarIdentity(bool nodes)
{
    Fixture f(nodes);
    const auto a = f.input("a", 8), b = f.input("b", 8);
    const auto wide = f.compute(::wolvrix::lib::dialect::grh::op::bitXor, f.type(8), std::array{a, b});
    const auto parent = f.own("wide", wide);
    if (nodes) {
        SemanticBinding binding;
        binding.semantic = parent;
        binding.value = wide;
        binding.operation = f.graph.valueDef(wide);
        binding.sourceWidth = 8;
        f.graph.addSemanticBinding(binding);
        f.own("wide$3_0", f.constant("1'b0"));
    }
    f.slice("low", wide, 0, 4);
    f.slice("high", wide, 4, 4);
    auto reference = f.design.clone();
    const auto oldOperation = f.graph.valueDef(wide);
    run(f);
    require(std::find(f.graph.operations().begin(), f.graph.operations().end(), oldOperation) != f.graph.operations().end(),
        "SplitNodes performed hidden liveness deletion");
    if (nodes) {
        const auto* tree = f.graph.semanticTree();
        require(!tree->contains(parent), "fully split parent was not retired");
        require(tree->findNode(tree->root(), "wide$3_0") && tree->findNode(tree->root(), "wide$3_0_0") &&
                tree->findNode(tree->root(), "wide$7_4"), "split child naming changed an existing identity");
        require(f.graph.semanticNodeBitSlices().size() == 2, "missing bit-split geometry");
        for (const auto& relation : f.graph.semanticNodeBitSlices()) {
            const auto bindings = f.graph.semanticBindingsForNode(relation.after);
            require(bindings.size() == 1 && bindings[0].sourceWidth == 8 &&
                    bindings[0].sourceBitOffset == relation.low && bindings[0].sourceBitWidth == relation.width,
                "split source binding lost its bit geometry");
        }
    }
    std::vector<std::map<std::string, uint64_t>> samples;
    for (uint64_t bits = 0; bits < 256; ++bits) samples.push_back({{"a", bits}, {"b", bits * 37}});
    compare(*reference.findGraph("top"), f.graph, samples);
    run(f, true);
    compare(*reference.findGraph("top"), f.graph, samples);
}

void arrayProjection(bool nodes, bool unknown)
{
    Fixture f(nodes);
    const auto base = f.constant("32'h11223344", {2, 2});
    const auto enable = unknown ? f.constant("1'bx") : f.input("enable", 1);
    const auto index = unknown ? f.constant("3'bx01") : f.input("index", 3);
    const auto one = f.constant("1'b1"), zero = f.constant("1'b0");
    const auto row = f.constant("16'hz5a7", {2}), byte = f.constant("8'h6z");
    const auto result = ::wolvrix::lib::dialect::grh::createCombArrayUpdate(f.graph, base, std::array{
        ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{enable, std::array{one}, row},
        ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{one, std::array{index, zero}, byte}});
    const auto parent = f.own("updated", result);
    if (nodes) {
        SemanticBinding binding;
        binding.semantic = parent;
        binding.value = result;
        binding.operation = f.graph.valueDef(result);
        binding.shape = {2, 2};
        binding.sourceWidth = 8;
        f.graph.addSemanticBinding(binding);
    }
    const auto leafValue = f.slice("leaf", result, 0, 8);
    f.bind(leafValue);
    const auto rowValue = f.compute(::wolvrix::lib::dialect::grh::op::sliceArray, f.type(16, {2}), std::array{result, one});
    f.own("row", rowValue);
    f.bind(rowValue);
    f.graph.bindOutputPort("row", rowValue);
    auto reference = f.design.clone();
    run(f);
    require(f.graph.opKind(f.graph.valueDef(rowValue)) == ::wolvrix::lib::dialect::grh::op::assign,
        "static array projection was not rewritten");
    if (nodes) {
        require(!f.graph.semanticTree()->contains(parent), "array projection retained replaced parent identity");
        for (const auto& relation : f.graph.semanticNodeBitSlices()) if (relation.before == parent) {
            const auto bindings = f.graph.semanticBindingsForNode(relation.after);
            require(bindings.size() == 1 && bindings[0].sourceWidth == 8 && bindings[0].sourceBitOffset == 0 &&
                    bindings[0].sourceBitWidth == 8 && bindings[0].projection ==
                    std::vector<int64_t>{relation.low / 16, relation.low % 16 / 8},
                "array child binding mixed packed bit offsets with source element coordinates");
        }
    }
    std::vector<std::map<std::string, uint64_t>> samples;
    if (unknown) samples.push_back({});
    else for (uint64_t enableValue = 0; enableValue < 2; ++enableValue)
        for (uint64_t indexValue = 0; indexValue < 8; ++indexValue)
            samples.push_back({{"enable", enableValue}, {"index", indexValue}});
    compare(*reference.findGraph("top"), f.graph, samples);
    run(f, true);
    compare(*reference.findGraph("top"), f.graph, samples);
}

void namedArrayWrapperRetainsNativeUsers(bool mixedUsers, bool unknown)
{
    Fixture f(true);
    const auto source = [&](const char* name, int32_t width, const char* literal) {
        const auto value = unknown ? f.constant(literal) : f.input(name, width);
        if (unknown) f.own(name, value);
        f.bind(value);
        return value;
    };
    const auto base = f.input("base", 16, {2});
    f.bind(base);
    const auto enable = source("enableEarly", 1, "1'bx");
    const auto writeIndex = source("writeIndex", 3, "3'bx01");
    const auto early = source("earlyData", 8, "8'bxz10z101");
    const auto lateEnable = source("enableLate", 1, "1'bz");
    const auto late = source("lateData", 8, "8'bz1x0x010");
    const auto fixedIndex = f.constant("32'b1");
    const auto fixedOwner = f.own("fixedIndex", fixedIndex);
    f.bind(fixedIndex);
    const auto updated = ::wolvrix::lib::dialect::grh::createCombArrayUpdate(f.graph, base, std::array{
        ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{enable, std::array{writeIndex}, early},
        ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{lateEnable, std::array{fixedIndex}, late}});
    const auto update = f.graph.valueDef(updated);
    const auto wrapped = f.compute(::wolvrix::lib::dialect::grh::op::assign, f.type(16, {2}), std::array{updated});
    const auto wrapper = f.graph.valueDef(wrapped);
    const auto parent = f.own("namedArray", wrapped, {update, wrapper});
    f.bind(wrapped);
    for (uint32_t slot = 0; slot < f.graph.opOperands(update).size(); ++slot) {
        const auto value = f.graph.opOperands(update)[slot];
        f.graph.addSemanticBoundaryUse({f.graph.valueSemanticIds(value).front(), parent, value, update, slot, "data"});
    }
    const auto selected = f.compute(::wolvrix::lib::dialect::grh::op::sliceArray, f.type(8), std::array{wrapped, fixedIndex});
    const auto staticOwner = f.own("staticRead", selected);
    f.bind(selected);
    f.graph.addSemanticBoundaryUse({parent, staticOwner, wrapped, f.graph.valueDef(selected), 0, "data"});
    f.graph.addSemanticBoundaryUse({fixedOwner, staticOwner, fixedIndex, f.graph.valueDef(selected), 1, "data"});
    f.graph.bindOutputPort("staticRead", selected);
    std::vector<SemanticId> readers{staticOwner};
    if (mixedUsers) {
        const auto whole = f.compute(::wolvrix::lib::dialect::grh::op::assign, f.type(16, {2}), std::array{wrapped});
        const auto wholeOwner = f.own("wholeRead", whole);
        f.bind(whole);
        f.graph.addSemanticBoundaryUse({parent, wholeOwner, wrapped, f.graph.valueDef(whole), 0, "data"});
        f.graph.bindOutputPort("wholeRead", whole);
        readers.push_back(wholeOwner);
        const auto readIndex = f.input("readIndex", 2);
        f.bind(readIndex);
        const auto dynamic = f.compute(::wolvrix::lib::dialect::grh::op::sliceArray, f.type(8), std::array{wrapped, readIndex});
        const auto dynamicOwner = f.own("dynamicRead", dynamic);
        f.bind(dynamic);
        f.graph.addSemanticBoundaryUse({parent, dynamicOwner, wrapped, f.graph.valueDef(dynamic), 0, "data"});
        f.graph.addSemanticBoundaryUse({f.graph.valueSemanticIds(readIndex).front(), dynamicOwner,
            readIndex, f.graph.valueDef(dynamic), 1, "data"});
        f.graph.bindOutputPort("dynamicRead", dynamic);
        readers.push_back(dynamicOwner);
    }
    std::vector<std::string> inputNames;
    std::vector<int64_t> inputNodes;
    for (const auto& port : f.graph.inputPorts()) {
        inputNames.push_back(port.name);
        inputNodes.push_back(f.graph.valueSemanticIds(port.value).front());
    }
    f.graph.setMetadata("firrtl.semanticPortNames", std::move(inputNames));
    f.graph.setMetadata("firrtl.semanticPortNodes", std::move(inputNodes));
    const auto connections = ::wolvrix::lib::transform::semanticConnections(f.graph);
    require(connections.complete && f.graph.validateSemanticBindings().empty(),
        "named array wrapper fixture lacks complete native source evidence");
    const auto parentState = f.graph.semanticNodeState(parent);
    std::vector<SemanticNodeState> readerStates;
    for (const auto reader : readers) readerStates.push_back(f.graph.semanticNodeState(reader));
    const std::vector<SemanticBinding> bindings(f.graph.semanticBindings().begin(), f.graph.semanticBindings().end());
    const std::vector<SemanticBoundaryUse> boundaries(f.graph.semanticBoundaryUses().begin(),
        f.graph.semanticBoundaryUses().end());
    const std::vector<ValueId> updateOperands(f.graph.opOperands(update).begin(), f.graph.opOperands(update).end());
    const auto users = [&]() {
        std::vector<std::pair<OperationId, uint32_t>> result;
        for (const auto user : f.graph.valueUsers(wrapped)) result.emplace_back(user.operation, user.operandIndex);
        return result;
    };
    const auto originalUsers = users();
    require(originalUsers.size() == (mixedUsers ? 3 : 1) && f.graph.valueSemanticIds(updated).empty(),
        "named array wrapper does not represent the native unanchored-update shape");
    auto reference = f.design.clone();
    run(f);
    require(f.graph.semanticNodeState(parent) == parentState && f.graph.semanticNodeBitSlices().empty(),
        "stable named array acquired a replacement identity or artificial child");
    require(f.graph.opKind(update) == ::wolvrix::lib::dialect::grh::op::combArrayUpdate &&
        f.graph.opKind(wrapper) == ::wolvrix::lib::dialect::grh::op::assign && f.graph.opOperands(wrapper).front() == updated &&
        std::vector<ValueId>(f.graph.opOperands(update).begin(), f.graph.opOperands(update).end()) == updateOperands &&
        ::wolvrix::lib::core::readAttribute<std::vector<int64_t>>(f.graph, update, "indexCounts") == std::vector<int64_t>{1, 1},
        "named array retention changed an ordered update, its control/index slot or wrapper");
    require(users() == originalUsers && f.graph.valueLogicalType(wrapped) == f.type(16, {2}) &&
        f.graph.valueSemanticIds(updated).empty(), "named array retention changed its exact typed source users");
    for (const auto& state : readerStates)
        require(f.graph.semanticNodeState(state.id) == state, "retained array reader lost its original identity or operation");
    require(std::vector<SemanticBinding>(f.graph.semanticBindings().begin(), f.graph.semanticBindings().end()) == bindings &&
        std::vector<SemanticBoundaryUse>(f.graph.semanticBoundaryUses().begin(), f.graph.semanticBoundaryUses().end()) == boundaries,
        "retained array lost an exact native binding or source operand-slot witness");
    const auto afterConnections = ::wolvrix::lib::transform::semanticConnections(f.graph);
    require(afterConnections.complete && afterConnections.connections == connections.connections,
        "retained array changed its public native dependency inventory");
    const auto explicitResult = [&](const Graph& graph) {
        grhsim_test::Oracle oracle(graph, {}, nullptr, true);
        const auto observed = oracle.eval({{"base", 0x55aa}, {"enableEarly", 1}, {"writeIndex", 1},
            {"earlyData", 0x33}, {"enableLate", 1}, {"lateData", 0xc7}, {"readIndex", 0}}).outputs;
        const auto staticExpected = slang::SVInt::fromString(unknown ? "8'hxx" : "8'hc7")
            .toString(slang::LiteralBase::Hex, true, 8);
        require(observed.at("staticRead") == staticExpected,
            "ordered array writes lost last-writer priority or unknown-control merge");
        if (mixedUsers) {
            const auto wholeExpected = slang::SVInt::fromString(unknown ? "16'hxxaa" : "16'hc7aa")
                .toString(slang::LiteralBase::Hex, true, 16);
            const auto dynamicExpected = slang::SVInt::fromString("8'haa").toString(slang::LiteralBase::Hex, true, 8);
            require(observed.at("wholeRead") == wholeExpected && observed.at("dynamicRead") == dynamicExpected,
                "retained ordered array changed the untouched cell or selected full array");
        }
    };
    explicitResult(f.graph);
    std::vector<std::map<std::string, uint64_t>> samples;
    for (uint64_t value = 0; value < 128; ++value)
        samples.push_back({{"base", value * 159 + 0x55aa}, {"enableEarly", value % 2},
            {"writeIndex", (value / 4) % 8}, {"earlyData", value * 13 + 0x33},
            {"enableLate", (value / 2) % 2}, {"lateData", value * 29 + 0xc7}, {"readIndex", value / 32}});
    compare(*reference.findGraph("top"), f.graph, samples);
    run(f, true);
    explicitResult(f.graph);
    compare(*reference.findGraph("top"), f.graph, samples);
}

void registerPair(bool nodes, bool masked = false, bool multipleWriters = false, bool multipleEvents = false)
{
    Fixture f(nodes);
    const auto clk = f.input("clk", 1), enable = f.input("enable", 1), data = f.input("data", 16);
    const auto mask = masked ? f.input("mask", 16) : ValueId{};
    const auto reset = multipleEvents ? f.input("reset", 1) : ValueId{};
    const auto state = f.graph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl, f.graph.internSymbol("reg"));
    ::wolvrix::lib::dialect::grh::setStateLogicalType(f.graph, state, f.type(16));
    ::wolvrix::lib::dialect::grh::setStateInitSpec(f.graph, state, {{::wolvrix::lib::dialect::grh::InitKind::Constant, "16'ha5f0"}});
    const auto read = f.compute(::wolvrix::lib::dialect::grh::op::registerReadPort, f.type(16), {});
    f.graph.setAttr(f.graph.valueDef(read), "regSymbol", std::string("reg"));
    const auto current = f.own("reg", read, {state, f.graph.valueDef(read)});
    const auto alias = f.compute(::wolvrix::lib::dialect::grh::op::registerReadPort, f.type(16), {});
    f.graph.setAttr(f.graph.valueDef(alias), "regSymbol", std::string("reg"));
    if (nodes) {
        f.graph.addOpSemanticIds(f.graph.valueDef(alias), std::span<const SemanticId>(&current, 1));
        f.graph.addValueSemanticIds(alias, std::span<const SemanticId>(&current, 1));
    }
    f.graph.bindOutputPort("alias", alias);
    const auto writer = f.graph.createOperation(masked ? ::wolvrix::lib::dialect::grh::op::registerWriteMaskPort : ::wolvrix::lib::dialect::grh::op::registerWritePort);
    f.graph.addOperand(writer, enable);
    f.graph.addOperand(writer, data);
    if (masked) f.graph.addOperand(writer, mask);
    f.graph.addOperand(writer, clk);
    if (multipleEvents) f.graph.addOperand(writer, reset);
    f.graph.setAttr(writer, "regSymbol", std::string("reg"));
    f.graph.setAttr(writer, "writerOrder", int64_t(0));
    f.graph.setAttr(writer, "eventEdge", multipleEvents ? std::vector<std::string>{"posedge", "negedge"} :
        std::vector<std::string>{"posedge"});
    const auto next = f.own("reg$next", data, {writer});
    if (nodes) {
        SemanticBinding binding;
        binding.semantic = current;
        binding.role = SemanticBindingRole::RegisterCurrent;
        binding.value = read;
        binding.operation = f.graph.valueDef(read);
        binding.sourceWidth = 16;
        f.graph.addSemanticBinding(binding);
        binding.value = alias;
        binding.operation = f.graph.valueDef(alias);
        f.graph.addSemanticBinding(binding);
        binding.semantic = next;
        binding.role = SemanticBindingRole::RegisterNext;
        binding.value = data;
        binding.operation = writer;
        f.graph.addSemanticBinding(binding);
        binding.role = SemanticBindingRole::Clock;
        binding.value = clk;
        binding.sourceWidth = 1;
        f.graph.addSemanticBinding(binding);
        if (multipleEvents) {
            binding.value = reset;
            f.graph.addSemanticBinding(binding);
            binding.role = SemanticBindingRole::Reset;
            f.graph.addSemanticBinding(binding);
        }
        f.graph.addSemanticBoundaryUse({next, current, {}, {}, std::numeric_limits<uint32_t>::max(), "state_update"});
    }
    if (multipleWriters) {
        const auto secondEnable = f.input("secondEnable", 1), secondData = f.input("secondData", 16);
        const auto second = f.graph.createOperation(::wolvrix::lib::dialect::grh::op::registerWritePort);
        for (const auto operand : {secondEnable, secondData, clk}) f.graph.addOperand(second, operand);
        f.graph.setAttr(second, "regSymbol", std::string("reg"));
        f.graph.setAttr(second, "writerOrder", int64_t(1));
        f.graph.setAttr(second, "eventEdge", std::vector<std::string>{"posedge"});
        const auto secondNext = f.own("reg$next1", secondData, {second});
        if (nodes) {
            SemanticBinding binding;
            binding.semantic = secondNext;
            binding.role = SemanticBindingRole::RegisterNext;
            binding.value = secondData;
            binding.operation = second;
            binding.sourceWidth = 16;
            f.graph.addSemanticBinding(binding);
            f.graph.addSemanticBoundaryUse({secondNext, current, {}, {}, std::numeric_limits<uint32_t>::max(), "state_update"});
        }
    }
    f.slice("low", read, 0, 4);
    f.slice("high", read, 12, 4);
    f.graph.bindOutputPort("whole", read);
    auto reference = f.design.clone();
    run(f);
    require(!f.graph.findOperation("reg"), "register family was not structurally replaced");
    require(std::count_if(f.graph.operations().begin(), f.graph.operations().end(), [&](OperationId operation) {
        return f.graph.opKind(operation) == ::wolvrix::lib::dialect::grh::op::registerDecl;
    }) == 3, "register current/next were not split using the same ranges");
    if (nodes) {
        require(!f.graph.semanticTree()->contains(current) && !f.graph.semanticTree()->contains(next),
            "register current/next parent identity remained");
        for (const auto& binding : f.graph.semanticBindings()) if (binding.role == SemanticBindingRole::Clock)
            require(binding.sourceBitOffset == 0 && binding.sourceBitWidth == -1 &&
                    (binding.value == clk || (multipleEvents && binding.value == reset)),
                "register splitting narrowed an event/control source");
        if (multipleEvents) {
            for (const auto& binding : f.graph.semanticBindings()) {
                if (binding.role == SemanticBindingRole::Clock) {
                    const auto rows = f.graph.semanticBindingsForNode(binding.semantic);
                    bool seenClock = false, seenReset = false;
                    for (const auto& row : rows) if (row.role == SemanticBindingRole::Clock && row.operation == binding.operation) {
                        seenClock = seenClock || row.value == clk;
                        seenReset = seenReset || row.value == reset;
                    }
                    require(seenClock && seenReset, "multi-event writer collapsed different Clock source slots");
                }
                if (binding.role == SemanticBindingRole::Reset)
                    require(binding.value == reset && binding.sourceBitOffset == 0 && binding.sourceBitWidth == -1,
                        "multi-event writer changed its Reset endpoint");
            }
        }
        for (const auto& binding : f.graph.semanticBindings()) if (binding.role == SemanticBindingRole::RegisterCurrent)
            require(f.graph.opKind(binding.operation) == ::wolvrix::lib::dialect::grh::op::registerReadPort &&
                    f.graph.opResults(binding.operation).front() == binding.value,
                "register splitting lost a distinct current-read endpoint context");
    }
    std::vector<std::map<std::string, uint64_t>> samples;
    for (uint64_t step = 0; step < 128; ++step)
        samples.push_back({{"clk", step % 2}, {"enable", step % 3 != 0}, {"data", step * 1399}, {"mask", step * 2297},
                           {"secondEnable", step % 5 != 0}, {"secondData", step * 827}, {"reset", step % 7 != 0}});
    compare(*reference.findGraph("top"), f.graph, samples);
    run(f, true);
    compare(*reference.findGraph("top"), f.graph, samples);
}

void overlappingRangesAndObserver()
{
    Fixture f(true);
    const auto a = f.input("a", 8), b = f.input("b", 8);
    const auto source = f.compute(::wolvrix::lib::dialect::grh::op::bitAnd, f.type(8), std::array{a, b});
    const auto parent = f.own("shared", source);
    f.bind(source);
    const auto low = f.slice("low", source, 0, 5), high = f.slice("high", source, 3, 5);
    f.bind(low); f.bind(high);
    auto reference = f.design.clone();
    const auto output = std::filesystem::path(WOLVRIX_F32_SPLIT_OUTPUT) / "overlap";
    ::wolvrix::lib::transform::SemanticExchangeOptions options;
    options.directory = output / "exchange";
    options.pass = "split-nodes";
    options.initialStage = "P2";
    options.inputSha256 = std::string(64, 'a');
    {
        ::wolvrix::lib::transform::SemanticNodeExchange exchange(f.graph, options);
        run(f);
        exchange.finish("P3");
        require(exchange.finished(), "split-nodes observer did not finish");
    }
    require(f.graph.semanticNodeBitSlices().size() == 3, "overlapping demand did not produce disjoint geometry");
    std::size_t outputConnections = 0;
    for (const auto& edge : f.graph.semanticBoundaryUses()) if (edge.source && edge.target)
        for (const auto& relation : f.graph.semanticNodeBitSlices())
            if (relation.before == parent && edge.source == relation.after &&
                (edge.target == f.graph.valueSemanticIds(low).front() || edge.target == f.graph.valueSemanticIds(high).front()))
                ++outputConnections;
    require(outputConnections == 4, "overlap remapping lost actual child-to-consumer slots");
    ::wolvrix::lib::transform::writeSemanticSnapshot(f.graph, output / "snapshot", "", "P3");
    require(std::filesystem::exists(output / "snapshot" / "bit-slices.tsv"), "static snapshot omitted bit-split map");
    std::vector<std::map<std::string, uint64_t>> samples;
    for (uint64_t bits = 0; bits < 256; ++bits) samples.push_back({{"a", bits}, {"b", bits * 37}});
    compare(*reference.findGraph("top"), f.graph, samples);
}

void dynamicArrayBoundary(bool nodes)
{
    Fixture f(nodes);
    const auto base = f.input("base", 16, {2}), data = f.input("data", 8), index = f.input("index", 1);
    const auto one = f.constant("1'b1");
    const auto result = ::wolvrix::lib::dialect::grh::createCombArrayUpdate(f.graph, base, std::array{::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{one, std::array{index}, data}});
    const auto owner = f.own("dynamic", result);
    f.bind(result);
    const auto selected = f.compute(::wolvrix::lib::dialect::grh::op::sliceArray, f.type(8), std::array{result, index});
    f.graph.bindOutputPort("out", selected);
    auto reference = f.design.clone();
    run(f);
    require(f.graph.opKind(f.graph.valueDef(result)) == ::wolvrix::lib::dialect::grh::op::combArrayUpdate,
        "dynamic selection was incorrectly treated as a fixed element");
    if (nodes) require(f.graph.semanticTree()->contains(owner), "dynamic unsplit Node was implicitly retired");
    std::vector<std::map<std::string, uint64_t>> samples;
    for (uint64_t bits = 0; bits < 64; ++bits)
        samples.push_back({{"base", bits * 159}, {"data", bits * 13}, {"index", bits % 2}});
    compare(*reference.findGraph("top"), f.graph, samples);
}

void arithmeticAndShift(bool nodes, LogicDomain domain, bool twoState = false)
{
    Fixture f(nodes, domain);
    const auto a = f.input("a", 8), b = f.input("b", 8), shift = f.constant("4'h2");
    unsigned ordinal = 0;
    for (const auto kind : {::wolvrix::lib::dialect::grh::op::add, ::wolvrix::lib::dialect::grh::op::sub, ::wolvrix::lib::dialect::grh::op::mul, ::wolvrix::lib::dialect::grh::op::div,
                           ::wolvrix::lib::dialect::grh::op::mod, ::wolvrix::lib::dialect::grh::op::shl, ::wolvrix::lib::dialect::grh::op::lShr, ::wolvrix::lib::dialect::grh::op::aShr}) {
        const auto amount = kind == ::wolvrix::lib::dialect::grh::op::shl || kind == ::wolvrix::lib::dialect::grh::op::lShr || kind == ::wolvrix::lib::dialect::grh::op::aShr ? shift : b;
        const auto result = f.compute(kind, f.type(8), std::array{a, amount});
        const auto name = std::string("expr") + std::to_string(ordinal++);
        f.own(name, result); f.bind(result);
        f.slice((name + "Low").c_str(), result, 0, 3);
        f.slice((name + "High").c_str(), result, 5, 3);
    }
    const auto unit = f.input("unit", 4);
    const auto repeated = f.compute(::wolvrix::lib::dialect::grh::op::replicate, f.type(16), std::array{unit});
    f.graph.setAttr(f.graph.valueDef(repeated), "rep", int64_t(4));
    f.own("repeated", repeated); f.bind(repeated);
    f.slice("repeatedMiddle", repeated, 3, 10);
    const auto source = f.input("source", 16), variable = f.input("variable", 4);
    for (const bool dynamic : {false, true}) {
        const auto selected = f.compute(::wolvrix::lib::dialect::grh::op::sliceDynamic, f.type(8), std::array{source, dynamic ? variable : shift});
        const auto name = dynamic ? "variableSlice" : "fixedSlice";
        f.own(name, selected); f.bind(selected);
        f.slice((std::string(name) + "Low").c_str(), selected, 0, 2);
        f.slice((std::string(name) + "High").c_str(), selected, 5, 3);
    }
    if (domain == LogicDomain::FourState && !twoState) {
        const auto unknown = f.constant("8'hx5");
        const auto sum = f.compute(::wolvrix::lib::dialect::grh::op::add, f.type(8), std::array{unknown, a});
        f.own("unknownSum", sum); f.bind(sum);
        f.slice("unknownLow", sum, 0, 3);
        f.slice("unknownHigh", sum, 5, 3);
    }
    auto reference = f.design.clone();
    run(f, false, nullptr, twoState);
    bool narrowAdd = false;
    for (const auto operation : f.graph.operations()) if (f.graph.opKind(operation) == ::wolvrix::lib::dialect::grh::op::add) {
        const auto width = f.graph.valueWidth(f.graph.opResults(operation).front());
        if (domain == LogicDomain::FourState && !twoState) require(width == 8, "FourState arithmetic discarded unknown high inputs");
        else narrowAdd = narrowAdd || width == 3;
    }
    if (domain == LogicDomain::TwoState || twoState) require(narrowAdd, "TwoState arithmetic was not narrowed to its demanded prefix");
    std::vector<std::map<std::string, uint64_t>> samples;
    for (uint64_t bits = 0; bits < 256; ++bits)
        samples.push_back({{"a", bits}, {"b", bits * 37}, {"unit", bits}, {"source", bits * 223}, {"variable", bits}});
    compare(*reference.findGraph("top"), f.graph, samples);
    run(f, true);
    compare(*reference.findGraph("top"), f.graph, samples);
}

void indirectStateCuts(bool nodes)
{
    Fixture f(nodes);
    const auto clk = f.input("clk", 1), enable = f.input("enable", 1), select = f.input("select", 1);
    const auto hi = f.input("hi", 128), lo = f.input("lo", 128);
    const auto makeState = [&](const char* name) {
        const auto state = f.graph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl, f.graph.internSymbol(name));
        ::wolvrix::lib::dialect::grh::setStateLogicalType(f.graph, state, f.type(256));
        ::wolvrix::lib::dialect::grh::setStateInitSpec(f.graph, state, {{::wolvrix::lib::dialect::grh::InitKind::Constant, "256'h0"}});
        const auto read = f.compute(::wolvrix::lib::dialect::grh::op::registerReadPort, f.type(256), {});
        f.graph.setAttr(f.graph.valueDef(read), "regSymbol", std::string(name));
        f.own(name, read, {state, f.graph.valueDef(read)}); f.bind(read);
        return read;
    };
    const auto source = makeState("zsource"), target = makeState("atarget");
    const auto left = f.compute(::wolvrix::lib::dialect::grh::op::concat, f.type(256), std::array{hi, lo});
    const auto right = f.compute(::wolvrix::lib::dialect::grh::op::concat, f.type(256), std::array{lo, hi});
    const auto mux = f.compute(::wolvrix::lib::dialect::grh::op::mux, f.type(256), std::array{select, left, right});
    const auto assigned = f.compute(::wolvrix::lib::dialect::grh::op::assign, f.type(256), std::array{mux});
    const auto upper = f.compute(::wolvrix::lib::dialect::grh::op::sliceStatic, f.type(128), std::array{source});
    f.graph.setAttr(f.graph.valueDef(upper), "sliceStart", int64_t(128));
    f.graph.setAttr(f.graph.valueDef(upper), "sliceEnd", int64_t(255));
    const auto lower = f.compute(::wolvrix::lib::dialect::grh::op::sliceStatic, f.type(128), std::array{source});
    f.graph.setAttr(f.graph.valueDef(lower), "sliceStart", int64_t(0));
    f.graph.setAttr(f.graph.valueDef(lower), "sliceEnd", int64_t(127));
    const auto recombined = f.compute(::wolvrix::lib::dialect::grh::op::concat, f.type(256), std::array{upper, lower});
    const auto inverted = f.compute(::wolvrix::lib::dialect::grh::op::bitNot, f.type(256), std::array{recombined});
    const auto write = [&](const char* name, ValueId data) {
        const auto operation = f.graph.createOperation(::wolvrix::lib::dialect::grh::op::registerWritePort);
        for (const auto argument : {enable, data, clk}) f.graph.addOperand(operation, argument);
        f.graph.setAttr(operation, "regSymbol", std::string(name));
        f.graph.setAttr(operation, "writerOrder", int64_t(0));
        f.graph.setAttr(operation, "eventEdge", std::vector<std::string>{"posedge"});
        f.own(std::string(name) + "$next", data, {operation}); f.bind(data);
    };
    write("zsource", assigned); write("atarget", inverted);
    f.graph.bindOutputPort("source", source); f.graph.bindOutputPort("target", target);
    auto reference = f.design.clone();
    run(f);
    require(!f.graph.findOperation("zsource") && !f.graph.findOperation("atarget"),
        "indirect next-state concat cuts did not propagate across register families");
    require(std::count_if(f.graph.operations().begin(), f.graph.operations().end(), [&](OperationId operation) {
        return f.graph.opKind(operation) == ::wolvrix::lib::dialect::grh::op::registerDecl;
    }) == 4, "indirect state split did not use matching current/next halves");
    std::vector<std::map<std::string, uint64_t>> samples;
    for (uint64_t step = 0; step < 128; ++step)
        samples.push_back({{"clk", step % 2}, {"enable", step % 3 != 0}, {"select", step % 5 != 0},
                           {"hi", step * 71}, {"lo", step * 13}});
    compare(*reference.findGraph("top"), f.graph, samples);
    run(f, true);
    compare(*reference.findGraph("top"), f.graph, samples);
}

void retainedMultiAnchorNode()
{
    Fixture f(true);
    const auto a = f.input("a", 8), b = f.input("b", 8);
    const auto first = f.compute(::wolvrix::lib::dialect::grh::op::bitXor, f.type(8), std::array{a, b});
    const auto second = f.compute(::wolvrix::lib::dialect::grh::op::bitAnd, f.type(8), std::array{a, b});
    const auto owner = f.own("multi", first);
    f.graph.addOpSemanticIds(f.graph.valueDef(second), std::span<const SemanticId>(&owner, 1));
    f.graph.addValueSemanticIds(second, std::span<const SemanticId>(&owner, 1));
    f.bind(first); f.bind(second);
    const auto low = f.slice("low", first, 0, 3), high = f.slice("high", first, 5, 3);
    f.graph.bindOutputPort("whole", second);
    auto reference = f.design.clone();
    run(f);
    require(f.graph.semanticTree()->contains(owner), "an incomplete multi-anchor replacement retired the whole Node");
    for (const auto value : {low, high}) {
        const auto replacement = f.graph.opOperands(f.graph.valueDef(value)).front();
        const auto membership = f.graph.opSemanticIds(f.graph.valueDef(replacement));
        require(std::find(membership.begin(), membership.end(), owner) != membership.end(),
            "retained multi-anchor Node left its new narrow implementation without an owner");
    }
    std::vector<std::map<std::string, uint64_t>> samples;
    for (uint64_t bits = 0; bits < 256; ++bits) samples.push_back({{"a", bits}, {"b", bits * 37}});
    compare(*reference.findGraph("top"), f.graph, samples);
    run(f, true);
    compare(*reference.findGraph("top"), f.graph, samples);
}

void sharedSourceWitnesses(bool forwarding, bool arrayUpdate = false, bool explicitForward = false)
{
    Fixture f(true);
    const int32_t sourceWidth = forwarding && !arrayUpdate ? 4 : 8;
    const auto shared = f.input("A", sourceWidth);
    const auto sourceA = f.graph.valueSemanticIds(shared).front();
    const auto sourceB = f.own("B", shared);
    const auto other = f.input("other", arrayUpdate ? 16 : sourceWidth,
        arrayUpdate ? std::vector<int64_t>{2} : std::vector<int64_t>{});
    const auto one = f.constant("1'b1"), zero = f.constant("1'b0");
    std::vector<std::pair<SemanticId, SemanticId>> targets;
    for (const auto selected : {sourceA, sourceB}) {
        const std::string prefix = selected == sourceA ? "useA" : "useB";
        ValueId value;
        uint32_t sourceSlot = 0;
        if (arrayUpdate) {
            value = ::wolvrix::lib::dialect::grh::createCombArrayUpdate(f.graph, other,
                std::array{::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{one, std::array{zero}, shared}});
            sourceSlot = 3;
        } else if (forwarding) {
            value = f.compute(::wolvrix::lib::dialect::grh::op::concat, f.type(8), std::array{other, shared});
            sourceSlot = 1;
        } else value = f.compute(::wolvrix::lib::dialect::grh::op::bitXor, f.type(8), std::array{shared, other});
        const auto target = f.own(prefix, value);
        f.bind(value);
        f.graph.addSemanticBoundaryUse({selected, target, shared,
            explicitForward ? OperationId{} : f.graph.valueDef(value),
            explicitForward ? std::numeric_limits<uint32_t>::max() : sourceSlot, "data"});
        targets.emplace_back(target, selected);
        const int32_t half = f.graph.valueWidth(value) / 2;
        f.slice((prefix + "Low").c_str(), value, 0, half);
        f.slice((prefix + "High").c_str(), value, half, half);
    }
    auto reference = f.design.clone();
    run(f);
    for (const auto& [parent, expectedSource] : targets) {
        std::size_t sourceEdges = 0;
        for (const auto& relation : f.graph.semanticNodeBitSlices()) if (relation.before == parent)
            for (const auto& edge : f.graph.semanticBoundaryUsesForNode(relation.after)) {
                if (edge.source != sourceA && edge.source != sourceB) continue;
                require(edge.source == expectedSource,
                    "shared physical value fabricated a source from its other Node owner");
                ++sourceEdges;
                if (forwarding) {
                    require(relation.low == 0 && edge.value == shared && !edge.user &&
                            edge.operandIndex == std::numeric_limits<uint32_t>::max(),
                        "direct named-value forwarding lost its exact native source witness");
                }
            }
        require(sourceEdges == (forwarding ? 1 : 2),
            "split projection lost the selected native source boundary");
    }
    std::vector<std::map<std::string, uint64_t>> samples;
    for (uint64_t bits = 0; bits < 256; ++bits) samples.push_back({{"A", bits}, {"other", bits * 173}});
    compare(*reference.findGraph("top"), f.graph, samples);
    run(f, true);
    compare(*reference.findGraph("top"), f.graph, samples);
}

void namedAliasSourceDemand(int32_t offset = 0)
{
    Fixture f(true);
    const auto high = f.input("high", 8);
    const auto low = f.input("low", 24 + offset);
    const auto packed = f.compute(::wolvrix::lib::dialect::grh::op::concat, f.type(32 + offset), std::array{high, low});
    const auto packedNode = f.own("packed", packed);
    auto source = packed;
    if (offset) {
        source = f.compute(::wolvrix::lib::dialect::grh::op::sliceStatic, f.type(32), std::array{packed});
        f.graph.setAttr(f.graph.valueDef(source), "sliceStart", int64_t(offset));
        f.graph.setAttr(f.graph.valueDef(source), "sliceEnd", int64_t(31 + offset));
    }
    const auto alias = f.compute(::wolvrix::lib::dialect::grh::op::assign, f.type(32), std::array{source});
    const auto aliasNode = f.own("alias", alias);
    f.graph.addSemanticBoundaryUse({packedNode, aliasNode, packed,
        offset ? f.graph.valueDef(source) : f.graph.valueDef(alias), 0, "data"});
    const auto whole = f.compute(::wolvrix::lib::dialect::grh::op::assign, f.type(32 + offset), std::array{packed});
    const auto wholeNode = f.own("whole", whole);
    f.graph.addSemanticBoundaryUse({packedNode, wholeNode, packed, f.graph.valueDef(whole), 0, "data"});
    f.graph.bindOutputPort("whole", whole);
    f.slice("selected", alias, 24, 8);

    const auto before = f.design.clone();
    run(f);
    const auto& tree = *f.graph.semanticTree();
    const auto aliasChild = tree.findNode(tree.root(), "alias$31_24");
    const auto sourceChild = tree.findNode(tree.root(),
        "packed$" + std::to_string(31 + offset) + "_" + std::to_string(24 + offset));
    require(aliasChild && sourceChild && !tree.contains(packedNode), "named alias demand did not split its source");
    const auto definition = f.graph.valueDef(f.graph.semanticNodeAnchors(aliasChild).front());
    const auto operands = f.graph.opOperands(definition);
    require(f.graph.opKind(definition) == ::wolvrix::lib::dialect::grh::op::assign && operands.size() == 1 &&
            ::wolvrix::lib::transform::semanticRhsSource(f.graph, aliasChild, definition, operands.front()).name == sourceChild,
        "alias child did not directly reference its matching source child");

    PassManager manager;
    manager.addPass(std::make_unique<AliasAnalysisPass>());
    PassDiagnostics diagnostics;
    require(manager.run(f.design, diagnostics).success && !tree.contains(aliasChild) && tree.contains(sourceChild),
        "AliasAnalysis did not retire the alias child into its source child");
    require(f.graph.validateSemanticTree().empty() && f.graph.validateSemanticBindings().empty(),
        "named alias source split left invalid semantic metadata");
    compare(*before.findGraph("top"), f.graph, {{{"high", 0x81}, {"low", 0x123456}},
        {{"high", 0xfe}, {"low", 0xabcdef}}});
}

void namedAliasDoesNotForceOpaqueSourceCuts()
{
    Fixture f(true);
    const auto left = f.input("left", 6);
    const auto right = f.input("right", 6);
    const auto source = f.compute(::wolvrix::lib::dialect::grh::op::bitAnd, f.type(6), std::array{left, right});
    auto parent = f.own("source", source);
    const auto sourceNode = parent;
    auto value = source;
    for (const auto name : {"middle", "sink"}) {
        const auto alias = f.compute(::wolvrix::lib::dialect::grh::op::assign, f.type(6), std::array{value});
        const auto node = f.own(name, alias);
        f.graph.addSemanticBoundaryUse({parent, node, value, f.graph.valueDef(alias), 0, "data"});
        value = alias;
        parent = node;
    }
    f.slice("upper", value, 3, 3);

    const auto before = f.design.clone();
    run(f);
    const auto& tree = *f.graph.semanticTree();
    require(tree.contains(sourceNode) && tree.findNode(tree.root(), "middle") && !tree.contains(parent) &&
            tree.findNode(tree.root(), "sink$5_3"), "downstream alias forced cuts through a whole-value producer");
    compare(*before.findGraph("top"), f.graph, {{{"left", 0x39}, {"right", 0x2e}},
        {{"left", 0x3f}, {"right", 0x07}}});
}

void splitAliasReconsidersWideSliceSource(bool reconstructed)
{
    Fixture f(true);
    f.staticReaders = 1;
    const auto input = f.input("input", reconstructed ? 320 : 400);
    auto packed = input;
    SemanticId packedNode = 0;
    if (reconstructed) {
        const auto padding = f.input("padding", 80);
        packed = f.compute(::wolvrix::lib::dialect::grh::op::concat, f.type(400), std::array{padding, input});
        packedNode = f.own("packed", packed);
        f.slice("paddingOut", packed, 320, 80);
    }
    const auto slice = f.compute(::wolvrix::lib::dialect::grh::op::sliceStatic, f.type(320), std::array{packed});
    const auto sliceOp = f.graph.valueDef(slice);
    f.graph.setAttr(sliceOp, "sliceStart", int64_t(0));
    f.graph.setAttr(sliceOp, "sliceEnd", int64_t(319));
    const auto source = f.compute(::wolvrix::lib::dialect::grh::op::assign, f.type(320), std::array{slice});
    const auto sourceNode = f.own("source", source, {sliceOp, f.graph.valueDef(source)});
    if (packedNode) f.graph.addSemanticBoundaryUse({packedNode, sourceNode, packed, sliceOp, 0, "data"});
    const auto alias = f.compute(::wolvrix::lib::dialect::grh::op::assign, f.type(320), std::array{source});
    const auto aliasNode = f.own("alias", alias);
    f.graph.addSemanticBoundaryUse({sourceNode, aliasNode, source, f.graph.valueDef(alias), 0, "data"});
    f.slice("low", alias, 0, 160);
    f.slice("high", alias, 160, 160);

    const auto before = f.design.clone();
    run(f);
    const auto& tree = *f.graph.semanticTree();
    require(!tree.contains(sourceNode) && tree.findNode(tree.root(), "source$159_0") &&
            tree.findNode(tree.root(), "source$319_160"), "split alias did not expose a profitable source cut");
    if (reconstructed)
        require(!tree.contains(packedNode) && f.graph.opKind(sliceOp) == ::wolvrix::lib::dialect::grh::op::assign,
            "outer split did not rewrite the original static slice");
    compare(*before.findGraph("top"), f.graph, {{{"input", 0x89abcdef}, {"padding", 0x12345678}},
        {{"input", 0x12345678}, {"padding", 0x89abcdef}}});
}

void nestedSliceUsesMatchingChild()
{
    Fixture f(true);
    const auto high = f.input("high", 8);
    const auto low = f.input("low", 24);
    const auto source = f.compute(::wolvrix::lib::dialect::grh::op::concat, f.type(32), std::array{high, low});
    const auto sourceNode = f.own("source", source);
    f.slice("direct", source, 24, 8);
    const auto inner = f.compute(::wolvrix::lib::dialect::grh::op::sliceStatic, f.type(10), std::array{source});
    const auto innerOp = f.graph.valueDef(inner);
    f.graph.setAttr(innerOp, "sliceStart", int64_t(22));
    f.graph.setAttr(innerOp, "sliceEnd", int64_t(31));
    const auto bridge = f.compute(::wolvrix::lib::dialect::grh::op::assign, f.type(10), std::array{inner});
    const auto selected = f.compute(::wolvrix::lib::dialect::grh::op::sliceStatic, f.type(8), std::array{bridge});
    const auto selectedOp = f.graph.valueDef(selected);
    f.graph.setAttr(selectedOp, "sliceStart", int64_t(2));
    f.graph.setAttr(selectedOp, "sliceEnd", int64_t(9));
    const auto selectedNode = f.own("selected", selected, {innerOp, f.graph.valueDef(bridge), selectedOp});
    f.graph.addSemanticBoundaryUse({sourceNode, selectedNode, source, innerOp, 0, "data"});
    f.graph.bindOutputPort("out", f.compute(::wolvrix::lib::dialect::grh::op::bitNot, f.type(8), std::array{selected}));

    const auto before = f.design.clone();
    run(f);
    const auto& tree = *f.graph.semanticTree();
    const auto child = tree.findNode(tree.root(), "source$31_24");
    require(child && !tree.contains(sourceNode), "nested selection source did not split");
    const auto operand = f.graph.opOperands(selectedOp).front();
    require(f.graph.opKind(selectedOp) == ::wolvrix::lib::dialect::grh::op::assign &&
            ::wolvrix::lib::transform::semanticRhsSource(f.graph, selectedNode, selectedOp, operand).name == child &&
            ::wolvrix::lib::transform::singleSemanticRhsPredecessors(f.graph, std::array{selectedNode}) == std::vector{child},
        "nested projection did not retain only its matching child dependency");
    PassManager manager;
    manager.addPass(std::make_unique<AliasAnalysisPass>());
    PassDiagnostics diagnostics;
    require(manager.run(f.design, diagnostics).success && !tree.contains(selectedNode),
        "AliasAnalysis did not retire the nested projection");
    compare(*before.findGraph("top"), f.graph, {{{"high", 0x81}, {"low", 0x123456}},
        {{"high", 0xfe}, {"low", 0xabcdef}}});
}

void nestedRegisterSliceUsesMatchingChild(bool registerReadBoundary = false)
{
    Fixture f(true);
    const auto declaration = f.graph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl, f.graph.internSymbol("state"));
    ::wolvrix::lib::dialect::grh::setStateLogicalType(f.graph, declaration, f.type(16));
    ::wolvrix::lib::dialect::grh::setStateInitSpec(f.graph, declaration, {{::wolvrix::lib::dialect::grh::InitKind::Constant, "16'ha5f0"}});
    const auto read = f.compute(::wolvrix::lib::dialect::grh::op::registerReadPort, f.type(16), {});
    f.graph.setAttr(f.graph.valueDef(read), "regSymbol", std::string("state"));
    const auto state = f.own("state", read, {declaration, f.graph.valueDef(read)});
    const auto alias = f.own("currentStatus", read);
    f.bind(read);
    const auto aliasOutput = f.compute(::wolvrix::lib::dialect::grh::op::assign, f.type(16), std::array{read});
    const auto aliasConsumer = f.own("statusOutput", aliasOutput);
    f.graph.addSemanticBoundaryUse({alias, aliasConsumer, read, f.graph.valueDef(aliasOutput), 0, "data"});
    f.graph.bindOutputPort("statusOutput", aliasOutput);
    f.slice("high", read, 8, 8, state);
    f.slice("low", read, 0, 8, state);

    const auto inner = f.compute(::wolvrix::lib::dialect::grh::op::sliceStatic, f.type(8), std::array{read});
    f.graph.setAttr(f.graph.valueDef(inner), "sliceStart", int64_t(0));
    f.graph.setAttr(f.graph.valueDef(inner), "sliceEnd", int64_t(7));
    const auto selected = f.compute(registerReadBoundary ? ::wolvrix::lib::dialect::grh::op::assign : ::wolvrix::lib::dialect::grh::op::sliceStatic,
                                    f.type(8), std::array{inner});
    const auto selectedOp = f.graph.valueDef(selected);
    const auto innerOp = f.graph.valueDef(inner);
    const auto readOp = f.graph.valueDef(read);
    SemanticId selectedNode;
    if (registerReadBoundary) {
        selectedNode = f.own("selected", selected, {readOp, innerOp, selectedOp});
        f.graph.addSemanticBoundaryUse({state, selectedNode, read, readOp,
            std::numeric_limits<uint32_t>::max(), "data"});
    } else {
        f.graph.setAttr(selectedOp, "sliceStart", int64_t(0));
        f.graph.setAttr(selectedOp, "sliceEnd", int64_t(7));
        selectedNode = f.own("selected", selected);
    }
    f.graph.bindOutputPort("out", f.compute(::wolvrix::lib::dialect::grh::op::bitNot, f.type(8), std::array{selected}));

    const auto before = f.design.clone();
    run(f);
    const auto& tree = *f.graph.semanticTree();
    const auto child = tree.findNode(tree.root(), "state$7_0");
    const auto aliasChild = tree.findNode(tree.root(), "currentStatus$7_0");
    const auto childDeclaration = f.graph.findOperation("state$7_0");
    require(child && aliasChild && childDeclaration, "register projection did not split its state source and alias");
    const auto storageOwners = f.graph.opSemanticIds(childDeclaration);
    require(storageOwners.size() == 1 && storageOwners.front() == child,
        "read alias acquired ownership of a split register declaration");
    const auto aliasAnchors = f.graph.semanticNodeAnchors(aliasChild);
    require(aliasAnchors.size() == 1, "split register alias lost its read anchor");
    const auto aliasRead = f.graph.valueDef(aliasAnchors.front());
    require(aliasRead && f.graph.opKind(aliasRead) == ::wolvrix::lib::dialect::grh::op::registerReadPort &&
            ::wolvrix::lib::core::readAttribute<std::string>(f.graph, aliasRead, "regSymbol") == "state$7_0",
        "split register alias no longer reads the corresponding member");
    const auto aliasBindings = f.graph.semanticBindingsForNode(aliasChild);
    require(std::ranges::any_of(aliasBindings, [&](const SemanticBinding& binding) {
        return binding.value == aliasAnchors.front() && binding.operation == aliasRead &&
            binding.sourceBitOffset == 0 && binding.sourceBitWidth == 8;
    }), "split register alias lost its projected value binding");
    const auto projectedOp = registerReadBoundary ? innerOp : selectedOp;
    const auto member = f.graph.opOperands(projectedOp).front();
    require(f.graph.opKind(selectedOp) == ::wolvrix::lib::dialect::grh::op::assign &&
            ::wolvrix::lib::transform::semanticRhsSource(f.graph, selectedNode, projectedOp, member).name == child &&
            ::wolvrix::lib::transform::singleSemanticRhsPredecessors(f.graph, std::array{selectedNode}) == std::vector{child},
        "nested register projection lost its exact member source");

    PassManager manager;
    manager.addPass(std::make_unique<AliasAnalysisPass>());
    PassDiagnostics diagnostics;
    require(manager.run(f.design, diagnostics).success && !tree.contains(selectedNode) && tree.contains(child),
        "AliasAnalysis did not retire the nested register projection");
    compare(*before.findGraph("top"), f.graph, {{}});
}

void anonymousRegisterReadsContributeCutCosts()
{
    Fixture f(true);
    const auto clock = f.input("clock", 1), enable = f.input("enable", 1), data = f.input("data", 4);
    const auto state = f.graph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl, f.graph.internSymbol("srcType"));
    ::wolvrix::lib::dialect::grh::setStateLogicalType(f.graph, state, f.type(4));
    ::wolvrix::lib::dialect::grh::setStateInitSpec(f.graph, state, {{::wolvrix::lib::dialect::grh::InitKind::Constant, "4'b1010"}});
    const auto read = [&] {
        const auto value = f.compute(::wolvrix::lib::dialect::grh::op::registerReadPort, f.type(4), {});
        f.graph.setAttr(f.graph.valueDef(value), "regSymbol", std::string("srcType"));
        return value;
    };
    const auto whole = read();
    const auto current = f.own("srcType", whole, {state, f.graph.valueDef(whole)});
    const auto wholeOut = f.compute(::wolvrix::lib::dialect::grh::op::assign, f.type(4), std::array{whole});
    const auto wholeOwner = f.own("whole", wholeOut);
    f.graph.addSemanticBoundaryUse({current, wholeOwner, whole, f.graph.valueDef(wholeOut), 0, "data"});
    f.graph.bindOutputPort("whole", wholeOut);

    const auto writer = f.graph.createOperation(::wolvrix::lib::dialect::grh::op::registerWritePort);
    for (const auto operand : {enable, data, clock}) f.graph.addOperand(writer, operand);
    f.graph.setAttr(writer, "regSymbol", std::string("srcType"));
    f.graph.setAttr(writer, "eventEdge", std::vector<std::string>{"posedge"});
    f.graph.setAttr(writer, "writerOrder", int64_t{0});
    const auto next = f.own("srcType$next", data, {writer});
    const auto structural = std::numeric_limits<uint32_t>::max();
    f.graph.addSemanticBoundaryUse({next, current, {}, writer, structural, "state_update"});

    const std::array readers{12, 11, 11};
    for (int32_t bit = 0; bit < static_cast<int32_t>(readers.size()); ++bit) {
        for (int index = 0; index < readers[bit]; ++index) {
            const auto value = read();
            const auto readOp = f.graph.valueDef(value);
            const auto slice = f.compute(::wolvrix::lib::dialect::grh::op::sliceStatic, f.type(1), std::array{value});
            const auto sliceOp = f.graph.valueDef(slice);
            f.graph.setAttr(sliceOp, "sliceStart", int64_t{bit});
            f.graph.setAttr(sliceOp, "sliceEnd", int64_t{bit});
            const auto name = "bit" + std::to_string(bit) + "_" + std::to_string(index);
            // A consumer can use the slice inside its own expression.
            const auto result = bit == 1
                ? f.compute(::wolvrix::lib::dialect::grh::op::bitAnd, f.type(1), std::array{slice, enable}) : slice;
            const auto consumer = f.own(name, result, {readOp, sliceOp});
            if (result != slice) f.graph.setOpSemanticIds(f.graph.valueDef(result), std::array{consumer});
            // FIRRTL indexed reads record the dependency on the read operation.
            // The temporary result has no SemanticNode anchor of its own.
            f.graph.addSemanticBoundaryUse({current, consumer, value, readOp, structural, "data"});
            if (index == 0) f.graph.bindOutputPort(name, result);
        }
    }

    const auto before = f.design.clone();
    run(f);
    require(!f.graph.findOperation("srcType"), "anonymous read references did not split the original register");
    const std::map<std::string, int32_t> expected{{"srcType$0_0", 1}, {"srcType$1_1", 1}, {"srcType$3_2", 2}};
    std::map<std::string, int32_t> declarations, writers;
    for (const auto operation : f.graph.operations()) {
        const auto kind = f.graph.opKind(operation);
        if (kind == ::wolvrix::lib::dialect::grh::op::registerDecl)
            declarations.emplace(f.graph.symbolText(f.graph.operationSymbol(operation)),
                                 ::wolvrix::lib::dialect::grh::stateLogicalType(f.graph, operation).width);
        if (kind != ::wolvrix::lib::dialect::grh::op::registerWritePort) continue;
        const auto target = ::wolvrix::lib::core::readAttribute<std::string>(f.graph, operation, "regSymbol");
        const auto operands = f.graph.opOperands(operation);
        require(operands.size() == 3 && operands[0] == enable && operands[2] == clock &&
                ::wolvrix::lib::core::readAttribute<int64_t>(f.graph, operation, "writerOrder") == 0 &&
                ::wolvrix::lib::core::readAttribute<std::vector<std::string>>(f.graph, operation, "eventEdge") ==
                    std::vector<std::string>{"posedge"}, "split writer changed enable, clock or ordering");
        require(target && writers.emplace(*target, f.graph.valueWidth(operands[1])).second,
                "split writer target is missing or duplicated");
    }
    require(declarations == expected && writers == expected, "anonymous reads produced the wrong bit ranges");
    compare(*before.findGraph("top"), f.graph,
        {{{"clock", 0}}, {{"enable", 1}, {"data", 13}, {"clock", 1}},
         {{"clock", 0}}, {{"enable", 0}, {"data", 2}, {"clock", 1}},
         {{"enable", 1}, {"clock", 0}}, {{"clock", 1}}});
}

void stateWriterDemandRetry()
{
    using namespace wolvrix::lib;
    ingest::IngestRequest request;
    const auto root = std::filesystem::path(__FILE__).parent_path().parent_path().parent_path().parent_path();
    request.sources.push_back({ingest::SourceLanguage::Firrtl,
        root / "reference/gsim/test/post-dce-semantic-nodes.fir", "f32-split-retry"});
    request.firrtl.nodeAnnotations = true;
    request.firrtl.invalidPolicy = ingest::FirrtlInvalidPolicy::Zero;
    auto result = ingest::readSources(request);
    require(result.success(), "native state-writer-demand FIRRTL ingest failed");
    auto& design = *result.design;
    const auto execute = [&](const std::string& name) {
        std::string error;
        auto pass = makePass(name, {}, error);
        require(bool(pass), error);
        PassManager manager;
        manager.options().keepDeclaredSymbols = false;
        manager.addPass(std::move(pass));
        manager.addPass(std::make_unique<GrhVerifyPass>());
        PassDiagnostics diagnostics;
        const auto outcome = manager.run(design, diagnostics);
        if (!outcome.success)
            for (const auto& message : diagnostics.messages()) std::cerr << message.message << '\n';
        require(outcome.success, "state writer retry failed at " + name);
        return outcome.changed;
    };
    for (const std::string name : {"xmr-resolve", "hier-flatten", "comb-loop-elim", "split-static-array",
                                   "dead-code-elim", "expr-opt", "used-bits"}) execute(name);
    auto& graph = *design.findGraph("PostDceSemanticNodes");
    auto reference = design.clone();
    require(graph.semanticTree()->size() == 14, "smoke input inventory changed before split");
    const auto selected = graph.semanticTree()->findNode(graph.semanticTree()->root(), "selected");
    require(selected != 0, "smoke selected Node missing before split");
    const auto next = graph.semanticTree()->findNode(graph.semanticTree()->root(), "state$NEXT");
    const auto current = graph.semanticTree()->findNode(graph.semanticTree()->root(), "state");
    require(std::count_if(graph.semanticBoundaryUses().begin(), graph.semanticBoundaryUses().end(), [&](const auto& edge) {
        return edge.source == next && edge.kind == "state_update" && edge.user;
    }) == 1, "native smoke no longer exercises a writer-bound structural state edge");
    std::vector<OperationId> localControl;
    for (const auto operation : graph.semanticNodeOperations(next))
        if (operationEffect(graph, operation) == OpEffect::Pure) localControl.push_back(operation);
    require(execute("split-nodes"), "state writer retry performed no split");
    const auto* tree = graph.semanticTree();
    require(!tree->contains(selected) && tree->findNode(tree->root(), "selected$127_0") &&
            tree->findNode(tree->root(), "selected$255_128"),
        "whole writer removal did not revisit its original named producer");
    require(tree->size() == 17, "post-split smoke inventory differs from the GSIM 17-Node baseline");
    const auto verifyStateUpdates = [&]() {
        const auto snapshot = ::wolvrix::lib::transform::semanticConnections(graph);
        require(std::count_if(snapshot.connections.begin(), snapshot.connections.end(), [](const auto& connection) {
            return connection.kind == "state_update" && connection.resolved();
        }) == 2, "native smoke public snapshot lost its two resolved state updates");
        for (const auto& before : graph.semanticNodeBitSlices()) if (before.before == next) {
            const auto paired = std::find_if(graph.semanticNodeBitSlices().begin(), graph.semanticNodeBitSlices().end(),
                [&](const auto& after) {
                    return after.before == current && after.low == before.low && after.width == before.width;
                });
            require(paired != graph.semanticNodeBitSlices().end(), "native smoke next/current child ranges differ");
            require(std::any_of(snapshot.connections.begin(), snapshot.connections.end(), [&](const auto& connection) {
                return connection.kind == "state_update" && connection.source == before.after &&
                    connection.target == paired->after;
            }), "native smoke public state update does not connect matching next/current children");
            const auto members = graph.semanticNodeOperations(before.after);
            const auto declarations = graph.semanticNodeOperations(paired->after);
            const auto selectedChild = std::find_if(graph.semanticNodeBitSlices().begin(), graph.semanticNodeBitSlices().end(),
                [&](const auto& relation) {
                    return relation.before == selected && relation.low == before.low && relation.width == before.width;
                });
            require(selectedChild != graph.semanticNodeBitSlices().end(), "native smoke selected/state child ranges differ");
            std::size_t dataSources = 0;
            for (const auto& connection : snapshot.connections)
                if (connection.target == before.after && connection.kind == "dependency" &&
                    connection.source != graph.valueSemanticIds(graph.inputPortValue("clock")).front()) {
                    require(connection.source == selectedChild->after,
                        "native smoke next child retained the opposite selected-child dependency");
                    ++dataSources;
                }
            require(dataSources == 1 && std::none_of(members.begin(), members.end(), [&](const auto operation) {
                return graph.opKind(operation) == ::wolvrix::lib::dialect::grh::op::concat;
            }), "native smoke next child retained a semantically unused whole reconstruction");
            require(std::any_of(graph.semanticBoundaryUses().begin(), graph.semanticBoundaryUses().end(), [&](const auto& edge) {
                return edge.source == before.after && edge.target == paired->after && edge.kind == "state_update" &&
                    !edge.value && edge.operandIndex == std::numeric_limits<uint32_t>::max() && edge.user &&
                    graph.opKind(edge.user) == ::wolvrix::lib::dialect::grh::op::registerWritePort &&
                    std::find(members.begin(), members.end(), edge.user) != members.end() &&
                    std::any_of(declarations.begin(), declarations.end(), [&](const auto operation) {
                        return graph.opKind(operation) == ::wolvrix::lib::dialect::grh::op::registerDecl &&
                            ::wolvrix::lib::core::readAttribute<std::string>(graph, edge.user, "regSymbol") ==
                                graph.symbolText(graph.operationSymbol(operation));
                    });
            }), "native smoke structural update does not use its actual next-child writer");
        }
    };
    verifyStateUpdates();
    require(!localControl.empty(), "native smoke lost its original next-state enable implementation");
    for (const auto& relation : graph.semanticNodeBitSlices()) if (relation.before == next) {
        const auto operations = graph.semanticNodeOperations(relation.after);
        for (const auto operation : localControl)
            require(std::find(operations.begin(), operations.end(), operation) != operations.end(),
                "native smoke split next-state child lost its owned enable computation");
    }
    std::vector<std::map<std::string, uint64_t>> samples;
    for (uint64_t step = 0; step < 128; ++step)
        samples.push_back({{"clock", step % 2}, {"a", step * 137}, {"b", step * 929}});
    compare(*reference.findGraph("PostDceSemanticNodes"), graph, samples);
    execute("dead-code-elim");
    require(graph.semanticTree()->size() == 16, "post-DCE smoke inventory differs from the GSIM 16-Node baseline");
    verifyStateUpdates();
    compare(*reference.findGraph("PostDceSemanticNodes"), graph, samples);
    // Like GSIM, one invocation need not reconsider a producer whose
    // consumers acquired narrower references later in that invocation.
    execute("split-nodes");
    compare(*reference.findGraph("PostDceSemanticNodes"), graph, samples);
}

void rewrittenSharedParentWitnesses(bool explicitForward)
{
    Fixture f(true);
    const auto a = f.input("a", 8), b = f.input("b", 8);
    const auto shared = f.compute(::wolvrix::lib::dialect::grh::op::bitXor, f.type(8), std::array{a, b});
    const auto ownerA = f.own("A", shared), ownerB = f.own("B", shared);
    std::vector<std::pair<SemanticId, SemanticId>> targets;
    for (const auto owner : {ownerA, ownerB}) {
        const std::string name = owner == ownerA ? "useA" : "useB";
        const auto value = f.compute(::wolvrix::lib::dialect::grh::op::sliceStatic, f.type(6), std::array{shared});
        const auto user = f.graph.valueDef(value);
        f.graph.setAttr(user, "sliceStart", owner == ownerA ? int64_t(0) : int64_t(2));
        f.graph.setAttr(user, "sliceEnd", owner == ownerA ? int64_t(5) : int64_t(7));
        const auto target = f.own(name, value);
        f.graph.addSemanticBoundaryUse({owner, target, shared,
            explicitForward ? OperationId{} : user,
            explicitForward ? std::numeric_limits<uint32_t>::max() : 0, "data"});
        targets.emplace_back(target, owner);
        f.slice((name + "Low").c_str(), value, 0, 3);
        f.slice((name + "High").c_str(), value, 3, 3);
    }
    // Removed native rows remain tombstones in Graph's backing vector.
    const auto dead = f.own("unused", f.constant("1'b0"));
    f.graph.addSemanticBoundaryUse({dead, targets.back().first, shared, {},
        std::numeric_limits<uint32_t>::max(), "data"});
    f.graph.eraseSemanticNode(dead);
    for (const auto source : {ownerA, ownerB}) {
        const std::string suffix = source == ownerA ? "A" : "B";
        f.slice(("sourcePrefix" + suffix).c_str(), shared, 0, 2, source);
        f.slice(("sourceMiddle" + suffix).c_str(), shared, 2, 4, source);
        f.slice(("sourceSuffix" + suffix).c_str(), shared, 6, 2, source);
    }
    auto reference = f.design.clone();
    run(f);
    for (const auto& [parent, expected] : targets) {
        std::size_t count = 0;
        for (const auto& child : f.graph.semanticNodeBitSlices()) if (child.before == parent)
            for (const auto& edge : f.graph.semanticBoundaryUsesForNode(child.after))
                for (const auto& source : f.graph.semanticNodeBitSlices())
                    if (edge.source == source.after && (source.before == ownerA || source.before == ownerB)) {
                        require(source.before == expected,
                            "rewritten shared consumer lost its original selected parent witness");
                        ++count;
                    }
        require(count >= 2, "rewritten shared consumer lost incoming source witnesses after source splitting");
    }
    std::vector<std::map<std::string, uint64_t>> samples;
    for (uint64_t bits = 0; bits < 256; ++bits) samples.push_back({{"a", bits}, {"b", bits * 173}});
    compare(*reference.findGraph("top"), f.graph, samples);
    run(f, true);
    compare(*reference.findGraph("top"), f.graph, samples);
}

void sharedParentRetirementPoolGrowth()
{
    Fixture f(true);
    const auto input = f.input("input", 8);
    const auto shared = f.constant("8'ha5");
    const auto sharedOperation = f.graph.valueDef(shared);
    constexpr std::size_t parents = 128;
    std::vector<SemanticId> oldParents;
    for (std::size_t index = 0; index < parents; ++index) {
        const auto value = f.compute(::wolvrix::lib::dialect::grh::op::bitXor, f.type(8), std::array{input, shared});
        const auto name = "parent" + std::to_string(index);
        oldParents.push_back(f.own(name, value, {sharedOperation, f.graph.valueDef(value)}));
        f.slice((name + "Low").c_str(), value, 0, 4);
        f.slice((name + "High").c_str(), value, 4, 4);
    }
    const auto before = f.graph.payloadStats().semanticIds;
    run(f);
    const auto growth = f.graph.payloadStats().semanticIds - before;
    std::cerr << "shared-parent semantic pool growth: " << growth << '\n';
    require(growth < parents * 32,
        "retiring shared split parents grew the semantic pool quadratically");
    for (const auto parent : oldParents)
        require(!f.graph.semanticTree()->contains(parent), "shared split parent was not retired");
}

void parentOwnedWriterControlCone()
{
    Fixture f(true);
    const auto clock = f.input("clock", 1), enable = f.input("enable", 1), data = f.input("data", 8);
    const auto one = f.constant("1'b1");
    const auto guard = f.compute(::wolvrix::lib::dialect::grh::op::bitAnd, f.type(1), std::array{enable, one});
    const auto unrelated = f.own("unrelated", f.constant("1'b0"), {f.graph.valueDef(guard)});
    const auto declaration = f.graph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl, f.graph.internSymbol("state"));
    ::wolvrix::lib::dialect::grh::setStateLogicalType(f.graph, declaration, f.type(8));
    ::wolvrix::lib::dialect::grh::setStateInitSpec(f.graph, declaration, {{::wolvrix::lib::dialect::grh::InitKind::Constant, "8'h00"}});
    const auto read = f.compute(::wolvrix::lib::dialect::grh::op::registerReadPort, f.type(8), {});
    f.graph.setAttr(f.graph.valueDef(read), "regSymbol", std::string("state"));
    const auto current = f.own("state", read, {declaration, f.graph.valueDef(read)});
    const auto writer = f.graph.createOperation(::wolvrix::lib::dialect::grh::op::registerWritePort);
    for (const auto value : {guard, data, clock}) f.graph.addOperand(writer, value);
    f.graph.setAttr(writer, "regSymbol", std::string("state"));
    f.graph.setAttr(writer, "writerOrder", int64_t(0));
    f.graph.setAttr(writer, "eventEdge", std::vector<std::string>{"posedge"});
    auto& tree = *f.graph.semanticTree();
    const auto next = f.graph.addSemanticNode({0, tree.root(), "state$next",
        {writer, f.graph.valueDef(guard), f.graph.valueDef(one)}, {}});
    f.graph.addSemanticBoundaryUse({f.graph.valueSemanticIds(enable).front(), next, enable,
        f.graph.valueDef(guard), 0, "control"});
    f.graph.addSemanticBoundaryUse({f.graph.valueSemanticIds(data).front(), next, data, writer, 1, "data"});
    f.graph.addSemanticBoundaryUse({f.graph.valueSemanticIds(clock).front(), next, clock, writer, 2, "clock"});
    f.graph.addSemanticBoundaryUse({next, current, {}, {}, std::numeric_limits<uint32_t>::max(), "state_update"});
    f.slice("low", read, 0, 4);
    f.slice("high", read, 4, 4);
    auto reference = f.design.clone();
    run(f);
    std::size_t children = 0;
    for (const auto& relation : f.graph.semanticNodeBitSlices()) if (relation.before == next) {
        ++children;
        const auto operations = f.graph.semanticNodeOperations(relation.after);
        for (const auto original : {f.graph.valueDef(guard), f.graph.valueDef(one)})
            require(std::find(operations.begin(), operations.end(), original) != operations.end(),
                "split next-state child lost its original owned pure control cone");
        const auto incoming = f.graph.semanticBoundaryUsesForNode(relation.after);
        require(std::any_of(incoming.begin(), incoming.end(), [&](const SemanticBoundaryUse& edge) {
            return edge.source == f.graph.valueSemanticIds(enable).front() && edge.value == enable &&
                edge.user == f.graph.valueDef(guard) && edge.operandIndex == 0;
        }), "split next-state control cone lost its actual named enable source");
        require(std::none_of(incoming.begin(), incoming.end(), [&](const SemanticBoundaryUse& edge) {
            return edge.source == unrelated;
        }), "shared control operation invented an unrelated source Node dependency");
    }
    require(children == 2, "writer-control fixture did not split its next state");
    std::vector<std::map<std::string, uint64_t>> samples;
    for (uint64_t step = 0; step < 32; ++step)
        samples.push_back({{"clock", step % 2}, {"enable", step % 3 != 0}, {"data", step * 17}});
    compare(*reference.findGraph("top"), f.graph, samples);
    run(f, true);
    compare(*reference.findGraph("top"), f.graph, samples);
}

void parentOwnedFullExpressionCone()
{
    Fixture f(true);
    const auto a = f.input("a", 8), b = f.input("b", 8);
    auto signedType = f.type(8);
    signedType.isSigned = true;
    const auto product = f.compute(::wolvrix::lib::dialect::grh::op::mul, signedType, std::array{a, b});
    const auto productOperation = f.graph.valueDef(product);
    const auto source = f.compute(::wolvrix::lib::dialect::grh::op::assign, f.type(8), std::array{product});
    const auto parent = f.own("product", source, {productOperation, f.graph.valueDef(source)});
    for (std::size_t slot = 0; slot < 2; ++slot) {
        const auto value = slot == 0 ? a : b;
        f.graph.addSemanticBoundaryUse({f.graph.valueSemanticIds(value).front(), parent, value,
            productOperation, static_cast<uint32_t>(slot), "data"});
    }
    f.slice("low", source, 0, 4);
    f.slice("high", source, 4, 4);
    auto reference = f.design.clone();
    run(f);
    for (const auto& relation : f.graph.semanticNodeBitSlices()) if (relation.before == parent) {
        const auto operations = f.graph.semanticNodeOperations(relation.after);
        require(std::find(operations.begin(), operations.end(), productOperation) != operations.end(),
            "full-expression projection lost its original owned pure computation");
        const auto incoming = f.graph.semanticBoundaryUsesForNode(relation.after);
        for (std::size_t slot = 0; slot < 2; ++slot) {
            const auto value = slot == 0 ? a : b;
            require(std::any_of(incoming.begin(), incoming.end(), [&](const SemanticBoundaryUse& edge) {
                return edge.source == f.graph.valueSemanticIds(value).front() && edge.value == value &&
                    edge.user == productOperation && edge.operandIndex == slot;
            }), "full-expression projection lost an actual source operand boundary");
        }
    }
    std::vector<std::map<std::string, uint64_t>> samples;
    for (uint64_t value = 0; value < 256; ++value)
        samples.push_back({{"a", value}, {"b", value * 137}});
    compare(*reference.findGraph("top"), f.graph, samples);
    run(f, true);
    compare(*reference.findGraph("top"), f.graph, samples);
}

void forwardConsumerBoundaryTransport(bool explicitForward)
{
    Fixture f(true);
    const auto a = f.input("a", 8), b = f.input("b", 8);
    const auto source = f.graph.createValue(f.type(8));
    const auto sourceA = f.own("A", source), sourceB = f.own("B", source);
    const auto otherAnchor = f.constant("8'h5a");
    f.graph.addValueSemanticIds(otherAnchor, std::span<const SemanticId>(&sourceA, 1));
    std::vector<std::pair<SemanticId, SemanticId>> consumers;
    // Physical operation order need not be topological: named forward uses
    // can be processed before their producer acquires its own static demands.
    for (const auto selected : {sourceA, sourceB}) {
        const std::string name = selected == sourceA ? "useA" : "useB";
        const auto consumer = f.compute(::wolvrix::lib::dialect::grh::op::sliceStatic, f.type(6), std::array{source});
        const auto operation = f.graph.valueDef(consumer);
        f.graph.setAttr(operation, "sliceStart", selected == sourceA ? int64_t(0) : int64_t(2));
        f.graph.setAttr(operation, "sliceEnd", selected == sourceA ? int64_t(5) : int64_t(7));
        const auto owner = f.own(name, consumer);
        f.graph.addSemanticBoundaryUse({selected, owner, source,
            explicitForward ? OperationId{} : operation,
            explicitForward ? std::numeric_limits<uint32_t>::max() : 0, "data"});
        consumers.emplace_back(owner, selected);
        f.slice((name + "Low").c_str(), consumer, 0, 3);
        f.slice((name + "High").c_str(), consumer, 3, 3);
    }
    const auto producer = f.graph.createOperation(::wolvrix::lib::dialect::grh::op::bitXor);
    f.graph.addOperand(producer, a);
    f.graph.addOperand(producer, b);
    f.graph.addResult(producer, source);
    f.graph.addOpSemanticIds(producer, std::array{sourceA, sourceB});
    for (const auto owner : {sourceA, sourceB})
        for (std::size_t slot = 0; slot < 2; ++slot) {
            const auto input = slot == 0 ? a : b;
            f.graph.addSemanticBoundaryUse({f.graph.valueSemanticIds(input).front(), owner, input,
                producer, static_cast<uint32_t>(slot), "data"});
        }
    for (const auto owner : {sourceA, sourceB}) {
        const std::string suffix = owner == sourceA ? "A" : "B";
        f.slice(("sourcePrefix" + suffix).c_str(), source, 0, 2, owner);
        f.slice(("sourceMiddle" + suffix).c_str(), source, 2, 4, owner);
        f.slice(("sourceSuffix" + suffix).c_str(), source, 6, 2, owner);
    }
    auto reference = f.design.clone();
    run(f);
    require(f.graph.semanticTree()->contains(sourceA) && !f.graph.semanticTree()->contains(sourceB),
        "forward fixture did not retain only the multi-anchor source identity");
    for (const auto& [parent, expected] : consumers) {
        std::size_t incoming = 0;
        for (const auto& child : f.graph.semanticNodeBitSlices()) if (child.before == parent)
            for (const auto& edge : f.graph.semanticBoundaryUsesForNode(child.after)) {
                bool sourceMatches = edge.source == expected;
                for (const auto& original : f.graph.semanticNodeBitSlices())
                    if (original.after == edge.source) sourceMatches = original.before == expected;
                require(sourceMatches, "forward consumer transport guessed the other shared-value source identity");
                require(!edge.user || edge.operandIndex == std::numeric_limits<uint32_t>::max() ||
                    f.graph.opOperands(edge.user)[edge.operandIndex] == edge.value,
                    "forward consumer transport restored an obsolete operand witness");
                ++incoming;
            }
        require(incoming >= 2, "forward consumer transport silently discarded its source edges");
    }
    std::vector<std::map<std::string, uint64_t>> samples;
    for (uint64_t value = 0; value < 256; ++value)
        samples.push_back({{"a", value}, {"b", value * 137}});
    compare(*reference.findGraph("top"), f.graph, samples);
    run(f, true);
    compare(*reference.findGraph("top"), f.graph, samples);
}

void gsimScalarCutPolicy()
{
    Fixture f(true);
    f.staticReaders = 1;
    const auto a = f.input("a", 256), b = f.input("b", 256), c = f.input("c", 256);
    const auto high = f.input("high", 128), low = f.input("low", 128);
    const auto d = f.input("d", 64), e = f.input("e", 64);
    f.graph.setMetadata("firrtl.semanticPortNames", std::vector<std::string>{"a", "b", "c", "high", "low", "d", "e"});
    std::vector<int64_t> portNodes;
    for (const auto value : {a, b, c, high, low, d, e})
        portNodes.push_back(f.graph.valueSemanticIds(value).front());
    f.graph.setMetadata("firrtl.semanticPortNodes", std::move(portNodes));
    const auto mixed = f.compute(::wolvrix::lib::dialect::grh::op::bitXor, f.type(256), std::array{a, b});
    const auto producer = f.compute(::wolvrix::lib::dialect::grh::op::concat, f.type(256), std::array{high, low});
    const auto small = f.compute(::wolvrix::lib::dialect::grh::op::bitXor, f.type(64), std::array{d, e});
    const auto mixedNode = f.own("mixed", mixed), producerNode = f.own("producer", producer);
    const auto smallNode = f.own("small", small);
    for (const auto input : {a, b})
        f.graph.addSemanticBoundaryUse({f.graph.valueSemanticIds(input).front(), mixedNode, input, {},
            std::numeric_limits<uint32_t>::max(), "data"});
    for (const auto input : {high, low})
        f.graph.addSemanticBoundaryUse({f.graph.valueSemanticIds(input).front(), producerNode, input, {},
            std::numeric_limits<uint32_t>::max(), "data"});
    f.bind(mixed);
    f.bind(producer);
    for (const auto value : {mixed, producer}) {
        const auto eq = f.compute(::wolvrix::lib::dialect::grh::op::eq, f.type(1), std::array{value, c});
        const std::string name = value == mixed ? "mixedWholeEq" : "producerWholeEq";
        const auto consumer = f.own(name, eq);
        const auto parent = value == mixed ? mixedNode : producerNode;
        f.graph.addSemanticBoundaryUse({parent, consumer, value, {}, std::numeric_limits<uint32_t>::max(), "data"});
        f.graph.addSemanticBoundaryUse({f.graph.valueSemanticIds(c).front(), consumer, c, {},
            std::numeric_limits<uint32_t>::max(), "data"});
        f.graph.bindOutputPort(name, eq);
    }
    f.slice("mixedLow", mixed, 0, 128);
    f.slice("mixedHigh", mixed, 128, 128);
    f.slice("smallLow", small, 0, 32);
    f.slice("smallHigh", small, 32, 32);
    auto reference = f.design.clone();
    run(f);
    const auto* tree = f.graph.semanticTree();
    for (const auto parent : {mixedNode, producerNode}) {
        require(!tree->contains(parent), "GSIM-profitable whole-use producer was not split");
        std::vector<std::pair<int64_t, int64_t>> slices;
        for (const auto& slice : f.graph.semanticNodeBitSlices()) if (slice.before == parent)
            slices.emplace_back(slice.low, slice.width);
        require(slices == std::vector<std::pair<int64_t, int64_t>>{{0, 128}, {128, 128}},
            "GSIM B/C/delta selected different profitable 128-bit cuts");
    }
    for (const auto& relation : f.graph.semanticNodeBitSlices()) if (relation.before == mixedNode) {
        const auto operations = f.graph.semanticNodeOperations(relation.after);
        for (const auto anchor : f.graph.semanticNodeAnchors(relation.after))
            for (const auto operand : f.graph.opOperands(f.graph.valueDef(anchor))) {
                const auto projection = f.graph.valueDef(operand);
                require(projection && f.graph.opKind(projection) == ::wolvrix::lib::dialect::grh::op::sliceStatic &&
                    std::find(operations.begin(), operations.end(), projection) != operations.end(),
                    "split bitwise child omitted the actual source projection operation");
            }
        for (const auto& edge : f.graph.semanticBoundaryUsesForNode(relation.after))
            require((edge.value == a || edge.value == b) && edge.user &&
                f.graph.opKind(edge.user) == ::wolvrix::lib::dialect::grh::op::sliceStatic,
                "split bitwise child moved its source boundary after the native projection");
    }
    require(tree->contains(smallNode) && std::none_of(f.graph.semanticNodeBitSlices().begin(),
        f.graph.semanticNodeBitSlices().end(), [&](const auto& slice) { return slice.before == smallNode; }),
        "GSIM cost-rejected 32-bit cut was still split");
    std::size_t wholeRebuilds = 0;
    for (const auto name : {"mixedWholeEq", "producerWholeEq"}) {
        const auto value = f.graph.outputPorts()[name == std::string_view("mixedWholeEq") ? 0 : 1].value;
        const auto operand = f.graph.opOperands(f.graph.valueDef(value)).front();
        require(f.graph.opKind(f.graph.valueDef(operand)) == ::wolvrix::lib::dialect::grh::op::concat,
            "whole consumer did not read a real Concat of split children");
        const auto owner = tree->findNode(tree->root(), name);
        const auto operations = f.graph.semanticNodeOperations(owner);
        require(std::find(operations.begin(), operations.end(), f.graph.valueDef(operand)) != operations.end(),
            "whole reconstruction Concat is missing from its actual consumer Node");
        const auto incoming = f.graph.semanticBoundaryUsesForNode(owner);
        for (const auto piece : f.graph.opOperands(f.graph.valueDef(operand)))
            require(std::any_of(incoming.begin(), incoming.end(), [&](const auto& edge) {
                return edge.value == piece && edge.user == f.graph.valueDef(operand) &&
                    std::any_of(f.graph.semanticNodeBitSlices().begin(), f.graph.semanticNodeBitSlices().end(),
                        [&](const auto& relation) { return relation.after == edge.source &&
                            (relation.before == mixedNode || relation.before == producerNode); });
            }), "native forward source witness was not transported to the real whole-rebuild child slot");
        ++wholeRebuilds;
    }
    require(wholeRebuilds == 2, "missing whole-use reconstruction witnesses");
    const auto verifyWholeConnections = [&]() {
        const std::array targets{tree->findNode(tree->root(), "mixedWholeEq"),
            tree->findNode(tree->root(), "producerWholeEq")};
        std::vector<std::pair<SemanticId, SemanticId>> expected, actual;
        for (std::size_t index = 0; index < targets.size(); ++index) {
            expected.emplace_back(f.graph.valueSemanticIds(c).front(), targets[index]);
            for (const auto& relation : f.graph.semanticNodeBitSlices())
                if (relation.before == (index == 0 ? mixedNode : producerNode))
                    expected.emplace_back(relation.after, targets[index]);
        }
        const auto snapshot = ::wolvrix::lib::transform::semanticConnections(f.graph, targets);
        require(snapshot.complete, "whole reconstruction public snapshot has an unresolved child endpoint");
        for (const auto& connection : snapshot.connections) {
            require(connection.resolved() && connection.kind == "dependency",
                "whole reconstruction public snapshot contains an unexpected connection");
            actual.emplace_back(*connection.source, connection.target);
        }
        std::sort(expected.begin(), expected.end());
        std::sort(actual.begin(), actual.end());
        require(actual == expected, "whole reconstruction public connections lost or guessed a split source alias");
    };
    verifyWholeConnections();
    std::vector<std::map<std::string, uint64_t>> samples;
    for (uint64_t value = 0; value < 128; ++value)
        samples.push_back({{"a", value * 137}, {"b", value * 929}, {"c", value * 137 ^ value * 929},
            {"high", value * 317}, {"low", value * 991}, {"d", value * 1531}, {"e", value * 677}});
    compare(*reference.findGraph("top"), f.graph, samples);
    run(f, true);
    for (const auto& relation : f.graph.semanticNodeBitSlices())
        if (relation.before == mixedNode || relation.before == producerNode)
            require(f.graph.semanticTree()->contains(relation.after),
                "DCE removed a split child still referenced by a real whole consumer");
    verifyWholeConnections();
    compare(*reference.findGraph("top"), f.graph, samples);
}

void namedOneBitConcatSource()
{
    Fixture f(true);
    const auto select = f.input("select", 1);
    const auto a = f.input("a", 1), b = f.input("b", 1), low = f.input("low", 63);
    const auto mux = f.compute(::wolvrix::lib::dialect::grh::op::mux, f.type(1), std::array{select, a, b});
    const auto bit = f.compute(::wolvrix::lib::dialect::grh::op::assign, f.type(1), std::array{mux});
    const auto bitNode = f.own("bit", bit, {f.graph.valueDef(mux), f.graph.valueDef(bit)});
    const auto packed = f.compute(::wolvrix::lib::dialect::grh::op::concat, f.type(64), std::array{bit, low});
    const auto parent = f.own("packed", packed);
    f.graph.addSemanticBoundaryUse({bitNode, parent, bit, f.graph.valueDef(packed), 0, "data"});
    f.slice("high", packed, 63, 1);
    f.slice("payload", packed, 0, 63);
    run(f);

    const auto child = f.graph.semanticTree()->findNode(f.graph.semanticTree()->root(), "packed$63_63");
    require(child && !f.graph.semanticTree()->contains(parent), "concat did not create a sign-bit child");
    const auto anchor = f.graph.semanticNodeAnchors(child).front();
    const auto definition = f.graph.valueDef(anchor);
    require(f.graph.opKind(definition) == ::wolvrix::lib::dialect::grh::op::assign && f.graph.opOperands(definition).front() == bit,
        "split child did not keep a reference to its named one-bit producer");
    require(::wolvrix::lib::transform::singleSemanticRhsPredecessors(f.graph, std::array{child}) == std::vector{bitNode},
        "split child did not keep its one-bit source boundary");

    PassManager manager;
    manager.addPass(std::make_unique<AliasAnalysisPass>());
    PassDiagnostics diagnostics;
    require(manager.run(f.design, diagnostics).success && !f.graph.semanticTree()->contains(child) &&
        f.graph.semanticTree()->contains(bitNode) && f.graph.opKind(f.graph.valueDef(mux)) == ::wolvrix::lib::dialect::grh::op::mux,
        "alias-analysis did not retire the sign-bit child while keeping its named Mux");
}

void repeatedConcatChildWitnesses(bool slicedUsers, bool stateUsers = false, bool singleClock = false)
{
    Fixture f(true);
    if (singleClock) f.graph.setMetadata("grhsim.model", std::string("single-clock"));
    f.staticReaders = 1;
    const auto high = f.input("h", 128), comparison = f.input("c", 256);
    const auto clock = stateUsers ? f.input("clock", 1) : ValueId{};
    std::vector<std::string> inputNames{"h", "c"};
    std::vector<int64_t> inputNodes{f.graph.valueSemanticIds(high).front(), f.graph.valueSemanticIds(comparison).front()};
    if (stateUsers) {
        inputNames.push_back("clock");
        inputNodes.push_back(f.graph.valueSemanticIds(clock).front());
    }
    f.graph.setMetadata("firrtl.semanticPortNames", std::move(inputNames));
    f.graph.setMetadata("firrtl.semanticPortNodes", std::move(inputNodes));
    const auto producer = f.compute(::wolvrix::lib::dialect::grh::op::concat, f.type(256), std::array{high, high});
    const auto parent = f.own("producer", producer);
    f.bind(producer);
    f.graph.addSemanticBoundaryUse({f.graph.valueSemanticIds(high).front(), parent, high, {},
        std::numeric_limits<uint32_t>::max(), "data"});
    const auto equal = f.compute(::wolvrix::lib::dialect::grh::op::eq, f.type(1), std::array{producer, comparison});
    const auto target = f.own("wholeEq", equal);
    f.graph.addSemanticBoundaryUse({parent, target, producer, {}, std::numeric_limits<uint32_t>::max(), "data"});
    f.graph.addSemanticBoundaryUse({f.graph.valueSemanticIds(comparison).front(), target, comparison, {},
        std::numeric_limits<uint32_t>::max(), "data"});
    f.graph.bindOutputPort("out", equal);
    if (slicedUsers) {
        f.slice("low", producer, 0, 128);
        f.slice("high", producer, 128, 128);
    }
    SemanticId next = 0;
    if (stateUsers) {
        const auto declaration = f.graph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl, f.graph.internSymbol("state"));
        ::wolvrix::lib::dialect::grh::setStateLogicalType(f.graph, declaration, f.type(256));
        ::wolvrix::lib::dialect::grh::setStateInitSpec(f.graph, declaration, {{::wolvrix::lib::dialect::grh::InitKind::Constant, "256'b0"}});
        const auto read = f.compute(::wolvrix::lib::dialect::grh::op::registerReadPort, f.type(256), {});
        f.graph.setAttr(f.graph.valueDef(read), "regSymbol", std::string("state"));
        const auto current = f.own("state", read, {declaration, f.graph.valueDef(read)});
        const auto enable = f.constant("1'b1");
        const auto writer = f.graph.createOperation(::wolvrix::lib::dialect::grh::op::registerWritePort);
        for (const auto value : {enable, producer, clock}) f.graph.addOperand(writer, value);
        f.graph.setAttr(writer, "regSymbol", std::string("state"));
        f.graph.setAttr(writer, "writerOrder", int64_t(0));
        f.graph.setAttr(writer, "eventEdge", std::vector<std::string>{"posedge"});
        next = f.graph.addSemanticNode({0, f.graph.semanticTree()->root(), "state$NEXT", {f.graph.valueDef(enable), writer}, {}});
        f.graph.addSemanticBoundaryUse({parent, next, producer, {}, std::numeric_limits<uint32_t>::max(), "data"});
        f.graph.addSemanticBoundaryUse({f.graph.valueSemanticIds(clock).front(), next, clock, writer, 2, "clock"});
        f.graph.addSemanticBoundaryUse({next, current, {}, writer, std::numeric_limits<uint32_t>::max(), "state_update"});
        f.slice("regLow", read, 0, 128);
        f.slice("regHigh", read, 128, 128);
    }
    auto reference = f.design.clone();
    run(f);
    const auto verify = [&]() {
        const auto rebuild = f.graph.valueDef(f.graph.opOperands(f.graph.valueDef(equal)).front());
        require(f.graph.opKind(rebuild) == ::wolvrix::lib::dialect::grh::op::concat,
            "repeated source did not create a whole reconstruction");
        std::vector<SemanticId> children;
        for (const auto& relation : f.graph.semanticNodeBitSlices()) if (relation.before == parent) {
            children.push_back(relation.after);
            require(f.graph.semanticTree()->contains(relation.after) &&
                f.graph.semanticNodeAnchors(relation.after).front() == high,
                "repeated source child lost its independent shared-value identity");
            const uint32_t expectedSlot = relation.low == 0 ? 1 : 0;
            const auto incoming = f.graph.semanticBoundaryUsesForNode(target);
            require(std::count_if(incoming.begin(), incoming.end(), [&](const auto& edge) {
                return edge.source == relation.after && edge.user == rebuild;
            }) == 1 && std::any_of(incoming.begin(), incoming.end(), [&](const auto& edge) {
                return edge.source == relation.after && edge.user == rebuild && edge.operandIndex == expectedSlot;
            }), "same-value siblings were assigned to both reconstruction operand slots");
            if (slicedUsers) {
                const auto* tree = f.graph.semanticTree();
                const std::array projection{tree->findNode(tree->root(), relation.low == 0 ? "low" : "high")};
                const auto connections = ::wolvrix::lib::transform::semanticConnections(f.graph, projection);
                require(connections.complete && connections.connections.size() == 1 &&
                    connections.connections.front().source == relation.after,
                    "direct repeated-source projection selected the other same-value sibling");
            }
            if (stateUsers) {
                const auto stateChild = std::find_if(f.graph.semanticNodeBitSlices().begin(), f.graph.semanticNodeBitSlices().end(),
                    [&](const auto& state) {
                        return state.before == next && state.low == relation.low && state.width == relation.width;
                    });
                require(stateChild != f.graph.semanticNodeBitSlices().end(), "repeated source did not split the matching state child");
                const std::array stateTarget{stateChild->after};
                const auto connections = ::wolvrix::lib::transform::semanticConnections(f.graph, stateTarget);
                require(connections.complete && connections.connections.size() == 2 &&
                    std::all_of(connections.connections.begin(), connections.connections.end(), [&](const auto& connection) {
                        return connection.resolved() && connection.kind == "dependency" &&
                            (connection.source == relation.after || connection.source == f.graph.valueSemanticIds(clock).front());
                    }), "state projection confused independent same-value source siblings");
                const auto members = f.graph.semanticNodeOperations(stateChild->after);
                if (singleClock) {
                    require(f.graph.semanticNodeAnchors(stateChild->after).empty(),
                        "single-clock write child claimed the shared combinational RHS anchor");
                    require(std::any_of(members.begin(), members.end(), [&](const auto operation) {
                        return f.graph.opKind(operation) == ::wolvrix::lib::dialect::grh::op::registerWritePort;
                    }), "single-clock write child lost its register write operation");
                }
                require(std::none_of(members.begin(), members.end(), [&](const auto operation) {
                    return f.graph.opKind(operation) == ::wolvrix::lib::dialect::grh::op::concat;
                }), "repeated source state child retained the whole reconstruction");
            }
        }
        require(children.size() == 2, "profitable repeated-source producer did not split into two children");
        const std::array targets{target};
        const auto snapshot = ::wolvrix::lib::transform::semanticConnections(f.graph, targets);
        require(snapshot.complete && snapshot.connections.size() == 3 &&
            std::all_of(snapshot.connections.begin(), snapshot.connections.end(), [](const auto& connection) {
                return connection.resolved() && connection.kind == "dependency";
            }), "same-value siblings made the public whole-user boundary ambiguous");
    };
    verify();
    run(f, true);
    verify();
    std::vector<std::map<std::string, uint64_t>> samples;
    for (uint64_t value = 0; value < 128; ++value)
        samples.push_back({{"h", value * 137}, {"c", value * 929}, {"clock", value % 2}});
    compare(*reference.findGraph("top"), f.graph, samples);
}

void coanchorArrayStaticAndDynamic(bool unknownPayload)
{
    Fixture f(true);
    f.staticReaders = 1;
    const auto base = f.input("base", 16, {2}), index = f.input("index", 2);
    const auto payload = unknownPayload ? f.constant("8'bxz10z101") : f.input("payload", 8);
    const auto payloadNode = unknownPayload ? f.own("payload", payload) : f.graph.valueSemanticIds(payload).front();
    std::vector<std::string> inputNames;
    std::vector<int64_t> inputNodes;
    for (const auto& port : f.graph.inputPorts()) {
        inputNames.push_back(port.name);
        inputNodes.push_back(f.graph.valueSemanticIds(port.value).front());
    }
    f.graph.setMetadata("firrtl.semanticPortNames", std::move(inputNames));
    f.graph.setMetadata("firrtl.semanticPortNodes", std::move(inputNodes));
    const auto one = f.constant("1'b1"), zero = f.constant("1'b0");
    const auto updated = ::wolvrix::lib::dialect::grh::createCombArrayUpdate(f.graph, base, std::array{
        ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{one, std::array{zero}, payload},
        ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{one, std::array{one}, payload}});
    const auto sourceA = f.own("A", updated), sourceB = f.own("B", updated);
    f.bind(updated);
    const auto update = f.graph.valueDef(updated);
    for (const auto owner : {sourceA, sourceB}) {
        f.graph.addSemanticBoundaryUse({f.graph.valueSemanticIds(base).front(), owner, base, update, 0, "data"});
        for (const uint32_t slot : {3u, 6u})
            f.graph.addSemanticBoundaryUse({payloadNode, owner, payload, update, slot, "data"});
    }
    const auto low = f.slice("low", updated, 0, 8, sourceA);
    const auto high = f.slice("high", updated, 8, 8, sourceA);
    const auto dynamic = f.compute(::wolvrix::lib::dialect::grh::op::sliceArray, f.type(8), std::array{updated, index});
    const auto dynamicNode = f.own("dynamic", dynamic);
    const auto dynamicOp = f.graph.valueDef(dynamic);
    f.graph.addSemanticBoundaryUse({sourceB, dynamicNode, updated, dynamicOp, 0, "data"});
    f.graph.addSemanticBoundaryUse({f.graph.valueSemanticIds(index).front(), dynamicNode, index, dynamicOp, 1, "data"});
    f.graph.bindOutputPort("dynamic", dynamic);
    require(f.graph.validateSemanticTree().empty() && ::wolvrix::lib::transform::semanticConnections(f.graph).complete,
        "co-anchor array fixture lacks complete native source evidence");
    auto reference = f.design.clone();
    run(f);
    const auto verify = [&]() {
        const auto* tree = f.graph.semanticTree();
        require(!tree->contains(sourceA) && tree->contains(sourceB),
            "the other alias's dynamic reader blocked an independently known static array projection");
        require(f.graph.opKind(update) == ::wolvrix::lib::dialect::grh::op::combArrayUpdate &&
            f.graph.opOperands(dynamicOp).front() == updated && f.graph.semanticNodeAnchors(sourceB).front() == updated,
            "static A projection changed B's dynamic array source");
        std::size_t children = 0;
        for (const auto& relation : f.graph.semanticNodeBitSlices()) if (relation.before == sourceA) {
            ++children;
            require(tree->contains(relation.after) && relation.width == 8 &&
                f.graph.semanticNodeAnchors(relation.after).front() == payload,
                "same-value array child lost its independent source geometry or identity");
            const auto value = relation.low == 0 ? low : high;
            const auto target = tree->findNode(tree->root(), relation.low == 0 ? "low" : "high");
            const std::array targets{target};
            const auto connections = ::wolvrix::lib::transform::semanticConnections(f.graph, targets);
            require(connections.complete && connections.connections.size() == 1 &&
                connections.connections.front().source == relation.after,
                "same-value array child selected its sibling at a static consumer slot");
            const auto rows = f.graph.semanticBoundaryUsesForNode(target);
            require(std::count_if(rows.begin(), rows.end(), [&](const auto& row) {
                return row.source == relation.after && row.value == payload &&
                    row.user == f.graph.valueDef(value) && row.operandIndex == 0;
            }) == 1, "array child lost its actual static consumer slot witness");
        }
        require(children == 2, "static co-anchor array projection has incomplete child coverage");
        const std::array targets{dynamicNode};
        const auto connections = ::wolvrix::lib::transform::semanticConnections(f.graph, targets);
        require(connections.complete && connections.connections.size() == 2 &&
            std::any_of(connections.connections.begin(), connections.connections.end(), [&](const auto& connection) {
                return connection.source == sourceB;
            }), "dynamic consumer no longer selects the exact retained B identity");
    };
    verify();
    std::vector<std::map<std::string, uint64_t>> samples;
    for (uint64_t value = 0; value < 64; ++value)
        samples.push_back({{"base", value * 159}, {"payload", value * 137}, {"index", value % 4}});
    compare(*reference.findGraph("top"), f.graph, samples);
    run(f, true);
    verify();
    compare(*reference.findGraph("top"), f.graph, samples);
}

void opaqueProducerDoesNotExpandFanIn()
{
    Fixture f(true);
    f.staticReaders = 1;
    const auto input = f.input("input", 256), other = f.input("other", 256);
    auto value = input;
    std::vector<OperationId> members;
    for (std::size_t depth = 0; depth < 1024; ++depth) {
        value = f.compute(::wolvrix::lib::dialect::grh::op::assign, f.type(256), std::array{value});
        members.push_back(f.graph.valueDef(value));
    }
    value = f.compute(::wolvrix::lib::dialect::grh::op::add, f.type(256), std::array{value, other});
    members.push_back(f.graph.valueDef(value));
    const auto parent = f.own("sum", value, members);
    f.graph.addSemanticBoundaryUse({f.graph.valueSemanticIds(input).front(), parent, input, members.front(), 0, "data"});
    f.graph.addSemanticBoundaryUse({f.graph.valueSemanticIds(other).front(), parent, other, members.back(), 1, "data"});
    f.slice("low", value, 0, 128);
    f.slice("high", value, 128, 128);
    auto reference = f.design.clone();
    std::string summary;
    run(f, false, &summary);
    require(!f.graph.semanticTree()->contains(parent), "opaque arithmetic producer lost its profitable cut");
    std::size_t children = 0;
    for (const auto& relation : f.graph.semanticNodeBitSlices()) if (relation.before == parent) {
        ++children;
        require(relation.width == 128 && (relation.low == 0 || relation.low == 128),
            "opaque producer shortcut changed the actual cut geometry");
        const std::array targets{relation.after};
        const auto connections = ::wolvrix::lib::transform::semanticConnections(f.graph, targets);
        require(connections.complete && connections.connections.size() == 2 &&
            std::all_of(connections.connections.begin(), connections.connections.end(), [&](const auto& connection) {
                return connection.source == f.graph.valueSemanticIds(input).front() ||
                    connection.source == f.graph.valueSemanticIds(other).front();
            }), "opaque producer shortcut lost its real input source witnesses");
    }
    require(children == 2, "opaque producer split has incomplete static demand coverage");
    std::vector<std::map<std::string, uint64_t>> samples;
    for (uint64_t value = 0; value < 32; ++value)
        samples.push_back({{"input", value * 137}, {"other", value * 929}});
    compare(*reference.findGraph("top"), f.graph, samples);
    const std::string counter = "producer-component-visits=";
    const auto position = summary.find(counter);
    require(position != std::string::npos, "split summary omitted deterministic producer inference work");
    const auto visits = std::stoull(summary.substr(position + counter.size()));
    std::cerr << "opaque producer component visits: " << visits << '\n';
    require(visits == 1, "opaque producer analysis expanded an irrelevant deep operand cone");
}

void anonymousHelperKeepsAliasWitness()
{
    Fixture f(true);
    const auto source = f.input("A", 64);
    const auto aliasA = f.graph.valueSemanticIds(source).front(), aliasB = f.own("B", source);
    const auto forwarded = f.compute(::wolvrix::lib::dialect::grh::op::assign, f.type(64), std::array{source});
    const auto bit = f.compute(::wolvrix::lib::dialect::grh::op::sliceStatic, f.type(1), std::array{forwarded});
    f.graph.setAttr(f.graph.valueDef(bit), "sliceStart", int64_t(0));
    f.graph.setAttr(f.graph.valueDef(bit), "sliceEnd", int64_t(0));
    const auto result = f.compute(::wolvrix::lib::dialect::grh::op::assign, f.type(1), std::array{bit});
    const auto consumer = f.own("result", result,
        {f.graph.valueDef(forwarded), f.graph.valueDef(bit), f.graph.valueDef(result)});
    f.graph.addSemanticBoundaryUse({aliasB, consumer, source, f.graph.valueDef(forwarded), 0, "data"});
    f.graph.bindOutputPort("out", result);
    auto reference = f.design.clone();
    run(f);
    require(f.graph.opKind(f.graph.valueDef(bit)) == ::wolvrix::lib::dialect::grh::op::sliceStatic &&
            f.graph.opOperands(f.graph.valueDef(forwarded)).front() == source,
        "anonymous helper was optimized as a separate logical Node");
    const auto incoming = f.graph.semanticBoundaryUsesForNode(consumer);
    require(incoming.size() == 1 && incoming.front().source == aliasB && incoming.front().source != aliasA &&
            incoming.front().value == source && incoming.front().user == f.graph.valueDef(forwarded),
        "anonymous forwarding helper lost its exact original alias witness");
    std::vector<std::map<std::string, uint64_t>> samples;
    for (uint64_t value = 0; value < 128; ++value) samples.push_back({{"A", value}});
    compare(*reference.findGraph("top"), f.graph, samples);
}

void projectedBoundarySelectsSharedAlias()
{
    Fixture f(true);
    const auto input = f.input("input", 50);
    const auto expected = f.input("expected", 50);
    const auto source = f.compute(::wolvrix::lib::dialect::grh::op::assign, f.type(50), std::array{input});
    const auto producer = f.own("producer", source);
    const auto wire = f.graph.addSemanticNode({0, f.graph.semanticTree()->root(), "wire", {}, {source}});
    f.graph.addSemanticBoundaryUse({producer, wire, source, {}, std::numeric_limits<uint32_t>::max(), "data"});

    const auto equal = f.compute(::wolvrix::lib::dialect::grh::op::eq, f.type(1), std::array{source, expected});
    const auto wholeUser = f.own("whole", equal);
    const auto equalOp = f.graph.valueDef(equal);
    f.graph.addSemanticBoundaryUse({producer, wholeUser, source, equalOp, 0, "data"});
    f.graph.bindOutputPort("whole", equal);

    struct Reader { OperationId slice; SemanticId owner; };
    const auto addReader = [&](int32_t low, int32_t width, const std::string& name, bool bitSeven = false) {
        const auto projected = f.compute(::wolvrix::lib::dialect::grh::op::sliceStatic, f.type(width), std::array{source});
        const auto slice = f.graph.valueDef(projected);
        f.graph.setAttr(slice, "sliceStart", int64_t(low));
        f.graph.setAttr(slice, "sliceEnd", int64_t(low + width - 1));
        const auto local = f.compute(::wolvrix::lib::dialect::grh::op::assign, f.type(width), std::array{projected});
        const auto assign = f.graph.valueDef(local);
        ValueId result = local;
        std::vector<OperationId> members{slice, assign};
        if (bitSeven) {
            result = f.compute(::wolvrix::lib::dialect::grh::op::sliceStatic, f.type(1), std::array{local});
            const auto select = f.graph.valueDef(result);
            f.graph.setAttr(select, "sliceStart", int64_t(7));
            f.graph.setAttr(select, "sliceEnd", int64_t(7));
            members.push_back(select);
        }
        const auto owner = f.own(name, result, members);
        // UsedBits attaches the source name to the projected value at the Assign slot.
        f.graph.addSemanticBoundaryUse({wire, owner, projected, assign, 0, "data"});
        f.graph.bindOutputPort(name, result);
        return Reader{slice, owner};
    };
    const auto low = addReader(0, 7, "low");
    const auto bitSeven = addReader(0, 8, "bitSeven", true);
    const auto high = addReader(7, 43, "high");
    addReader(7, 43, "highAgain");
    for (int index = 1; index < 37; ++index) addReader(0, 8, "bitSeven" + std::to_string(index), true);

    auto reference = f.design.clone();
    run(f);
    require(!f.graph.semanticTree()->contains(wire) && f.graph.semanticTree()->contains(producer),
        "projection result boundary did not select the original wire alias");
    const auto wholeEdges = f.graph.semanticBoundaryUsesForNode(wholeUser);
    require(f.graph.opOperands(equalOp).front() == source && wholeEdges.size() == 1 &&
            wholeEdges.front() == SemanticBoundaryUse{producer, wholeUser, source, equalOp, 0, "data"},
        "retiring a projected alias changed the independent whole-value reader");

    std::map<int64_t, std::pair<int64_t, SemanticId>> children;
    for (const auto& relation : f.graph.semanticNodeBitSlices())
        if (relation.before == wire) children.emplace(relation.low, std::pair{relation.width, relation.after});
    require(children.size() == 3 && children.contains(0) && children.at(0).first == 7 &&
            children.contains(7) && children.at(7).first == 1 && children.contains(8) && children.at(8).first == 42,
        "projection result boundaries changed the expected bit ranges");
    const auto lowChild = children.at(0).second;
    const auto lowValue = f.graph.semanticNodeAnchors(lowChild).front();
    require(f.graph.opKind(low.slice) == ::wolvrix::lib::dialect::grh::op::assign && f.graph.opOperands(low.slice).front() == lowValue,
        "the original low-bit projection did not forward the split value");

    const auto checkReaders = [&](Reader reader, std::set<SemanticId> sources) {
        const std::array targets{reader.owner};
        const auto connections = ::wolvrix::lib::transform::semanticConnections(f.graph, targets);
        require(connections.complete, "rewritten projection references are incomplete");
        for (const auto& edge : connections.connections)
            require(edge.resolved() && edge.kind == "dependency" && sources.erase(*edge.source) == 1,
                "rewritten projection selected an unexpected source");
        require(sources.empty(), "rewritten projection lost a split source");
    };
    checkReaders(low, {lowChild});
    checkReaders(bitSeven, {lowChild, children.at(7).second});
    checkReaders(high, {children.at(7).second, children.at(8).second});
    compare(*reference.findGraph("top"), f.graph, {
        {{"input", 0}, {"expected", 0}},
        {{"input", 0x1de45cb7890abULL}, {"expected", 0x1de45cb7890abULL}},
        {{"input", 0x2fb9876aaaa80ULL}, {"expected", 0x2fb9876aaaa00ULL}}
    });
}

void independentCoanchorCosts(bool reverse, bool sharedWhole = false, bool distinctWholeConsumers = false)
{
    Fixture f(true);
    f.staticReaders = 1;
    const auto a = f.input("a", 256), b = f.input("b", 256), c = f.input("c", 256);
    const auto source = f.compute(::wolvrix::lib::dialect::grh::op::bitXor, f.type(256), std::array{a, b});
    const auto first = f.own(reverse ? "B" : "A", source);
    const auto second = f.own(reverse ? "A" : "B", source);
    const auto ownerA = reverse ? second : first, ownerB = reverse ? first : second;
    const auto ownerC = sharedWhole ? f.own("C", source) : SemanticId{};
    f.slice("low", source, 0, 128, ownerA);
    f.slice("high", source, 128, 128, ownerA);
    const auto eq = f.compute(::wolvrix::lib::dialect::grh::op::eq, f.type(1), std::array{source, c});
    const auto consumer = f.own("wholeEq", eq);
    f.graph.addSemanticBoundaryUse({ownerB, consumer, source, f.graph.valueDef(eq), 0, "data"});
    const auto consumerC = ownerC && distinctWholeConsumers ? f.own("wholeEqC", eq) : consumer;
    if (ownerC) f.graph.addSemanticBoundaryUse({ownerC, consumerC, source, f.graph.valueDef(eq), 0, "data"});
    f.graph.bindOutputPort("eq", eq);
    if (ownerC && distinctWholeConsumers) f.graph.bindOutputPort("eqC", eq);
    auto reference = f.design.clone();
    run(f);
    const auto* tree = f.graph.semanticTree();
    require(!tree->contains(ownerA) && tree->contains(ownerB) && (!ownerC || tree->contains(ownerC)),
        "shared physical anchor merged independent logical Node cut costs");
    require(f.graph.opOperands(f.graph.valueDef(eq)).front() == source,
        "splitting A retargeted B's independent whole reference");
    const auto operations = f.graph.semanticNodeOperations(ownerB);
    require(std::find(operations.begin(), operations.end(), f.graph.valueDef(source)) != operations.end(),
        "retiring A removed B's shared original implementation");
    const auto incoming = f.graph.semanticBoundaryUsesForNode(consumer);
    require(std::count_if(incoming.begin(), incoming.end(), [&](const auto& edge) {
        return edge.source == ownerB && edge.value == source && edge.user == f.graph.valueDef(eq);
    }) == 1, "splitting A changed B's exact original source witness");
    const auto incomingC = f.graph.semanticBoundaryUsesForNode(consumerC);
    if (ownerC) require(std::count_if(incomingC.begin(), incomingC.end(), [&](const auto& edge) {
        return edge.source == ownerC && edge.value == source && edge.user == f.graph.valueDef(eq);
    }) == 1, "splitting independent A dropped the shared B/C source candidates");
    if (distinctWholeConsumers) {
        require(incoming.size() == 1 && incomingC.size() == 1,
            "shared physical consumer mixed two independent logical target source witnesses");
    }
    std::vector<std::map<std::string, uint64_t>> samples;
    for (uint64_t value = 0; value < 64; ++value)
        samples.push_back({{"a", value * 137}, {"b", value * 991}, {"c", value * 137 ^ value * 991}});
    compare(*reference.findGraph("top"), f.graph, samples);
    run(f, true);
    compare(*reference.findGraph("top"), f.graph, samples);
}

void sharedWideAliasPlanning(std::size_t aliases, bool ambiguous = false, bool missingWitness = false)
{
    Fixture f(true);
    f.staticReaders = 1;
    const auto source = f.constant("256'hffffffffffffffffffffffffffffffff00000000000000000000000000000000");
    std::vector<SemanticId> owners;
    for (std::size_t index = 0; index < aliases; ++index)
        owners.push_back(f.own("alias" + std::to_string(index), source));
    f.bind(source);
    struct Reader { SemanticId parent, target; OperationId operation; int32_t low; };
    std::vector<Reader> readers;
    for (std::size_t index = 0; index < aliases; ++index) for (const int32_t low : {0, 128}) {
        const auto name = "alias" + std::to_string(index) + "_" + std::to_string(low);
        const auto value = f.slice(name.c_str(), source, low, 128, owners[index]);
        readers.push_back({owners[index], f.graph.valueSemanticIds(value).front(), f.graph.valueDef(value), low});
    }
    if (ambiguous || missingWitness) {
        const auto extra = f.compute(::wolvrix::lib::dialect::grh::op::sliceStatic, f.type(128), std::array{source});
        f.graph.setAttr(f.graph.valueDef(extra), "sliceStart", int64_t{0});
        f.graph.setAttr(f.graph.valueDef(extra), "sliceEnd", int64_t{127});
        const auto target = f.own("extra", extra);
        f.graph.bindOutputPort("extra", extra);
        if (ambiguous) for (std::size_t index = 0; index < 2; ++index)
            f.graph.addSemanticBoundaryUse({owners[index], target, source, f.graph.valueDef(extra), 0, "data"});
    }
    auto reference = f.design.clone();
    std::string summary;
    run(f, false, &summary);
    const auto counter = [&](const std::string& name) {
        const auto position = summary.find(name + "=");
        require(position != std::string::npos, "split summary omitted " + name);
        return std::stoull(summary.substr(position + name.size() + 1));
    };
    const auto users = aliases * 2 + (ambiguous || missingWitness ? 1 : 0);
    require(counter("selection-user-visits") == users,
        "shared aliases repeatedly scanned the physical users during source selection");
    const auto expectedConsumers = missingWitness ? 0 : (aliases - (ambiguous ? 2 : 0)) * 2;
    require(counter("reference-consumer-visits") == expectedConsumers,
        "shared aliases inferred consumers without a matching native source witness");
    std::map<std::pair<SemanticId, int64_t>, SemanticId> children;
    for (const auto& relation : f.graph.semanticNodeBitSlices()) {
        require(relation.width == 128 && (relation.low == 0 || relation.low == 128),
            "shared alias indexing changed the greedy cut geometry");
        children[{relation.before, relation.low}] = relation.after;
    }
    for (std::size_t index = 0; index < aliases; ++index) {
        const bool retained = missingWitness || (ambiguous && index < 2);
        require(f.graph.semanticTree()->contains(owners[index]) == retained,
            "shared alias indexing changed ambiguity rejection or parent retirement");
        require(children.contains({owners[index], 0}) != retained &&
                children.contains({owners[index], 128}) != retained,
            "shared alias children do not cover their exact retired parent");
    }
    for (const auto& reader : readers) {
        const auto child = children.find({reader.parent, reader.low});
        const auto expected = child == children.end() ? reader.parent : child->second;
        const auto edges = f.graph.semanticBoundaryUsesForNode(reader.target);
        require(edges.size() == 1 && edges.front().source == expected &&
                edges.front().user == reader.operation && edges.front().operandIndex == 0 &&
                edges.front().value == f.graph.opOperands(reader.operation).front(),
            "shared alias indexing mixed independent native source slots");
    }
    compare(*reference.findGraph("top"), f.graph, {{}});
    grhsim_test::Oracle after(f.graph, {}, nullptr, true);
    const auto observation = after.eval({});
    for (std::size_t index = 0; index < aliases; ++index) for (const int32_t low : {0, 128}) {
        const auto name = "alias" + std::to_string(index) + "_" + std::to_string(low);
        const auto expected = low ? ~slang::SVInt(128, 0, false) : slang::SVInt(128, 0, false);
        require(exactlyEqual(slang::SVInt::fromString(observation.outputs.at(name)), expected),
            "shared wide constant changed its independently expected half");
    }
}

void verifyForwardedOutgoing(const Fixture& f, SemanticId parent,
                            const std::vector<std::pair<int64_t, SemanticId>>& consumers)
{
    std::map<int64_t, SemanticId> children;
    for (const auto& relation : f.graph.semanticNodeBitSlices())
        if (relation.before == parent) children.emplace(relation.low, relation.after);
    std::vector<SemanticId> targets;
    std::set<std::pair<SemanticId, SemanticId>> expected, actual;
    for (const auto& [low, target] : consumers) {
        targets.push_back(target);
        const auto child = children.at(low);
        expected.emplace(child, target);
        const auto rows = f.graph.semanticBoundaryUsesForNode(target);
        const auto output = f.graph.semanticNodeAnchors(target).front();
        const auto operation = f.graph.valueDef(output);
        require(rows.size() == 1 && rows.front().source == child && rows.front().kind == "data" &&
                rows.front().user == operation && rows.front().operandIndex == 0 &&
                rows.front().value == f.graph.opOperands(operation).front() &&
                rows.front().value == f.graph.semanticNodeAnchors(child).front(),
            "forwarded outgoing boundary lost its exact child, data kind or original consumer slot");
    }
    const auto snapshot = ::wolvrix::lib::transform::semanticConnections(f.graph, targets);
    require(snapshot.complete && snapshot.connections.size() == consumers.size(),
        "forwarded outgoing public connections are incomplete or contain extra candidates");
    for (const auto& connection : snapshot.connections) {
        require(connection.resolved() && connection.kind == "dependency",
            "forwarded outgoing public connection is not an exact dependency");
        actual.emplace(*connection.source, connection.target);
    }
    require(actual == expected, "forwarded outgoing public connections changed the complete expected child/target set");
}

void forwardedSplitChildKeepsIdentity()
{
    Fixture f(true);
    f.staticReaders = 1;
    const auto x = f.input("x", 64), y = f.input("y", 64), z = f.input("z", 128);
    // Original operation order can contain forward references after flatten.
    const auto outerOperation = f.graph.createOperation(::wolvrix::lib::dialect::grh::op::concat);
    const auto outer = f.graph.createValue(f.type(256));
    f.graph.addResult(outerOperation, outer);
    const auto inner = f.compute(::wolvrix::lib::dialect::grh::op::concat, f.type(128), std::array{x, y});
    const auto innerOwner = f.own("inner", inner);
    f.graph.addOperand(outerOperation, z);
    f.graph.addOperand(outerOperation, inner);
    const auto low = f.compute(::wolvrix::lib::dialect::grh::op::sliceStatic, f.type(128), std::array{outer});
    f.graph.setAttr(f.graph.valueDef(low), "sliceStart", int64_t{0});
    f.graph.setAttr(f.graph.valueDef(low), "sliceEnd", int64_t{127});
    const auto high = f.compute(::wolvrix::lib::dialect::grh::op::sliceStatic, f.type(128), std::array{outer});
    f.graph.setAttr(f.graph.valueDef(high), "sliceStart", int64_t{128});
    f.graph.setAttr(f.graph.valueDef(high), "sliceEnd", int64_t{255});
    const auto outerOwner = f.own("outer", outer,
        {outerOperation, f.graph.valueDef(low), f.graph.valueDef(high)});
    const auto lowOwner = f.own("low", low), highOwner = f.own("high", high);
    f.graph.addSemanticBoundaryUse({innerOwner, outerOwner, inner, outerOperation, 1, "data"});
    f.graph.addSemanticBoundaryUse({innerOwner, outerOwner, inner, {},
        std::numeric_limits<uint32_t>::max(), "forward"});
    f.graph.addSemanticBoundaryUse({f.graph.valueSemanticIds(z).front(), outerOwner, z, outerOperation, 0, "data"});
    f.graph.addSemanticBoundaryUse({outerOwner, lowOwner, outer, f.graph.valueDef(low), 0, "data"});
    f.graph.addSemanticBoundaryUse({outerOwner, highOwner, outer, f.graph.valueDef(high), 0, "data"});
    f.graph.bindOutputPort("low", low);
    f.graph.bindOutputPort("high", high);
    f.slice("innerLow", inner, 0, 64, innerOwner);
    f.slice("innerHigh", inner, 64, 64, innerOwner);
    auto reference = f.design.clone();
    run(f);
    require(!f.graph.semanticTree()->contains(outerOwner), "forward fixture did not split its outer producer");
    std::size_t children = 0;
    for (const auto& relation : f.graph.semanticNodeBitSlices()) if (relation.before == outerOwner) {
        ++children;
        require(f.graph.semanticTree()->contains(relation.after) && relation.width == 128,
            "forwarded child was re-planned and retired in the same pass");
    }
    require(children == 2, "forwarded outer children have incomplete geometry");
    for (const auto& relation : f.graph.semanticNodeBitSlices()) if (relation.before == outerOwner) {
        const auto target = relation.low == 0 ? lowOwner : highOwner;
        const auto operation = f.graph.valueDef(relation.low == 0 ? low : high);
        const auto rows = f.graph.semanticBoundaryUsesForNode(target);
        require(rows.size() == 1 && rows.front().source == relation.after && rows.front().kind == "data" &&
                rows.front().user == operation && rows.front().operandIndex == 0 &&
                rows.front().value == f.graph.semanticNodeAnchors(relation.after).front() &&
                rows.front().value == f.graph.opOperands(operation).front(),
            "forwarded child lost its exact original consumer operand witness");
    }
    require(!f.graph.semanticTree()->contains(innerOwner), "forwarded child blocked its original producer alias plan");
    SemanticId lowChild = 0;
    for (const auto& relation : f.graph.semanticNodeBitSlices())
        if (relation.before == outerOwner && relation.low == 0) lowChild = relation.after;
    std::set<SemanticId> innerChildren;
    for (const auto& relation : f.graph.semanticNodeBitSlices())
        if (relation.before == innerOwner) innerChildren.insert(relation.after);
    const auto dependencies = f.graph.semanticBoundaryUsesForNode(lowChild);
    require(innerChildren.size() == 2 && dependencies.size() == 4,
        "forwarded child lost the original producer's two real child dependencies");
    using Edge = std::tuple<SemanticId, std::string, uint32_t, uint32_t, uint32_t>;
    std::set<Edge> expectedEdges, actualEdges;
    const auto anchor = f.graph.semanticNodeAnchors(lowChild).front();
    const auto reconstruction = f.graph.valueDef(f.graph.opOperands(f.graph.valueDef(anchor)).front());
    for (const auto& relation : f.graph.semanticNodeBitSlices()) if (relation.before == innerOwner)
        for (const auto* kind : {"data", "forward"})
            expectedEdges.emplace(relation.after, kind, reconstruction.index, relation.low == 0 ? 1 : 0,
                f.graph.semanticNodeAnchors(relation.after).front().index);
    for (const auto& edge : dependencies) {
        require(innerChildren.contains(edge.source) && edge.user &&
                edge.value == f.graph.opOperands(edge.user)[edge.operandIndex],
            "forwarded child dependency does not identify an actual producer-child slot");
        actualEdges.emplace(edge.source, edge.kind, edge.user.index, edge.operandIndex, edge.value.index);
    }
    require(actualEdges == expectedEdges, "forwarded child lost an exact original data/forward source slot");
    verifyForwardedOutgoing(f, outerOwner, {{0, lowOwner}, {128, highOwner}});
    std::vector<std::map<std::string, uint64_t>> samples;
    for (uint64_t value = 0; value < 128; ++value)
        samples.push_back({{"x", value * 137}, {"y", value * 991}, {"z", value * 1777}});
    compare(*reference.findGraph("top"), f.graph, samples);
    run(f, true);
    verifyForwardedOutgoing(f, outerOwner, {{0, lowOwner}, {128, highOwner}});
    compare(*reference.findGraph("top"), f.graph, samples);
}

void forwardedStateChildKeepsIdentity()
{
    Fixture f(true);
    f.staticReaders = 2;
    const auto clock = f.input("clock", 1), enable = f.input("enable", 1);
    const auto data = f.input("data", 128), upper = f.input("upper", 128);
    const auto state = f.graph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl, f.graph.internSymbol("forwardedState"));
    ::wolvrix::lib::dialect::grh::setStateLogicalType(f.graph, state, f.type(128));
    ::wolvrix::lib::dialect::grh::setStateInitSpec(f.graph, state, {{::wolvrix::lib::dialect::grh::InitKind::Constant, "128'hfedcba98765432100123456789abcdef"}});
    const auto read = f.compute(::wolvrix::lib::dialect::grh::op::registerReadPort, f.type(128), {});
    f.graph.setAttr(f.graph.valueDef(read), "regSymbol", std::string("forwardedState"));
    const auto current = f.own("state", read, {state, f.graph.valueDef(read)});
    const auto writer = f.graph.createOperation(::wolvrix::lib::dialect::grh::op::registerWritePort);
    for (const auto value : {enable, data, clock}) f.graph.addOperand(writer, value);
    f.graph.setAttr(writer, "regSymbol", std::string("forwardedState"));
    f.graph.setAttr(writer, "writerOrder", int64_t{0});
    f.graph.setAttr(writer, "eventEdge", std::vector<std::string>{"posedge"});
    const auto next = f.own("state$next", data, {writer});
    f.graph.addSemanticBoundaryUse({next, current, {}, {}, std::numeric_limits<uint32_t>::max(), "state_update"});
    const auto outer = f.compute(::wolvrix::lib::dialect::grh::op::concat, f.type(256), std::array{upper, read});
    const auto parent = f.own("stateOuter", outer);
    f.bind(outer);
    f.graph.addSemanticBoundaryUse({current, parent, read, f.graph.valueDef(outer), 1, "data"});
    f.graph.addSemanticBoundaryUse({current, parent, read, {}, std::numeric_limits<uint32_t>::max(), "forward"});
    f.graph.addSemanticBoundaryUse({f.graph.valueSemanticIds(upper).front(), parent,
        upper, f.graph.valueDef(outer), 0, "data"});
    const auto outerLow = f.slice("outerLow", outer, 0, 128, parent);
    const auto outerHigh = f.slice("outerHigh", outer, 128, 128, parent);
    const auto lowTarget = f.graph.valueSemanticIds(outerLow).front();
    const auto highTarget = f.graph.valueSemanticIds(outerHigh).front();
    f.slice("stateLow", read, 0, 64, current);
    f.slice("stateHigh", read, 64, 64, current);
    auto reference = f.design.clone();
    run(f);
    if (f.graph.semanticTree()->contains(current) || f.graph.semanticTree()->contains(next) ||
        f.graph.semanticTree()->contains(parent)) std::cerr << "state current=" <<
        f.graph.semanticTree()->contains(current) << " next=" << f.graph.semanticTree()->contains(next) <<
        " outer=" << f.graph.semanticTree()->contains(parent) << " slices=" << f.graph.semanticNodeBitSlices().size() << '\n';
    require(!f.graph.semanticTree()->contains(current) && !f.graph.semanticTree()->contains(next) &&
            !f.graph.semanticTree()->contains(parent), "forwarded state fixture did not split original families");
    SemanticId child = 0;
    std::set<SemanticId> currentChildren;
    for (const auto& relation : f.graph.semanticNodeBitSlices()) {
        if (relation.before == parent && relation.low == 0) child = relation.after;
        if (relation.before == current) currentChildren.insert(relation.after);
    }
    require(child && f.graph.semanticTree()->contains(child) && currentChildren.size() == 2,
        "forwarded state child or original current children disappeared");
    const auto anchors = f.graph.semanticNodeAnchors(child);
    require(anchors.size() == 1 && f.graph.valueWidth(anchors.front()) == 128,
        "forwarded state child lost its complete original endpoint");
    const auto bindings = f.graph.semanticBindingsForNode(child);
    require(bindings.size() == 1 && bindings.front().value == anchors.front() &&
            bindings.front().sourceWidth == 256 && bindings.front().sourceBitOffset == 0 &&
            bindings.front().sourceBitWidth == 128, "forwarded state child lost its source binding geometry");
    for (const auto value : {outerLow, outerHigh}) {
        const auto target = f.graph.valueSemanticIds(value).front();
        const auto rows = f.graph.semanticBoundaryUsesForNode(target);
        require(rows.size() == 1 && rows.front().user == f.graph.valueDef(value) &&
                rows.front().operandIndex == 0 && rows.front().kind == "data" &&
                rows.front().value == f.graph.opOperands(rows.front().user).front() &&
                rows.front().value == f.graph.semanticNodeAnchors(rows.front().source).front(),
            "forwarded state child lost its original external projection slot");
    }
    const auto dependencies = f.graph.semanticBoundaryUsesForNode(child);
    require(dependencies.size() == 4, "forwarded state child lost its actual state member dependencies");
    using Edge = std::tuple<SemanticId, std::string, uint32_t, uint32_t, uint32_t>;
    std::set<Edge> expectedEdges, actualEdges;
    for (const auto& relation : f.graph.semanticNodeBitSlices()) if (relation.before == current)
        for (const auto* kind : {"data", "forward"})
            expectedEdges.emplace(relation.after, kind, f.graph.valueDef(read).index, relation.low == 0 ? 1 : 0,
                f.graph.semanticNodeAnchors(relation.after).front().index);
    for (const auto& edge : dependencies) {
        require(currentChildren.contains(edge.source) && edge.user &&
                edge.value == f.graph.opOperands(edge.user)[edge.operandIndex],
            "forwarded state dependency does not point to a real current-member operand");
        actualEdges.emplace(edge.source, edge.kind, edge.user.index, edge.operandIndex, edge.value.index);
    }
    require(actualEdges == expectedEdges, "forwarded state child lost an exact original data/forward source slot");
    verifyForwardedOutgoing(f, parent, {{0, lowTarget}, {128, highTarget}});
    std::vector<std::map<std::string, uint64_t>> samples;
    for (uint64_t step = 0; step < 128; ++step)
        samples.push_back({{"clock", step % 2}, {"enable", step % 3 != 0},
            {"data", step * 1117}, {"upper", step * 787}});
    compare(*reference.findGraph("top"), f.graph, samples);
    run(f, true);
    verifyForwardedOutgoing(f, parent, {{0, lowTarget}, {128, highTarget}});
    compare(*reference.findGraph("top"), f.graph, samples);
}

void coanchorReferencesInOneConsumer()
{
    Fixture f(true);
    f.staticReaders = 1;
    const auto a = f.input("a", 256), b = f.input("b", 256);
    const auto source = f.compute(::wolvrix::lib::dialect::grh::op::bitXor, f.type(256), std::array{a, b});
    const auto ownerA = f.own("A", source), ownerB = f.own("B", source);
    const auto half = f.compute(::wolvrix::lib::dialect::grh::op::sliceStatic, f.type(128), std::array{source});
    f.graph.setAttr(f.graph.valueDef(half), "sliceStart", int64_t(0));
    f.graph.setAttr(f.graph.valueDef(half), "sliceEnd", int64_t(127));
    const auto joined = f.compute(::wolvrix::lib::dialect::grh::op::concat, f.type(384), std::array{half, source});
    const auto consumer = f.own("joined", joined, {f.graph.valueDef(half), f.graph.valueDef(joined)});
    f.graph.addSemanticBoundaryUse({ownerA, consumer, source, f.graph.valueDef(half), 0, "data"});
    f.graph.addSemanticBoundaryUse({ownerB, consumer, source, f.graph.valueDef(joined), 1, "data"});
    f.graph.bindOutputPort("out", joined);
    auto reference = f.design.clone();
    run(f);
    require(!f.graph.semanticTree()->contains(ownerA) && f.graph.semanticTree()->contains(ownerB),
        "different source slots inside one consumer merged A and B cut costs");
    require(f.graph.opOperands(f.graph.valueDef(joined))[1] == source,
        "splitting the A projection rewrote the same consumer's distinct B operand");
    const auto incoming = f.graph.semanticBoundaryUsesForNode(consumer);
    require(std::any_of(incoming.begin(), incoming.end(), [&](const auto& edge) {
        return edge.source == ownerB && edge.user == f.graph.valueDef(joined) && edge.operandIndex == 1 && edge.value == source;
    }), "per-slot cost planning lost the whole B source witness");
    compare(*reference.findGraph("top"), f.graph, {{{"a", 17}, {"b", 93}}, {{"a", 71}, {"b", 42}}});
}

void highFaninConsumerUsesFocusedWitnesses()
{
    Fixture f(true);
    f.staticReaders = 1;
    constexpr std::size_t count = 64;
    std::vector<ValueId> sources;
    std::vector<SemanticId> parents;
    std::map<std::string, uint64_t> sample;
    for (std::size_t index = 0; index < count; ++index) {
        const auto suffix = std::to_string(index);
        const auto a = f.input("a" + suffix, 256), b = f.input("b" + suffix, 256);
        const auto source = f.compute(::wolvrix::lib::dialect::grh::op::bitXor, f.type(256), std::array{a, b});
        sources.push_back(source);
        parents.push_back(f.own("source" + suffix, source));
        f.slice(("low" + suffix).c_str(), source, 0, 128);
        f.slice(("high" + suffix).c_str(), source, 128, 128);
        sample.emplace("a" + suffix, index * 137 + 11);
        sample.emplace("b" + suffix, index * 991 + 53);
    }
    const auto joined = f.compute(::wolvrix::lib::dialect::grh::op::concat, f.type(count * 256), sources);
    const auto operation = f.graph.valueDef(joined);
    const auto consumer = f.own("joined", joined);
    for (std::size_t index = 0; index < count; ++index)
        f.graph.addSemanticBoundaryUse({parents[index], consumer, sources[index], operation,
            static_cast<uint32_t>(index), "data"});
    f.graph.bindOutputPort("joined", joined);
    auto reference = f.design.clone();
    std::string summary;
    run(f, false, &summary);
    for (const auto parent : parents) {
        require(!f.graph.semanticTree()->contains(parent),
            "high-fanin consumer lost an independent source's profitable cut");
        std::size_t children = 0;
        for (const auto& relation : f.graph.semanticNodeBitSlices()) if (relation.before == parent) {
            ++children;
            require(relation.width == 128 && (relation.low == 0 || relation.low == 128),
                "focused witness lookup changed a source's cut geometry");
        }
        require(children == 2, "high-fanin source children do not cover their retired parent");
    }
    const std::string counter = "focused-boundary-visits=";
    const auto position = summary.find(counter);
    require(position != std::string::npos, "split summary omitted focused witness work");
    const auto visits = std::stoull(summary.substr(position + counter.size()));
    require(visits > 0 && visits <= count * 32,
        "focused source lookup repeatedly scanned the high-fanin consumer's unrelated incoming rows");
    compare(*reference.findGraph("top"), f.graph, {sample});
    run(f, true);
    compare(*reference.findGraph("top"), f.graph, {sample});
}

void balancedConsumerPrunesIndependentSubtrees()
{
    Fixture f(true);
    f.staticReaders = 1;
    constexpr std::size_t count = 128;
    std::vector<ValueId> level;
    std::vector<SemanticId> parents;
    std::vector<OperationId> members;
    struct Witness { SemanticId source; ValueId value; OperationId user; uint32_t slot; };
    std::vector<Witness> witnesses;
    std::map<std::string, uint64_t> sample;
    for (std::size_t index = 0; index < count; ++index) {
        const auto suffix = std::to_string(index);
        const auto a = f.input("a" + suffix, 256), b = f.input("b" + suffix, 256);
        const auto source = f.compute(::wolvrix::lib::dialect::grh::op::bitXor, f.type(256), std::array{a, b});
        level.push_back(source);
        parents.push_back(f.own("source" + suffix, source));
        f.slice(("low" + suffix).c_str(), source, 0, 128);
        f.slice(("high" + suffix).c_str(), source, 128, 128);
        sample.emplace("a" + suffix, index * 137 + 11);
        sample.emplace("b" + suffix, index * 991 + 53);
    }
    bool leaves = true;
    while (level.size() > 1) {
        std::vector<ValueId> next;
        for (std::size_t index = 0; index < level.size(); index += 2) {
            const auto value = f.compute(::wolvrix::lib::dialect::grh::op::concat,
                f.type(f.graph.valueWidth(level[index]) * 2), std::array{level[index], level[index + 1]});
            const auto user = f.graph.valueDef(value);
            members.push_back(user);
            if (leaves) for (uint32_t slot = 0; slot < 2; ++slot)
                witnesses.push_back({parents[index + slot], level[index + slot], user, slot});
            next.push_back(value);
        }
        leaves = false;
        level = std::move(next);
    }
    const auto root = level.front();
    const auto consumer = f.own("balanced", root, members);
    for (const auto& witness : witnesses)
        f.graph.addSemanticBoundaryUse({witness.source, consumer, witness.value,
            witness.user, witness.slot, "data"});
    f.graph.bindOutputPort("balanced", root);
    auto reference = f.design.clone();
    std::string summary;
    run(f, false, &summary);
    for (const auto parent : parents) {
        require(!f.graph.semanticTree()->contains(parent),
            "dependency pruning removed a balanced consumer's profitable source cut");
        std::size_t children = 0;
        for (const auto& relation : f.graph.semanticNodeBitSlices()) if (relation.before == parent) {
            ++children;
            require(relation.width == 128 && (relation.low == 0 || relation.low == 128),
                "dependency pruning changed the balanced source cut geometry");
        }
        require(children == 2, "balanced source children do not cover their retired parent");
    }
    const auto counter = [&](const std::string& name) {
        const auto position = summary.find(name + "=");
        require(position != std::string::npos, "split summary omitted " + name);
        return std::stoull(summary.substr(position + name.size() + 1));
    };
    const auto direct = counter("direct-component-visits"), dependencies = counter("focused-dependency-visits");
    std::cerr << "balanced consumer direct visits=" << direct << " dependency visits=" << dependencies << '\n';
    require(direct > 0 && direct <= count * 64 && dependencies > 0 && dependencies <= count * 64,
        "focused inference replayed every independent branch of the balanced consumer for each source");
    compare(*reference.findGraph("top"), f.graph, {sample});
    run(f, true);
    compare(*reference.findGraph("top"), f.graph, {sample});
}

void focusedPruningFollowsUnownedResults()
{
    Fixture f(true);
    f.staticReaders = 1;
    const auto a = f.input("a", 256), b = f.input("b", 256);
    const auto source = f.compute(::wolvrix::lib::dialect::grh::op::bitXor, f.type(256), std::array{a, b});
    const auto parent = f.own("source", source);
    const auto low = f.compute(::wolvrix::lib::dialect::grh::op::sliceStatic, f.type(128), std::array{source});
    f.graph.setAttr(f.graph.valueDef(low), "sliceStart", int64_t(0));
    f.graph.setAttr(f.graph.valueDef(low), "sliceEnd", int64_t(127));
    const auto high = f.compute(::wolvrix::lib::dialect::grh::op::sliceStatic, f.type(128), std::array{source});
    f.graph.setAttr(f.graph.valueDef(high), "sliceStart", int64_t(128));
    f.graph.setAttr(f.graph.valueDef(high), "sliceEnd", int64_t(255));
    const auto padding = f.input("padding", 128);
    // These operations belong to another Node, but their results are unowned.
    // component() traverses by value boundaries, not operation membership.
    auto& tree = *f.graph.semanticTree();
    const auto elsewhere = f.graph.addSemanticNode({0, tree.root(), "elsewhere",
        {f.graph.valueDef(low), f.graph.valueDef(high)}, {}});
    const auto joined = f.compute(::wolvrix::lib::dialect::grh::op::concat, f.type(512), std::array{padding, low, padding, high});
    const auto result = f.compute(::wolvrix::lib::dialect::grh::op::sliceStatic, f.type(384), std::array{joined});
    f.graph.setAttr(f.graph.valueDef(result), "sliceStart", int64_t(0));
    f.graph.setAttr(f.graph.valueDef(result), "sliceEnd", int64_t(383));
    const auto consumer = f.own("result", result, {f.graph.valueDef(joined), f.graph.valueDef(result)});
    for (const auto value : {low, high})
        f.graph.addSemanticBoundaryUse({parent, consumer, source, f.graph.valueDef(value), 0, "data"});
    f.graph.bindOutputPort("result", result);
    auto reference = f.design.clone();
    run(f);
    require(!f.graph.semanticTree()->contains(parent),
        "focused dependency pruning stopped at another Node's operation with an unowned result");
    require(f.graph.semanticTree()->contains(elsewhere), "splitting a dependency retired an unrelated operation owner");
    const std::vector<std::map<std::string, uint64_t>> samples{
        {{"a", 17}, {"b", 93}, {"padding", 37}}, {{"a", 71}, {"b", 42}, {"padding", 19}}};
    compare(*reference.findGraph("top"), f.graph, samples);
    run(f, true);
    compare(*reference.findGraph("top"), f.graph, samples);
}

void focusedPruningKeepsMuxSelectorIgnored()
{
    Fixture f(true);
    f.staticReaders = 1;
    const auto a = f.input("a", 256), b = f.input("b", 256);
    const auto source = f.compute(::wolvrix::lib::dialect::grh::op::bitXor, f.type(256), std::array{a, b});
    const auto parent = f.own("source", source);
    f.slice("low", source, 0, 128);
    f.slice("high", source, 128, 128);
    const auto condition = f.compute(::wolvrix::lib::dialect::grh::op::sliceStatic, f.type(1), std::array{source});
    f.graph.setAttr(f.graph.valueDef(condition), "sliceStart", int64_t(0));
    f.graph.setAttr(f.graph.valueDef(condition), "sliceEnd", int64_t(0));
    const auto yes = f.input("yes", 256), no = f.input("no", 256);
    const auto result = f.compute(::wolvrix::lib::dialect::grh::op::mux, f.type(256), std::array{condition, yes, no});
    const auto consumer = f.own("result", result, {f.graph.valueDef(condition), f.graph.valueDef(result)});
    f.graph.addSemanticBoundaryUse({parent, consumer, source, f.graph.valueDef(condition), 0, "data"});
    f.graph.bindOutputPort("result", result);
    auto reference = f.design.clone();
    run(f);
    require(!f.graph.semanticTree()->contains(parent), "selector-only dependency blocked a profitable source cut");
    std::size_t children = 0;
    for (const auto& relation : f.graph.semanticNodeBitSlices()) if (relation.before == parent) {
        ++children;
        require(relation.width == 128 && (relation.low == 0 || relation.low == 128),
            "conservative selector dependency introduced a direct data range into Mux cut costs");
    }
    require(children == 2, "selector-only source children changed their original geometry");
    const std::vector<std::map<std::string, uint64_t>> samples{
        {{"a", 17}, {"b", 92}, {"yes", 37}, {"no", 13}},
        {{"a", 71}, {"b", 43}, {"yes", 19}, {"no", 53}}};
    compare(*reference.findGraph("top"), f.graph, samples);
    run(f, true);
    compare(*reference.findGraph("top"), f.graph, samples);
}

void focusedPruningKeepsSpaceReferenceDedup()
{
    Fixture f(true);
    f.staticReaders = 1;
    const auto a = f.input("a", 64), b = f.input("b", 64);
    const auto source = f.compute(::wolvrix::lib::dialect::grh::op::bitXor, f.type(64), std::array{a, b});
    const auto parent = f.own("source", source);
    const auto half = f.compute(::wolvrix::lib::dialect::grh::op::sliceStatic, f.type(32), std::array{source});
    f.graph.setAttr(f.graph.valueDef(half), "sliceStart", int64_t(0));
    f.graph.setAttr(f.graph.valueDef(half), "sliceEnd", int64_t(31));
    const auto repeated = f.compute(::wolvrix::lib::dialect::grh::op::add, f.type(32), std::array{half, half});
    const auto result = f.compute(::wolvrix::lib::dialect::grh::op::add, f.type(32), std::array{repeated, repeated});
    const auto consumer = f.own("result", result,
        {f.graph.valueDef(half), f.graph.valueDef(repeated), f.graph.valueDef(result)});
    f.graph.addSemanticBoundaryUse({parent, consumer, source, f.graph.valueDef(half), 0, "data"});
    f.graph.bindOutputPort("result", result);
    auto reference = f.design.clone();
    run(f);
    // One deduplicated 32-bit reference is below the delta=4 cut threshold.
    // Counting each repeated Add operand separately would introduce a cut.
    require(f.graph.semanticTree()->contains(parent),
        "focused pruning counted duplicate generic SPACE source ranges as separate cut demand");
    require(std::none_of(f.graph.semanticNodeBitSlices().begin(), f.graph.semanticNodeBitSlices().end(),
        [&](const auto& relation) { return relation.before == parent; }),
        "generic SPACE reference dedup changed the rejected source's cut geometry");
    const std::vector<std::map<std::string, uint64_t>> samples{
        {{"a", 17}, {"b", 93}}, {{"a", 0x12345678}, {"b", 0x87654321}}};
    compare(*reference.findGraph("top"), f.graph, samples);
    run(f, true);
    compare(*reference.findGraph("top"), f.graph, samples);
}

void producerBoundarySkipsDiscardedExpansion()
{
    Fixture f(true);
    f.staticReaders = 1;
    constexpr std::size_t count = 192;
    const auto seed = f.input("seed", 256), salt = f.input("salt", 256);
    auto value = seed;
    std::vector<SemanticId> parents;
    for (std::size_t index = 0; index < count; ++index) {
        const auto kind = index % 3 == 0 ? ::wolvrix::lib::dialect::grh::op::bitXor :
                          index % 3 == 1 ? ::wolvrix::lib::dialect::grh::op::bitOr : ::wolvrix::lib::dialect::grh::op::bitAnd;
        value = f.compute(kind, f.type(256), std::array{value, salt});
        parents.push_back(f.own("stage" + std::to_string(index), value));
    }
    f.slice("low", value, 0, 128);
    f.slice("high", value, 128, 128);
    auto reference = f.design.clone();
    std::string summary;
    run(f, false, &summary);
    // Earlier stages have whole-value downstream references. Only the final
    // forced producer root has profitable half-width demand.
    for (std::size_t index = 0; index + 1 < count; ++index)
        require(f.graph.semanticTree()->contains(parents[index]),
            "producer boundary shortcut changed a whole-reference stage's cut decision");
    require(!f.graph.semanticTree()->contains(parents.back()),
        "producer boundary shortcut suppressed forced-root inference and its profitable cut");
    std::size_t children = 0;
    for (const auto& relation : f.graph.semanticNodeBitSlices()) if (relation.before == parents.back()) {
        ++children;
        require(relation.width == 128 && (relation.low == 0 || relation.low == 128),
            "producer boundary shortcut changed the forced root's cut geometry");
    }
    require(children == 2, "forced producer root lost its complete two-half partition");
    const std::string counter = "producer-component-visits=";
    const auto position = summary.find(counter);
    require(position != std::string::npos, "split summary omitted producer inference work");
    const auto visits = std::stoull(summary.substr(position + counter.size()));
    std::cerr << "nested named producer component visits=" << visits << '\n';
    require(visits > 0 && visits <= count * 16,
        "producer inference expanded and discarded every named ancestor cone for each stage");
    std::vector<std::map<std::string, uint64_t>> samples;
    for (uint64_t index = 0; index < 8; ++index)
        samples.push_back({{"seed", index * 137 + 11}, {"salt", index * 991 + 53}});
    compare(*reference.findGraph("top"), f.graph, samples);
    run(f, true);
    compare(*reference.findGraph("top"), f.graph, samples);
}

void producerMemoReusesValidNamedForwarding()
{
    Fixture f(true);
    f.staticReaders = 1;
    constexpr std::size_t count = 192;
    const auto input = f.input("input", 256), expected = f.input("expected", 256);
    auto value = input;
    auto owner = f.graph.valueSemanticIds(input).front();
    std::vector<SemanticId> parents;
    for (std::size_t index = 0; index < count; ++index) {
        const auto next = f.compute(::wolvrix::lib::dialect::grh::op::assign, f.type(256), std::array{value});
        const auto parent = f.own("forward" + std::to_string(index), next);
        f.graph.addSemanticBoundaryUse({owner, parent, value, f.graph.valueDef(next), 0, "data"});
        parents.push_back(parent);
        value = next;
        owner = parent;
    }
    const auto equal = f.compute(::wolvrix::lib::dialect::grh::op::eq, f.type(1), std::array{value, expected});
    const auto consumer = f.own("equal", equal);
    f.graph.addSemanticBoundaryUse({owner, consumer, value, f.graph.valueDef(equal), 0, "data"});
    f.graph.bindOutputPort("equal", equal);
    auto reference = f.design.clone();
    std::string summary;
    run(f, false, &summary);
    for (const auto parent : parents)
        require(f.graph.semanticTree()->contains(parent),
            "producer memo introduced cuts into a fully-valid whole forwarding chain");
    require(f.graph.semanticNodeBitSlices().empty(), "whole forwarding memo changed split geometry");
    const auto counter = [&](const std::string& name) {
        const auto position = summary.find(name + "=");
        require(position != std::string::npos, "split summary omitted " + name);
        return std::stoull(summary.substr(position + name.size() + 1));
    };
    const auto visits = counter("producer-component-visits"), hits = counter("producer-component-cache-hits");
    std::cerr << "named forwarding producer visits=" << visits << " cache hits=" << hits << '\n';
    require(visits > 0 && visits <= count * 16 && hits > 0,
        "producer memo replayed each fully-valid named forwarding ancestor cone");
    const std::vector<std::map<std::string, uint64_t>> samples{
        {{"input", 17}, {"expected", 17}}, {{"input", 71}, {"expected", 42}}};
    compare(*reference.findGraph("top"), f.graph, samples);
    run(f, true);
    compare(*reference.findGraph("top"), f.graph, samples);
}

void producerLocalMemoSharesDiamondOperands()
{
    Fixture f(true);
    f.staticReaders = 1;
    constexpr std::size_t depth = 64, branches = 64;
    constexpr int32_t memberWidth = 128;
    constexpr int32_t resultWidth = memberWidth * branches * 2;
    const auto seed = f.input("seed", memberWidth), expected = f.input("expected", resultWidth);
    auto shared = seed;
    std::vector<OperationId> operations;
    for (std::size_t index = 0; index < depth; ++index) {
        shared = f.compute(::wolvrix::lib::dialect::grh::op::assign, f.type(memberWidth), std::array{shared});
        operations.push_back(f.graph.valueDef(shared));
    }
    std::vector<ValueId> inputs;
    for (std::size_t index = 0; index < branches; ++index) {
        const auto branch = f.compute(::wolvrix::lib::dialect::grh::op::assign, f.type(memberWidth), std::array{shared});
        operations.push_back(f.graph.valueDef(branch));
        inputs.push_back(branch);
        inputs.push_back(branch);
    }
    const auto result = f.compute(::wolvrix::lib::dialect::grh::op::concat, f.type(resultWidth), inputs);
    operations.push_back(f.graph.valueDef(result));
    const auto parent = f.own("diamond", result, operations);
    const auto equal = f.compute(::wolvrix::lib::dialect::grh::op::eq, f.type(1), std::array{result, expected});
    const auto consumer = f.own("equal", equal);
    f.graph.addSemanticBoundaryUse({parent, consumer, result, f.graph.valueDef(equal), 0, "data"});
    f.graph.bindOutputPort("equal", equal);
    auto reference = f.design.clone();
    std::string summary;
    run(f, false, &summary);
    require(!f.graph.semanticTree()->contains(parent), "shared producer diamond lost its profitable partition");
    std::set<int64_t> offsets;
    for (const auto& relation : f.graph.semanticNodeBitSlices()) if (relation.before == parent) {
        require(relation.width == memberWidth && relation.low % memberWidth == 0,
            "shared producer diamond changed repeated operand cut geometry");
        offsets.insert(relation.low);
    }
    require(offsets.size() == branches * 2 && *offsets.begin() == 0 &&
        *offsets.rbegin() == resultWidth - memberWidth,
        "shared producer diamond lost a repeated operand member");
    const std::string counter = "producer-component-visits=";
    const auto position = summary.find(counter);
    require(position != std::string::npos, "split summary omitted local producer work");
    const auto visits = std::stoull(summary.substr(position + counter.size()));
    std::cerr << "shared producer diamond visits=" << visits << '\n';
    require(visits > 0 && visits <= 2 * (depth + branches) + 12,
        "producer inference replayed shared components for different users or repeated slots");
    const std::vector<std::map<std::string, uint64_t>> samples{
        {{"seed", 0}, {"expected", 0}}, {{"seed", 17}, {"expected", 17}},
        {{"seed", 0x12345678}, {"expected", 0}}, {{"seed", 0xff}, {"expected", 0xff}}};
    compare(*reference.findGraph("top"), f.graph, samples);
    run(f, true);
    compare(*reference.findGraph("top"), f.graph, samples);
}

void producerCycleFallbackDoesNotPublish()
{
    Fixture f(false);
    const auto expected = f.input("expected", 256);
    const auto left = f.graph.createValue(f.type(256)), right = f.graph.createValue(f.type(256));
    const auto leftOperation = f.graph.createOperation(::wolvrix::lib::dialect::grh::op::assign);
    f.graph.addOperand(leftOperation, right);
    f.graph.addResult(leftOperation, left);
    const auto rightOperation = f.graph.createOperation(::wolvrix::lib::dialect::grh::op::assign);
    f.graph.addOperand(rightOperation, left);
    f.graph.addResult(rightOperation, right);
    const auto equal = f.compute(::wolvrix::lib::dialect::grh::op::eq, f.type(1), std::array{left, expected});
    f.graph.bindOutputPort("equal", equal);
    const auto count = f.graph.operations().size();
    std::string summary;
    run(f, false, &summary);
    require(f.graph.operations().size() == count && f.graph.opOperands(leftOperation)[0] == right &&
        f.graph.opOperands(rightOperation)[0] == left,
        "producer cycle fallback rewrote a whole-reference cycle");
    const auto counter = [&](const std::string& name) {
        const auto position = summary.find(name + "=");
        require(position != std::string::npos, "split summary omitted " + name);
        return std::stoull(summary.substr(position + name.size() + 1));
    };
    require(counter("producer-component-visits") > 0 && counter("producer-component-visits") <= 32,
        "producer cycle fallback did not terminate its component work");
    require(counter("producer-component-cache-hits") == 0,
        "producer cycle fallback published an invocation's partial components");
    // This checks structural cycle fallback only. Behavioral evaluation is
    // defined after comb-loop-elim, so do not run the Oracle on this cycle.
    run(f, true);
    require(f.graph.opOperands(leftOperation)[0] == right && f.graph.opOperands(rightOperation)[0] == left,
        "DCE changed the retained whole-reference cycle");
}

void anchorlessEffectCutCosts()
{
    Fixture f(true);
    f.staticReaders = 1;
    const auto a = f.input("a", 256), b = f.input("b", 256);
    const auto source = f.compute(::wolvrix::lib::dialect::grh::op::bitXor, f.type(256), std::array{a, b});
    const auto parent = f.own("source", source);
    f.slice("low", source, 0, 128);
    f.slice("high", source, 128, 128);
    const auto enable = f.constant("1'b1");
    for (std::size_t index = 0; index < 2; ++index) {
        const auto task = f.graph.createOperation(::wolvrix::lib::dialect::grh::op::systemTask,
            f.graph.internSymbol("effect" + std::to_string(index)));
        f.graph.addOperand(task, enable);
        f.graph.addOperand(task, source);
        f.graph.setAttr(task, "name", std::string("display"));
        f.graph.setAttr(task, "hasReturn", false);
        auto& tree = *f.graph.semanticTree();
        const auto consumer = f.graph.addSemanticNode({0, tree.root(), "effect" + std::to_string(index), {task}, {}});
        f.graph.addSemanticBoundaryUse({parent, consumer, source, task, 1, "data"});
    }
    auto reference = f.design.clone();
    run(f);
    require(f.graph.semanticTree()->contains(parent),
        "anchorless common effect consumers did not contribute their crossing cost");
    std::vector<std::map<std::string, uint64_t>> samples;
    for (uint64_t value = 0; value < 16; ++value) samples.push_back({{"a", value * 137}, {"b", value * 991}});
    compare(*reference.findGraph("top"), f.graph, samples);
}

void coanchorEffectsKeepSlotCosts()
{
    Fixture f(true);
    f.staticReaders = 1;
    const auto a = f.input("a", 256), b = f.input("b", 256);
    const auto source = f.compute(::wolvrix::lib::dialect::grh::op::bitXor, f.type(256), std::array{a, b});
    const auto ownerA = f.own("A", source), ownerB = f.own("B", source);
    for (const auto owner : {ownerA, ownerB}) {
        const std::string suffix = owner == ownerA ? "A" : "B";
        f.slice(("low" + suffix).c_str(), source, 0, 128, owner);
        f.slice(("high" + suffix).c_str(), source, 128, 128, owner);
    }
    const auto enable = f.constant("1'b1");
    for (std::size_t index = 0; index < 2; ++index) {
        const auto task = f.graph.createOperation(::wolvrix::lib::dialect::grh::op::systemTask,
            f.graph.internSymbol("effect" + std::to_string(index)));
        for (const auto value : {enable, source, source}) f.graph.addOperand(task, value);
        f.graph.setAttr(task, "name", std::string("display"));
        f.graph.setAttr(task, "hasReturn", false);
        auto& tree = *f.graph.semanticTree();
        const auto consumer = f.graph.addSemanticNode({0, tree.root(), "effect" + std::to_string(index), {task}, {}});
        f.graph.addSemanticBoundaryUse({ownerA, consumer, source, task, 1, "data"});
        f.graph.addSemanticBoundaryUse({ownerB, consumer, source, task, 2, "data"});
    }
    auto reference = f.design.clone();
    run(f);
    require(f.graph.semanticTree()->contains(ownerA) && f.graph.semanticTree()->contains(ownerB),
        "co-anchor effect root operands lost their exact source slot cost");
    compare(*reference.findGraph("top"), f.graph, {{{"a", 17}, {"b", 93}}, {{"a", 71}, {"b", 42}}});
}

void mismatchedProducerComponents(OperationKind kind)
{
    Fixture f(true);
    f.staticReaders = 1;
    const auto a = f.input("a", 128), b = f.input("b", 128);
    const auto c = f.input("c", 64), d = f.input("d", 192), expected = f.input("expected", 256);
    const auto select = f.input("select", 1);
    const auto left = f.compute(::wolvrix::lib::dialect::grh::op::concat, f.type(256), std::array{a, b});
    const auto right = f.compute(::wolvrix::lib::dialect::grh::op::concat, f.type(256), std::array{c, d});
    const auto value = kind == ::wolvrix::lib::dialect::grh::op::mux ?
        f.compute(kind, f.type(256), std::array{select, left, right}) :
        f.compute(kind, f.type(256), std::array{left, right});
    const auto parent = f.own("value", value);
    const auto eq = f.compute(::wolvrix::lib::dialect::grh::op::eq, f.type(1), std::array{value, expected});
    const auto user = f.own("eq", eq);
    f.graph.addSemanticBoundaryUse({parent, user, value, f.graph.valueDef(eq), 0, "data"});
    f.graph.bindOutputPort("out", eq);
    auto reference = f.design.clone();
    run(f);
    require(f.graph.semanticTree()->contains(parent), "incompatible producer partitions were unioned into extra cuts");
    compare(*reference.findGraph("top"), f.graph, {{{"a", 13}, {"b", 37}, {"c", 19}, {"d", 41},
        {"expected", 41}, {"select", 0}}, {{"a", 71}, {"b", 23}, {"c", 47}, {"d", 59},
        {"expected", 23}, {"select", 1}}});
}

void unmaterializedStateCutsDoNotPropagate()
{
    Fixture f(true);
    f.staticReaders = 1;
    const auto clock = f.input("clock", 1), high = f.input("high", 128), low = f.input("low", 128);
    const auto enable = f.constant("1'b1");
    const auto state = [&](const char* name, bool random) {
        const auto declaration = f.graph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl, f.graph.internSymbol(name));
        ::wolvrix::lib::dialect::grh::setStateLogicalType(f.graph, declaration, f.type(256));
        if (random) ::wolvrix::lib::dialect::grh::setStateInitSpec(f.graph, declaration, {{::wolvrix::lib::dialect::grh::InitKind::Random}});
        else ::wolvrix::lib::dialect::grh::setStateInitSpec(f.graph, declaration, {{::wolvrix::lib::dialect::grh::InitKind::Constant, "256'h0"}});
        const auto value = f.compute(::wolvrix::lib::dialect::grh::op::registerReadPort, f.type(256), {});
        f.graph.setAttr(f.graph.valueDef(value), "regSymbol", std::string(name));
        f.own(name, value, {declaration, f.graph.valueDef(value)});
        f.graph.bindOutputPort(name, value);
        return value;
    };
    const auto source = state("source", true), target = state("target", false);
    const auto data = f.compute(::wolvrix::lib::dialect::grh::op::concat, f.type(256), std::array{high, low});
    const auto forwarded = f.compute(::wolvrix::lib::dialect::grh::op::bitNot, f.type(256), std::array{source});
    for (const auto& [name, value] : std::array{std::pair{"source", data}, std::pair{"target", forwarded}}) {
        const auto writer = f.graph.createOperation(::wolvrix::lib::dialect::grh::op::registerWritePort);
        for (const auto operand : {enable, value, clock}) f.graph.addOperand(writer, operand);
        f.graph.setAttr(writer, "regSymbol", std::string(name));
        f.graph.setAttr(writer, "writerOrder", int64_t(0));
        f.graph.setAttr(writer, "eventEdge", std::vector<std::string>{"posedge"});
        f.own(std::string(name) + "$next", value, {writer});
    }
    const auto before = DesignStamp::capture(f.graph);
    run(f);
    require(before.matches(f.graph) && f.graph.findOperation("source") && f.graph.findOperation("target"),
        "a non-materialized random state exposed virtual cuts to downstream state");
    require(f.graph.semanticNodeBitSlices().empty(), "random state unexpectedly acquired split identities");
}

void synchronousResetPreservesUpdateCuts()
{
    Fixture f(true);
    f.staticReaders = 1;
    const auto clock = f.input("clock", 1), reset = f.input("reset", 1);
    const auto high = f.input("high", 64), low = f.input("low", 64);
    const auto enable = f.constant("1'b1"), zero = f.constant("128'h0");
    const auto state = f.graph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl, f.graph.internSymbol("state"));
    ::wolvrix::lib::dialect::grh::setStateLogicalType(f.graph, state, f.type(128));
    ::wolvrix::lib::dialect::grh::setStateInitSpec(f.graph, state,
        {{::wolvrix::lib::dialect::grh::InitKind::Constant, "128'h0"}});
    const auto read = f.compute(::wolvrix::lib::dialect::grh::op::registerReadPort, f.type(128), {});
    f.graph.setAttr(f.graph.valueDef(read), "regSymbol", std::string("state"));
    f.own("state", read, {state, f.graph.valueDef(read)});
    f.slice("lowOut", read, 0, 64);
    f.slice("highOut", read, 64, 64);
    const auto whole = f.compute(::wolvrix::lib::dialect::grh::op::eq, f.type(1), std::array{read, zero});
    f.own("isZero", whole);
    f.graph.bindOutputPort("isZero", whole);

    const auto data = f.compute(::wolvrix::lib::dialect::grh::op::concat, f.type(128), std::array{high, low});
    const auto addWriter = [&](ValueId condition, ValueId value, int64_t order) {
        const auto writer = f.graph.createOperation(::wolvrix::lib::dialect::grh::op::registerWritePort);
        for (const auto operand : {condition, value, clock}) f.graph.addOperand(writer, operand);
        f.graph.setAttr(writer, "regSymbol", std::string("state"));
        f.graph.setAttr(writer, "writerOrder", order);
        f.graph.setAttr(writer, "eventEdge", std::vector<std::string>{"posedge"});
        return writer;
    };
    const auto update = addWriter(enable, data, 0);
    const auto resetWriter = addWriter(reset, zero, 1);
    f.graph.setAttr(resetWriter, "firrtl.resetWriter", std::string("sync"));
    f.own("state$NEXT", data, {f.graph.valueDef(data), update, resetWriter});
    const auto reference = f.design.clone();
    run(f);
    require(!f.graph.findOperation("state") && f.graph.findOperation("state$63_0") &&
            f.graph.findOperation("state$127_64"),
        "synchronous reset hid the profitable 64-bit NEXT assignment boundary");
    std::set<std::string> resetTargets;
    for (const auto operation : f.graph.operations()) {
        if (f.graph.opKind(operation) != ::wolvrix::lib::dialect::grh::op::registerWritePort ||
            readAttribute<std::string>(f.graph, operation, "firrtl.resetWriter") != "sync") continue;
        const auto symbol = readAttribute<std::string>(f.graph, operation, "regSymbol");
        require(symbol && f.graph.opOperands(operation).front() == reset &&
            readAttribute<int64_t>(f.graph, operation, "writerOrder") == 1,
            "split reset writer lost its target, enable or priority");
        require(resetTargets.insert(*symbol).second, "split state duplicated a reset writer");
    }
    require(resetTargets == std::set<std::string>{"state$63_0", "state$127_64"}, "split state lost a reset writer");
    compare(*reference.findGraph("top"), f.graph, {
        {{"clock", 0}, {"high", 13}, {"low", 37}},
        {{"clock", 1}, {"high", 13}, {"low", 37}},
        {{"clock", 0}, {"reset", 1}, {"high", 71}, {"low", 23}},
        {{"clock", 1}, {"reset", 1}, {"high", 71}, {"low", 23}},
        {{"clock", 0}},
    });
}

void deepComponentDag()
{
    Fixture f(true);
    f.staticReaders = 1;
    const auto high = f.input("high", 128), low = f.input("low", 128), expected = f.input("expected", 256);
    auto value = f.compute(::wolvrix::lib::dialect::grh::op::concat, f.type(256), std::array{high, low});
    std::vector<OperationId> operations{f.graph.valueDef(value)};
    for (std::size_t depth = 0; depth < 1024; ++depth) {
        value = f.compute(::wolvrix::lib::dialect::grh::op::assign, f.type(256), std::array{value});
        operations.push_back(f.graph.valueDef(value));
    }
    const auto parent = f.own("deep", value, operations);
    const auto eq = f.compute(::wolvrix::lib::dialect::grh::op::eq, f.type(1), std::array{value, expected});
    const auto user = f.own("eq", eq);
    f.graph.addSemanticBoundaryUse({parent, user, value, f.graph.valueDef(eq), 0, "data"});
    f.graph.bindOutputPort("out", eq);
    auto reference = f.design.clone();
    run(f);
    require(!f.graph.semanticTree()->contains(parent), "deep Assign DAG lost its profitable producer partition");
    compare(*reference.findGraph("top"), f.graph, {{{"high", 13}, {"low", 37}, {"expected", 37}},
        {{"high", 0}, {"low", 41}, {"expected", 41}}});
}
} // namespace

int main()
{
    try {
        fourStateMuxOracle();
        activeCase = "synchronous reset preserves the NEXT assignment cut";
        synchronousResetPreservesUpdateCuts();
        activeCase = "GSIM scalar cut cost and whole reconstruction";
        gsimScalarCutPolicy();
        activeCase = "split child reference to named one-bit concat operand";
        namedOneBitConcatSource();
        for (const auto [copies, consumers] : {std::pair{1, 1}, std::pair{4, 1}, std::pair{1, 4}, std::pair{2, 2}}) {
            activeCase = "anonymous Concat source occurrences copies=" + std::to_string(copies) +
                " consumers=" + std::to_string(consumers);
            anonymousConcatOccurrenceCosts(copies, consumers);
        }
        activeCase = "same-value split sibling reconstruction witnesses";
        repeatedConcatChildWitnesses(false);
        activeCase = "same-value split sibling direct projection witnesses";
        repeatedConcatChildWitnesses(true);
        activeCase = "same-value split sibling state reconstruction witnesses";
        repeatedConcatChildWitnesses(false, true);
        activeCase = "single-clock writer keeps projected RHS on the producer";
        repeatedConcatChildWitnesses(false, true, true);
        activeCase = "co-anchor array static/dynamic reader demand";
        coanchorArrayStaticAndDynamic(false);
        activeCase = "co-anchor four-state array static/dynamic reader demand";
        coanchorArrayStaticAndDynamic(true);
        activeCase = "opaque producer avoids deep irrelevant fan-in";
        opaqueProducerDoesNotExpandFanIn();
        for (const bool mixedUsers : {false, true}) for (const bool unknown : {false, true}) {
            activeCase = std::string("named array wrapper exact users mixed=") + (mixedUsers ? "true" : "false") +
                " unknown=" + (unknown ? "true" : "false");
            namedArrayWrapperRetainsNativeUsers(mixedUsers, unknown);
        }
        activeCase = "anonymous helper exact alias witness";
        anonymousHelperKeepsAliasWitness();
        activeCase = "projected boundary for shared alias";
        projectedBoundarySelectsSharedAlias();
        activeCase = "independent co-anchor logical costs";
        independentCoanchorCosts(false);
        activeCase = "independent co-anchor reversed owner order";
        independentCoanchorCosts(true);
        activeCase = "independent co-anchor shared B/C whole witness";
        independentCoanchorCosts(false, true);
        activeCase = "shared physical consumer independent logical targets";
        independentCoanchorCosts(false, true, true);
        activeCase = "co-anchor references in one logical consumer";
        coanchorReferencesInOneConsumer();
        activeCase = "high-fanin consumer focused witness scaling";
        highFaninConsumerUsesFocusedWitnesses();
        activeCase = "balanced consumer focused dependency scaling";
        balancedConsumerPrunesIndependentSubtrees();
        activeCase = "focused dependency follows unowned results across operation ownership";
        focusedPruningFollowsUnownedResults();
        activeCase = "focused selector-only dependency retains Mux data costs";
        focusedPruningKeepsMuxSelectorIgnored();
        activeCase = "focused dependency retains generic SPACE reference dedup";
        focusedPruningKeepsSpaceReferenceDedup();
        activeCase = "producer boundary skips discarded named ancestor expansion";
        producerBoundarySkipsDiscardedExpansion();
        activeCase = "producer memo reuses fully-valid named forwarding";
        producerMemoReusesValidNamedForwarding();
        activeCase = "producer local memo shares diamond users and repeated slots";
        producerLocalMemoSharesDiamondOperands();
        activeCase = "producer cycle fallback avoids partial memo publication";
        producerCycleFallbackDoesNotPublish();
        activeCase = "shared wide alias planning 128 owners";
        sharedWideAliasPlanning(128);
        activeCase = "shared wide alias planning 512 owners";
        sharedWideAliasPlanning(512);
        activeCase = "shared wide alias local ambiguity";
        sharedWideAliasPlanning(128, true);
        activeCase = "shared wide alias missing witness";
        sharedWideAliasPlanning(128, false, true);
        activeCase = "forwarded child original producer revisit";
        forwardedSplitChildKeepsIdentity();
        activeCase = "forwarded state child original family split";
        forwardedStateChildKeepsIdentity();
        activeCase = "anchorless common effect cut costs";
        anchorlessEffectCutCosts();
        activeCase = "co-anchor resultless effect source slot costs";
        coanchorEffectsKeepSlotCosts();
        activeCase = "mismatched bitwise producer components";
        mismatchedProducerComponents(::wolvrix::lib::dialect::grh::op::bitXor);
        activeCase = "mismatched Mux producer components";
        mismatchedProducerComponents(::wolvrix::lib::dialect::grh::op::mux);
        activeCase = "unmaterialized state producer cuts";
        unmaterializedStateCutsDoNotPropagate();
        activeCase = "deep iterative component DAG";
        deepComponentDag();
        overlappingRangesAndObserver();
        retainedMultiAnchorNode();
        activeCase = "shared source native slots";
        sharedSourceWitnesses(false);
        activeCase = "shared source Concat forwarding";
        sharedSourceWitnesses(true);
        activeCase = "shared source array overwrite forwarding";
        sharedSourceWitnesses(true, true);
        activeCase = "shared source forward references and slots";
        sharedSourceWitnesses(false, false, true);
        activeCase = "shared source explicit Concat forwarding";
        sharedSourceWitnesses(true, false, true);
        activeCase = "shared source explicit array forwarding";
        sharedSourceWitnesses(true, true, true);
        activeCase = "native FIRRTL state writer demand retry";
        stateWriterDemandRetry();
        activeCase = "named alias source demand";
        namedAliasSourceDemand();
        activeCase = "named alias source demand through high slice";
        namedAliasSourceDemand(2);
        activeCase = "named alias cuts stay downstream of a whole producer";
        namedAliasDoesNotForceOpaqueSourceCuts();
        activeCase = "split alias exposes a profitable wide slice source cut";
        splitAliasReconsidersWideSliceSource(false);
        activeCase = "split alias exposes a profitable reconstructed source cut";
        splitAliasReconsidersWideSliceSource(true);
        activeCase = "nested static slice exact child";
        nestedSliceUsesMatchingChild();
        activeCase = "nested register slice exact child";
        nestedRegisterSliceUsesMatchingChild();
        activeCase = "register-read boundary selects exact child";
        nestedRegisterSliceUsesMatchingChild(true);
        activeCase = "anonymous register reads contribute cut costs";
        anonymousRegisterReadsContributeCutCosts();
        activeCase = "rewritten shared parents with original slots";
        rewrittenSharedParentWitnesses(false);
        activeCase = "rewritten shared parents with forward references";
        rewrittenSharedParentWitnesses(true);
        activeCase = "shared parent retirement pool growth";
        sharedParentRetirementPoolGrowth();
        activeCase = "parent owned writer control cone";
        parentOwnedWriterControlCone();
        activeCase = "parent owned full expression cone";
        parentOwnedFullExpressionCone();
        activeCase = "forward consumer original slot boundary transport";
        forwardConsumerBoundaryTransport(false);
        activeCase = "forward consumer explicit boundary transport";
        forwardConsumerBoundaryTransport(true);
        for (const bool nodes : {false, true}) {
            activeCase = "unknown array update preserves equal Z lanes";
            unknownArrayUpdatePreservesEqualZ(nodes);
            activeCase = "large-array materialized stride above 4096 cells";
            largeArrayLeafStride(nodes, 4097, true);
            activeCase = "large-array materialized stride at budget";
            largeArrayLeafStride(nodes, 65536, true);
            activeCase = "large-array preserved stride beyond budget";
            largeArrayLeafStride(nodes, 65537, true);
            activeCase = "huge-array no-enumeration boundary";
            largeArrayLeafStride(nodes, 100000000, false);
            activeCase = "huge unchanged array reshape reconstruction";
            hugeUnchangedArrayReshape(nodes);
            activeCase = std::string("scalarIdentity nodes=") + (nodes ? "true" : "false");
            scalarIdentity(nodes);
            activeCase = std::string("arrayProjection nodes=") + (nodes ? "true" : "false");
            arrayProjection(nodes, false);
            activeCase = std::string("arrayProjection unknown nodes=") + (nodes ? "true" : "false");
            arrayProjection(nodes, true);
            activeCase = std::string("registerPair nodes=") + (nodes ? "true" : "false");
            registerPair(nodes);
            activeCase = std::string("maskedRegisterPair nodes=") + (nodes ? "true" : "false");
            registerPair(nodes, true);
            activeCase = std::string("multiwriterRegisterPair nodes=") + (nodes ? "true" : "false");
            registerPair(nodes, false, true);
            activeCase = std::string("maskedMultiwriterRegisterPair nodes=") + (nodes ? "true" : "false");
            registerPair(nodes, true, true);
            activeCase = std::string("multiEventRegisterPair nodes=") + (nodes ? "true" : "false");
            registerPair(nodes, true, false, true);
            activeCase = std::string("dynamicArrayBoundary nodes=") + (nodes ? "true" : "false");
            dynamicArrayBoundary(nodes);
            activeCase = std::string("arithmeticFourState nodes=") + (nodes ? "true" : "false");
            arithmeticAndShift(nodes, LogicDomain::FourState);
            activeCase = std::string("arithmeticTwoState nodes=") + (nodes ? "true" : "false");
            arithmeticAndShift(nodes, LogicDomain::TwoState);
            activeCase = "explicit two-state arithmetic on FIRRTL domain";
            arithmeticAndShift(nodes, LogicDomain::FourState, true);
            activeCase = std::string("indirectStateCuts nodes=") + (nodes ? "true" : "false");
            indirectStateCuts(nodes);
        }
        std::cout << "F32 SplitNodes passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
