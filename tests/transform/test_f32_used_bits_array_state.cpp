#include "../ingest/firrtl_four_state_fixture.hpp"
#include "core/attributes.hpp"
#include "core/op_definition.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "transform/pass_factory.hpp"
#include "transform/semantic_exchange.hpp"
#include "core/store.hpp"
#include "core/transform.hpp"
#include "ingest/firrtl.hpp"
#include "transform/used_bits.hpp"
#include "transform/verify.hpp"
#include "slang/numeric/SVInt.h"

#include <algorithm>
#include <array>
#include <filesystem>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using namespace wolvrix::lib::core;
namespace transform = wolvrix::lib::transform;

void require(bool condition, const std::string& message)
{
    if (!condition) throw std::runtime_error(message);
}

struct Fixture {
    Design design;
    Graph& graph = design.createGraph("top");
    ::wolvrix::lib::dialect::grh::WriterOrder writerOrder;
    bool nodes;
    std::map<std::string, SemanticId> identities;

    explicit Fixture(bool annotated) : nodes(annotated) { design.markAsTop("top"); }

    LogicalType type(int32_t width, std::vector<int64_t> shape = {}) const
    {
        return {ValueType::Logic, width, false, LogicDomain::FourState, std::move(shape)};
    }

    SemanticId own(const std::string& name, ValueId value,
                   SemanticBindingRole role = SemanticBindingRole::Value,
                   OperationId context = {}, std::vector<int64_t> sourceShape = {},
                   std::vector<int64_t> projection = {})
    {
        if (!nodes) return 0;
        auto& tree = graph.getOrCreateSemanticTree("array-state", "test", "top");
        const auto producer = graph.valueDef(value);
        const auto operation = context ? context : producer;
        const auto id = graph.addSemanticNode({0, tree.root(), name,
            operation ? std::vector<OperationId>{operation} : std::vector<OperationId>{},
            role == SemanticBindingRole::RegisterNext ? std::vector<ValueId>{} : std::vector<ValueId>{value}});
        SemanticBinding binding;
        binding.semantic = id;
        binding.role = role;
        binding.value = value;
        binding.operation = operation;
        binding.sourceWidth = sourceShape.empty() ? graph.valueLogicalType(value).leafWidth() : 8;
        binding.shape = sourceShape.empty() ? graph.valueLogicalType(value).shape : std::move(sourceShape);
        binding.projection = std::move(projection);
        graph.addSemanticBinding(binding);
        identities.emplace(name, id);
        return id;
    }

    ValueId input(const std::string& name, int32_t width, std::vector<int64_t> shape = {})
    {
        const auto value = graph.createValue(graph.internSymbol(name), type(width, std::move(shape)));
        graph.bindInputPort(name, value);
        own(name, value);
        return value;
    }

    ValueId compute(const std::string& name, OperationKind kind, LogicalType valueType,
                    std::span<const ValueId> args)
    {
        const auto operation = graph.createOperation(kind);
        for (const auto arg : args) graph.addOperand(operation, arg);
        const auto value = graph.createValue(graph.internSymbol(name), valueType);
        graph.addResult(operation, value);
        return value;
    }

    ValueId constant(const std::string& name, unsigned number)
    {
        const auto value = compute(name, ::wolvrix::lib::dialect::grh::op::constant, type(8), {});
        graph.setAttr(graph.valueDef(value), "constValue", "8'd" + std::to_string(number));
        return value;
    }

    ValueId stateRead(const std::string& name, const LogicalType& stateType, std::span<const ValueId> indices = {})
    {
        auto resultType = stateType;
        for (std::size_t i = 0; i < indices.size(); ++i) resultType.width /= resultType.shape[i];
        resultType.shape.erase(resultType.shape.begin(), resultType.shape.begin() + indices.size());
        const auto value = compute(name, indices.empty() ? ::wolvrix::lib::dialect::grh::op::registerReadPort :
            ::wolvrix::lib::dialect::grh::op::registerReadArrayPort, resultType, indices);
        graph.setAttr(graph.valueDef(value), "regSymbol", std::string("bank"));
        std::vector<int64_t> projection(stateType.shape.size(), -1);
        for (std::size_t i = 0; i < indices.size(); ++i) {
            const auto producer = graph.valueDef(indices[i]);
            if (producer && graph.opKind(producer) == ::wolvrix::lib::dialect::grh::op::constant)
                projection[i] = slang::SVInt::fromString(
                    ::wolvrix::lib::core::readAttribute<std::string>(graph, producer, "constValue").value()).as<uint64_t>().value();
        }
        own(name, value, SemanticBindingRole::RegisterCurrent, graph.valueDef(value), stateType.shape, projection);
        return value;
    }

    ValueId select(const std::string& name, ValueId source, std::span<const ValueId> indices)
    {
        auto resultType = graph.valueLogicalType(source);
        for (std::size_t i = 0; i < indices.size(); ++i) resultType.width /= resultType.shape[i];
        resultType.shape.erase(resultType.shape.begin(), resultType.shape.begin() + indices.size());
        std::vector<ValueId> args{source};
        args.insert(args.end(), indices.begin(), indices.end());
        const auto value = compute(name, ::wolvrix::lib::dialect::grh::op::sliceArray, resultType, args);
        own(name, value);
        return value;
    }

    void observe(const std::string& name, ValueId value)
    {
        for (int32_t bit = 0; bit < 3; ++bit) {
            const auto output = name + std::to_string(bit);
            const auto probe = compute(output, ::wolvrix::lib::dialect::grh::op::sliceStatic, type(1), std::array{value});
            graph.setAttr(graph.valueDef(probe), "sliceStart", int64_t(bit));
            graph.setAttr(graph.valueDef(probe), "sliceEnd", int64_t(bit));
            graph.bindOutputPort(output, probe);
            own(output, probe);
        }
    }

    void checkJsonRoundTrip() const
    {
        wolvrix::lib::core::StoreJson store;
        const auto json = store.storeToString(design);
        require(json.has_value(), "array-state reference store failed");
        Design::fromJsonString(*json);
    }

    void run()
    {
        ::wolvrix::lib::core::PassManager manager;
        manager.options().keepDeclaredSymbols = false;
        manager.addPass(std::make_unique<transform::UsedBitsPass>());
        manager.addPass(std::make_unique<transform::GrhVerifyPass>());
        ::wolvrix::lib::core::PassDiagnostics diagnostics;
        const auto result = manager.run(design, diagnostics);
        if (!result.success) for (const auto& message : diagnostics.messages()) std::cerr << message.message << '\n';
        require(result.success, "array-state UsedBits/verify failed");
        require(graph.validateSemanticTree().empty() && graph.validateSemanticBindings().empty() &&
            graph.validateUseLists().empty(), "array-state rewrite left invalid references");
        if (nodes) for (const auto& [name, id] : identities)
            require(graph.semanticTree()->contains(id) && graph.semanticNodeState(id).name == name,
                "array-state rewrite changed source identity");
    }
};

void arrayState(bool nodes, bool suffix, bool flatPayload, bool fill, bool unbasedFill)
{
    Fixture fixture(nodes);
    auto& graph = fixture.graph;
    const auto shape = suffix || fill ? std::vector<int64_t>{2, 2} : std::vector<int64_t>{2};
    const unsigned cells = suffix || fill ? 4 : 2;
    const auto storageType = fixture.type(cells * 8, shape);
    const auto declaration = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl, graph.internSymbol("bank"));
    ::wolvrix::lib::dialect::grh::setStateLogicalType(graph, declaration, storageType);
    const std::vector<std::string> patterns = cells == 2 ? std::vector<std::string>{"z01001x1", "1z01x010"} :
        std::vector<std::string>{"1z01x010", "z01001x1", "1z10x101", "x010011z"};
    std::string packed;
    for (auto it = patterns.rbegin(); it != patterns.rend(); ++it) packed += *it;
    ::wolvrix::lib::dialect::grh::InitSpec init{{::wolvrix::lib::dialect::grh::InitKind::Constant, std::to_string(cells * 8) + "'b" + packed}};
    if (unbasedFill) init = {{::wolvrix::lib::dialect::grh::InitKind::Fill, "x"}};
    if (fill) {
        ::wolvrix::lib::dialect::grh::InitStep range{::wolvrix::lib::dialect::grh::InitKind::Fill, unbasedFill ? "'1" : "8'bxxxx1z01"};
        range.start = 1; range.count = 2;
        init.push_back(range);
    }
    ::wolvrix::lib::dialect::grh::setStateInitSpec(graph, declaration, init);
    const auto clock = fixture.input("clock", 1), enable = fixture.input("enable", 1);
    const auto row = fixture.input("row", 8), column = fixture.input("column", 8);
    const auto payloadShape = suffix && !flatPayload ? std::vector<int64_t>{2} : std::vector<int64_t>{};
    const auto data = fixture.input("data", suffix ? 16 : 8, payloadShape);
    const auto mask = fixture.input("mask", suffix ? 16 : 8, payloadShape);
    const auto current = fixture.stateRead("current", storageType);
    ValueId selected;
    if (suffix) {
        const auto subarray = fixture.stateRead("partial", storageType, std::array{row});
        selected = fixture.select("selected_value", subarray, std::array{column});
    } else selected = fixture.select("selected_value", current, fill ? std::span<const ValueId>(std::array{row, column}) :
        std::span<const ValueId>(std::array{row}));
    fixture.observe("selected", selected);
    for (unsigned cell = 0; cell < cells; ++cell) {
        const auto first = fixture.constant("index" + std::to_string(cell), shape.size() == 1 ? cell : cell / 2);
        const auto last = fixture.constant("column" + std::to_string(cell), cell % 2);
        const auto value = fixture.stateRead("cell" + std::to_string(cell), storageType,
            shape.size() == 1 ? std::span<const ValueId>(std::array{first}) : std::span<const ValueId>(std::array{first, last}));
        fixture.observe("cell" + std::to_string(cell) + '_', value);
    }
    const auto writer = graph.createOperation(fill ? ::wolvrix::lib::dialect::grh::op::registerFillPort : ::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort);
    graph.addOperand(writer, enable);
    if (!fill) graph.addOperand(writer, row);
    const auto dataSlot = graph.opOperands(writer).size();
    graph.addOperand(writer, data);
    if (!fill) graph.addOperand(writer, mask);
    graph.addOperand(writer, clock);
    graph.setAttr(writer, "regSymbol", std::string("bank"));
    graph.setAttr(writer, "eventEdge", std::vector<std::string>{"posedge"});
    fixture.writerOrder.assign(graph, writer, "bank");
    const auto next = fixture.own("next", data, SemanticBindingRole::RegisterNext, writer, shape,
        std::vector<int64_t>(shape.size(), -1));
    if (nodes) for (std::size_t slot = 0; slot < graph.opOperands(writer).size(); ++slot) {
        const auto value = graph.opOperands(writer)[slot];
        for (const auto source : graph.valueSemanticIds(value)) if (source != next)
            graph.addSemanticBoundaryUse({source, next, value, writer, static_cast<uint32_t>(slot), slot + 1 == graph.opOperands(writer).size() ? "clock" : "data"});
    }
    fixture.checkJsonRoundTrip();
    fixture.run();
    const auto narrowedType = ::wolvrix::lib::dialect::grh::stateLogicalType(graph, declaration);
    require(narrowedType.leafWidth() == 3 && narrowedType.width == int32_t(cells * 3) && narrowedType.shape == shape,
        "register array retained leaf8 instead of independent leaf3 demand");
    require(graph.valueWidth(current) == int32_t(cells * 3) &&
        std::equal(graph.valueShape(current).begin(), graph.valueShape(current).end(), shape.begin(), shape.end()),
        "whole state read lost its narrowed cell layout");
    require(graph.valueWidth(row) == 8 && graph.valueWidth(column) == 8 && graph.valueWidth(clock) == 1 &&
        graph.valueWidth(enable) == 1, "array-state rewrite narrowed a control/index endpoint");
    for (const auto slot : fill ? std::vector<std::size_t>{dataSlot} : std::vector<std::size_t>{dataSlot, dataSlot + 1})
        require(graph.valueLogicalType(graph.opOperands(writer)[slot]).leafWidth() == 3 &&
            graph.valueWidth(graph.opOperands(writer)[slot]) == (suffix ? 6 : 3),
            "array-state payload/mask was not repacked per suffix cell");
    if (nodes) {
        for (const auto& binding : graph.semanticBindingsForValue(current))
            require(binding.sourceWidth == 8 && binding.sourceBitOffset == 0 && binding.sourceBitWidth == 3 && binding.shape == shape,
                "array current endpoint lost original leaf geometry");
        const auto bindings = graph.semanticBindingsForNode(next);
        require(bindings.size() == 1 && bindings.front().sourceWidth == 8 && bindings.front().sourceBitWidth == 3 &&
            bindings.front().shape == shape && bindings.front().value == graph.opOperands(writer)[dataSlot],
            "array next endpoint was not rebound to truthful leaf geometry");
        const auto uses = graph.semanticBoundaryUsesForNode(next);
        require(uses.size() == graph.opOperands(writer).size(), "array writer lost native operand boundaries");
        for (const auto& use : uses) require(use.user == writer && use.operandIndex < graph.opOperands(writer).size() &&
            use.value == graph.opOperands(writer)[use.operandIndex], "array writer boundary uses a stale operand");
    }
}

void conservativeState(bool nodes, unsigned variant)
{
    Fixture fixture(nodes);
    auto& graph = fixture.graph;
    const auto cells = variant == 3 ? 65537 : 2;
    const auto storageType = fixture.type(cells * 8, {cells});
    const auto declaration = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl, graph.internSymbol("bank"));
    ::wolvrix::lib::dialect::grh::setStateLogicalType(graph, declaration, storageType);
    ::wolvrix::lib::dialect::grh::InitStep init{::wolvrix::lib::dialect::grh::InitKind::Fill, "8'h00"};
    if (variant == 0) { init.value.clear(); init.random = true; init.seed = 17; }
    ::wolvrix::lib::dialect::grh::setStateInitSpec(graph, declaration, {init});
    ValueId current;
    if (variant == 1) {
        current = fixture.compute("current", ::wolvrix::lib::dialect::grh::op::registerReadPort, fixture.type(16, {4}), {});
        graph.setAttr(graph.valueDef(current), "regSymbol", std::string("bank"));
        fixture.own("current", current);
    } else current = fixture.stateRead("current", storageType);
    const auto index = fixture.constant("index", 0);
    fixture.observe("selected", fixture.select("selected_value", current, std::array{index}));
    if (variant == 2 || variant == 4) {
        const auto enable = fixture.input("enable", 1), clock = fixture.input("clock", 1);
        const auto data = fixture.input("data", 16, variant == 2 ? std::vector<int64_t>{4} : std::vector<int64_t>{});
        const auto writer = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerWritePort);
        for (const auto input : {enable, data, clock}) graph.addOperand(writer, input);
        graph.setAttr(writer, "regSymbol", std::string("bank"));
        graph.setAttr(writer, "eventEdge", std::vector<std::string>{"posedge"});
        fixture.writerOrder.assign(graph, writer, "bank");
        if (variant == 4) fixture.own("flat_next", data, SemanticBindingRole::RegisterNext, writer);
    }
    fixture.run();
    require(::wolvrix::lib::dialect::grh::stateLogicalType(graph, declaration).leafWidth() == 8 && graph.valueWidth(current) == cells * 8,
        "array state with unsupported init/tiling/source geometry or budget changed its packed layout");
}

void legacyStorageEndpoint(bool array, bool offset, bool mismatched)
{
    Fixture fixture(true);
    auto& graph = fixture.graph;
    const auto shape = array ? std::vector<int64_t>{2} : std::vector<int64_t>{};
    const auto storageType = fixture.type(array ? 16 : 8, shape);
    const auto declaration = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl, graph.internSymbol("bank"));
    ::wolvrix::lib::dialect::grh::setStateLogicalType(graph, declaration, storageType);
    ::wolvrix::lib::dialect::grh::setStateInitSpec(graph, declaration, {{::wolvrix::lib::dialect::grh::InitKind::Constant, array ? "16'ha651" : "8'h51"}});
    const auto current = fixture.stateRead("current", storageType);
    const auto selected = array ? fixture.select("selected", current, std::array{fixture.constant("index", 0)}) : current;
    fixture.observe("selected", selected);
    auto& tree = graph.getOrCreateSemanticTree("array-state", "test", "top");
    const auto storage = graph.addSemanticNode({0, tree.root(), "legacy_storage", {declaration}, {}});
    SemanticBinding binding;
    binding.semantic = storage;
    binding.role = SemanticBindingRole::MemoryStorage;
    binding.operation = declaration;
    binding.sourceWidth = offset ? 12 : 8;
    binding.shape = shape;
    binding.sourceBitOffset = offset ? 4 : 0;
    binding.sourceBitWidth = mismatched ? 4 : offset ? 8 : -1;
    graph.addSemanticBinding(binding);
    fixture.run();
    const auto bindings = graph.semanticBindingsForNode(storage);
    require(bindings.size() == 1 && bindings.front().operation == declaration && !bindings.front().value &&
        bindings.front().sourceWidth == binding.sourceWidth && bindings.front().sourceBitOffset == binding.sourceBitOffset &&
        bindings.front().shape == shape && bindings.front().sourceBitWidth == (mismatched ? binding.sourceBitWidth : 3),
        "legacy declaration endpoint changed source geometry or retained an obsolete whole-leaf interval");
    require(::wolvrix::lib::dialect::grh::stateLogicalType(graph, declaration).leafWidth() == (mismatched ? 8 : 3),
        "legacy declaration endpoint narrowed an unrepresentable source interval");
}

void nativeFirrtlStorage(bool nodes, bool memory)
{
    namespace ingest = wolvrix::lib::ingest;
    ingest::IngestRequest request;
    request.sources.push_back({ingest::SourceLanguage::Firrtl,
        std::filesystem::path(WOLVRIX_F32_ARRAY_STATE_INPUT_DIR) /
            (memory ? "f32-used-bits-depth2-memory.fir" : "f32-used-bits-depth2-register.fir"), "depth2"});
    request.firrtl.nodeAnnotations = nodes;
    request.firrtl.initPolicy = ingest::FirrtlInitPolicy::Unknown;
    request.firrtl.invalidPolicy = ingest::FirrtlInvalidPolicy::Zero;
    auto imported = ingest::readSources(request);
    if (!imported.success()) for (const auto& diagnostic : imported.diagnostics) std::cerr << diagnostic.message << '\n';
    require(imported.success(), "native depth2 FIRRTL ingest failed");
    auto& design = *imported.design;
    const auto run = [&](const std::string& name) {
        std::string error;
        auto pass = transform::makePass(name, {}, error);
        require(bool(pass), error);
        ::wolvrix::lib::core::PassManager manager;
        manager.options().keepDeclaredSymbols = false;
        manager.addPass(std::move(pass));
        manager.addPass(std::make_unique<transform::GrhVerifyPass>());
        ::wolvrix::lib::core::PassDiagnostics diagnostics;
        const auto result = manager.run(design, diagnostics);
        if (!result.success) for (const auto& message : diagnostics.messages()) std::cerr << message.message << '\n';
        require(result.success, "native depth2 pass failed at " + name);
    };
    for (const std::string pass : {"xmr-resolve", "hier-flatten", "comb-loop-elim", "split-static-array", "dead-code-elim", "expr-opt"})
        run(pass);
    auto& graph = *design.findGraph("top");
    OperationId declaration;
    std::vector<OperationId> reads, writers;
    for (const auto operation : graph.operations()) {
        const auto kind = graph.opKind(operation);
        if (kind == ::wolvrix::lib::dialect::grh::op::registerDecl) {
            require(!declaration, "native depth2 fixture unexpectedly has multiple state declarations");
            declaration = operation;
        } else if (kind == ::wolvrix::lib::dialect::grh::op::registerReadArrayPort) reads.push_back(operation);
        else if (kind == ::wolvrix::lib::dialect::grh::op::registerWriteArrayPort || kind == ::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort)
            writers.push_back(operation);
    }
    require(declaration && reads.size() == 1 && writers.size() == 1, "native depth2 fixture lost its storage ports");
    const auto beforeType = ::wolvrix::lib::dialect::grh::stateLogicalType(graph, declaration);
    require(beforeType.width == 16 && beforeType.leafWidth() == 8 && beforeType.shape == std::vector<int64_t>{2} &&
        bool(::wolvrix::lib::core::readAttribute<std::string>(graph, declaration, "firrtl.memory")) == memory,
        "native depth2 fixture did not expose canonical memory/register metadata");
    run("used-bits");
    const auto leaf = memory ? 8 : 3;
    const auto afterType = ::wolvrix::lib::dialect::grh::stateLogicalType(graph, declaration);
    require(afterType.width == 2 * leaf && afterType.leafWidth() == leaf && afterType.shape == beforeType.shape,
        memory ? "canonical FIRRTL memory narrowed despite its full-width reader policy" :
                 "ordinary native FIRRTL array register lost its narrowing opportunity");
    const auto read = reads.front(), writer = writers.front();
    require(graph.valueWidth(graph.opResults(read).front()) == leaf, "native storage read lost its required leaf demand");
    const auto operands = graph.opOperands(writer);
    const auto eventStart = ::wolvrix::lib::dialect::grh::firstEventOperandIndex(graph, writer).value();
    const auto firstData = eventStart - (memory ? 2 : 1);
    for (std::size_t slot = firstData; slot < eventStart; ++slot)
        require(graph.valueWidth(operands[slot]) == leaf, "native storage writer data/mask lost its required leaf demand");
    require(graph.valueWidth(operands[0]) == 1 && graph.valueWidth(operands[1]) == 1 &&
        graph.valueWidth(operands.back()) == 1 && graph.valueWidth(graph.findValue("data")) == 8,
        "native storage rewrite altered control/index or formal payload widths");
    require(graph.validateSemanticTree().empty() && graph.validateSemanticBindings().empty() && graph.validateUseLists().empty(),
        "native storage rewrite left invalid source/use geometry");
}

void scalarMemoryPipelineState(bool nodes)
{
    Fixture fixture(nodes);
    auto& graph = fixture.graph;
    const auto storageType = fixture.type(8);
    const auto declaration = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl, graph.internSymbol("bank"));
    ::wolvrix::lib::dialect::grh::setStateLogicalType(graph, declaration, storageType);
    graph.setAttr(declaration, "firrtl.memoryPipeline", true);
    ::wolvrix::lib::dialect::grh::setStateInitSpec(graph, declaration, {{::wolvrix::lib::dialect::grh::InitKind::Constant, "8'h51"}});
    const auto current = fixture.stateRead("current", storageType);
    fixture.observe("selected", current);
    fixture.run();
    require(::wolvrix::lib::dialect::grh::stateLogicalType(graph, declaration).width == 3 && graph.valueWidth(current) == 3 &&
        ::wolvrix::lib::core::readAttribute<bool>(graph, declaration, "firrtl.memoryPipeline").value_or(false),
        "array memory policy changed existing scalar pipeline-state narrowing");
}

void checkSampledArrayBehavior(const Graph& graph, std::string_view stage)
{
    require(std::ranges::none_of(graph.operations(), [&](auto op) {
        return operationEffect(graph, op) == OpEffect::External;
    }), "sampled-array fixture has a new external effect " + std::string(stage));
    const firrtl_test::FourStateFixture fixture(graph);
    auto registers = fixture.initialRegisters();
    const auto clock = graph.inputPortValue("clock"), enable = graph.inputPortValue("enable");
    const auto data = graph.inputPortValue("data");
    firrtl_test::FourStateFixture::Inputs previous{{clock, 0}, {enable, 0}, {data, 0}};
    std::optional<unsigned> sampled;
    for (unsigned pattern = 0; pattern < 16; ++pattern) {
        const unsigned packed = (pattern * 0x1111) & 0xffff;
        for (unsigned enabled = 0; enabled < 2; ++enabled) {
            for (unsigned edge = 0; edge < 2; ++edge) {
                const firrtl_test::FourStateFixture::Inputs current{{clock, edge}, {enable, enabled}, {data, packed}};
                fixture.step(previous, current, registers);
                previous = current;
                if (edge && enabled) sampled = packed;
                for (unsigned lane = 0; lane < 8; ++lane) {
                    const auto rhs = graph.outputPortValue("rhs" + std::to_string(lane));
                    const auto state = graph.outputPortValue("current" + std::to_string(lane));
                    const auto shift = lane * 2;
                    const auto stateExpected = sampled ? slang::SVInt(1, (*sampled >> shift) & 1, false)
                                                       : slang::SVInt::createFillX(1, false);
                    const auto message = " for pattern " + std::to_string(pattern) + ", enable " +
                        std::to_string(enabled) + ", clock " + std::to_string(edge) +
                        ", lane " + std::to_string(lane) + " " + std::string(stage);
                    require(exactlyEqual(fixture.evaluate(rhs, current, registers),
                                         slang::SVInt(2, (packed >> shift) & 3, false)),
                            "sampled-array changed the RHS" + message);
                    require(exactlyEqual(fixture.evaluate(state, current, registers), stateExpected),
                            "sampled-array changed the stored low bit" + message);
                }
            }
        }
    }
}

void nativeSampledArrayAnchors()
{
    namespace ingest = wolvrix::lib::ingest;
    ingest::IngestRequest request;
    request.sources.push_back({ingest::SourceLanguage::Firrtl,
        std::filesystem::path(WOLVRIX_F32_ARRAY_STATE_INPUT_DIR) / "f32-used-bits-sampled-array.fir", "sampled-array"});
    request.firrtl.nodeAnnotations = true;
    request.firrtl.initPolicy = ingest::FirrtlInitPolicy::Unknown;
    request.firrtl.invalidPolicy = ingest::FirrtlInvalidPolicy::Zero;
    auto imported = ingest::readSources(request);
    require(imported.success(), "native sampled-array FIRRTL ingest failed");
    auto& design = *imported.design;
    const auto run = [&](const std::string& name) {
        std::string error;
        auto pass = transform::makePass(name, {}, error);
        require(bool(pass), error);
        ::wolvrix::lib::core::PassManager manager;
        manager.options().keepDeclaredSymbols = false;
        manager.addPass(std::move(pass));
        manager.addPass(std::make_unique<transform::GrhVerifyPass>());
        ::wolvrix::lib::core::PassDiagnostics diagnostics;
        const auto result = manager.run(design, diagnostics);
        if (!result.success) for (const auto& message : diagnostics.messages()) std::cerr << message.message << '\n';
        require(result.success, "native sampled-array pass failed at " + name);
    };
    for (const std::string pass : {"xmr-resolve", "hier-flatten", "comb-loop-elim", "split-static-array", "dead-code-elim", "expr-opt"})
        run(pass);
    auto& graph = *design.findGraph("SyntheticArrayRhs");
    std::map<SemanticId, std::vector<ValueId>> originalAnchors;
    for (SemanticId node = 1; node < graph.semanticTree()->nodeCapacity(); ++node)
        if (graph.semanticTree()->contains(node))
            originalAnchors.emplace(node, graph.semanticNodeAnchors(node));
    const std::vector<OperationId> originalOperations(graph.operations().begin(), graph.operations().end());
    wolvrix::lib::core::StoreJson store;
    const auto json = store.storeToString(design);
    require(json.has_value(), "sampled-array reference store failed");
    const auto reference = Design::fromJsonString(*json);
    checkSampledArrayBehavior(*reference.findGraph("SyntheticArrayRhs"), "before UsedBits");
    run("used-bits");
    checkSampledArrayBehavior(graph, "after UsedBits");
    for (const auto& [node, anchors] : originalAnchors)
        require(graph.semanticNodeAnchors(node) == anchors,
            "operand reconstruction added complete result anchors to " + graph.semanticNodeState(node).name);
    std::size_t helpers = 0;
    for (const auto operation : graph.operations())
        if (std::find(originalOperations.begin(), originalOperations.end(), operation) == originalOperations.end()) {
            ++helpers;
            require(!graph.opSemanticIds(operation).empty(), "sampled-array helper lost operation ownership");
            for (const auto value : graph.opResults(operation))
                require(graph.valueSemanticIds(value).empty(), "sampled-array operand fragment became a result anchor");
        }
    require(helpers > 0, "sampled-array did not exercise operand reconstruction");
    std::size_t states = 0;
    for (const auto operation : graph.operations()) if (graph.opKind(operation) == ::wolvrix::lib::dialect::grh::op::registerDecl) {
        ++states;
        require(::wolvrix::lib::dialect::grh::stateLogicalType(graph, operation).width == 1, "sampled-array state did not narrow to low1");
    }
    require(states == 8, "sampled-array lost a state cell");
    for (const auto& connection : ::wolvrix::lib::transform::semanticConnections(graph).connections) if (connection.source) {
        const auto& source = graph.semanticNodeState(*connection.source).name;
        const auto& target = graph.semanticNodeState(connection.target).name;
        require(source.find("$NEXT") == std::string::npos || target.find("$NEXT") != std::string::npos ||
                target.starts_with("bank_"), "operand reconstruction invented a NEXT-to-RHS dependency");
    }
}
} // namespace

int main()
{
    bool failed = false;
    try {
        nativeSampledArrayAnchors();
        std::cout << "native sampled-array result anchors passed\n";
    } catch (const std::exception& error) {
        std::cerr << "native sampled-array result anchors: " << error.what() << '\n';
        failed = true;
    }
    for (const bool nodes : {false, true}) for (const bool memory : {false, true}) {
        try {
            nativeFirrtlStorage(nodes, memory);
            std::cout << "native depth2 nodes=" << nodes << " memory=" << memory << " passed\n";
        } catch (const std::exception& error) {
            std::cerr << "native depth2 nodes=" << nodes << " memory=" << memory << ": " << error.what() << '\n';
            failed = true;
        }
    }
    for (const bool nodes : {false, true}) {
        try {
            scalarMemoryPipelineState(nodes);
            std::cout << "scalar memory-pipeline nodes=" << nodes << " passed\n";
        } catch (const std::exception& error) {
            std::cerr << "scalar memory-pipeline nodes=" << nodes << ": " << error.what() << '\n';
            failed = true;
        }
    }
    for (const bool nodes : {false, true}) for (unsigned variant = 0; variant < 5; ++variant) {
        try {
            arrayState(nodes, variant == 1 || variant == 2, variant == 2, variant >= 3, variant == 4);
            std::cout << "nodes=" << nodes << " variant=" << variant << " passed\n";
        } catch (const std::exception& error) {
            std::cerr << "nodes=" << nodes << " variant=" << variant << ": " << error.what() << '\n';
            failed = true;
        }
    }
    for (const bool array : {false, true}) for (const bool offset : {false, true}) for (const bool mismatched : {false, true}) {
        try {
            legacyStorageEndpoint(array, offset, mismatched);
            std::cout << "legacy storage array=" << array << " offset=" << offset << " mismatched=" << mismatched << " passed\n";
        } catch (const std::exception& error) {
            std::cerr << "legacy storage array=" << array << " offset=" << offset << " mismatched=" << mismatched << ": " << error.what() << '\n';
            failed = true;
        }
    }
    for (const bool nodes : {false, true}) for (unsigned variant = 0; variant < 5; ++variant) {
        if (!nodes && variant == 4) continue;
        try {
            conservativeState(nodes, variant);
            std::cout << "conservative nodes=" << nodes << " variant=" << variant << " passed\n";
        } catch (const std::exception& error) {
            std::cerr << "conservative nodes=" << nodes << " variant=" << variant << ": " << error.what() << '\n';
            failed = true;
        }
    }
    return failed ? 1 : 0;
}
