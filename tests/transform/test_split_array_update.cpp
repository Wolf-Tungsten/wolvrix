#include "dialect/grh/comb_array_update.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "transform/semantic_exchange.hpp"
#include "core/transform.hpp"
#include "transform/split_static_array.hpp"
#include "transform/verify.hpp"
#include "slang/numeric/SVInt.h"
#include "grhsim_oracle.hpp"

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

namespace {
using namespace wolvrix::lib::core;
using namespace wolvrix::lib::transform;
using slang::SVInt;

void require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

ValueId constant(Graph& graph, const char* name, const char* literal,
                 std::vector<int64_t> shape = {}) {
    const auto bits = SVInt::fromString(literal);
    const auto value = graph.createValue(graph.internSymbol(name),
        {ValueType::Logic, static_cast<int32_t>(bits.getBitWidth()), false, LogicDomain::FourState, std::move(shape)});
    const auto operation = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::constant);
    graph.setAttr(operation, "constValue", std::string(literal));
    graph.addResult(operation, value);
    return value;
}

SemanticId own(Graph& graph, const char* name, ValueId value) {
    auto& tree = graph.getOrCreateSemanticTree("test", "test", graph.symbol());
    const auto producer = graph.valueDef(value);
    return graph.addSemanticNode({0, tree.root(), name,
        producer ? std::vector<OperationId>{producer} : std::vector<OperationId>{}, {value}});
}

ValueId read(Graph& graph, const char* name, ValueId array, std::span<const ValueId> indices) {
    auto type = graph.valueLogicalType(array);
    for (std::size_t axis = 0; axis < indices.size(); ++axis) type.width /= type.shape[axis];
    type.shape.erase(type.shape.begin(), type.shape.begin() + indices.size());
    const auto result = graph.createValue(graph.internSymbol(name), type);
    const auto operation = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::sliceArray);
    graph.addOperand(operation, array);
    for (const auto index : indices) graph.addOperand(operation, index);
    graph.addResult(operation, result);
    graph.bindOutputPort(name, result);
    own(graph, name, result);
    return result;
}

// Independently evaluate only the projected primitive cone. Encountering an
// unprojected update is a failure, even when its value would have been correct.
class ProjectedValues {
public:
    explicit ProjectedValues(const Graph& graph) : graph_(graph) {}
    void input(ValueId id, const char* literal) { values_.insert_or_assign(id, SVInt::fromString(literal)); }
    SVInt get(ValueId value) {
        if (const auto found = values_.find(value); found != values_.end()) return found->second;
        require(active_.insert(value).second, "projection introduced a cycle");
        const auto operation = graph_.valueDef(value);
        require(operation.valid(), "projected cone contains an unbound input");
        const auto operands = graph_.opOperands(operation);
        std::vector<SVInt> parts;
        for (const auto operand : operands) parts.push_back(get(operand));
        SVInt result;
        switch (graph_.opKind(operation)) {
        case ::wolvrix::lib::dialect::grh::op::constant:
            result = SVInt::fromString(graph_.opAttrRange(operation).find("constValue")->value().asString());
            break;
        case ::wolvrix::lib::dialect::grh::op::assign: result = parts.at(0); break;
        case ::wolvrix::lib::dialect::grh::op::arrayCreate:
            std::reverse(parts.begin(), parts.end());
            [[fallthrough]];
        case ::wolvrix::lib::dialect::grh::op::concat: result = SVInt::concat(parts); break;
        case ::wolvrix::lib::dialect::grh::op::mux: result = SVInt::conditional(parts.at(0), parts.at(1), parts.at(2)); break;
        case ::wolvrix::lib::dialect::grh::op::sliceStatic: {
            const auto attributes = graph_.opAttrRange(operation);
            const auto start = attributes.find("sliceStart")->value().asInt();
            result = parts.at(0).slice(start + graph_.valueWidth(value) - 1, start);
            break;
        }
        default: throw std::runtime_error("projection still depends on " + std::string(toString(graph_.opKind(operation))));
        }
        result = result.resize(graph_.valueWidth(value));
        result.setSigned(graph_.valueSigned(value));
        active_.erase(value);
        values_.emplace(value, result);
        return result;
    }
private:
    const Graph& graph_;
    std::unordered_map<ValueId, SVInt, ValueIdHash> values_;
    std::unordered_set<ValueId, ValueIdHash> active_;
};

void split(Graph& graph) {
    PassManager manager;
    manager.options().keepDeclaredSymbols = false;
    manager.addPass(std::make_unique<SplitStaticArrayPass>());
    manager.addPass(std::make_unique<GrhVerifyPass>());
    PassDiagnostics diagnostics;
    const auto result = manager.runGraph(graph, diagnostics);
    require(result.success && !diagnostics.hasError(), "split or verifier failed");
    require(graph.validateSemanticTree().empty() && graph.validateUseLists().empty(),
            "split corrupted Node membership or use lists");
}

std::string contents(const std::filesystem::path& path) {
    std::ifstream input(path);
    require(input.good(), "missing public exchange file " + path.string());
    return {(std::istreambuf_iterator<char>(input)), {}};
}

void staticProjection(bool trace) {
    Design design;
    auto& graph = design.createGraph("StaticUpdates");
    const auto base = constant(graph, "base", "48'h050403020100", {2, 3});
    const auto yes = constant(graph, "yes", "1'b1");
    const auto zero = constant(graph, "zero", "1'b0");
    const auto two = constant(graph, "two", "2'd2");
    const auto outside = constant(graph, "outside", "65'h10000000000000000");
    const auto byte = constant(graph, "byte", "8'haa");
    const auto row = constant(graph, "row", "24'hccbbdd", {3});
    const auto finalByte = constant(graph, "finalByte", "8'hee");
    const auto zByte = constant(graph, "zByte", "8'hzz");
    const auto enable = graph.createValue(graph.internSymbol("enable"), {ValueType::Logic, 1, false});
    graph.bindInputPort("enable", enable);
    own(graph, "enable", enable);
    const std::array leaf{yes, two};
    const std::array rows{yes};
    const std::array firstRowLeaf{zero, yes};
    const std::array origin{zero, zero};
    const std::array bad{outside};
    const auto updated = ::wolvrix::lib::dialect::grh::createCombArrayUpdate(graph, base, std::array{
        ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{yes, leaf, byte}, ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{yes, rows, row},
        ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{enable, firstRowLeaf, finalByte}, ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{zero, {}, base},
        ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{yes, bad, row}, ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{yes, origin, zByte}});
    const auto parent = own(graph, "a", updated);
    std::array<ValueId, 6> outputs;
    for (std::size_t rowIndex = 0; rowIndex < 2; ++rowIndex) {
        for (std::size_t column = 0; column < 3; ++column) {
            const auto index = constant(graph, ("column" + std::to_string(rowIndex * 3 + column)).c_str(),
                                        ("2'd" + std::to_string(column)).c_str());
            const std::array indices{rowIndex ? yes : zero, index};
            outputs[rowIndex * 3 + column] = read(graph,
                ("out" + std::to_string(rowIndex * 3 + column)).c_str(), updated, indices);
        }
    }
    const auto rowRead = read(graph, "rowRead", updated, std::array{zero});
    const auto directory = std::filesystem::path(WOLVRIX_ARRAY_UPDATE_ARTIFACT_DIR) / "static";
    std::unique_ptr<::wolvrix::lib::transform::SemanticNodeExchange> exchange;
    if (trace) {
        ::wolvrix::lib::transform::SemanticExchangeOptions options; options.directory = directory; options.pass = "split-static-array";
        exchange = std::make_unique<::wolvrix::lib::transform::SemanticNodeExchange>(graph, options);
    }
    split(graph);
    require(!graph.semanticTree()->contains(parent), "static update array did not replace its Node");
    std::map<std::string, SemanticId> names;
    for (const auto id : graph.semanticTree()->nodeIds()) names.emplace(graph.semanticTree()->name(id), id);
    for (std::size_t index = 0; index < outputs.size(); ++index) {
        const auto name = "a_" + std::to_string(index / 3) + "_" + std::to_string(index % 3);
        std::string inventory;
        for (const auto& [entry, node] : names)
            inventory += entry + ":" + std::to_string(graph.semanticNodeAnchors(node).size()) + ",";
        require(names.contains(name) && !graph.semanticNodeAnchors(names.at(name)).empty(),
                "multi-dimensional scalar member/anchor " + name + "; inventory=" + inventory);
    }
    for (const auto& [en, expectedByte] : std::array{
            std::array{"1'b0", "8'h01"}, std::array{"1'b1", "8'hee"},
            std::array{"1'bx", "8'bxxx0xxxx"}}) {
        ProjectedValues values(graph); values.input(enable, en);
        const std::array expected{"8'hzz", expectedByte, "8'h02", "8'hdd", "8'hbb", "8'hcc"};
        for (std::size_t index = 0; index < outputs.size(); ++index) {
            require(exactlyEqual(values.get(outputs[index]), SVInt::fromString(expected[index])),
                    "static projection changed ordered, OOB or four-state leaf " + std::to_string(index));
            const auto name = "a_" + std::to_string(index / 3) + "_" + std::to_string(index % 3);
            for (const auto anchor : graph.semanticNodeAnchors(names.at(name))) {
                const auto actual = values.get(anchor);
                std::string shape;
                for (const auto extent : graph.valueShape(anchor)) shape += std::to_string(extent) + ",";
                require(graph.valueShape(anchor).empty() && graph.valueWidth(anchor) == 8 &&
                        exactlyEqual(actual, SVInt::fromString(expected[index])),
                        "scalar member anchor mismatch node=" + name + " anchor=" + std::to_string(anchor.index) +
                        " symbol=" + std::string(graph.symbolText(graph.valueSymbol(anchor))) +
                        " producer=" + std::string(toString(graph.opKind(graph.valueDef(anchor)))) +
                        " width=" + std::to_string(graph.valueWidth(anchor)) + " shape=[" + shape +
                        "] actual=" + actual.toString(0, true) + " expected=" + expected[index] + " enable=" + en);
            }
        }
        require(exactlyEqual(values.get(rowRead), SVInt::concat(std::array{
                    SVInt::fromString("8'h02"), SVInt::fromString(expectedByte), SVInt::fromString("8'hzz")})),
                "partial overlapping row projection changed the packed suffix");
    }
    if (exchange) {
        exchange->finish("split-static-array");
        const auto evolution = contents(directory / "evolution.tsv");
        require(evolution.find("\ndecision\t") != std::string::npos &&
                evolution.find("\"outcome\":\"replace\"") != std::string::npos &&
                evolution.find("lineage") != std::string::npos,
                "static member replacement omitted public decision or native lineage");
    }
}

void dynamicBoundary() {
    Design design;
    auto& graph = design.createGraph("DynamicUpdates");
    const auto base = constant(graph, "base", "48'h050403020100", {2, 3});
    const auto yes = constant(graph, "yes", "1'b1");
    const auto data = constant(graph, "data", "8'hff");
    const auto index = graph.createValue(graph.internSymbol("index"), {ValueType::Logic, 65, false});
    graph.bindInputPort("index", index);
    own(graph, "index", index);
    const std::array indices{yes, index};
    const auto updated = ::wolvrix::lib::dialect::grh::createCombArrayUpdate(graph, base, std::array{::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{yes, indices, data}});
    const auto parent = own(graph, "a", updated);
    const auto operation = graph.valueDef(updated);
    const auto before = graph.semanticNodeState(parent);
    read(graph, "out", updated, std::array{yes, yes});
    ::wolvrix::lib::transform::SemanticExchangeOptions options;
    options.directory = std::filesystem::path(WOLVRIX_ARRAY_UPDATE_ARTIFACT_DIR) / "dynamic";
    options.pass = "split-static-array";
    ::wolvrix::lib::transform::SemanticNodeExchange exchange(graph, options);
    split(graph);
    exchange.finish("split-static-array");
    require(graph.semanticTree()->contains(parent) && graph.semanticNodeState(parent) == before &&
            graph.opKind(operation) == ::wolvrix::lib::dialect::grh::op::combArrayUpdate,
            "dynamic update lost its Node identity or native indexed update");
    const auto evolution = contents(options.directory / "evolution.tsv");
    require(evolution.find("dynamic_update_index") != std::string::npos &&
            evolution.find("\"outcome\":\"retain\"") != std::string::npos &&
            evolution.find("\"update_ordinal\":0") != std::string::npos &&
            evolution.find("\"axis\":1") != std::string::npos,
            "dynamic retention omitted per-Node decision, update ordinal or axis");
}

void decisionRollback() {
    Design design;
    auto& graph = design.createGraph("DecisionRollback");
    const auto value = constant(graph, "value", "8'h12");
    const auto node = own(graph, "value", value);
    ::wolvrix::lib::transform::SemanticExchangeOptions options;
    options.directory = std::filesystem::path(WOLVRIX_ARRAY_UPDATE_ARTIFACT_DIR) / "decision-rollback";
    ::wolvrix::lib::transform::SemanticNodeExchange exchange(graph, options);
    bool rejected = false;
    try { exchange.decision(node, "retain", "outside_transaction"); }
    catch (const std::logic_error&) { rejected = true; }
    require(rejected, "public decision accepted outside a running pass transaction");
    exchange.begin("split-static-array", "aborted");
    exchange.decision(node, "retain", "aborted_decision", {}, 0, 0);
    exchange.abort();
    exchange.begin("split-static-array", "committed");
    exchange.decision(node, "retain", "committed_decision", {}, 0, 0);
    exchange.commit();
    exchange.finish("split-static-array");
    const auto evolution = contents(options.directory / "evolution.tsv");
    require(evolution.find("aborted_decision") == std::string::npos &&
            evolution.find("committed_decision") != std::string::npos &&
            evolution.find("outside_transaction") == std::string::npos,
            "public decisions escaped transaction rollback");
}

void overwrittenDynamicHistory() {
    Design design;
    auto& graph = design.createGraph("DeadDynamicHistory");
    const auto base = graph.createValue(graph.internSymbol("base"),
        {ValueType::Logic, 16, false, LogicDomain::FourState, {2}});
    graph.bindInputPort("base", base);
    const auto index = graph.createValue(graph.internSymbol("index"), {ValueType::Logic, 65, false});
    graph.bindInputPort("index", index);
    const auto yes = constant(graph, "yes", "1'b1");
    const auto data = constant(graph, "data", "8'hff");
    const auto replacement = constant(graph, "replacement", "16'h1234", {2});
    const auto updated = ::wolvrix::lib::dialect::grh::createCombArrayUpdate(graph, base, std::array{
        ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{yes, std::array{index}, data}, ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{yes, {}, replacement}});
    const auto parent = own(graph, "a", updated);
    const auto zero = constant(graph, "zero", "1'b0");
    const auto low = read(graph, "low", updated, std::array{zero});
    const auto high = read(graph, "high", updated, std::array{yes});
    split(graph);
    require(!graph.semanticTree()->contains(parent), "dead dynamic history retained the array Node");
    ProjectedValues values(graph);
    require(exactlyEqual(values.get(low), SVInt::fromString("8'h34")) &&
            exactlyEqual(values.get(high), SVInt::fromString("8'h12")),
            "whole overwrite did not remove old dynamic/base dependencies");
}

void namedDynamicPayloadCanSplit() {
    Design design;
    auto& graph = design.createGraph("DynamicPayload");
    const auto low = constant(graph, "low", "4'h1");
    const auto high = constant(graph, "high", "4'h2");
    const auto payload = ::wolvrix::lib::dialect::grh::createArray(graph, std::array{low, high});
    const auto payloadNode = own(graph, "payload", payload);
    const auto base = constant(graph, "base", "16'h4321", {2, 2});
    const auto index = graph.createValue(graph.internSymbol("index"), {ValueType::Logic, 2, false});
    graph.bindInputPort("index", index);
    const auto yes = constant(graph, "yes", "1'b1");
    const auto updated = ::wolvrix::lib::dialect::grh::createCombArrayUpdate(graph, base, std::array{
        ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{yes, std::array{index}, payload}});
    const auto parent = own(graph, "a", updated);
    const auto zero = constant(graph, "zero", "1'b0");
    read(graph, "out", updated, std::array{zero, zero});
    split(graph);
    require(graph.semanticTree()->contains(parent) && !graph.semanticTree()->contains(payloadNode) &&
            graph.semanticTree()->findNode(graph.semanticTree()->root(), "payload_0") &&
            graph.semanticTree()->findNode(graph.semanticTree()->root(), "payload_1"),
            "dynamic target index incorrectly blocked independent payload Node splitting");
    require(graph.opKind(graph.valueDef(updated)) == ::wolvrix::lib::dialect::grh::op::combArrayUpdate &&
            ::wolvrix::lib::dialect::grh::verifyCombArrayUpdate(graph, graph.valueDef(updated)).empty(),
            "payload memberization corrupted the retained indexed update");
}

void namedDynamicBaseIsSnapshot(bool unknownEnable) {
    Design design;
    auto& graph = design.createGraph("DynamicBaseConsumer");
    const auto low = constant(graph, "low", "8'b1x010010");
    const auto high = constant(graph, "high", "8'h34");
    const auto base = ::wolvrix::lib::dialect::grh::createArray(graph, std::array{low, high});
    const auto source = own(graph, "source", base);
    const auto index = graph.createValue(graph.internSymbol("index"), {ValueType::Logic, 2, false});
    graph.bindInputPort("index", index);
    const auto enable = unknownEnable ? constant(graph, "enable", "1'bx") :
        graph.createValue(graph.internSymbol("enable"), {ValueType::Logic, 1, false});
    if (!unknownEnable) graph.bindInputPort("enable", enable);
    const auto payload = constant(graph, "payload", "8'b01z00101");
    const auto updated = ::wolvrix::lib::dialect::grh::createCombArrayUpdate(graph, base, std::array{
        ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{enable, std::array{index}, payload}});
    const auto target = own(graph, "target", updated);
    const auto zero = constant(graph, "zero", "1'b0");
    const auto one = constant(graph, "one", "1'b1");
    read(graph, "sourceOut", base, std::array{zero});
    read(graph, "targetOut", updated, std::array{zero});
    read(graph, "targetOut1", updated, std::array{one});
    std::vector<std::map<std::string, std::string>> expected;
    grhsim_test::Oracle before(graph, {}, nullptr, true);
    for (unsigned indexValue = 0; indexValue < 4; ++indexValue)
        for (unsigned enabled = 0; enabled < 2; ++enabled)
            expected.push_back(before.eval({{"index", indexValue}, {"enable", enabled}}).outputs);
    ::wolvrix::lib::transform::SemanticExchangeOptions options;
    options.directory = std::filesystem::path(WOLVRIX_ARRAY_UPDATE_ARTIFACT_DIR) /
        (unknownEnable ? "unknown-enable-base-snapshot" : "dynamic-base-snapshot");
    options.pass = "split-static-array";
    ::wolvrix::lib::transform::SemanticNodeExchange exchange(graph, options);
    split(graph);
    exchange.finish("split-static-array");
    const auto* tree = graph.semanticTree();
    require(!tree->contains(source) && tree->contains(target) &&
            tree->findNode(tree->root(), "source_0") && tree->findNode(tree->root(), "source_1"),
            "a different Node's dynamic update blocked source snapshot splitting");
    require(graph.opKind(graph.valueDef(updated)) == ::wolvrix::lib::dialect::grh::op::combArrayUpdate &&
            graph.opOperands(graph.valueDef(updated))[0] == base,
            "source memberization rewrote the retained update's old-value snapshot");
    grhsim_test::Oracle after(graph, {}, nullptr, true);
    std::size_t sample = 0;
    for (unsigned indexValue = 0; indexValue < 4; ++indexValue)
        for (unsigned enabled = 0; enabled < 2; ++enabled)
            require(after.eval({{"index", indexValue}, {"enable", enabled}}).outputs == expected[sample++],
                    "source snapshot memberization changed dynamic update, OOB or four-state results");
    const auto evolution = contents(options.directory / "evolution.tsv");
    require(evolution.find("\tstatic_array_split\tnode\tbefore\t" + std::to_string(source) + "\t") != std::string::npos &&
            evolution.find("\tdynamic_update_index\tnode\tbefore\t" + std::to_string(target) + "\t") != std::string::npos,
            "source snapshot or retained dynamic target omitted its native decision");
}

ValueId arrayProjection(Graph& graph, const char* name, ValueId base, std::span<const ValueId> indices) {
    auto type = graph.valueLogicalType(base);
    for (std::size_t axis = 0; axis < indices.size(); ++axis) type.width /= type.shape[axis];
    type.shape.erase(type.shape.begin(), type.shape.begin() + indices.size());
    const auto result = graph.createValue(graph.internSymbol(name), type);
    const auto operation = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::sliceArray);
    graph.addOperand(operation, base);
    for (const auto index : indices) graph.addOperand(operation, index);
    graph.addResult(operation, result);
    return result;
}

ValueId bitProjection(Graph& graph, const char* name, ValueId base, int64_t offset,
                      const LogicalType& type) {
    const auto result = graph.createValue(graph.internSymbol(name), type);
    const auto operation = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::sliceStatic);
    graph.addOperand(operation, base);
    graph.addResult(operation, result);
    graph.setAttr(operation, "sliceStart", offset);
    graph.setAttr(operation, "sliceEnd", offset + type.width - 1);
    return result;
}

void namedStaticProjectionChain() {
    Design design;
    auto& graph = design.createGraph("StaticProjectionChain");
    const auto a = constant(graph, "a", "8'h10");
    const auto b = constant(graph, "b", "8'h21");
    const auto c = constant(graph, "c", "8'h32");
    const auto d = constant(graph, "d", "8'h43");
    const auto e = constant(graph, "e", "8'h54");
    const auto f = constant(graph, "f", "8'h65");
    const auto row0 = ::wolvrix::lib::dialect::grh::createArray(graph, std::array{a, b, c});
    const auto row1 = ::wolvrix::lib::dialect::grh::createArray(graph, std::array{d, e, f});
    const auto plane0 = ::wolvrix::lib::dialect::grh::createArray(graph, std::array{row0});
    const auto plane1 = ::wolvrix::lib::dialect::grh::createArray(graph, std::array{row1});
    const auto source = ::wolvrix::lib::dialect::grh::createArray(graph, std::array{plane0, plane1});
    const auto zero = constant(graph, "zero", "1'b0");
    const auto one = constant(graph, "one", "1'b1");
    const auto prefix = arrayProjection(graph, "prefix", source, std::array{one, zero});
    const auto bits = bitProjection(graph, "bits", prefix, 8,
        {ValueType::Logic, 16, false, LogicDomain::FourState, {2}});
    const auto alias = graph.createValue(graph.internSymbol("alias"), graph.valueLogicalType(bits));
    const auto assign = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::assign);
    graph.addOperand(assign, bits);
    graph.addResult(assign, alias);
    // Reverse public order exercises recursive upstream decisions through views.
    const auto aliasNode = own(graph, "alias", alias);
    const auto bitsNode = own(graph, "bits", bits);
    const auto prefixNode = own(graph, "prefix", prefix);
    const auto sourceNode = own(graph, "source", source);
    const auto out0 = read(graph, "out0", alias, std::array{zero});
    const auto out1 = read(graph, "out1", alias, std::array{one});
    split(graph);
    const auto* tree = graph.semanticTree();
    for (const auto parent : {aliasNode, bitsNode, prefixNode, sourceNode})
        require(!tree->contains(parent), "a static array view retained a named parent after upstream splitting");
    for (const auto* name : {"alias_0", "alias_1", "bits_0", "bits_1", "prefix_0", "prefix_1", "prefix_2"})
        require(tree->findNode(tree->root(), name), "static projected member is missing");
    ProjectedValues values(graph);
    require(exactlyEqual(values.get(out0), SVInt::fromString("8'h54")) &&
            exactlyEqual(values.get(out1), SVInt::fromString("8'h65")),
            "three-dimensional prefix/singleton/static-bit-view coordinates differ");
}

void staticBitProjectionCrossesElements() {
    Design design;
    auto& graph = design.createGraph("CrossElementBitProjection");
    const auto low = constant(graph, "low", "16'h3210");
    const auto high = constant(graph, "high", "16'h7654");
    const auto source = ::wolvrix::lib::dialect::grh::createArray(graph, std::array{low, high});
    const auto sourceNode = own(graph, "source", source);
    const auto projected = bitProjection(graph, "projected", source, 4,
        {ValueType::Logic, 16, false, LogicDomain::FourState, {2}});
    const auto parent = own(graph, "projected", projected);
    const auto zero = constant(graph, "zero", "1'b0");
    const auto one = constant(graph, "one", "1'b1");
    const auto out0 = read(graph, "out0", projected, std::array{zero});
    const auto out1 = read(graph, "out1", projected, std::array{one});
    split(graph);
    require(!graph.semanticTree()->contains(parent) && !graph.semanticTree()->contains(sourceNode),
            "static bit projection could not split across source element boundaries");
    ProjectedValues values(graph);
    require(exactlyEqual(values.get(out0), SVInt::fromString("8'h21")) &&
            exactlyEqual(values.get(out1), SVInt::fromString("8'h43")),
            "static bit projection selected incorrect source bit intervals");
}

void unnamedStaticViewPreservesDynamicRead() {
    Design design;
    auto& graph = design.createGraph("DynamicReadThroughView");
    const auto low = constant(graph, "low", "8'h12");
    const auto high = constant(graph, "high", "8'h34");
    const auto row = ::wolvrix::lib::dialect::grh::createArray(graph, std::array{low, high});
    const auto source = ::wolvrix::lib::dialect::grh::createArray(graph, std::array{row, row});
    const auto sourceNode = own(graph, "source", source);
    const auto zero = constant(graph, "zero", "1'b0");
    const auto view = arrayProjection(graph, "view", source, std::array{zero});
    graph.setOpSemanticIds(graph.valueDef(view), std::span<const SemanticId>(&sourceNode, 1));
    const auto index = graph.createValue(graph.internSymbol("index"), {ValueType::Logic, 1, false});
    graph.bindInputPort("index", index);
    read(graph, "out", view, std::array{index});
    split(graph);
    require(graph.semanticTree()->contains(sourceNode) &&
            !graph.semanticTree()->findNode(graph.semanticTree()->root(), "source_0_0"),
            "an unnamed static view hid a real dynamic source read");
}

void sameNodeDynamicBaseRemainsBlocked() {
    Design design;
    auto& graph = design.createGraph("LocalDynamicUpdate");
    const auto low = constant(graph, "low", "8'h12");
    const auto high = constant(graph, "high", "8'h34");
    const auto base = ::wolvrix::lib::dialect::grh::createArray(graph, std::array{low, high});
    const auto parent = own(graph, "a", base);
    const auto index = graph.createValue(graph.internSymbol("index"), {ValueType::Logic, 1, false});
    graph.bindInputPort("index", index);
    const auto yes = constant(graph, "yes", "1'b1");
    const auto updated = ::wolvrix::lib::dialect::grh::createCombArrayUpdate(graph, base, std::array{
        ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{yes, std::array{index}, low}});
    graph.setOpSemanticIds(graph.valueDef(updated), std::span<const SemanticId>(&parent, 1));
    graph.setValueSemanticIds(updated, std::span<const SemanticId>(&parent, 1));
    const auto zero = constant(graph, "zero", "1'b0");
    read(graph, "out", updated, std::array{zero});
    split(graph);
    require(graph.semanticTree()->contains(parent) &&
            !graph.semanticTree()->findNode(graph.semanticTree()->root(), "a_0"),
            "a dynamic update inside the source Node was treated as an independent snapshot consumer");
}

void mixedDynamicBaseRemainsBlocked(bool sharedResult) {
    Design design;
    auto& graph = design.createGraph(sharedResult ? "MixedResultDynamicUpdate" : "MixedOperationDynamicUpdate");
    const auto low = constant(graph, "low", "8'h12");
    const auto high = constant(graph, "high", "8'h34");
    const auto base = ::wolvrix::lib::dialect::grh::createArray(graph, std::array{low, high});
    const auto source = own(graph, "source", base);
    const auto index = graph.createValue(graph.internSymbol("index"), {ValueType::Logic, 2, false});
    graph.bindInputPort("index", index);
    const auto yes = constant(graph, "yes", "1'b1");
    const auto payload = constant(graph, "payload", "8'haa");
    const auto updated = ::wolvrix::lib::dialect::grh::createCombArrayUpdate(graph, base, std::array{
        ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{yes, std::array{index}, payload}});
    const auto target = own(graph, "target", updated);
    graph.addOpSemanticIds(graph.valueDef(updated), std::span<const SemanticId>(&source, 1));
    if (sharedResult) {
        graph.addValueSemanticIds(updated, std::span<const SemanticId>(&source, 1));
        // Keep the old array as the primary anchor so the consumer check,
        // rather than the updated anchor's producer, must detect mixed owners.
        graph.setValueSemanticIds(base, {});
        graph.setValueSemanticIds(base, std::span<const SemanticId>(&source, 1));
    }
    const auto zero = constant(graph, "zero", "1'b0");
    read(graph, "sourceOut", base, std::array{zero});
    read(graph, "targetOut", updated, std::array{zero});
    read(graph, "targetOut1", updated, std::array{yes});
    std::vector<std::map<std::string, std::string>> expected;
    grhsim_test::Oracle before(graph, {}, nullptr, true);
    for (unsigned value = 0; value < 4; ++value)
        expected.push_back(before.eval({{"index", value}}).outputs);
    ::wolvrix::lib::transform::SemanticExchangeOptions options;
    options.directory = std::filesystem::path(WOLVRIX_ARRAY_UPDATE_ARTIFACT_DIR) /
        (sharedResult ? "mixed-result-dynamic-base" : "mixed-operation-dynamic-base");
    options.pass = "split-static-array";
    ::wolvrix::lib::transform::SemanticNodeExchange exchange(graph, options);
    split(graph);
    exchange.finish("split-static-array");
    const auto* tree = graph.semanticTree();
    require(tree->contains(source) && tree->contains(target) &&
            !tree->findNode(tree->root(), "source_0") && !tree->findNode(tree->root(), "source_1"),
            "a mixed-owner dynamic update was treated as an independent snapshot consumer");
    const auto owners = graph.opSemanticIds(graph.valueDef(updated));
    require(std::find(owners.begin(), owners.end(), source) != owners.end() &&
            std::find(owners.begin(), owners.end(), target) != owners.end() &&
            graph.opKind(graph.valueDef(updated)) == ::wolvrix::lib::dialect::grh::op::combArrayUpdate &&
            graph.opOperands(graph.valueDef(updated))[0] == base,
            "retained mixed-owner update lost an owner or changed its old-value snapshot");
    grhsim_test::Oracle after(graph, {}, nullptr, true);
    for (unsigned value = 0; value < 4; ++value)
        require(after.eval({{"index", value}}).outputs == expected[value],
                "retaining mixed-owner dynamic update changed indexed writes or OOB results");
    const auto evolution = contents(options.directory / "evolution.tsv");
    require(evolution.find("\tdynamic_consumer_index\tnode\tbefore\t" + std::to_string(source) + "\t") != std::string::npos &&
            evolution.find("\tdynamic_update_index\tnode\tbefore\t" + std::to_string(target) + "\t") != std::string::npos,
            "mixed-owner source and target omitted their native retention decisions");
}

void outOfBoundsProjectionRemainsBlocked() {
    Design design;
    auto& graph = design.createGraph("InvalidStaticProjection");
    const auto low = constant(graph, "low", "8'h12");
    const auto high = constant(graph, "high", "8'h34");
    const auto row = ::wolvrix::lib::dialect::grh::createArray(graph, std::array{low, high});
    const auto source = ::wolvrix::lib::dialect::grh::createArray(graph, std::array{row, row});
    const auto sourceNode = own(graph, "source", source);
    const auto outside = constant(graph, "outside", "2'd2");
    const auto view = arrayProjection(graph, "view", source, std::array{outside});
    const auto viewNode = own(graph, "view", view);
    const auto zero = constant(graph, "zero", "1'b0");
    read(graph, "out", view, std::array{zero});
    split(graph);
    require(graph.semanticTree()->contains(sourceNode) && graph.semanticTree()->contains(viewNode),
            "an out-of-bounds static view was accepted as a valid array projection");
}

void dynamicConsumerIgnoresNewMemberOwner() {
    Design design;
    auto& graph = design.createGraph("DynamicConsumerMember");
    const auto low = constant(graph, "low", "8'h12");
    const auto high = constant(graph, "high", "8'h34");
    const auto base = ::wolvrix::lib::dialect::grh::createArray(graph, std::array{low, high});
    const auto index = graph.createValue(graph.internSymbol("index"), {ValueType::Logic, 2, false});
    graph.bindInputPort("index", index);
    const auto selected = graph.createValue(graph.internSymbol("selected"),
        {ValueType::Logic, 8, false, LogicDomain::FourState});
    const auto dynamicRead = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::sliceArray);
    graph.addOperand(dynamicRead, base);
    graph.addOperand(dynamicRead, index);
    graph.addResult(dynamicRead, selected);
    const auto collected = ::wolvrix::lib::dialect::grh::createArray(graph, std::array{selected, low});
    // Visit the consumer first so its scalar member owns the dynamic result
    // before the source records its retain decision.
    const auto consumer = own(graph, "consumer", collected);
    const auto source = own(graph, "source", base);
    const auto zero = constant(graph, "zero", "1'b0");
    read(graph, "out", collected, std::array{zero});
    const auto initialCapacity = graph.semanticTree()->nodeCapacity();
    ::wolvrix::lib::transform::SemanticExchangeOptions options;
    options.directory = std::filesystem::path(WOLVRIX_ARRAY_UPDATE_ARTIFACT_DIR) / "dynamic-consumer-member";
    options.pass = "split-static-array";
    ::wolvrix::lib::transform::SemanticNodeExchange exchange(graph, options);
    split(graph);
    exchange.finish("split-static-array");
    const auto member = graph.semanticTree()->findNode(graph.semanticTree()->root(), "consumer_0");
    require(member >= initialCapacity && !graph.semanticTree()->contains(consumer) &&
            graph.semanticTree()->contains(source),
            "dynamic-consumer fixture did not split the consumer before retaining the source");
    const auto anchors = graph.semanticNodeAnchors(member);
    require(std::find(anchors.begin(), anchors.end(), selected) != anchors.end(),
            "dynamic slice result did not acquire the new consumer member owner");
    const auto evolution = contents(options.directory / "evolution.tsv");
    const auto record = "\tdynamic_consumer_index\tnode\tbefore\t" + std::to_string(source) + "\t";
    const auto position = evolution.find(record);
    require(position != std::string::npos, "source omitted its dynamic-consumer decision after memberization");
    const auto end = evolution.find('\n', position);
    const auto decision = evolution.substr(position, end - position);
    require(decision.find("\"blocker_node_ids\":[" + std::to_string(member)) == std::string::npos,
            "dynamic-consumer decision used a new member outside the before inventory");
}

void shapedStateMaskSnapshot() {
    Design design;
    auto& graph = design.createGraph("StateMaskBoundary");
    const LogicalType type{ValueType::Logic, 16, false, LogicDomain::FourState, {2}};
    const auto yes = constant(graph, "yes", "1'b1");
    const auto zero = constant(graph, "zero", "1'b0");
    const auto index = graph.createValue(graph.internSymbol("index"), {ValueType::Logic, 2, false});
    graph.bindInputPort("index", index);
    const auto clock = graph.createValue(graph.internSymbol("clock"), {ValueType::Logic, 1, false});
    graph.bindInputPort("clock", clock);
    const auto maskBase = constant(graph, "maskBase", "16'h0000", {2});
    const auto byteMask = constant(graph, "byteMask", "8'hff");
    const auto mask = ::wolvrix::lib::dialect::grh::createCombArrayUpdate(graph, maskBase, std::array{
        ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{yes, std::array{index}, byteMask}});
    const auto maskNode = own(graph, "mask", mask);
    const auto data = constant(graph, "data", "16'h1234", {2});
    const auto declaration = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl, graph.internSymbol("r"));
    ::wolvrix::lib::dialect::grh::setStateLogicalType(graph, declaration, type);
    ::wolvrix::lib::dialect::grh::setStateInitSpec(graph, declaration, {::wolvrix::lib::dialect::grh::InitStep{::wolvrix::lib::dialect::grh::InitKind::Constant, "16'h5aa5"}});
    const auto current = graph.createValue(graph.internSymbol("current"), type);
    const auto reader = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::registerReadPort);
    graph.setAttr(reader, "regSymbol", std::string("r"));
    graph.addResult(reader, current);
    auto& tree = graph.getOrCreateSemanticTree("test", "test", graph.symbol());
    const auto currentNode = graph.addSemanticNode({0, tree.root(), "r", {declaration, reader}, {current}});
    const auto writer = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::registerWriteMaskPort);
    for (const auto operand : {yes, data, mask, clock}) graph.addOperand(writer, operand);
    graph.setAttr(writer, "regSymbol", std::string("r"));
    graph.setAttr(writer, "eventEdge", std::vector<std::string>{"posedge"});
    graph.setAttr(writer, "writerOrder", int64_t{0});
    const auto nextNode = graph.addSemanticNode({0, tree.root(), "next", {writer}, {}});
    graph.addSemanticBoundaryUse({maskNode, nextNode, mask, writer, 2, "data"});
    read(graph, "out", current, std::array{zero});
    read(graph, "out1", current, std::array{yes});
    const std::array<std::map<std::string, uint64_t>, 8> samples{{
        {{"clock", 0}, {"index", 0}}, {{"clock", 1}, {"index", 0}},
        {{"clock", 0}, {"index", 1}}, {{"clock", 1}, {"index", 1}},
        {{"clock", 0}, {"index", 2}}, {{"clock", 1}, {"index", 2}},
        {{"clock", 0}, {"index", 3}}, {{"clock", 1}, {"index", 3}}}};
    std::vector<std::map<std::string, std::string>> expected;
    grhsim_test::Oracle before(graph, {}, nullptr, true);
    for (const auto& sample : samples) expected.push_back(before.eval(sample).outputs);
    require(expected[0] != expected[1] && expected[2] != expected[3] &&
            expected[3] == expected[4] && expected[4] == expected[5] &&
            expected[5] == expected[6] && expected[6] == expected[7],
            "mask snapshot fixture did not observe distinct byte writes and OOB holds");
    ::wolvrix::lib::transform::SemanticExchangeOptions options;
    options.directory = std::filesystem::path(WOLVRIX_ARRAY_UPDATE_ARTIFACT_DIR) / "state-mask";
    options.pass = "split-static-array";
    ::wolvrix::lib::transform::SemanticNodeExchange exchange(graph, options);
    split(graph);
    exchange.finish("split-static-array");
    require(!tree.contains(currentNode) && !tree.contains(nextNode) && tree.contains(maskNode) &&
            !graph.findOperation("r") && graph.findOperation("r_0") && graph.findOperation("r_1") &&
            graph.opKind(graph.valueDef(mask)) == ::wolvrix::lib::dialect::grh::op::combArrayUpdate,
            "state members did not retain the dynamic mask's independent aggregate snapshot");
    std::size_t scalarWriters = 0;
    for (const auto operation : graph.operations()) {
        if (graph.opKind(operation) != ::wolvrix::lib::dialect::grh::op::registerWriteMaskPort) continue;
        ++scalarWriters;
        const auto operands = graph.opOperands(operation);
        const auto maskSlice = graph.valueDef(operands[2]);
        require(graph.valueWidth(operands[2]) == 8 && graph.valueShape(operands[2]).empty() &&
                graph.opKind(maskSlice) == ::wolvrix::lib::dialect::grh::op::sliceStatic &&
                graph.opOperands(maskSlice)[0] == mask,
                "state mask member expanded or lost the original dynamic snapshot");
    }
    require(scalarWriters == 2, "state mask snapshot did not produce exactly two scalar writers");
    const auto connections = ::wolvrix::lib::transform::semanticConnections(graph).connections;
    for (const auto* name : {"next_0", "next_1"}) {
        const auto member = tree.findNode(tree.root(), name);
        require(member && std::any_of(connections.begin(), connections.end(), [&](const auto& use) {
                    return use.source == maskNode && use.target == member;
                }), "state member lost its connection to the retained mask snapshot Node");
    }
    grhsim_test::Oracle after(graph, {}, nullptr, true);
    for (std::size_t sample = 0; sample < samples.size(); ++sample)
        require(after.eval(samples[sample]).outputs == expected[sample],
                "state mask memberization changed sampled writes, retained bytes or OOB holds");
    const auto evolution = contents(options.directory / "evolution.tsv");
    require(evolution.find("\tdynamic_update_index\tnode\tbefore\t" + std::to_string(maskNode) + "\t") != std::string::npos &&
            evolution.find("\tstate_array_split\tnode\tbefore\t" + std::to_string(currentNode) + "\t") != std::string::npos &&
            evolution.find("\tstate_array_split\tnode\tbefore\t" + std::to_string(nextNode) + "\t") != std::string::npos &&
            evolution.find("unsplit_state_payload") == std::string::npos,
            "mask snapshot and scalarized current/next Nodes omitted their native decisions");
}
} // namespace

int main() {
    try {
        staticProjection(false);
        staticProjection(true);
        dynamicBoundary();
        decisionRollback();
        overwrittenDynamicHistory();
        namedDynamicPayloadCanSplit();
        namedDynamicBaseIsSnapshot(false);
        namedDynamicBaseIsSnapshot(true);
        namedStaticProjectionChain();
        staticBitProjectionCrossesElements();
        unnamedStaticViewPreservesDynamicRead();
        sameNodeDynamicBaseRemainsBlocked();
        mixedDynamicBaseRemainsBlocked(true);
        mixedDynamicBaseRemainsBlocked(false);
        outOfBoundsProjectionRemainsBlocked();
        dynamicConsumerIgnoresNewMemberOwner();
        shapedStateMaskSnapshot();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "[split-array-update] " << error.what() << '\n';
        return 1;
    }
}
