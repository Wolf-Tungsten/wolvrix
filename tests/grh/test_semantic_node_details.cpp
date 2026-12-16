#include "core/wolvrix.hpp"
#include "dialect/grh/ops.hpp"
#include "transform/semantic_exchange.hpp"
#include "core/store.hpp"

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

using namespace wolvrix::lib::core;

namespace {
void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}
std::string read(const std::filesystem::path& path) {
    std::ifstream input(path);
    require(bool(input), "missing static snapshot artifact");
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}
std::vector<std::string> records(const std::string& text, const std::string& type) {
    std::vector<std::string> result;
    std::istringstream input(text);
    std::string line;
    const auto prefix = "{\"record\":\"" + type + "\",";
    while (std::getline(input, line)) if (line.starts_with(prefix)) result.push_back(line);
    return result;
}
template<class Ref> std::string reference(Ref ref) {
    std::ostringstream out;
    out << "{\"index\":" << ref.index << ",\"generation\":" << ref.generation
        << ",\"graph\":{\"index\":" << ref.graph.index << ",\"generation\":" << ref.graph.generation << "}}";
    return out.str();
}
std::string rowWith(const std::string& text, const std::string& type, const std::string& field) {
    for (const auto& row : records(text, type)) if (row.find(field) != std::string::npos) return row;
    return {};
}
std::string body(const std::string& text) { return text.substr(text.find('\n') + 1); }
std::string stringField(const std::string& row, const std::string& key) {
    const auto start = row.find('"' + key + "\":\"");
    require(start != std::string::npos, "missing identity field");
    const auto value = start + key.size() + 4;
    return row.substr(value, row.find('"', value) - value);
}
ValueId constant(Graph& graph, const std::string& name, SemanticId owner) {
    const auto value = graph.createValue(graph.internSymbol(name), 8, false);
    const auto op = graph.createOperation(::wolvrix::lib::dialect::grh::op::constant, graph.internSymbol(name + "_op"));
    graph.addResult(op, value);
    graph.setAttr(op, "constValue", std::string("8'h53"));
    graph.setValueSemanticIds(value, {&owner, 1});
    graph.setOpSemanticIds(op, {&owner, 1});
    return value;
}

void testSerializationIdentityMap(const std::filesystem::path& directory) {
    Design design;
    auto& graph = design.createGraph("Map");
    design.markAsTop("Map");
    const auto discarded = graph.createValue(graph.internSymbol("discarded"), 8, false);
    const auto dead = graph.createOperation(::wolvrix::lib::dialect::grh::op::bitNot);
    graph.eraseOp(dead);
    graph.eraseValue(discarded);
    auto& tree = graph.getOrCreateSemanticTree("unit", "circuit", "Map");
    const auto owner = tree.addNode(tree.root(), "value");
    const auto input = graph.createValue(graph.internSymbol("input"), 8, false);
    graph.bindInputPort("input", input);
    const auto output = graph.createValue(graph.internSymbol("output"), 8, false);
    const auto operation = graph.createOperation(::wolvrix::lib::dialect::grh::op::bitNot, graph.internSymbol("invert"));
    graph.addOperand(operation, input);
    graph.addResult(operation, output);
    graph.bindOutputPort("output", output);
    graph.setValueSemanticIds(output, {&owner, 1});
    graph.setOpSemanticIds(operation, {&owner, 1});
    const auto plain = directory / "map-plain", mapped = directory / "map-enabled";
    ::wolvrix::lib::transform::writeSemanticSnapshot(graph, plain, {}, "map-stage");
    ::wolvrix::lib::transform::writeSemanticSnapshot(graph, mapped, {}, "map-stage", {}, true);
    require(!std::filesystem::exists(plain / "serialization-id-map.tsv"), "default snapshot emitted costly identity map");
    const auto text = read(mapped / "serialization-id-map.tsv");
    require(text.find("grh.native-serialization-map.v1") != std::string::npos &&
            stringField(text, "snapshot_id") == stringField(read(mapped / "nodes.tsv"), "snapshot_id") &&
            stringField(text, "graph_symbol") == "Map", "native identity map lacks snapshot/graph identity");
    std::ostringstream expected;
    expected << "value\t1\t" << input.index << '\t' << input.generation << '\n'
        << "value\t2\t" << output.index << '\t' << output.generation << '\n'
        << "operation\t1\t" << operation.index << '\t' << operation.generation << '\n';
    require(text.find(expected.str()) != std::string::npos && text.find("\"rowCount\":3") != std::string::npos,
            "identity map did not preserve live-range numbering and generations");
    wolvrix::lib::core::StoreJson store;
    wolvrix::lib::core::StoreOptions options;
    options.jsonMode = wolvrix::lib::core::JsonPrintMode::PrettyCompact;
    const auto serialized = store.storeToString(design, options);
    require(serialized && serialized->find("{\"id\": 1, \"sym\": \"input\"") != std::string::npos &&
            serialized->find("{\"id\": 2, \"sym\": \"output\"") != std::string::npos &&
            serialized->find("{\"id\": 1, \"sym\": \"invert\", \"kind\": \"grh.bitNot\", \"in\": [1], \"out\": [2]") != std::string::npos,
            "identity map numbering differs from actual StoreJson values and operation slots");
    require(graph.values().size() == 2 && graph.operations().size() == 1 && graph.valueDef(output) == operation,
            "native identity map or StoreJson mutated graph");
}

void testCurrentRawDetails(const std::filesystem::path& directory) {
    Design design;
    auto& graph = design.createGraph("Details");
    auto& tree = graph.getOrCreateSemanticTree("unit", "circuit", "Details");
    const auto unrelated = tree.addNode(tree.root(), "unrelated");
    const auto producer = tree.addNode(tree.root(), "producer");
    const auto alias = tree.addNode(tree.root(), "alias\n\t\"\\");
    const auto other = tree.addNode(tree.root(), "other_source");
    const auto consumer = tree.addNode(tree.root(), "consumer");
    const auto empty = tree.addNode(tree.root(), "empty_source");
    const auto erased = tree.addNode(tree.root(), "erased");
    graph.eraseSemanticNode(erased);
    const auto unrelatedValue = constant(graph, "unrelated_value", unrelated);
    const auto source = constant(graph, "source", producer);
    const std::array sourceMembers{producer, alias, other};
    graph.setValueSemanticIds(source, sourceMembers);
    const auto result = graph.createValue(graph.internSymbol("sum"), 8, false);
    const auto add = graph.createOperation(::wolvrix::lib::dialect::grh::op::add, graph.internSymbol("add"));
    graph.addOperand(add, source);
    graph.addOperand(add, source);
    graph.addResult(add, result);
    graph.setOpSemanticIds(add, {&consumer, 1});
    graph.setValueSemanticIds(result, {&consumer, 1});
    graph.setAttr(add, "flag", true);
    graph.setAttr(add, "count", int64_t{-42});
    graph.setAttr(add, "ratio", 0.125);
    graph.setAttr(add, "text", std::string("line\n\t\"\\"));
    graph.setAttr(add, "flags", std::vector<bool>{true, false});
    graph.setAttr(add, "indices", std::vector<int64_t>{-1, 2});
    graph.setAttr(add, "ratios", std::vector<double>{0.5, 1.25});
    graph.setAttr(add, "strings", std::vector<std::string>{"a", "b\n"});
    const auto farValue = graph.createValue(graph.internSymbol("far"), 8, false);
    const auto far = graph.createOperation(::wolvrix::lib::dialect::grh::op::bitNot, graph.internSymbol("far_op"));
    graph.addOperand(far, result);
    graph.addResult(far, farValue);
    graph.setOpSemanticIds(far, {&unrelated, 1});
    graph.bindOutputPort("direct", source);
    graph.setMetadata("firrtl.semanticPortNames", std::vector<std::string>{"direct", "phantom"});
    graph.setMetadata("firrtl.semanticPortNodes", std::vector<int64_t>{alias, empty});
    const auto noOperand = std::numeric_limits<uint32_t>::max();
    graph.addSemanticBoundaryUse({alias, consumer, source, add, 0, "data"});
    graph.addSemanticBoundaryUse({other, consumer, source, add, 1, "data"});
    graph.addSemanticBoundaryUse({other, consumer, source, add, noOperand, "data"});
    graph.addSemanticBoundaryUse({producer, other, source, {}, noOperand, "data"});
    graph.addSemanticBoundaryUse({other, alias, source, {}, noOperand, "opaque_relation"});
    graph.addSemanticBoundaryUse({alias, consumer, {}, {}, noOperand, "state_update"});
    SemanticBinding binding;
    binding.semantic = alias;
    binding.role = SemanticBindingRole::MemoryReadAddress;
    binding.value = source;
    binding.projection = {-1};
    binding.shape = {2};
    binding.shapeFieldDepths = {1};
    binding.sourceWidth = 8;
    binding.sourceSigned = true;
    graph.addSemanticBinding(binding);
    const auto effect = graph.createOperation(::wolvrix::lib::dialect::grh::op::systemTask, graph.internSymbol("display"));
    graph.addOperand(effect, source);
    graph.setAttr(effect, "taskName", std::string("$display"));
    graph.setOpSemanticIds(effect, {&alias, 1});
    binding = {};
    binding.semantic = alias;
    binding.role = SemanticBindingRole::Effect;
    binding.operation = effect;
    binding.sourceWidth = 8;
    graph.addSemanticBinding(binding);
    binding = {};
    binding.semantic = empty;
    binding.sourceWidth = 0;
    binding.shape = {0};
    graph.addSemanticBinding(binding);
    binding = {};
    binding.semantic = other;
    binding.value = source;
    binding.sourceWidth = 8;
    graph.addSemanticBinding(binding);
    graph.freeze();
    const std::vector<ValueId> originalValues(graph.values().begin(), graph.values().end());
    const std::vector<OperationId> originalOps(graph.operations().begin(), graph.operations().end());
    const std::vector<SemanticBinding> originalBindings(graph.semanticBindings().begin(), graph.semanticBindings().end());
    const std::vector<SemanticBoundaryUse> originalBoundaries(graph.semanticBoundaryUses().begin(), graph.semanticBoundaryUses().end());
    const auto originalIds = tree.nodeIds();
    const auto nextNode = tree.nextNodeId();
    const auto plain = directory / "plain";
    const auto detailed = directory / "detailed";
    ::wolvrix::lib::transform::writeSemanticSnapshot(graph, plain);
    const std::array requested{alias, empty, erased, alias};
    ::wolvrix::lib::transform::writeSemanticSnapshot(graph, detailed, {}, "current", requested);
    require(!std::filesystem::exists(plain / "node-details.jsonl"), "empty default request wrote native details");
    const auto details = read(detailed / "node-details.jsonl");
    const auto metadata = records(details, "metadata");
    require(metadata.size() == 1 && metadata[0].find("semantic-node-details.v1") != std::string::npos,
            "missing native detail schema");
    require(stringField(metadata[0], "snapshot_id") == stringField(read(detailed / "nodes.tsv"), "snapshot_id"),
            "details and inventory do not share snapshot identity");
    require(body(read(plain / "nodes.tsv")) == body(read(detailed / "nodes.tsv")) &&
            body(read(plain / "connections.tsv")) == body(read(detailed / "connections.tsv")),
            "optional details changed the two inventory tables");
    require(records(details, "node").size() == 3 &&
            rowWith(details, "node", "\"node_id\":" + std::to_string(erased) + ',').find("\"exists\":false") != std::string::npos,
            "requested missing identity was dropped or renumbered");
    const auto aliasRow = rowWith(details, "node", "\"node_id\":" + std::to_string(alias) + ',');
    require(aliasRow.find("alias\\n\\t\\\"\\\\") != std::string::npos &&
            aliasRow.find(reference(source)) != std::string::npos, "node name or full anchor identity was lost");
    const auto sourceRow = rowWith(details, "value", "\"value\":" + reference(source));
    require(sourceRow.find("\"users_included\":true") != std::string::npos &&
            sourceRow.find("\"operation\":" + reference(add) + ",\"operand_index\":0") != std::string::npos &&
            sourceRow.find("\"operation\":" + reference(add) + ",\"operand_index\":1") != std::string::npos,
            "actual repeated user slots were conflated");
    const auto peripheral = rowWith(details, "value", "\"value\":" + reference(result));
    require(peripheral.find("\"users_included\":false") != std::string::npos &&
            peripheral.find("\"users\":") == std::string::npos &&
            rowWith(details, "operation", "\"operation\":" + reference(far)).empty() &&
            rowWith(details, "value", "\"value\":" + reference(unrelatedValue)).empty(),
            "detail closure recursed into unrelated users or claimed absent users");
    const auto operation = rowWith(details, "operation", "\"operation\":" + reference(add));
    for (const auto* type : {"bool", "int", "double", "string", "bool[]", "int[]", "double[]", "string[]"})
        require(operation.find("\"t\":\"" + std::string(type) + '"') != std::string::npos, "typed operation attribute was lost");
    require(records(details, "boundary").size() == 6 && details.find("opaque_relation") != std::string::npos &&
            details.find("\"value\":null,\"user\":null") != std::string::npos,
            "raw incoming/outgoing/same-Value/empty boundary evidence was lost");
    require(records(details, "binding").size() == 3 && details.find("\"role\":\"memory-read-address\"") != std::string::npos &&
            details.find("\"projection\":[-1]") != std::string::npos && details.find("\"source_width\":0") != std::string::npos,
            "current special or zero-width SemanticBinding was not exported");
    require(records(details, "formal_port").size() == 1 && records(details, "formal_identity").size() == 2 &&
            rowWith(details, "formal_identity", "\"name\":\"phantom\"").find("\"node_id\":" + std::to_string(empty)) != std::string::npos,
            "exact formal identity without a physical port was omitted");
    const auto footer = records(details, "footer");
    require(footer.size() == 1 && footer[0].find("\"complete\":true") != std::string::npos &&
            footer[0].find("\"requested_nodes\":3") != std::string::npos &&
            footer[0].find("\"existing_nodes\":2") != std::string::npos &&
            footer[0].find("\"formal_identities\":2") != std::string::npos,
            "detail completeness or counts are missing");
    require(graph.frozen() && tree.nodeIds() == originalIds && tree.nextNodeId() == nextNode &&
            std::vector<ValueId>(graph.values().begin(), graph.values().end()) == originalValues &&
            std::vector<OperationId>(graph.operations().begin(), graph.operations().end()) == originalOps &&
            std::vector<SemanticBinding>(graph.semanticBindings().begin(), graph.semanticBindings().end()) == originalBindings &&
            std::vector<SemanticBoundaryUse>(graph.semanticBoundaryUses().begin(), graph.semanticBoundaryUses().end()) == originalBoundaries &&
            graph.opOperands(add).size() == 2 && graph.opOperands(add)[0] == source && graph.opOperands(add)[1] == source &&
            graph.valueSemanticIds(source).size() == 3 && graph.opSemanticIds(add).front() == consumer &&
            graph.validateSemanticTree().empty() && graph.validateUseLists().empty() && !graph.semanticExchangeObserver(),
            "static details mutated graph identities, bindings, memberships or physical use lists");
    require(!std::filesystem::exists(detailed / "evolution.tsv"), "static details enabled evolution recording");

    graph.setMetadata("firrtl.semanticPortNames", std::vector<std::string>{"broken"});
    graph.setMetadata("firrtl.semanticPortNodes", std::vector<int64_t>{});
    ::wolvrix::lib::transform::writeSemanticSnapshot(graph, directory / "invalid-formal", {}, "invalid", std::array{alias});
    const auto invalid = records(read(directory / "invalid-formal/node-details.jsonl"), "footer");
    require(invalid.size() == 1 && invalid[0].find("\"complete\":false") != std::string::npos &&
            invalid[0].find("\"formal_map\":false") != std::string::npos,
            "invalid exact formal map was silently reported complete");
}

void testInactiveBoundaryRows(const std::filesystem::path& directory) {
    Design design;
    auto& graph = design.createGraph("InactiveBoundaries");
    auto& tree = graph.getOrCreateSemanticTree("unit", "circuit", "InactiveBoundaries");
    const auto producer = tree.addNode(tree.root(), "producer");
    const auto alias = tree.addNode(tree.root(), "alias");
    const auto consumer = tree.addNode(tree.root(), "consumer");
    const auto retired = tree.addNode(tree.root(), "retired_consumer");
    const auto source = constant(graph, "source", producer);
    graph.setValueSemanticIds(source, std::array{producer, alias});
    const auto live = graph.createOperation(::wolvrix::lib::dialect::grh::op::systemTask, graph.internSymbol("live_user"));
    graph.addOperand(live, source);
    graph.setOpSemanticIds(live, {&consumer, 1});
    graph.addSemanticBoundaryUse({alias, consumer, source, live, 0, "data"});
    const auto erased = graph.createOperation(::wolvrix::lib::dialect::grh::op::systemTask, graph.internSymbol("erased_user"));
    graph.addOperand(erased, source);
    graph.setOpSemanticIds(erased, {&retired, 1});
    graph.addSemanticBoundaryUse({producer, retired, source, erased, 0, "data"});
    graph.replaceSemanticBoundaryUsesForNode(retired, {});
    require(graph.eraseOp(erased), "failed to erase inactive boundary user");
    const auto inactive = graph.semanticBoundaryUses()[1];
    require(!inactive.source && !inactive.target && inactive.value == source && inactive.user == erased,
            "fixture did not retain an inactive row with stale physical references");

    const auto verify = [&](std::string_view stage) {
        const std::vector<SemanticBoundaryUse> original(graph.semanticBoundaryUses().begin(), graph.semanticBoundaryUses().end());
        const auto output = directory / std::string(stage);
        ::wolvrix::lib::transform::writeSemanticSnapshot(graph, output, {}, stage, std::array{alias});
        const auto details = read(output / "node-details.jsonl");
        const auto boundaries = records(details, "boundary");
        require(boundaries.size() == 1 && boundaries[0].find("\"ordinal\":1,") != std::string::npos,
                "inactive same-seed boundary was exported");
        require(records(details, "operation").size() == 2 &&
                rowWith(details, "operation", "\"operation\":" + reference(erased)).empty(),
                "inactive boundary expanded into an erased operation");
        require(records(details, "metadata")[0].find("\"raw_boundaries_active_only\":true") != std::string::npos &&
                records(details, "footer")[0].find("\"complete\":true") != std::string::npos,
                "active boundary scope or completeness is missing");
        require(std::vector<SemanticBoundaryUse>(graph.semanticBoundaryUses().begin(), graph.semanticBoundaryUses().end()) == original,
                "detail reader removed or rewrote inactive boundary storage");
    };
    verify("inactive-before-compact");
    graph.compact();
    require(graph.semanticBoundaryUses()[1] == inactive,
            "fixture compact unexpectedly remapped inactive boundary references");
    verify("inactive-after-compact");
}
void testSharedAnchorDependencies() {
    namespace op = wolvrix::lib::dialect::grh::op;
    namespace tx = wolvrix::lib::transform;
    Design design;
    auto& graph = design.createGraph("SharedAnchor");
    auto& tree = graph.getOrCreateSemanticTree("unit", "circuit", "SharedAnchor");
    const auto inputId = tree.addNode(tree.root(), "input");
    const auto consumer = tree.addNode(tree.root(), "consumer");
    const auto aliasA = tree.addNode(tree.root(), "aliasA");
    const auto aliasB = tree.addNode(tree.root(), "aliasB");
    const auto input = graph.createValue(graph.internSymbol("input"), 8, false);
    graph.bindInputPort("input", input);
    graph.setValueSemanticIds(input, {&inputId, 1});
    const auto invert = [&](ValueId source) {
        const auto value = graph.createTemporaryValue(graph.valueLogicalType(source));
        const auto operation = graph.createTemporaryOperation(op::bitNot);
        graph.addOperand(operation, source);
        graph.addResult(operation, value);
        return value;
    };
    const auto shared = invert(input);
    const auto output = invert(shared);
    const std::array owners{consumer, aliasA, aliasB};
    graph.setValueSemanticIds(shared, owners);
    graph.setValueSemanticIds(output, {&consumer, 1});

    const std::array targets{consumer};
    auto connections = tx::semanticConnections(graph, targets).connections;
    require(connections.size() == 1 && connections.front().source == inputId,
            "shared names generated spurious dependencies on the target's own anchor");
    graph.addSemanticBoundaryUse({aliasA, consumer, shared, graph.valueDef(output), 0, "data"});
    connections = tx::semanticConnections(graph, targets).connections;
    require(connections.size() == 2 && std::ranges::any_of(connections, [&](const auto& edge) {
        return edge.source == aliasA;
    }), "shared-anchor fallback interfered with explicit boundary evidence");
}
} // namespace

int main() {
    try {
        const std::filesystem::path directory(WOLVRIX_NODE_DETAILS_ARTIFACT_DIR);
        std::filesystem::remove_all(directory);
        testCurrentRawDetails(directory);
        testInactiveBoundaryRows(directory);
        testSerializationIdentityMap(directory);
        testSharedAnchorDependencies();
    } catch (const std::exception& error) {
        std::cerr << "[grh-semantic-node-details] " << error.what() << '\n';
        return 1;
    }
    return 0;
}
