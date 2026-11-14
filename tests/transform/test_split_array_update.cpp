#include "core/array_update.hpp"
#include "core/semantic_exchange.hpp"
#include "core/state.hpp"
#include "core/transform.hpp"
#include "transform/split_static_array.hpp"
#include "transform/verify.hpp"
#include "slang/numeric/SVInt.h"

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
using namespace wolvrix::lib::grh;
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
    const auto operation = graph.createTemporaryOperation(OperationKind::kConstant);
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
    const auto operation = graph.createTemporaryOperation(OperationKind::kSliceArray);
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
        case OperationKind::kConstant:
            result = SVInt::fromString(graph_.opAttrRange(operation).find("constValue")->value().asString());
            break;
        case OperationKind::kAssign: result = parts.at(0); break;
        case OperationKind::kArrayCreate:
            std::reverse(parts.begin(), parts.end());
            [[fallthrough]];
        case OperationKind::kConcat: result = SVInt::concat(parts); break;
        case OperationKind::kMux: result = SVInt::conditional(parts.at(0), parts.at(1), parts.at(2)); break;
        case OperationKind::kSliceStatic: {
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
    const auto updated = graph.createArrayUpdate(base, std::array{
        ArrayUpdateEntry{yes, leaf, byte}, ArrayUpdateEntry{yes, rows, row},
        ArrayUpdateEntry{enable, firstRowLeaf, finalByte}, ArrayUpdateEntry{zero, {}, base},
        ArrayUpdateEntry{yes, bad, row}, ArrayUpdateEntry{yes, origin, zByte}});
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
    std::unique_ptr<SemanticNodeExchange> exchange;
    if (trace) {
        SemanticExchangeOptions options; options.directory = directory; options.pass = "split-static-array";
        exchange = std::make_unique<SemanticNodeExchange>(graph, options);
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
    const auto updated = graph.createArrayUpdate(base, std::array{ArrayUpdateEntry{yes, indices, data}});
    const auto parent = own(graph, "a", updated);
    const auto operation = graph.valueDef(updated);
    const auto before = graph.semanticNodeState(parent);
    read(graph, "out", updated, std::array{yes, yes});
    SemanticExchangeOptions options;
    options.directory = std::filesystem::path(WOLVRIX_ARRAY_UPDATE_ARTIFACT_DIR) / "dynamic";
    options.pass = "split-static-array";
    SemanticNodeExchange exchange(graph, options);
    split(graph);
    exchange.finish("split-static-array");
    require(graph.semanticTree()->contains(parent) && graph.semanticNodeState(parent) == before &&
            graph.opKind(operation) == OperationKind::kArrayUpdate,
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
    SemanticExchangeOptions options;
    options.directory = std::filesystem::path(WOLVRIX_ARRAY_UPDATE_ARTIFACT_DIR) / "decision-rollback";
    SemanticNodeExchange exchange(graph, options);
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
    const auto updated = graph.createArrayUpdate(base, std::array{
        ArrayUpdateEntry{yes, std::array{index}, data}, ArrayUpdateEntry{yes, {}, replacement}});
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
    const auto payload = graph.createArray(std::array{low, high});
    const auto payloadNode = own(graph, "payload", payload);
    const auto base = constant(graph, "base", "16'h4321", {2, 2});
    const auto index = graph.createValue(graph.internSymbol("index"), {ValueType::Logic, 2, false});
    graph.bindInputPort("index", index);
    const auto yes = constant(graph, "yes", "1'b1");
    const auto updated = graph.createArrayUpdate(base, std::array{
        ArrayUpdateEntry{yes, std::array{index}, payload}});
    const auto parent = own(graph, "a", updated);
    const auto zero = constant(graph, "zero", "1'b0");
    read(graph, "out", updated, std::array{zero, zero});
    split(graph);
    require(graph.semanticTree()->contains(parent) && !graph.semanticTree()->contains(payloadNode) &&
            graph.semanticTree()->findNode(graph.semanticTree()->root(), "payload_0") &&
            graph.semanticTree()->findNode(graph.semanticTree()->root(), "payload_1"),
            "dynamic target index incorrectly blocked independent payload Node splitting");
    require(graph.opKind(graph.valueDef(updated)) == OperationKind::kArrayUpdate &&
            verifyArrayUpdate(graph, graph.valueDef(updated)).empty(),
            "payload memberization corrupted the retained indexed update");
}

void namedDynamicBaseReportsConsumer() {
    Design design;
    auto& graph = design.createGraph("DynamicBaseConsumer");
    const auto low = constant(graph, "low", "8'h12");
    const auto high = constant(graph, "high", "8'h34");
    const auto base = graph.createArray(std::array{low, high});
    const auto source = own(graph, "source", base);
    const auto index = graph.createValue(graph.internSymbol("index"), {ValueType::Logic, 2, false});
    graph.bindInputPort("index", index);
    const auto yes = constant(graph, "yes", "1'b1");
    const auto updated = graph.createArrayUpdate(base, std::array{
        ArrayUpdateEntry{yes, std::array{index}, low}});
    const auto target = own(graph, "target", updated);
    const auto zero = constant(graph, "zero", "1'b0");
    read(graph, "sourceOut", base, std::array{zero});
    read(graph, "targetOut", updated, std::array{zero});
    SemanticExchangeOptions options;
    options.directory = std::filesystem::path(WOLVRIX_ARRAY_UPDATE_ARTIFACT_DIR) / "dynamic-base-consumer";
    options.pass = "split-static-array";
    SemanticNodeExchange exchange(graph, options);
    split(graph);
    exchange.finish("split-static-array");
    require(graph.semanticTree()->contains(source) && graph.semanticTree()->contains(target),
            "dynamic base consumer did not retain both named array boundaries");
    const auto evolution = contents(options.directory / "evolution.tsv");
    const auto record = "\tdynamic_consumer_index\tnode\tbefore\t" + std::to_string(source) + "\t";
    const auto position = evolution.find(record);
    require(position != std::string::npos, "source Node omitted its dynamic-consumer retention decision");
    const auto end = evolution.find('\n', position);
    const auto decision = evolution.substr(position, end - position);
    require(decision.find("\"blocker_node_ids\":[" + std::to_string(target) + "]") != std::string::npos,
            "source Node omitted the named dynamic update consumer blocker");
}

void dynamicConsumerIgnoresNewMemberOwner() {
    Design design;
    auto& graph = design.createGraph("DynamicConsumerMember");
    const auto low = constant(graph, "low", "8'h12");
    const auto high = constant(graph, "high", "8'h34");
    const auto base = graph.createArray(std::array{low, high});
    const auto index = graph.createValue(graph.internSymbol("index"), {ValueType::Logic, 2, false});
    graph.bindInputPort("index", index);
    const auto selected = graph.createValue(graph.internSymbol("selected"),
        {ValueType::Logic, 8, false, LogicDomain::FourState});
    const auto dynamicRead = graph.createTemporaryOperation(OperationKind::kSliceArray);
    graph.addOperand(dynamicRead, base);
    graph.addOperand(dynamicRead, index);
    graph.addResult(dynamicRead, selected);
    const auto collected = graph.createArray(std::array{selected, low});
    // Visit the consumer first so its scalar member owns the dynamic result
    // before the source records its retain decision.
    const auto consumer = own(graph, "consumer", collected);
    const auto source = own(graph, "source", base);
    const auto zero = constant(graph, "zero", "1'b0");
    read(graph, "out", collected, std::array{zero});
    const auto initialCapacity = graph.semanticTree()->nodeCapacity();
    SemanticExchangeOptions options;
    options.directory = std::filesystem::path(WOLVRIX_ARRAY_UPDATE_ARTIFACT_DIR) / "dynamic-consumer-member";
    options.pass = "split-static-array";
    SemanticNodeExchange exchange(graph, options);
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

void shapedStateMaskBoundary() {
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
    const auto mask = graph.createArrayUpdate(maskBase, std::array{
        ArrayUpdateEntry{yes, std::array{index}, byteMask}});
    const auto maskNode = own(graph, "mask", mask);
    const auto data = constant(graph, "data", "16'h1234", {2});
    const auto declaration = graph.createOperation(OperationKind::kRegister, graph.internSymbol("r"));
    setStateLogicalType(graph, declaration, type);
    setStateInitSpec(graph, declaration, {InitStep{InitKind::Constant, "16'h0000"}});
    const auto current = graph.createValue(graph.internSymbol("current"), type);
    const auto reader = graph.createTemporaryOperation(OperationKind::kRegisterReadPort);
    graph.setAttr(reader, "regSymbol", std::string("r"));
    graph.addResult(reader, current);
    auto& tree = graph.getOrCreateSemanticTree("test", "test", graph.symbol());
    const auto currentNode = graph.addSemanticNode({0, tree.root(), "r", {declaration, reader}, {current}});
    const auto writer = graph.createTemporaryOperation(OperationKind::kRegisterWriteMaskPort);
    for (const auto operand : {yes, data, mask, clock}) graph.addOperand(writer, operand);
    graph.setAttr(writer, "regSymbol", std::string("r"));
    graph.setAttr(writer, "eventEdge", std::vector<std::string>{"posedge"});
    graph.setAttr(writer, "writerOrder", int64_t{0});
    const auto nextNode = graph.addSemanticNode({0, tree.root(), "next", {writer}, {}});
    read(graph, "out", current, std::array{zero});
    SemanticExchangeOptions options;
    options.directory = std::filesystem::path(WOLVRIX_ARRAY_UPDATE_ARTIFACT_DIR) / "state-mask";
    options.pass = "split-static-array";
    SemanticNodeExchange exchange(graph, options);
    split(graph);
    exchange.finish("split-static-array");
    require(tree.contains(currentNode) && tree.contains(nextNode) && tree.contains(maskNode) &&
            graph.findOperation("r") == declaration && !graph.findOperation("r_0"),
            "state split bypassed an unsplit named shaped mask");
    const auto evolution = contents(options.directory / "evolution.tsv");
    require(evolution.find("unsplit_state_payload") != std::string::npos &&
            evolution.find("\"blocker_node_ids\":[" + std::to_string(maskNode) + "]") != std::string::npos,
            "retained state omitted the precise shaped-mask blocker");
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
        namedDynamicBaseReportsConsumer();
        dynamicConsumerIgnoresNewMemberOwner();
        shapedStateMaskBoundary();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "[split-array-update] " << error.what() << '\n';
        return 1;
    }
}
