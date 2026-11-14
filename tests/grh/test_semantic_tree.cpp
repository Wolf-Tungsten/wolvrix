#include "core/grh.hpp"
#include "core/semantic_exchange.hpp"
#include "transform/node_evolution.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <map>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <vector>

using namespace wolvrix::lib::grh;

namespace {
void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}
void valid(const Graph& graph) {
    const auto errors = graph.validateSemanticTree();
    if (!errors.empty()) throw std::runtime_error(errors.front());
}
void attach(Graph& graph, OperationId op, ValueId value, SemanticId node) {
    graph.setOpSemanticIds(op, std::span<const SemanticId>(&node, 1));
    graph.setValueSemanticIds(value, std::span<const SemanticId>(&node, 1));
}

void testPathsAndFlatten() {
    SemanticTree tree("unit", "circuit", "Top");
    const auto instance = tree.addPath(tree.root(), "u.core");
    const auto bundle = tree.addPath(instance, "bundle");
    require(tree.addPath(instance, "bundle") == bundle, "same Path was duplicated");
    const auto node = tree.addNode(bundle, "data[0]\\x");
    const auto empty = tree.addNode(tree.root(), "input");
    const auto orphan = tree.addPath(tree.root(), "orphan");
    tree.addPath(orphan, "unused");
    require(tree.size() == 2 && tree.pathCount() == 5, "Path and Node counts are mixed");
    const std::vector<std::string> tokens{"Top", "u.core", "bundle", "data[0]\\x"};
    require(tree.path(node) == tokens, "leaf path differs");
    tree.pruneEmptyPaths();
    require(tree.size() == 2 && tree.contains(empty) && tree.pathCount() == 3,
            "path pruning removed an empty-op Node");
    const auto qualified = tree.qualifiedName(node);
    tree.flatten();
    require(tree.isFlat() && tree.namesFlattened() && tree.pathCount() == 1,
            "flatten retained internal Paths");
    require(tree.node(node).parent == tree.root() && tree.name(node) == qualified,
            "flatten changed Node identity or qualifier");
    require(tree.path(node) == tokens, "flatten name did not preserve reversible path tokens");
    tree.flatten();
    require(tree.name(node) == qualified, "flatten escaped an already flattened name twice");
    const std::vector<std::string> prefix{"outer.unit"};
    require(tree.qualifiedName(node, prefix) == "outer\\.unit." + qualified,
            "qualifiedName re-escaped an existing flattened name");
}

void testSparseImportAndAppend() {
    SemanticTree source("unit", "circuit", "Child");
    source.importPath(20, source.root(), "bundle");
    source.importNode(80, 20, "payload");
    source.importNode(3, source.root(), "input");
    require(source.nodeIds() == std::vector<SemanticId>({3, 80}), "sparse Node enumeration differs");
    SemanticTree target("unit", "circuit", "Top");
    const auto map = target.appendTree(source, target.root(), "u");
    require(map.nodeIds.size() == 81 && map.nodeIds[80] && map.nodeIds[3],
            "append lacks explicit sparse Node mapping");
    require(target.path(map.nodeIds[80]) == std::vector<std::string>({"Top", "u", "bundle", "payload"}),
            "appended Node path differs");
    require(target.operations(map.nodeIds[80]).empty(), "append copied graph-local member references");
    source.flatten();
    const auto flatMap = target.appendTree(source, target.root(), "v");
    target.flatten();
    require(target.name(flatMap.nodeIds[80]) == "v.bundle.payload", "copy of flattened source escaped qualifiers twice");
}

void testMembershipAndLifecycle() {
    Design design;
    auto& graph = design.createGraph("Top");
    auto& tree = graph.getOrCreateSemanticTree("unit", "circuit", "Top");
    const auto lhs = tree.addNode(tree.root(), "lhs");
    const auto rhs = tree.addNode(tree.root(), "rhs");
    const auto input = tree.addNode(tree.root(), "input");
    const auto deadValue = graph.createTemporaryValue(8, false);
    const auto deadOp = graph.createTemporaryOperation(OperationKind::kNot);
    const auto value = graph.createTemporaryValue(8, false);
    const auto op = graph.createTemporaryOperation(OperationKind::kNot);
    graph.addResult(op, value);
    const std::vector<SemanticId> owners{lhs, rhs, lhs};
    graph.setOpSemanticIds(op, owners);
    graph.setValueSemanticIds(value, owners);
    require(graph.opSemanticIds(op).size() == 2 && graph.valueSemanticIds(value).size() == 2,
            "Node membership is not a set");
    require(tree.operations(lhs).size() == 1 && tree.operations(rhs).size() == 1,
            "one operation cannot belong to multiple Nodes");
    require(graph.semanticNodeOperations(lhs) == std::vector<OperationId>{op} &&
            graph.semanticNodeAnchors(lhs) == std::vector<ValueId>{value}, "typed Node members differ");
    const auto port = graph.createTemporaryValue(8, false);
    graph.bindInputPort("input", port);
    graph.setValueSemanticIds(port, std::span<const SemanticId>(&input, 1));
    require(tree.operations(input).empty() && tree.anchors(input).size() == 1, "input Node needs artificial ops");
    graph.setOpSemanticIds(op, std::span<const SemanticId>(&rhs, 1));
    require(tree.operations(lhs).empty() && tree.operations(rhs).size() == 1, "replace membership left old owners");
    graph.addOpSemanticIds(op, owners);
    graph.addValueSemanticIds(value, graph.valueSemanticIds(value));
    valid(graph);
    auto& clone = design.cloneGraph("Top", "Clone");
    valid(clone);
    require(clone.semanticTree()->operations(lhs).size() == 1, "clone doubled memberships");
    graph.setOpSemanticIds(op, {});
    require(clone.semanticTree()->operations(lhs).size() == 1, "source edit mutated clone Node members");
    attach(graph, op, value, rhs);
    require(graph.eraseOp(deadOp) && graph.eraseValue(deadValue), "failed to create compaction holes");
    graph.compact();
    valid(graph);
    require(tree.contains(lhs) && tree.contains(rhs) && tree.contains(input), "compact renumbered Node IDs");
    const auto liveOp = graph.semanticNodeOperations(rhs).front();
    const auto liveValue = graph.semanticNodeAnchors(rhs).front();
    require(liveOp.index == 1 && liveValue.index == 1, "compact left stale member references");
    require(graph.eraseOp(liveOp), "failed to erase Node operation");
    require(tree.operations(rhs).empty(), "eraseOp left stale forward membership");
    require(graph.eraseValue(liveValue), "failed to erase Node anchor");
    require(tree.anchors(rhs).empty(), "eraseValue left stale forward membership");
    graph.pruneSemanticTree();
    require(tree.size() == 3 && tree.contains(lhs), "prune deleted a named empty Node");
    valid(graph);
}

void testRemapAndLargeSharedSet() {
    Design design;
    auto& source = design.createGraph("Source");
    auto& sourceTree = source.getOrCreateSemanticTree("unit", "circuit", "Source");
    std::vector<SemanticId> nodes;
    for (int i = 0; i < 4096; ++i) nodes.push_back(sourceTree.addNode(sourceTree.root(), "s" + std::to_string(i)));
    const auto value = source.createTemporaryValue(1, false);
    const auto op = source.createTemporaryOperation(OperationKind::kNot);
    source.addResult(op, value);
    source.setOpSemanticIds(op, nodes);
    source.setValueSemanticIds(value, nodes);
    valid(source);
    auto& target = design.createGraph("Target");
    auto& targetTree = target.getOrCreateSemanticTree("unit", "circuit", "Target");
    const auto map = target.appendSemanticTree(source, targetTree.root(), "u");
    const auto targetValue = target.createTemporaryValue(1, false);
    const auto targetOp = target.createTemporaryOperation(OperationKind::kNot);
    target.addResult(targetOp, targetValue);
    require(target.remapValueBlockSemantics(source, std::span<const ValueId>(&value, 1),
        std::span<const ValueId>(&targetValue, 1), map.nodeIds) == 1, "anchor remap count differs");
    require(target.remapOperationBlockSemantics(source, std::span<const OperationId>(&op, 1),
        std::span<const OperationId>(&targetOp, 1), map.nodeIds) == 1, "operation remap count differs");
    require(targetTree.operations(map.nodeIds[nodes.back()]).size() == 1, "block remap skipped forward members");
    valid(target);
    targetTree.flatten();
    valid(target);
}

void testValidationAndView() {
    Design design;
    auto& graph = design.createGraph("Top");
    auto& tree = graph.getOrCreateSemanticTree("unit", "circuit", "Top");
    const auto node = tree.addNode(tree.root(), "wire");
    const std::vector<int64_t> shape{2};
    const auto from = graph.createTemporaryValue(8, false, ValueType::Logic, shape);
    const auto to = graph.createTemporaryValue(8, false);
    graph.setValueSemanticIds(from, std::span<const SemanticId>(&node, 1));
    const auto view = graph.replaceAllUsesWithView(from, to);
    require(view != to && tree.operations(node).size() == 1, "new shape view has no Node operation membership");
    valid(graph);
    tree.addNode(tree.root(), "wire");
    require(!graph.validateSemanticTree().empty(), "duplicate named leaves passed validation");
}

void testNodeEdits() {
    Design design;
    auto& graph = design.createGraph("Top");
    auto& tree = graph.getOrCreateSemanticTree("unit", "circuit", "Top");
    const auto input = graph.createTemporaryValue(8, false);
    const auto result = graph.createTemporaryValue(8, false);
    const auto op = graph.createTemporaryOperation(OperationKind::kNot);
    graph.addOperand(op, input);
    graph.addResult(op, result);
    const auto original = graph.addSemanticNode({0, tree.root(), "array", {op}, {result}});
    const auto shared = graph.addSemanticNode({0, tree.root(), "shared", {op}, {input}});
    const std::vector<SemanticNodeState> members{
        {0, tree.root(), "array_0", {op}, {result}},
        {0, tree.root(), "array_1", {op}, {result}}};
    const auto children = graph.replaceSemanticNodes(std::span<const SemanticId>(&original, 1), members);
    require(!tree.contains(original) && children.size() == 2 && children.front() > shared,
            "split reused the parent identity or retained the parent Node");
    require(tree.operations(shared).size() == 1 && graph.opSemanticIds(op).size() == 3,
            "Node replacement lost an unrelated shared owner");
    require(tree.node(children.front()).parent == tree.root(), "split made parent Node into a container");
    auto merged = graph.semanticNodeState(children.front());
    merged.name = "merged";
    graph.replaceSemanticNodes(children, std::span<const SemanticNodeState>(&merged, 1));
    require(tree.contains(children.front()) && !tree.contains(children.back()),
            "many-to-one replacement did not preserve its selected identity");
    graph.renameSemanticNode(children.front(), "renamed");
    require(tree.name(children.front()) == "renamed", "rename changed the wrong Node");
    const auto state = graph.semanticNodeState(shared);
    auto invalid = state;
    invalid.id = 0;
    invalid.name = "invalid";
    invalid.operations.push_back(OperationId{999999, 0, graph.id()});
    bool rejected = false;
    try { graph.replaceSemanticNodes(std::span<const SemanticId>(&shared, 1),
                                     std::span<const SemanticNodeState>(&invalid, 1)); }
    catch (const std::exception&) { rejected = true; }
    require(rejected && graph.semanticNodeState(shared) == state,
            "invalid replacement partially changed a live Node");
    const auto rejectUnchanged = [&](const auto& edit, const char* message) {
        const auto count = tree.size();
        const auto before = graph.semanticNodeState(shared);
        bool refused = false;
        try { edit(); } catch (const std::exception&) { refused = true; }
        require(refused && tree.size() == count && graph.semanticNodeState(shared) == before, message);
    };
    rejectUnchanged([&] { graph.renameSemanticNode(shared, "renamed"); },
                    "duplicate Node rename changed the tree");
    tree.addPath(tree.root(), "reserved");
    rejectUnchanged([&] { graph.renameSemanticNode(shared, "reserved"); },
                    "Node rename collided with a Path");
    rejectUnchanged([&] {
        auto duplicateName = state;
        duplicateName.id = 0;
        duplicateName.name = "renamed";
        graph.replaceSemanticNodes(std::span<const SemanticId>(&shared, 1),
                                   std::span<const SemanticNodeState>(&duplicateName, 1));
    }, "replacement stole an unrelated Node name");
    rejectUnchanged([&] {
        const std::vector<SemanticId> duplicate{shared, shared};
        graph.replaceSemanticNodes(duplicate, {});
    }, "duplicate before IDs changed the tree");
    rejectUnchanged([&] {
        const std::vector<SemanticNodeState> duplicate{state, state};
        graph.replaceSemanticNodes(std::span<const SemanticId>(&shared, 1), duplicate);
    }, "duplicate after IDs changed the tree");
    auto& foreign = design.createGraph("Foreign");
    const auto foreignOp = foreign.createTemporaryOperation(OperationKind::kNot);
    rejectUnchanged([&] {
        auto crossGraph = state;
        crossGraph.operations = {foreignOp};
        graph.replaceSemanticNodes(std::span<const SemanticId>(&shared, 1),
                                   std::span<const SemanticNodeState>(&crossGraph, 1));
    }, "foreign operation reference changed the tree");
    rejectUnchanged([&] {
        auto stale = state;
        ++stale.operations.front().generation;
        graph.replaceSemanticNodes(std::span<const SemanticId>(&shared, 1),
                                   std::span<const SemanticNodeState>(&stale, 1));
    }, "stale operation generation changed the tree");
    rejectUnchanged([&] {
        auto stale = state;
        ++stale.anchors.front().generation;
        graph.replaceSemanticNodes(std::span<const SemanticId>(&shared, 1),
                                   std::span<const SemanticNodeState>(&stale, 1));
    }, "stale anchor generation changed the tree");
    graph.eraseSemanticNode(children.front());
    require(graph.opSemanticIds(op).size() == 1 && graph.opSemanticIds(op).front() == shared,
            "deleting a Node removed shared implementation ownership");
    rejected = false;
    try { tree.importNode(original, tree.root(), "reused"); }
    catch (const std::invalid_argument&) { rejected = true; }
    require(rejected, "retired Node identity was reused");
    const auto next = graph.addSemanticNode({0, tree.root(), "next", {}, {}});
    require(next > children.back(), "fresh Node allocation reused a hole");
    valid(graph);
}

void testNativeNodeTrace() {
    using wolvrix::lib::transform::SemanticNodeEvolution;
    Design design;
    auto& graph = design.createGraph("Trace");
    auto& tree = graph.getOrCreateSemanticTree("unit", "circuit", "Trace");
    const auto value = graph.createTemporaryValue(1, false);
    const auto op = graph.createTemporaryOperation(OperationKind::kConstant);
    graph.addResult(op, value);
    const auto original = graph.addSemanticNode({0, tree.root(), "a", {op}, {value}});
    const auto output = std::filesystem::path(WOLVRIX_SEMANTIC_ARTIFACT_DIR);
    std::filesystem::create_directories(output);
    const auto path = output / "edits.jsonl";
    {
        SemanticNodeEvolution trace(graph, path.string(), "core-node-test");
        bool rejected = false;
        try { graph.renameSemanticNode(original, "outside"); }
        catch (const std::logic_error&) { rejected = true; }
        require(rejected && tree.name(original) == "a", "unscoped edit escaped native trace");
        trace.begin("split-array");
        const auto child0 = graph.addSemanticNode({0, tree.root(), "a_0", {}, {}});
        const auto child1 = graph.addSemanticNode({0, tree.root(), "a_1", {}, {}});
        const std::vector<SemanticId> children{child0, child1};
        graph.setOpSemanticIds(op, children);
        graph.setValueSemanticIds(value, children);
        graph.eraseSemanticNode(original);
        trace.commit();
        trace.begin("implementation-rewrite");
        trace.touchOperation(op);
        trace.commit();
        trace.begin("add-boundary");
        const auto added = graph.addSemanticNode({0, tree.root(), "added", {}, {}});
        trace.commit();
        trace.begin("delete-boundary");
        graph.eraseSemanticNode(added);
        trace.commit();
        trace.begin("rolled-back-rename");
        graph.renameSemanticNode(child0, "temporary");
        graph.renameSemanticNode(child0, "a_0");
        trace.abort();
        auto& clone = design.cloneGraph("Trace", "Clone");
        clone.renameSemanticNode(child0, "clone-only");
        require(tree.name(child0) == "a_0", "clone copied the active mutation observer");
        trace.finish();
    }
    require(!std::filesystem::exists(path.string() + ".node-cache"), "Node replay cache survived completion");
    std::ifstream stream(path);
    const std::string evidence((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
    require(evidence.find("\"schema\":\"wolvrix.semantic-node-evolution.v1\"") != std::string::npos &&
            evidence.find("\"eventCount\":4") != std::string::npos &&
            evidence.find("\"action\":\"add\"") != std::string::npos &&
            evidence.find("\"action\":\"delete\"") != std::string::npos &&
            evidence.find("\"replayComplete\":true") != std::string::npos,
            "native split and forced same-ID rewrite were not recorded");
    require(evidence.find("rolled-back-rename") == std::string::npos, "aborted edit became trace evidence");
    {
        SemanticNodeEvolution trace(graph, (output / "unobserved.jsonl").string(), "negative-control");
        // Bypassing Graph is intentionally unsupported; finish must detect it.
        const auto id = tree.nodeIds().front();
        tree.renameNode(id, tree.root(), "unobserved");
        bool rejected = false;
        try { trace.finish(); }
        catch (const std::logic_error&) { rejected = true; }
        require(rejected, "unobserved Node mutation passed replay closure");
    }
    valid(graph);
}

void testNativeErasePreflight() {
    using wolvrix::lib::transform::SemanticNodeEvolution;
    const auto output = std::filesystem::path(WOLVRIX_SEMANTIC_ARTIFACT_DIR);
    std::filesystem::create_directories(output);
    // Isolate operation, result, replacement and consumer owners: the erased
    // operation itself need not belong to the Node whose implementation changes.
    for (unsigned mode = 0; mode < 8; ++mode) {
        Design design;
        auto& graph = design.createGraph("Erase");
        auto& tree = graph.getOrCreateSemanticTree("unit", "circuit", "Erase");
        const auto value = graph.createTemporaryValue(1, false);
        const auto replacement = graph.createTemporaryValue(1, false);
        const auto consumerResult = graph.createTemporaryValue(1, false);
        const auto operation = graph.createTemporaryOperation(OperationKind::kConstant);
        const bool eraseValue = mode == 3 || mode == 4;
        if (!eraseValue) graph.addResult(operation, value);
        const auto consumer = graph.createTemporaryOperation(OperationKind::kNot);
        const bool hasConsumer = mode == 1 || mode == 2 || mode == 4 || mode == 5 || mode == 6;
        graph.addOperand(consumer, hasConsumer ? value : replacement);
        graph.addResult(consumer, consumerResult);
        const auto owner = graph.addSemanticNode({0, tree.root(), "owner", {}, {}});
        if (mode == 0 || mode == 1) graph.setOpSemanticIds(operation, {&owner, 1});
        else if (mode == 5) graph.setOpSemanticIds(consumer, {&owner, 1});
        else graph.setValueSemanticIds(mode == 6 ? replacement : value, {&owner, 1});
        const auto before = graph.semanticNodeState(owner);
        const std::vector<OperationId> operations(graph.operations().begin(), graph.operations().end());
        const std::vector<ValueId> values(graph.values().begin(), graph.values().end());
        const auto operands = std::vector<ValueId>(graph.opOperands(consumer).begin(), graph.opOperands(consumer).end());
        const auto definingOp = graph.valueDef(value);
        const auto users = graph.valueUsers(value).size();
        SemanticNodeEvolution trace(graph, (output / ("erase-preflight-" + std::to_string(mode) + ".jsonl")).string(),
                                    "erase-preflight");
        bool rejected = false;
        try {
            if (mode == 0 || mode == 7) graph.eraseOp(operation);
            else if (mode == 1) graph.eraseOpUnchecked(operation);
            else if (mode == 3) graph.eraseValue(value);
            else if (mode == 4) graph.eraseValueUnchecked(value);
            else graph.eraseOp(operation, {&replacement, 1});
        } catch (const std::logic_error&) { rejected = true; }
        require(rejected, "unscoped erase escaped the Node observer");
        require(std::equal(operations.begin(), operations.end(), graph.operations().begin(), graph.operations().end()) &&
                std::equal(values.begin(), values.end(), graph.values().begin(), graph.values().end()),
                "rejected erase retired physical IR before observer preflight");
        require(graph.semanticNodeState(owner) == before && graph.valueDef(value) == definingOp &&
                graph.valueUsers(value).size() == users &&
                std::equal(operands.begin(), operands.end(), graph.opOperands(consumer).begin(), graph.opOperands(consumer).end()),
                "rejected erase changed membership, definitions or uses");
        valid(graph);
        trace.finish();
    }
}

void testPublicSemanticExchange() {
    const auto output = std::filesystem::path(WOLVRIX_SEMANTIC_ARTIFACT_DIR) / "public-exchange";
    Design design;
    auto& graph = design.createGraph("Exchange");
    auto& tree = graph.getOrCreateSemanticTree("unit", "circuit", "Exchange");
    const auto input = graph.createTemporaryValue(8, false);
    const auto array = graph.createTemporaryValue(8, false);
    const auto out = graph.createTemporaryValue(8, false);
    const auto producer = graph.createTemporaryOperation(OperationKind::kNot);
    graph.addOperand(producer, input); graph.addResult(producer, array);
    const auto consumer = graph.createTemporaryOperation(OperationKind::kAssign);
    graph.addOperand(consumer, array); graph.addResult(consumer, out);
    const auto source = graph.addSemanticNode({0, tree.root(), "input", {}, {input}});
    const auto parent = graph.addSemanticNode({0, tree.root(), "a", {producer}, {array}});
    const auto sink = graph.addSemanticNode({0, tree.root(), "out", {consumer}, {out}});
    graph.addSemanticBoundaryUse({source, parent, input, producer, 0, "data"});
    graph.addSemanticBoundaryUse({parent, sink, array, consumer, 0, "data"});
    auto initial = semanticConnections(graph);
    require(initial.complete && initial.connections.size() == 2, "native boundary snapshot lost an actual connection");
    writeSemanticSnapshot(graph, output / "static");
    require(!std::filesystem::exists(output / "static" / "evolution.tsv"), "static export unexpectedly requires trace");
    {
        SemanticExchangeOptions options;
        options.directory = output / "trace";
        SemanticNodeExchange exchange(graph, options);
        require(!std::filesystem::exists(options.directory / "evolution.tsv"), "evolution published before native execution finishes");
        exchange.begin("split-static-array", "actual-array-memberization");
        const auto first = graph.addSemanticNode({0, tree.root(), "a_0", {producer}, {array}});
        const auto second = graph.addSemanticNode({0, tree.root(), "a_1", {producer}, {array}});
        graph.addSemanticBoundaryUse({source, first, input, producer, 0, "data"});
        graph.addSemanticBoundaryUse({source, second, input, producer, 0, "data"});
        const SemanticBoundaryUse redirected{first, sink, array, consumer, 0, "data"};
        graph.replaceSemanticBoundaryUsesForNode(sink, {&redirected, 1});
        graph.eraseSemanticNode(parent);
        const int64_t zero = 0, one = 1;
        exchange.lineage(parent, first, {&zero, 1});
        exchange.lineage(parent, second, {&one, 1});
        exchange.commit();
        exchange.begin("comb-loop-elim", "same-id-implementation-touch");
        exchange.touch(sink, true);
        exchange.commit();
        exchange.finish("split-static-array");
        require(exchange.finished(), "public native recorder did not finish");
    }
    std::ifstream stream(output / "trace" / "evolution.tsv");
    const std::string events((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
    require(events.find("version") == std::string::npos && events.find("lineage") != std::string::npos &&
            events.find("same-id-implementation-touch") != std::string::npos &&
            events.find("actual-array-memberization") != std::string::npos,
            "public evolution omitted native lineage or same-ID evidence");
    std::ifstream nodes(output / "trace" / "after.nodes.tsv");
    const std::string inventory((std::istreambuf_iterator<char>(nodes)), std::istreambuf_iterator<char>());
    require(inventory.starts_with("#meta\t") && inventory.find("#footer\t") != std::string::npos &&
            inventory.find("node_id\tname_path_json\tnative_name") != std::string::npos,
            "static inventory does not use the public metadata/header contract");
    valid(graph);
}

void testPublicExchangeOwnerMutationRecomputesConsumers() {
    const auto output = std::filesystem::path(WOLVRIX_SEMANTIC_ARTIFACT_DIR) / "public-exchange-owner-mutation";
    Design design;
    auto& graph = design.createGraph("OwnerMutation");
    auto& tree = graph.getOrCreateSemanticTree("unit", "circuit", "OwnerMutation");
    const auto input = graph.createTemporaryValue(1, false);
    const auto unused = graph.createTemporaryValue(1, false);
    const auto result = graph.createTemporaryValue(1, false);
    const auto consumer = graph.createTemporaryOperation(OperationKind::kNot);
    graph.addOperand(consumer, input);
    graph.addResult(consumer, result);
    const auto source = graph.addSemanticNode({0, tree.root(), "source", {}, {input}});
    const auto competingOwner = graph.addSemanticNode({0, tree.root(), "other", {}, {unused}});
    const auto target = graph.addSemanticNode({0, tree.root(), "target", {consumer}, {result}});

    const auto before = semanticConnections(graph, {&target, 1});
    require(before.complete && before.connections.size() == 1 &&
            before.connections.front().source == source,
            "single value owner did not produce one resolved consumer edge");
    SemanticExchangeOptions options;
    options.directory = output;
    options.pass = "owner-mutation-test";
    SemanticNodeExchange exchange(graph, options);
    exchange.begin("owner-mutation-test", "owner-added-to-consumed-value");
    const std::array owners{source, competingOwner};
    graph.setValueSemanticIds(input, owners);
    exchange.commit();
    exchange.finish("after-owner-mutation");

    const auto after = semanticConnections(graph, {&target, 1});
    require(!after.complete && after.connections.size() == 1 && !after.connections.front().resolved() &&
            after.connections.front().target == target &&
            after.connections.front().candidates == std::vector<SemanticId>{source, competingOwner},
            "adding a second owner did not make the consumer boundary ambiguous");
    std::ifstream stream(output / "after.connections.tsv");
    const std::string inventory((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
    require(inventory.find("\\N\t" + std::to_string(target) + "\tdependency\tunresolved\t[" +
                std::to_string(source) + "," + std::to_string(competingOwner) + "]") != std::string::npos,
            "incremental exchange snapshot did not replay the updated consumer connection");
    options.directory = output / "cached";
    options.validateAtFinish = false;
    SemanticNodeExchange cached(graph, options);
    cached.finish("after-owner-mutation");
    std::ifstream cachedStream(options.directory / "after.connections.tsv");
    const std::string cachedInventory((std::istreambuf_iterator<char>(cachedStream)), std::istreambuf_iterator<char>());
    require(inventory.substr(inventory.find("#footer\t")) ==
                cachedInventory.substr(cachedInventory.find("#footer\t")),
            "cached ambiguous connection coverage differs from native verification");
}

void testPublicConnectionTargetSelection() {
    Design design;
    auto& graph = design.createGraph("TargetSelection");
    auto& tree = graph.getOrCreateSemanticTree("unit", "circuit", "TargetSelection");
    const auto firstInput = graph.createTemporaryValue(1, false);
    const auto secondInput = graph.createTemporaryValue(1, false);
    const auto ambiguousInput = graph.createTemporaryValue(1, false);
    const auto firstSource = graph.addSemanticNode({0, tree.root(), "first", {}, {firstInput, ambiguousInput}});
    const auto secondSource = graph.addSemanticNode({0, tree.root(), "second", {}, {secondInput, ambiguousInput}});
    const auto addTarget = [&](std::string name, ValueId lhs, ValueId rhs) {
        const auto result = graph.createTemporaryValue(1, false);
        const auto operation = graph.createTemporaryOperation(OperationKind::kXor);
        graph.addOperand(operation, lhs);
        graph.addOperand(operation, rhs);
        graph.addResult(operation, result);
        return graph.addSemanticNode({0, tree.root(), std::move(name), {operation}, {result}});
    };
    const auto firstTarget = addTarget("ambiguous", ambiguousInput, secondInput);
    const auto secondTarget = addTarget("resolved", firstInput, secondInput);
    const auto retired = graph.addSemanticNode({0, tree.root(), "retired", {}, {}});
    graph.eraseSemanticNode(retired);
    const auto complete = semanticConnections(graph);
    require(!complete.complete && complete.connections.size() == 4 &&
            std::count_if(complete.connections.begin(), complete.connections.end(), [&](const auto& edge) {
                return !edge.resolved() && edge.target == firstTarget &&
                    edge.candidates == std::vector<SemanticId>{firstSource, secondSource};
            }) == 1,
            "target-selection fixture lost its native ambiguous dependency");
    const std::array ordered{firstTarget, secondTarget};
    const std::array reordered{secondTarget, firstTarget, secondTarget, retired, firstTarget};
    const auto selected = semanticConnections(graph, ordered);
    const auto repeated = semanticConnections(graph, reordered);
    require(selected.connections == complete.connections && repeated.connections == complete.connections &&
            selected.complete == complete.complete && repeated.complete == complete.complete &&
            selected.kindComplete == complete.kindComplete && repeated.kindComplete == complete.kindComplete,
            "target selection order or repeated/deleted targets changed the native connection inventory");
    valid(graph);
}

void testPublicExchangeRebuiltIncomingBuckets() {
    const auto output = std::filesystem::path(WOLVRIX_SEMANTIC_ARTIFACT_DIR) / "public-exchange-rebuilt-buckets";
    Design design;
    auto& graph = design.createGraph("RebuiltBuckets");
    auto& tree = graph.getOrCreateSemanticTree("unit", "circuit", "RebuiltBuckets");
    const std::array inputs{graph.createTemporaryValue(1, false), graph.createTemporaryValue(1, false),
                            graph.createTemporaryValue(1, false)};
    for (std::size_t index = 0; index < inputs.size(); ++index)
        graph.addSemanticNode({0, tree.root(), "source" + std::to_string(index), {}, {inputs[index]}});
    std::vector<OperationId> operations;
    const std::array<std::array<std::size_t, 2>, 3> selections{{{0, 2}, {1, 2}, {0, 1}}};
    for (std::size_t index = 0; index < selections.size(); ++index) {
        const auto operation = graph.createTemporaryOperation(OperationKind::kXor);
        graph.addOperand(operation, inputs[selections[index][0]]);
        graph.addOperand(operation, inputs[selections[index][1]]);
        const auto result = graph.createTemporaryValue(1, false);
        graph.addResult(operation, result);
        graph.addSemanticNode({0, tree.root(), "target" + std::to_string(index), {operation}, {result}});
        operations.push_back(operation);
    }
    SemanticExchangeOptions options;
    options.directory = output;
    SemanticNodeExchange exchange(graph, options);
    exchange.begin("rewire", "defer-indexes-with-multiple-incoming-edges");
    graph.replaceOperand(operations[1], 0, inputs[0]);
    exchange.commitFinal();
    // Resuming must rebuild sorted incoming buckets from the unordered cache.
    exchange.begin("rewire", "rebuild-indexes-and-change-two-targets");
    graph.replaceOperand(operations[0], 0, inputs[1]);
    graph.replaceOperand(operations[1], 1, inputs[0]);
    exchange.commit();
    exchange.finish("after-rewire");
    const auto actual = semanticConnections(graph);
    require(exchange.finished() && actual.complete && actual.connections.size() == 5,
            "resumed multi-target exchange did not deduplicate the final native dependencies");
    writeSemanticSnapshot(graph, output / "actual", "", "after-rewire");
    const auto definitions = [](const std::filesystem::path& path) {
        std::ifstream input(path);
        require(input.good(), "missing rebuilt-bucket connection inventory");
        std::map<std::string, std::string> rows;
        std::string line;
        while (std::getline(input, line)) {
            if (line.starts_with('#') || line.starts_with("connection_id\t")) continue;
            const auto separator = line.find('\t');
            require(separator != std::string::npos, "malformed rebuilt-bucket connection row");
            require(rows.emplace(line.substr(separator + 1), line.substr(0, separator)).second,
                    "rebuilt-bucket inventory contains a duplicate native connection");
        }
        return rows;
    };
    const auto before = definitions(output / "before.connections.tsv");
    const auto after = definitions(output / "after.connections.tsv");
    const auto independent = definitions(output / "actual" / "connections.tsv");
    require(before.size() == 6 && after.size() == independent.size(),
            "rebuilt-bucket trace changed the static connection inventory size");
    std::size_t retained = 0;
    for (const auto& [definition, id] : after) {
        require(independent.contains(definition), "resumed exchange differs from the independent native snapshot");
        if (const auto found = before.find(definition); found != before.end()) {
            require(found->second == id, "rebuilding incoming buckets renumbered a retained connection");
            ++retained;
        }
    }
    require(retained == 3, "rebuilt-bucket fixture lost its unchanged native connections");
    valid(graph);
}

void testPublicExchangeTransactionLifecycle() {
    const auto output = std::filesystem::path(WOLVRIX_SEMANTIC_ARTIFACT_DIR) / "public-exchange-lifecycle";
    Design design;
    auto& graph = design.createGraph("ExchangeLifecycle");
    auto& tree = graph.getOrCreateSemanticTree("unit", "circuit", "ExchangeLifecycle");
    const std::array inputs{graph.createTemporaryValue(1, false), graph.createTemporaryValue(1, false)};
    const auto result = graph.createTemporaryValue(1, false);
    const auto consumer = graph.createTemporaryOperation(OperationKind::kNot);
    graph.addOperand(consumer, inputs[0]);
    graph.addResult(consumer, result);
    const std::array sources{
        graph.addSemanticNode({0, tree.root(), "first", {}, {inputs[0]}}),
        graph.addSemanticNode({0, tree.root(), "second", {}, {inputs[1]}})};
    const auto target = graph.addSemanticNode({0, tree.root(), "target", {consumer}, {result}});
    SemanticExchangeOptions options;
    options.directory = output;
    SemanticNodeExchange exchange(graph, options);
    // Every change retires the preceding event's connection. Continue across
    // journal growth and a deferred-index commit followed by another begin.
    for (unsigned step = 0; step < 12; ++step) {
        exchange.begin("rewire", "select-source-" + std::to_string(step));
        if (step == 0) graph.renameSemanticNode(sources[0], "renamed-first");
        graph.replaceOperand(consumer, 0, inputs[(step + 1) % 2]);
        if (step == 3) exchange.commitFinal();
        else exchange.commit();
    }
    exchange.begin("rewire", "empty-transaction");
    exchange.commit();
    exchange.begin("rewire", "aborted-transaction");
    graph.renameSemanticNode(target, "temporary-name");
    graph.replaceOperand(consumer, 0, inputs[1]);
    graph.replaceOperand(consumer, 0, inputs[0]);
    graph.renameSemanticNode(target, "target");
    exchange.abort();
    exchange.begin("rewire", "final-selection");
    graph.replaceOperand(consumer, 0, inputs[1]);
    exchange.commitFinal();
    exchange.finish("after-rewire");
    require(exchange.finished(), "native exchange lifecycle did not finish");
    const auto actual = semanticConnections(graph);
    require(actual.complete && actual.connections.size() == 1 &&
            actual.connections.front().source == sources[1] && actual.connections.front().target == target &&
            tree.name(target) == "target" && tree.name(sources[0]) == "renamed-first",
            "transaction lifecycle changed the final native graph");
    std::ifstream evolution(output / "evolution.tsv");
    const std::string events((std::istreambuf_iterator<char>(evolution)), std::istreambuf_iterator<char>());
    require(events.find("\"eventCount\":13") != std::string::npos &&
            events.find("\"replayComplete\":true") != std::string::npos &&
            events.find("empty-transaction") == std::string::npos &&
            events.find("aborted-transaction") == std::string::npos &&
            events.find("temporary-name") == std::string::npos,
            "native lifecycle trace omitted committed changes or published aborted/empty changes");
    std::ifstream connections(output / "after.connections.tsv");
    const std::string inventory((std::istreambuf_iterator<char>(connections)), std::istreambuf_iterator<char>());
    require(inventory.find("\t" + std::to_string(sources[1]) + "\t" + std::to_string(target) +
                           "\tdependency\tresolved\t[]\t\\N\n") != std::string::npos,
            "native lifecycle snapshot lost the final connection");
    options.directory = output / "cached";
    options.validateAtFinish = false;
    SemanticNodeExchange cached(graph, options);
    cached.finish("after-rewire");
    std::ifstream cachedStream(options.directory / "after.connections.tsv");
    const std::string cachedInventory((std::istreambuf_iterator<char>(cachedStream)), std::istreambuf_iterator<char>());
    require(inventory.substr(inventory.find("#footer\t")) ==
                cachedInventory.substr(cachedInventory.find("#footer\t")),
            "cached resolved connection coverage differs from native verification");
    valid(graph);
}

void testPublicExchangeDeletedFallbackTarget() {
    const auto output = std::filesystem::path(WOLVRIX_SEMANTIC_ARTIFACT_DIR) / "public-exchange-deleted-fallback";
    Design design;
    auto& graph = design.createGraph("DeletedFallback");
    auto& tree = graph.getOrCreateSemanticTree("unit", "circuit", "DeletedFallback");
    const auto input = graph.createTemporaryValue(1, false);
    graph.bindInputPort("input", input);
    const auto result = graph.createTemporaryValue(1, false);
    const auto operation = graph.createTemporaryOperation(OperationKind::kNot);
    graph.addOperand(operation, input);
    graph.addResult(operation, result);
    const auto target = graph.addSemanticNode({0, tree.root(), "deleted-target", {operation}, {result}});
    const auto before = semanticConnections(graph);
    require(tree.size() == 1 && before.connections.size() == 1 &&
            !before.connections.front().resolved() && before.connections.front().target == target &&
            before.connections.front().reason == "missing-native-input-boundary",
            "deleted-fallback fixture lacks an unowned input reader");
    SemanticExchangeOptions options;
    options.directory = output;
    SemanticNodeExchange exchange(graph, options);
    exchange.begin("delete", "retire-only-fallback-target");
    graph.eraseSemanticNode(target);
    require(graph.eraseOp(operation) && graph.eraseValue(result),
            "failed to retire the fallback reader's physical cone");
    exchange.commitFinal();
    require(tree.size() == 0 && graph.valueUsers(input).empty(),
            "final deletion did not leave an empty target inventory");

    // begin() must retire the deleted reader even though no live target remains
    // to scan. Adding an owner to its old input must not touch that dead Node.
    exchange.begin("replace", "name-formerly-unowned-input");
    const auto source = graph.addSemanticNode({0, tree.root(), "source", {}, {input}});
    exchange.commit();
    exchange.begin("replace", "aborted-empty-transaction");
    exchange.abort();
    exchange.finish("after-replacement");
    const auto actual = semanticConnections(graph);
    require(exchange.finished() && tree.nodeIds() == std::vector<SemanticId>{source} &&
            graph.semanticNodeAnchors(source) == std::vector<ValueId>{input} &&
            actual.complete && actual.connections.empty(),
            "deleted fallback reader leaked into the next transaction's graph");
    writeSemanticSnapshot(graph, output / "actual", "", "after-replacement");
    const auto inventoryBody = [](const std::filesystem::path& path) {
        std::ifstream input(path);
        require(input.good(), "missing deleted-fallback inventory");
        const std::string text((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
        const auto firstLine = text.find('\n');
        require(firstLine != std::string::npos, "deleted-fallback inventory lacks metadata");
        return text.substr(firstLine + 1);
    };
    require(inventoryBody(output / "after.nodes.tsv") == inventoryBody(output / "actual" / "nodes.tsv") &&
            inventoryBody(output / "after.connections.tsv") == inventoryBody(output / "actual" / "connections.tsv"),
            "resumed exchange inventories differ from an independent native snapshot");
    valid(graph);
    require(graph.validateUseLists().empty(), "fallback target retirement corrupted physical use lists");
}

void testPublicBoundaryAmbiguity() {
    Design design;
    auto& graph = design.createGraph("Ambiguous");
    auto& tree = graph.getOrCreateSemanticTree("unit", "circuit", "Ambiguous");
    const auto shared = graph.createTemporaryValue(1, false);
    const auto result = graph.createTemporaryValue(1, false);
    const auto op = graph.createTemporaryOperation(OperationKind::kNot);
    graph.addOperand(op, shared); graph.addResult(op, result);
    const auto first = graph.addSemanticNode({0, tree.root(), "a", {}, {shared}});
    const auto second = graph.addSemanticNode({0, tree.root(), "b", {}, {shared}});
    const auto sink = graph.addSemanticNode({0, tree.root(), "out", {op}, {result}});
    auto snapshot = semanticConnections(graph, {&sink, 1});
    require(!snapshot.complete && snapshot.connections.size() == 1 && !snapshot.connections.front().resolved() &&
            snapshot.connections.front().candidates == std::vector<SemanticId>{first, second},
            "shared anchor fabricated a resolved source");
    graph.addSemanticBoundaryUse({first, sink, shared, op, 0, "data"});
    snapshot = semanticConnections(graph, {&sink, 1});
    require(snapshot.complete && snapshot.connections.size() == 1 && snapshot.connections.front().source == first,
            "exact native use evidence did not disambiguate shared anchor");
}

void testPublicSelfBoundary() {
    Design design;
    auto& graph = design.createGraph("SelfBoundary");
    auto& tree = graph.getOrCreateSemanticTree("unit", "circuit", "SelfBoundary");
    const auto input = graph.createTemporaryValue(8, false);
    const auto value = graph.createTemporaryValue(8, false);
    const auto producer = graph.createTemporaryOperation(OperationKind::kAssign);
    graph.addOperand(producer, input); graph.addResult(producer, value);
    const auto writer = graph.createTemporaryOperation(OperationKind::kRegisterWritePort);
    graph.addOperand(writer, value);
    const auto source = graph.addSemanticNode({0, tree.root(), "input", {}, {input}});
    const auto target = graph.addSemanticNode({0, tree.root(), "state$NEXT", {producer, writer}, {value}});
    graph.addSemanticBoundaryUse({source, target, input, producer, 0, "data"});
    auto snapshot = semanticConnections(graph, {&target, 1});
    require(snapshot.complete && snapshot.connections.size() == 1 &&
            snapshot.connections.front().source == source && snapshot.connections.front().target == target,
            "writer consuming its own implementation anchor fabricated a self dependency");
    // A true source-language self reference has exact native use evidence.
    graph.addSemanticBoundaryUse({target, target, value, writer, 0, "data"});
    snapshot = semanticConnections(graph, {&target, 1});
    require(snapshot.complete && snapshot.connections.size() == 2 &&
            std::any_of(snapshot.connections.begin(), snapshot.connections.end(), [&](const auto& edge) {
                return edge.source == target && edge.target == target && edge.kind == "dependency";
            }), "native self-reference evidence was discarded with inferred own membership");
}

void testPublicNestedReadBoundary() {
    Design design;
    auto& graph = design.createGraph("NestedRead");
    auto& tree = graph.getOrCreateSemanticTree("unit", "circuit", "NestedRead");
    const auto state = graph.createTemporaryValue(8, false);
    const auto index = graph.createTemporaryValue(1, false);
    const auto input = graph.createTemporaryValue(8, false);
    const auto selected = graph.createTemporaryValue(8, false);
    const auto result = graph.createTemporaryValue(8, false);
    const auto read = graph.createTemporaryOperation(OperationKind::kRegisterReadArrayPort);
    graph.addOperand(read, index); graph.addResult(read, selected);
    const auto combine = graph.createTemporaryOperation(OperationKind::kXor);
    graph.addOperand(combine, selected); graph.addOperand(combine, input); graph.addResult(combine, result);
    const auto current = graph.addSemanticNode({0, tree.root(), "state", {}, {state}});
    const auto indexNode = graph.addSemanticNode({0, tree.root(), "index", {}, {index}});
    const auto source = graph.addSemanticNode({0, tree.root(), "input", {}, {input}});
    const auto target = graph.addSemanticNode({0, tree.root(), "out", {read, combine}, {result}});
    graph.addSemanticBoundaryUse({current, target, selected, read, std::numeric_limits<uint32_t>::max(), "data"});
    graph.addSemanticBoundaryUse({source, target, input, combine, 1, "data"});
    const auto snapshot = semanticConnections(graph, {&target, 1});
    require(snapshot.complete && snapshot.connections.size() == 3 &&
            std::any_of(snapshot.connections.begin(), snapshot.connections.end(), [&](const auto& edge) {
                return edge.source == current && edge.target == target;
            }), "nested state-read result lost its native producer boundary");
    require(std::any_of(snapshot.connections.begin(), snapshot.connections.end(), [&](const auto& edge) {
                return edge.source == indexNode;
            }), "nested state-read lost its actual index dependency");
    // An exact consumer use takes priority over producer-level provenance.
    graph.addSemanticBoundaryUse({source, target, selected, combine, 0, "data"});
    const auto exact = semanticConnections(graph, {&target, 1});
    require(exact.complete && exact.connections.size() == 1 && exact.connections.front().source == source,
            "producer-read provenance overrode the exact native consumer reference");
}

void testPublicExternalBoundary() {
    Design design;
    auto& graph = design.createGraph("External");
    auto& tree = graph.getOrCreateSemanticTree("unit", "circuit", "External");
    const auto firstInput = graph.createTemporaryValue(1, false);
    const auto secondInput = graph.createTemporaryValue(1, false);
    graph.bindInputPort("a", firstInput);
    graph.bindInputPort("b", secondInput);
    graph.addSemanticNode({0, tree.root(), "a", {}, {firstInput}});
    graph.addSemanticNode({0, tree.root(), "b", {}, {secondInput}});
    const auto firstOutput = graph.createTemporaryValue(1, false);
    const auto secondOutput = graph.createTemporaryValue(1, false);
    const auto external = graph.createTemporaryOperation(OperationKind::kBlackbox);
    graph.addOperand(external, firstInput); graph.addOperand(external, secondInput);
    graph.addResult(external, firstOutput); graph.addResult(external, secondOutput);
    graph.addSemanticNode({0, tree.root(), "x", {external}, {firstOutput}});
    graph.addSemanticNode({0, tree.root(), "y", {external}, {secondOutput}});
    const auto snapshot = semanticConnections(graph);
    require(!snapshot.complete && snapshot.connections.size() == 2 &&
            !snapshot.kindComplete.at("external_binding"), "unresolved external boundary was declared complete");
    for (const auto& connection : snapshot.connections)
        require(!connection.resolved() && connection.kind == "external_binding" && connection.candidates.empty(),
                "external inputs were connected to every result without native port evidence");

    auto& missing = design.createGraph("MissingInput");
    auto& missingTree = missing.getOrCreateSemanticTree("unit", "circuit", "MissingInput");
    const auto unowned = missing.createTemporaryValue(1, false);
    const auto result = missing.createTemporaryValue(1, false);
    missing.bindInputPort("input", unowned);
    const auto op = missing.createTemporaryOperation(OperationKind::kNot);
    missing.addOperand(op, unowned); missing.addResult(op, result);
    missing.addSemanticNode({0, missingTree.root(), "out", {op}, {result}});
    const auto incomplete = semanticConnections(missing);
    require(!incomplete.complete && incomplete.connections.size() == 1 &&
            !incomplete.connections.front().resolved() &&
            incomplete.connections.front().reason == "missing-native-input-boundary",
            "unowned native input reference silently disappeared");
}

void testNativeBoundaryLifecycle() {
    Design design;
    auto& graph = design.createGraph("Boundary");
    auto& tree = graph.getOrCreateSemanticTree("unit", "circuit", "Boundary");
    const auto source = tree.addNode(tree.root(), "source");
    const auto target = tree.addNode(tree.root(), "target");
    const auto hole = graph.createTemporaryValue(8, false);
    const auto input = graph.createTemporaryValue(8, false);
    const auto extra = graph.createTemporaryValue(8, false);
    const auto output = graph.createTemporaryValue(8, false);
    const auto op = graph.createTemporaryOperation(OperationKind::kNot);
    graph.addOperand(op, input); graph.addResult(op, output);
    graph.setValueSemanticIds(input, {&source, 1});
    attach(graph, op, output, target);
    graph.addSemanticBoundaryUse({source, target, input, op, 0, "data"});
    graph.addSemanticBoundaryUse({source, target, input, op, 0, "data"});
    require(graph.semanticBoundaryUsesForNode(target).size() == 1, "native references were duplicated");
    auto& clone = design.cloneGraph("Boundary", "BoundaryClone");
    valid(clone);
    const auto cloned = clone.semanticBoundaryUsesForNode(target).front();
    require(cloned.value.graph == clone.id() && cloned.user.graph == clone.id(),
            "clone retained foreign native reference IDs");
    graph.insertOperand(op, 0, extra);
    require(graph.semanticBoundaryUsesForNode(target).front().operandIndex == 1,
            "operand insertion left native reference index stale");
    require(graph.semanticBoundaryUsesForValue(input).size() == 1,
            "native value index lost its pre-replacement boundary");
    graph.replaceOperand(op, 1, extra);
    require(graph.semanticBoundaryUsesForNode(target).front().value == extra,
            "operand replacement left native reference value stale");
    require(graph.semanticBoundaryUsesForValue(input).empty(),
            "operand replacement retained the boundary under its old value");
    const auto redirected = graph.semanticBoundaryUsesForValue(extra);
    require(redirected.size() == 1 && redirected.front().user == op && redirected.front().operandIndex == 1,
            "operand replacement did not move the boundary into the new value index");
    const auto selected = graph.createTemporaryValue(8, false);
    const auto relocated = graph.createTemporaryValue(8, false);
    graph.addSemanticBoundaryUse({source, target, selected, op,
                                  std::numeric_limits<uint32_t>::max(), "data"});
    graph.remapSemanticBindingValues({&selected, 1}, {&relocated, 1});
    require(graph.semanticBoundaryUsesForValue(selected).empty(),
            "value relocation retained the boundary under its source value");
    const auto relocatedUses = graph.semanticBoundaryUsesForValue(relocated);
    require(relocatedUses.size() == 1 && !relocatedUses.front().user &&
            relocatedUses.front().operandIndex == std::numeric_limits<uint32_t>::max(),
            "value relocation did not update the boundary indexes and selected-read user");
    graph.eraseOperand(op, 0);
    valid(graph);
    graph.eraseValue(hole);
    graph.compact();
    valid(graph);
    const auto compacted = graph.semanticBoundaryUsesForNode(target).front();
    require(graph.opOperands(compacted.user)[0] == compacted.value,
            "compaction did not relocate native reference evidence");
    graph.eraseSemanticNode(source);
    require(graph.semanticBoundaryUsesForNode(target).empty(), "erased source retained a live reference");
    valid(graph);
    require(clone.semanticBoundaryUsesForNode(target).size() == 1, "source deletion mutated cloned references");
}

void testNativeBoundaryIndexHighFanoutRemoval() {
    Design design;
    auto& graph = design.createGraph("BoundaryFanout");
    auto& tree = graph.getOrCreateSemanticTree("unit", "circuit", "BoundaryFanout");
    const auto source = tree.addNode(tree.root(), "source");
    constexpr std::size_t fanout = 4096;
    std::vector<SemanticId> targets;
    std::vector<ValueId> values;
    std::vector<OperationId> operations;
    targets.reserve(fanout);
    values.reserve(fanout);
    operations.reserve(fanout);
    for (std::size_t i = 0; i < fanout; ++i) {
        const auto suffix = std::to_string(i);
        const auto target = tree.addNode(tree.root(), "target" + suffix);
        const auto value = graph.createTemporaryValue(1, false);
        const auto operation = graph.createTemporaryOperation(OperationKind::kNot);
        graph.addSemanticBoundaryUse({source, target, value, operation, 0, "data"});
        targets.push_back(target);
        values.push_back(value);
        operations.push_back(operation);
    }
    for (std::size_t i = 0; i < fanout; i += 127) {
        require(graph.semanticBoundaryUsesForValue(values[i]).size() == 1,
                "high-fanout value index lost a boundary");
        require(graph.semanticBoundaryUsesForOperation(operations[i]).size() == 1,
                "high-fanout operation index lost a boundary");
    }
    graph.eraseSemanticNode(source);
    for (std::size_t i = 0; i < fanout; i += 127) {
        require(graph.semanticBoundaryUsesForNode(targets[i]).empty(),
                "high-fanout removal left a target index row");
        require(graph.semanticBoundaryUsesForValue(values[i]).empty(),
                "high-fanout removal left a value index row");
        require(graph.semanticBoundaryUsesForOperation(operations[i]).empty(),
                "high-fanout removal left an operation index row");
    }
    valid(graph);
}
} // namespace

int main() {
    try {
        static_assert(std::is_trivially_copyable_v<SemanticNode>);
        static_assert(sizeof(SemanticEntityRef) == 8);
        testPathsAndFlatten();
        testSparseImportAndAppend();
        testMembershipAndLifecycle();
        testRemapAndLargeSharedSet();
        testValidationAndView();
        testNodeEdits();
        testNativeNodeTrace();
        testNativeErasePreflight();
        testPublicSemanticExchange();
        testPublicExchangeOwnerMutationRecomputesConsumers();
        testPublicConnectionTargetSelection();
        testPublicExchangeRebuiltIncomingBuckets();
        testPublicExchangeTransactionLifecycle();
        testPublicExchangeDeletedFallbackTarget();
        testPublicBoundaryAmbiguity();
        testPublicSelfBoundary();
        testPublicNestedReadBoundary();
        testPublicExternalBoundary();
        testNativeBoundaryLifecycle();
        testNativeBoundaryIndexHighFanoutRemoval();
        std::cout << "semantic tree tests passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
