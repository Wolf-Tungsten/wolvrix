#include "dialect/grh/comb_array_update.hpp"
#include "dialect/grh/ops.hpp"
#include "core/load.hpp"
#include "core/op_definition.hpp"
#include "core/store.hpp"
#include "core/transform.hpp"
#include "transform/hier_flatten.hpp"
#include "transform/verify.hpp"
#include "transform/xmr_resolve.hpp"
#include "slang/numeric/SVInt.h"

#include <algorithm>
#include <array>
#include <iostream>
#include <limits>
#include <stdexcept>

namespace {
using namespace wolvrix::lib;
using namespace wolvrix::lib::core;

void require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

template<typename Action> void rejects(Action&& action, const char* message) {
    bool rejected = false;
    try { action(); } catch (const std::exception&) { rejected = true; }
    require(rejected, message);
}

ValueId input(Graph& graph, LogicalType type) {
    const auto value = graph.createValue(type);
    graph.bindInputPort("v" + std::to_string(value.index), value);
    return value;
}

slang::SVInt bits(const char* literal) { return slang::SVInt::fromString(literal); }

bool verifies(Design& design) {
    ::wolvrix::lib::core::PassManager manager;
    manager.addPass(std::make_unique<transform::GrhVerifyPass>());
    ::wolvrix::lib::core::PassDiagnostics diagnostics;
    return manager.run(design, diagnostics).success && !diagnostics.hasError();
}

void layoutAndPersistence() {
    Design design;
    auto& graph = design.createGraph("updates");
    design.markAsTop(graph.symbol());
    const LogicalType type{ValueType::Logic, 48, false, LogicDomain::TwoState, {2, 3}};
    const LogicalType byte{ValueType::Logic, 8, false, LogicDomain::TwoState, {}};
    const LogicalType bit{ValueType::Logic, 1, false, LogicDomain::TwoState, {}};
    const LogicalType index{ValueType::Logic, 65, false, LogicDomain::TwoState, {}};
    const auto base = input(graph, type), enable = input(graph, bit);
    const auto i = input(graph, index), j = input(graph, index);
    const auto data = input(graph, byte);
    auto rowType = type; rowType.width = 24; rowType.shape = {3};
    const auto row = input(graph, rowType);
    const std::array indices{i, j};
    const std::array rows{i};
    const std::array updates{::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{enable, indices, data},
                            ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{enable, rows, row},
                            ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{enable, {}, base}};
    const auto result = ::wolvrix::lib::dialect::grh::createCombArrayUpdate(graph, base, updates);
    graph.bindOutputPort("result", result);
    const auto operation = graph.valueDef(result);
    require(parseOperationKind("grh.combArrayUpdate") == ::wolvrix::lib::dialect::grh::op::combArrayUpdate, "kind not registered");
    require(operationEffect(graph, operation) == OpEffect::Pure && canCseOperation(graph, operation),
            "update is not pure/CSE eligible");
    const ::wolvrix::lib::dialect::grh::CombArrayUpdateView view(graph, operation);
    require(view.base() == base && view.size() == 3, "wrong array update layout");
    std::size_t ordinal = 0;
    for (const auto entry : view) {
        require(entry.enable == updates[ordinal].enable && entry.data == updates[ordinal].data &&
                std::ranges::equal(entry.indices, updates[ordinal].indices), "groups not preserved");
        ++ordinal;
    }
    require(verifies(design), "valid mixed-rank update failed grh.verify");
    ::wolvrix::lib::core::StoreJson writer;
    const auto text = writer.storeToString(design);
    require(text.has_value(), "store failed");
    ::wolvrix::lib::core::LoadJson reader;
    auto loaded = reader.load(*text);
    require(verifies(loaded) && writer.storeToString(loaded) == text, "update roundtrip changed operands/type/attrs");
    auto cloned = design.clone();
    require(verifies(cloned) && writer.storeToString(cloned) == text, "clone changed update");
    graph.setAttr(operation, "indexCounts", std::vector<int64_t>{-1});
    const auto malformed = writer.storeToString(design);
    require(malformed.has_value(), "malformed raw op could not be serialized for loader test");
    rejects([&] { reader.load(*malformed); }, "loader accepted malformed update groups");
}

void invalidContracts() {
    for (unsigned bad = 0; bad != 23; ++bad) {
        Design design;
        auto& graph = design.createGraph("invalid");
        LogicalType baseType{ValueType::Logic, 16, false, LogicDomain::TwoState, {2}};
        LogicalType bit{ValueType::Logic, 1, false, LogicDomain::TwoState, {}};
        LogicalType index{ValueType::Logic, 4, false, LogicDomain::TwoState, {}};
        LogicalType dataType{ValueType::Logic, 8, false, LogicDomain::TwoState, {}};
        if (bad == 7) bit.width = 2;
        if (bad == 8) bit.isSigned = true;
        if (bad == 9) bit.shape = {1};
        if (bad == 10) index.isSigned = true;
        if (bad == 11) index.shape = {1};
        if (bad == 12) dataType.width = 4;
        if (bad == 13) dataType.shape = {1};
        if (bad == 14) dataType.domain = LogicDomain::FourState;
        if (bad == 16) bit.domain = LogicDomain::FourState;
        if (bad == 17) index.domain = LogicDomain::FourState;
        if (bad == 18) baseType.shape.clear();
        if (bad == 22) dataType.isSigned = true;
        const auto base = input(graph, baseType), enable = input(graph, bit);
        const auto i = input(graph, index), data = input(graph, dataType);
        const auto operation = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::combArrayUpdate);
        for (auto value : {base, enable, i}) graph.addOperand(operation, value);
        if (bad == 4) graph.addOperand(operation, i);
        if (bad != 6) graph.addOperand(operation, data);
        if (bad == 5) graph.addOperand(operation, data);
        auto outputType = baseType;
        if (bad == 15) outputType.isSigned = true;
        const auto result = graph.createValue(outputType);
        if (bad != 21) graph.addResult(operation, result);
        if (bad == 19) graph.addResult(operation, graph.createValue(outputType));
        if (bad != 0) graph.setAttr(operation, "indexCounts", bad == 1 ? std::vector<int64_t>{} :
            bad == 2 ? std::vector<int64_t>{-1} :
            bad == 3 ? std::vector<int64_t>{std::numeric_limits<int64_t>::max()} :
            bad == 4 ? std::vector<int64_t>{2} : std::vector<int64_t>{1});
        if (bad == 20) graph.setAttr(operation, "indexCounts", std::string("1"));
        require(!verifyOpDefinition(graph, operation).empty(), "invalid update case " + std::to_string(bad) + " passed");
        require(!verifies(design), "grh.verify accepted invalid update " + std::to_string(bad));
    }
    Design design;
    auto& graph = design.createGraph("constructor");
    const auto base = input(graph, {ValueType::Logic, 16, false, LogicDomain::TwoState, {2}});
    const auto before = graph.operations().size();
    rejects([&] { ::wolvrix::lib::dialect::grh::createCombArrayUpdate(graph, base, {}); }, "builder accepted no updates");
    require(graph.operations().size() == before, "rejected builder changed graph");
}

void orderedValues() {
    Design design;
    auto& graph = design.createGraph("values");
    const auto base = input(graph, {ValueType::Logic, 48, false, LogicDomain::FourState, {2, 3}});
    const auto enable = input(graph, {ValueType::Logic, 1, false});
    const auto i = input(graph, {ValueType::Logic, 65, false});
    const auto j = input(graph, {ValueType::Logic, 2, false});
    const auto byte = input(graph, {ValueType::Logic, 8, false});
    const auto row = input(graph, {ValueType::Logic, 24, false, LogicDomain::FourState, {3}});
    const auto rowIndex = input(graph, graph.valueLogicalType(i));
    const auto rowEnable = input(graph, graph.valueLogicalType(enable));
    const auto finalEnable = input(graph, graph.valueLogicalType(enable));
    const auto finalI = input(graph, graph.valueLogicalType(i));
    const auto finalJ = input(graph, graph.valueLogicalType(j));
    const auto finalData = input(graph, graph.valueLogicalType(byte));
    const std::array ij{i, j};
    const std::array rows{rowIndex};
    const std::array finalIndices{finalI, finalJ};
    const auto result = ::wolvrix::lib::dialect::grh::createCombArrayUpdate(graph, base, std::array{
        ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{enable, ij, byte}, ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{rowEnable, rows, row},
        ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{finalEnable, finalIndices, finalData}});
    const auto operation = graph.valueDef(result);
    const std::vector values{bits("48'h050403020100"), bits("1'b1"), bits("65'd1"), bits("2'd2"), bits("8'haa"),
        bits("1'b1"), bits("65'd1"), bits("24'hccbbdd"),
        bits("1'b1"), bits("65'd0"), bits("2'd1"), bits("8'hee")};
    require(exactlyEqual(::wolvrix::lib::dialect::grh::evaluateCombArrayUpdate(graph, operation, values), bits("48'hccbbdd02ee00")),
            "overlapping multi-dimensional updates lost order");
    auto outside = values;
    outside[2] = bits("65'h10000000000000000");
    outside[5] = bits("1'b0"); outside[8] = bits("1'b0");
    require(exactlyEqual(::wolvrix::lib::dialect::grh::evaluateCombArrayUpdate(graph, operation, outside), values[0]),
            "wide index truncated into valid range");
    outside[8] = bits("1'b1");
    require(exactlyEqual(::wolvrix::lib::dialect::grh::evaluateCombArrayUpdate(graph, operation, outside), bits("48'h05040302ee00")),
            "OOB update suppressed a later valid update");
}

void fourStateValues() {
    Design design;
    auto& graph = design.createGraph("four_state");
    const auto base = input(graph, {ValueType::Logic, 4, false, LogicDomain::FourState, {4}});
    const auto enable = input(graph, {ValueType::Logic, 1, false});
    const auto index = input(graph, {ValueType::Logic, 1, false});
    const auto data = input(graph, {ValueType::Logic, 1, false});
    const std::array indices{index};
    const auto result = ::wolvrix::lib::dialect::grh::createCombArrayUpdate(graph, base, std::array{::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{enable, indices, data}});
    const auto operation = graph.valueDef(result);
    for (const auto& [en, at, payload, expected] : std::array{
            std::array{"1'b1", "1'b1", "1'bz", "4'b01z1"},
            std::array{"1'bx", "1'b0", "1'b0", "4'b010x"},
            std::array{"1'b1", "1'bx", "1'b1", "4'b01x1"},
            std::array{"1'b0", "1'bx", "1'bz", "4'b0101"}}) {
        const std::array values{bits("4'b0101"), bits(en), bits(at), bits(payload)};
        require(exactlyEqual(::wolvrix::lib::dialect::grh::evaluateCombArrayUpdate(graph, operation, values), bits(expected)),
                "four-state update changed known bits, unknown control or Z payload");
    }
    // Whole-array updates have no indices and preserve exact X/Z patterns.
    const auto wholeData = input(graph, graph.valueLogicalType(base));
    const auto whole = ::wolvrix::lib::dialect::grh::createCombArrayUpdate(graph, base, std::array{::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{enable, {}, wholeData}});
    const std::array wholeValues{bits("4'b0000"), bits("1'b1"), bits("4'bxz10")};
    require(exactlyEqual(::wolvrix::lib::dialect::grh::evaluateCombArrayUpdate(graph, graph.valueDef(whole), wholeValues), bits("4'bxz10")),
            "whole-array update lost X/Z");
}

void immutableBaseSnapshot() {
    Design design;
    auto& graph = design.createGraph("base_snapshot");
    const auto base = input(graph, {ValueType::Logic, 16, false, LogicDomain::FourState, {2}});
    const auto enable = input(graph, {ValueType::Logic, 1, false});
    const auto index = input(graph, {ValueType::Logic, 1, false});
    const auto data = input(graph, {ValueType::Logic, 8, false});
    const auto secondIndex = input(graph, {ValueType::Logic, 1, false});
    const auto secondData = input(graph, {ValueType::Logic, 8, false});
    const std::array indices{index};
    const std::array secondIndices{secondIndex};
    const auto result = ::wolvrix::lib::dialect::grh::createCombArrayUpdate(graph, base, std::array{
        ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{enable, indices, data}, ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{enable, {}, base},
        ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{enable, secondIndices, secondData}});
    const std::array values{bits("16'h1234"), bits("1'b1"), bits("1'b0"), bits("8'hff"),
        bits("1'b1"), bits("16'h1234"), bits("1'b1"), bits("1'b1"), bits("8'haa")};
    require(exactlyEqual(::wolvrix::lib::dialect::grh::evaluateCombArrayUpdate(graph, graph.valueDef(result), values), bits("16'haa34")),
            "base used as later data observed an intermediate mutable result");
}

void unknownPromotionPreservesKnownBytes() {
    Design design;
    auto& graph = design.createGraph("unknown_promotion");
    const auto base = input(graph, {ValueType::Logic, 96, false, LogicDomain::FourState, {12}});
    const auto enable = input(graph, {ValueType::Logic, 1, false});
    const auto index = input(graph, {ValueType::Logic, 4, false});
    const auto data = input(graph, {ValueType::Logic, 8, false});
    const std::array indices{index};
    const auto result = ::wolvrix::lib::dialect::grh::createCombArrayUpdate(graph, base, std::array{::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{enable, indices, data}});
    for (const auto& [en, payload, expected] : std::array{
            std::array{"1'bx", "8'h00", "96'h102030405060708090a0b0xx"},
            std::array{"1'b1", "8'hzz", "96'h102030405060708090a0b0zz"}}) {
        const std::array values{bits("96'h102030405060708090a0b0ff"), bits(en), bits("4'd0"), bits(payload)};
        require(exactlyEqual(::wolvrix::lib::dialect::grh::evaluateCombArrayUpdate(graph, graph.valueDef(result), values), bits(expected)),
                "introducing low X/Z corrupted known high bytes");
    }
}

void hierarchyRemapping() {
    // One instance exercises source consumption, two exercise shared-source
    // imports. Both topology planners must preserve the complete new operation.
    for (const bool global : {false, true}) for (const unsigned copies : {1u, 2u}) {
        Design design;
        auto& child = design.createGraph("child");
        auto& childTree = child.getOrCreateSemanticTree("fixture", "top", "child");
        const LogicalType array{ValueType::Logic, 48, false, LogicDomain::FourState, {2, 3}};
        const std::array names{"base", "enable", "i", "j", "data", "row"};
        const std::array types{array,
            LogicalType{ValueType::Logic, 1, false, LogicDomain::TwoState, {}},
            LogicalType{ValueType::Logic, 65, false, LogicDomain::TwoState, {}},
            LogicalType{ValueType::Logic, 3, false, LogicDomain::FourState, {}},
            LogicalType{ValueType::Logic, 8, false, LogicDomain::FourState, {}},
            LogicalType{ValueType::Logic, 24, false, LogicDomain::FourState, {3}}};
        std::array<ValueId, 6> formal;
        for (std::size_t index = 0; index < formal.size(); ++index) {
            formal[index] = child.createValue(child.internSymbol(names[index]), types[index]);
            child.bindInputPort(names[index], formal[index]);
            const auto node = childTree.addNode(childTree.root(), names[index]);
            child.setValueSemanticIds(formal[index], {&node, 1});
        }
        const std::array ij{formal[2], formal[3]};
        const std::array rowIndex{formal[2]};
        const auto updated = ::wolvrix::lib::dialect::grh::createCombArrayUpdate(child, formal[0], std::array{
            ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{formal[1], ij, formal[4]},
            ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{formal[1], rowIndex, formal[5]},
            ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{formal[1], {}, formal[0]}});
        child.bindOutputPort("y", updated);
        const auto outputNode = childTree.addNode(childTree.root(), "y");
        child.setValueSemanticIds(updated, {&outputNode, 1});
        child.setOpSemanticIds(child.valueDef(updated), {&outputNode, 1});

        auto& top = design.createGraph("top");
        design.markAsTop("top");
        auto& tree = top.getOrCreateSemanticTree("fixture", "top", "top");
        std::vector<std::array<ValueId, 6>> actuals(copies);
        std::vector<ValueId> outputs(copies);
        std::vector<SemanticId> outputNodes(copies);
        for (unsigned copy = 0; copy < copies; ++copy) {
            const auto name = "u" + std::to_string(copy);
            const auto path = tree.addPath(tree.root(), name);
            const auto instance = top.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::instance);
            std::vector<SemanticId> instanceNodes;
            for (std::size_t index = 0; index < formal.size(); ++index) {
                const auto actualName = name + "_" + names[index];
                const auto actual = top.createValue(top.internSymbol(actualName), types[index]);
                top.bindInputPort(actualName, actual);
                const auto node = tree.addNode(path, names[index]);
                top.setValueSemanticIds(actual, {&node, 1});
                top.addOperand(instance, actual);
                actuals[copy][index] = actual;
                instanceNodes.push_back(node);
            }
            const auto output = top.createValue(top.internSymbol(name + "_y"), array);
            top.bindOutputPort(name + "_y", output);
            const auto node = tree.addNode(path, "y");
            top.setValueSemanticIds(output, {&node, 1});
            outputNodes[copy] = node;
            outputs[copy] = output;
            instanceNodes.push_back(node);
            top.setOpSemanticIds(instance, instanceNodes);
            top.addResult(instance, output);
            top.setAttr(instance, "moduleName", std::string("child"));
            top.setAttr(instance, "instanceName", name);
            top.setAttr(instance, "inputPortName", std::vector<std::string>(names.begin(), names.end()));
            top.setAttr(instance, "outputPortName", std::vector<std::string>{"y"});
        }
        transform::HierFlattenOptions options;
        options.useGlobalPlan = global;
        options.numThreads = 2;
        ::wolvrix::lib::core::PassManager manager;
        manager.addPass(std::make_unique<transform::XmrResolvePass>());
        manager.addPass(std::make_unique<transform::HierFlattenPass>(options));
        manager.addPass(std::make_unique<transform::GrhVerifyPass>());
        ::wolvrix::lib::core::PassDiagnostics diagnostics;
        require(manager.run(design, diagnostics).success && !diagnostics.hasError(),
                "xmr/flatten rejected a valid array update hierarchy");
        require(top.validateSemanticTree().empty() && top.validateUseLists().empty() && tree.isFlat(),
                "array update hierarchy corrupted Node anchors or uses");
        std::vector<OperationId> mapped;
        for (const auto operation : top.operations())
            if (top.opKind(operation) == ::wolvrix::lib::dialect::grh::op::combArrayUpdate) mapped.push_back(operation);
        require(mapped.size() == copies, "flatten lost or shared an instance's update operation");
        for (unsigned copy = 0; copy < copies; ++copy) {
            const auto operation = top.valueDef(outputs[copy]);
            const ::wolvrix::lib::dialect::grh::CombArrayUpdateView view(top, operation);
            require(::wolvrix::lib::dialect::grh::verifyCombArrayUpdate(top, operation).empty() &&
                    top.valueLogicalType(outputs[copy]) == array && view.size() == 3 &&
                    view.base() == actuals[copy][0], "flatten changed result/base full type or grouping");
            std::size_t ordinal = 0;
            for (const auto entry : view) {
                require(entry.enable == actuals[copy][1], "instance enable mapped to another value");
                const std::size_t rank = ordinal == 0 ? 2 : ordinal == 1 ? 1 : 0;
                require(entry.indices.size() == rank, "flatten changed mixed indexCounts");
                for (std::size_t axis = 0; axis < rank; ++axis)
                    require(entry.indices[axis] == actuals[copy][axis + 2], "instance index mapped to another value");
                const auto expectedData = actuals[copy][ordinal == 0 ? 4 : ordinal == 1 ? 5 : 0];
                require(entry.data == expectedData, "instance data mapped to another value");
                ++ordinal;
            }
            require(top.semanticNodeOperations(outputNodes[copy]) == std::vector<OperationId>{operation} &&
                    top.semanticNodeAnchors(outputNodes[copy]) == std::vector<ValueId>{outputs[copy]},
                    "flatten did not assign the actual update to its output Node");
        }
        // Clone and shared-column attr imports must detach mutable group lists.
        auto cloned = design.clone();
        auto& clone = *cloned.findGraph("top");
        const auto clonedOperation = clone.valueDef(clone.outputPorts().front().value);
        clone.setAttr(clonedOperation, "indexCounts", std::vector<int64_t>{0});
        require(::wolvrix::lib::dialect::grh::verifyCombArrayUpdate(clone, clonedOperation) != "" &&
                ::wolvrix::lib::dialect::grh::verifyCombArrayUpdate(top, top.valueDef(outputs.front())).empty(),
                "mutating a clone changed the source's update grouping");
        if (copies == 2) {
            top.setAttr(top.valueDef(outputs[0]), "indexCounts", std::vector<int64_t>{0});
            require(::wolvrix::lib::dialect::grh::verifyCombArrayUpdate(top, top.valueDef(outputs[1])).empty(),
                    "mutating one flattened instance changed another's group list");
        }
    }
}

void crossModuleUpdateOperands() {
    for (const unsigned copies : {1u, 2u}) for (const bool global : {false, true}) {
        Design design;
        auto& source = design.createGraph("source");
        const LogicalType array{ValueType::Logic, 16, false, LogicDomain::FourState, {1, 2, 1}};
        const std::array names{"base", "enable", "i", "j", "data", "row"};
        const std::array literals{"16'h1234", "1'b1", "65'd0", "2'd1", "8'hab", "16'hcdef"};
        const std::array types{array, LogicalType{ValueType::Logic, 1, false},
            LogicalType{ValueType::Logic, 65, false}, LogicalType{ValueType::Logic, 2, false},
            LogicalType{ValueType::Logic, 8, false, LogicDomain::FourState, {1}},
            LogicalType{ValueType::Logic, 16, false, LogicDomain::FourState, {2, 1}}};
        for (std::size_t index = 0; index < names.size(); ++index) {
            const auto value = source.createValue(source.internSymbol(names[index]), types[index]);
            const auto operation = source.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::constant);
            source.setAttr(operation, "constValue", std::string(literals[index]));
            source.addResult(operation, value);
        }
        auto& top = design.createGraph("top");
        design.markAsTop("top");
        std::vector<ValueId> results;
        for (unsigned copy = 0; copy < copies; ++copy) {
            const auto name = "u" + std::to_string(copy);
            const auto instance = top.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::instance);
            top.setAttr(instance, "moduleName", std::string("source"));
            top.setAttr(instance, "instanceName", name);
            top.setAttr(instance, "inputPortName", std::vector<std::string>{});
            top.setAttr(instance, "outputPortName", std::vector<std::string>{});
            top.setAttr(instance, "inoutPortName", std::vector<std::string>{});
            std::array<ValueId, 6> references;
            for (std::size_t index = 0; index < references.size(); ++index) {
                references[index] = top.createValue(types[index]);
                const auto operation = top.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::xmrRead);
                top.setAttr(operation, "xmrPath", name + "." + names[index]);
                top.addResult(operation, references[index]);
            }
            const std::array ij{references[2], references[3]};
            const std::array rowIndex{references[2]};
            const auto result = ::wolvrix::lib::dialect::grh::createCombArrayUpdate(top, references[0], std::array{
                ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{references[1], ij, references[4]},
                ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{references[1], rowIndex, references[5]},
                ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{references[1], {}, references[0]}});
            top.bindOutputPort(name, result);
            results.push_back(result);
        }
        ::wolvrix::lib::core::PassManager xmr;
        xmr.addPass(std::make_unique<transform::XmrResolvePass>());
        ::wolvrix::lib::core::PassDiagnostics diagnostics;
        require(xmr.run(design, diagnostics).success && !diagnostics.hasError(),
                "actual cross-module update operands failed XMR resolve");
        for (const auto operation : top.operations())
            require(top.opKind(operation) != ::wolvrix::lib::dialect::grh::op::xmrRead, "XMR read survived resolution");
        for (const auto result : results)
            require(::wolvrix::lib::dialect::grh::verifyCombArrayUpdate(top, top.valueDef(result)).empty(), "XMR remap lost suffix types or groups");
        transform::HierFlattenOptions options;
        options.useGlobalPlan = global;
        ::wolvrix::lib::core::PassManager flatten;
        flatten.addPass(std::make_unique<transform::HierFlattenPass>(options));
        flatten.addPass(std::make_unique<transform::GrhVerifyPass>());
        ::wolvrix::lib::core::PassDiagnostics flatDiagnostics;
        require(flatten.run(design, flatDiagnostics).success && !flatDiagnostics.hasError(),
                "flatten of actual cross-module update operands failed");
        require(top.validateUseLists().empty(), "XMR/flatten corrupted update use lists");
        for (const auto result : results) {
            const auto operation = top.valueDef(result);
            require(::wolvrix::lib::dialect::grh::verifyCombArrayUpdate(top, operation).empty() && top.valueLogicalType(result) == array,
                    "XMR/flatten changed size-one axes or ordered groups");
            std::vector<slang::SVInt> values;
            for (auto operand : top.opOperands(operation)) {
                for (unsigned depth = 0; depth < 32; ++depth) {
                    const auto producer = top.valueDef(operand);
                    if (top.opKind(producer) != ::wolvrix::lib::dialect::grh::op::assign) break;
                    operand = top.opOperands(producer).front();
                }
                const auto producer = top.valueDef(operand);
                require(top.opKind(producer) == ::wolvrix::lib::dialect::grh::op::constant, "XMR operand did not reach its source constant");
                values.push_back(bits(std::string(top.opAttrRange(producer).find("constValue")->value().asString()).c_str()));
            }
            require(exactlyEqual(::wolvrix::lib::dialect::grh::evaluateCombArrayUpdate(top, operation, values), bits("16'h1234")),
                    "XMR remapping changed ordered overwrite results");
        }
    }
}

} // namespace

int main() {
    try {
        layoutAndPersistence();
        invalidContracts();
        orderedValues();
        fourStateValues();
        immutableBaseSnapshot();
        unknownPromotionPreservesKnownBytes();
        hierarchyRemapping();
        crossModuleUpdateOperands();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "[array-update] " << error.what() << '\n';
        return 1;
    }
}
