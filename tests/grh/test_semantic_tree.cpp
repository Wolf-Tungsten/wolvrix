#include "core/wolvrix.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "transform/semantic_exchange.hpp"
#include "transform/node_evolution.hpp"

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <map>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

using namespace wolvrix::lib::core;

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
    const auto deadOp = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::bitNot);
    const auto value = graph.createTemporaryValue(8, false);
    const auto op = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::bitNot);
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
    const auto op = source.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::bitNot);
    source.addResult(op, value);
    source.setOpSemanticIds(op, nodes);
    source.setValueSemanticIds(value, nodes);
    valid(source);
    auto& target = design.createGraph("Target");
    auto& targetTree = target.getOrCreateSemanticTree("unit", "circuit", "Target");
    const auto map = target.appendSemanticTree(source, targetTree.root(), "u");
    const auto targetValue = target.createTemporaryValue(1, false);
    const auto targetOp = target.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::bitNot);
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
    const auto view = ::wolvrix::lib::dialect::grh::replaceAllUsesWithView(graph, from, to);
    require(view != to && tree.operations(node).size() == 1, "new shape view has no Node operation membership");
    valid(graph);
    tree.addNode(tree.root(), "wire");
    require(!graph.validateSemanticTree().empty(), "duplicate named leaves passed validation");
}

void testForwardMembershipDiagnostics() {
    for (const auto ownerCount : {0, 63, 64}) {
        Design design;
        auto& graph = design.createGraph("Top");
        auto& tree = graph.getOrCreateSemanticTree("unit", "circuit", "Top");
        std::vector<SemanticId> owners;
        for (int index = 0; index < ownerCount; ++index)
            owners.push_back(tree.addNode(tree.root(), "owner" + std::to_string(index)));
        const auto missing = tree.addNode(tree.root(), "missing");
        const auto operation = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::bitNot);
        const auto value = graph.createTemporaryValue(1, false);
        graph.setOpSemanticIds(operation, owners);
        graph.setValueSemanticIds(value, owners);
        valid(graph);

        tree.addOperation(missing, {operation.index, operation.generation});
        tree.addAnchor(missing, {value.index, value.generation});
        const std::vector<std::string> mismatched{
            "Node operation reverse membership differs",
            "Node anchor reverse membership differs",
            "Node operation membership counts differ",
            "Node anchor membership counts differ"};
        require(graph.validateSemanticTree() == mismatched,
                "forward membership mismatch diagnostics differ at the owner threshold");

        tree.removeOperation(missing, {operation.index, operation.generation});
        tree.removeAnchor(missing, {value.index, value.generation});
        valid(graph);
        if (owners.empty()) continue;
        tree.addOperation(owners.front(), {operation.index, operation.generation});
        tree.addAnchor(owners.front(), {value.index, value.generation});
        const std::vector<std::string> duplicate{
            "duplicate Node operation",
            "duplicate Node anchor",
            "Node operation membership counts differ",
            "Node anchor membership counts differ"};
        require(graph.validateSemanticTree() == duplicate,
                "forward duplicate diagnostics differ at the owner threshold");
    }
}

void testInvalidForwardMemberDiagnostics() {
    for (const auto invalidKind : {0, 1, 2}) {
        Design design;
        auto& graph = design.createGraph("Top");
        auto& tree = graph.getOrCreateSemanticTree("unit", "circuit", "Top");
        const auto node = tree.addNode(tree.root(), "wire");
        const auto operation = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::bitNot);
        const auto value = graph.createTemporaryValue(1, false);
        const auto erasedOperation = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::bitNot);
        const auto erasedValue = graph.createTemporaryValue(1, false);
        require(graph.eraseOp(erasedOperation) && graph.eraseValue(erasedValue),
                "failed to create erased forward-member targets");
        SemanticEntityRef operationRef{operation.index, 1}, valueRef{value.index, 1};
        if (invalidKind == 1) {
            operationRef = {erasedOperation.index + 1, 0};
            valueRef = {erasedValue.index + 1, 0};
        } else if (invalidKind == 2) {
            operationRef = {erasedOperation.index, erasedOperation.generation};
            valueRef = {erasedValue.index, erasedValue.generation};
        }
        tree.addOperation(node, operationRef);
        tree.addAnchor(node, valueRef);
        const std::vector<std::string> expected{
            "Node operation is not live",
            "Node anchor is not live",
            "Node operation membership counts differ",
            "Node anchor membership counts differ"};
        require(graph.validateSemanticTree() == expected,
                "invalid forward member did not retain liveness diagnostic order");
    }
}

void testNodeEdits() {
    Design design;
    auto& graph = design.createGraph("Top");
    auto& tree = graph.getOrCreateSemanticTree("unit", "circuit", "Top");
    const auto input = graph.createTemporaryValue(8, false);
    const auto result = graph.createTemporaryValue(8, false);
    const auto op = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::bitNot);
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
    const auto foreignOp = foreign.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::bitNot);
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

    graph.setOpSemanticIds(op, std::array{shared, next});
    graph.setValueSemanticIds(input, std::array{shared, next});
    graph.addSemanticBoundaryUse({shared, next, input, op, 0, "data"});
    // Exercise the larger target row before any source-index query.
    for (unsigned i = 0; i < 300; ++i) {
        auto src = graph.addSemanticNode({0, tree.root(), "source_" + std::to_string(i), {}, {}});
        graph.addSemanticBoundaryUse({src, next, {}, {}, 0, "data"});
        graph.addSemanticBoundaryUse({src, next, {}, {}, 0, "data"});
    }
    graph.addSemanticBoundaryUse({shared, next, input, op, 0, "data"});
    graph.addSemanticBoundaryUse({shared, next, result, {}, 0, "data"});
    graph.addSemanticBoundaryUse({shared, next, result, {}, 0, "data"});
    require(graph.semanticBoundaryUsesForNode(next).size() == 302 &&
            graph.semanticBoundaryUsesForValue(result).size() == 1,
            "large boundary target lost a source or accepted a duplicate");
    SemanticBinding binding;
    binding.semantic = shared;
    binding.value = input;
    binding.sourceWidth = 8;
    graph.addSemanticBinding(binding);
    require(graph.semanticBoundaryUsesForOperation(op).size() == 1 &&
            graph.semanticBoundaryUsesForValue(input).size() == 1 &&
            graph.semanticBoundaryUseIndicesForSource(shared).size() == 2, "missing boundary indexes");
    const auto all = tree.nodeIds();
    const auto rows = graph.semanticBoundaryUses().size();
    require(tree.findNode(tree.root(), "next") == next, "missing indexed name before bulk removal");
    require(graph.replaceSemanticNodes(all, {}).empty() && !tree.size(), "bulk deletion retained Nodes");
    require(graph.semanticBoundaryUses().size() == rows && !tree.findNode(tree.root(), "next"),
            "bulk deletion lost row identities or retained a name");
    for (const auto& use : graph.semanticBoundaryUses())
        require(!use.source && !use.target, "bulk deletion left a live boundary");
    require(graph.opSemanticIds(op).empty() && graph.valueSemanticIds(input).empty() &&
            graph.semanticBindings().empty() && graph.semanticBoundaryUsesForOperation(op).empty() &&
            graph.semanticBoundaryUsesForValue(input).empty() && graph.semanticBoundaryUsesForNode(next).empty() &&
            graph.semanticBoundaryUseIndicesForSource(shared).empty(), "bulk deletion retained semantic references");
    const auto fresh = graph.addSemanticNode({0, tree.root(), "next", {op}, {result}});
    require(fresh > next && tree.operations(fresh).size() == 1 && tree.anchors(fresh).size() == 1,
            "bulk deletion reused a retired identity or lost new memberships");
    const auto sink = graph.addSemanticNode({0, tree.root(), "new_sink", {}, {}});
    graph.addSemanticBoundaryUse({fresh, sink, input, op, 0, "data"});
    require(graph.semanticBoundaryUsesForOperation(op).size() == 1 &&
            graph.semanticBoundaryUsesForValue(input).size() == 1 &&
            graph.semanticBoundaryUsesForNode(sink).size() == 1 &&
            graph.semanticBoundaryUseIndicesForSource(fresh).size() == 1 &&
            graph.semanticBoundaryUseIndicesForSource(fresh).front() == rows &&
            tree.findNode(tree.root(), "next") == fresh, "stale indexes after rebuilding semantic boundaries");
    rejected = false;
    try { tree.importNode(next, tree.root(), "old_id"); }
    catch (const std::invalid_argument&) { rejected = true; }
    require(rejected, "bulk deletion allowed reuse of an old identity");
    valid(graph);
}

void testNativeNodeTrace() {
    using wolvrix::lib::transform::SemanticNodeEvolution;
    Design design;
    auto& graph = design.createGraph("Trace");
    auto& tree = graph.getOrCreateSemanticTree("unit", "circuit", "Trace");
    const auto value = graph.createTemporaryValue(1, false);
    const auto op = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::constant);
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
        const auto operation = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::constant);
        const bool eraseValue = mode == 3 || mode == 4;
        if (!eraseValue) graph.addResult(operation, value);
        const auto consumer = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::bitNot);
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
    const auto producer = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::bitNot);
    graph.addOperand(producer, input); graph.addResult(producer, array);
    const auto consumer = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::assign);
    graph.addOperand(consumer, array); graph.addResult(consumer, out);
    const auto source = graph.addSemanticNode({0, tree.root(), "input", {}, {input}});
    const auto parent = graph.addSemanticNode({0, tree.root(), "a", {producer}, {array}});
    const auto sink = graph.addSemanticNode({0, tree.root(), "out", {consumer}, {out}});
    graph.addSemanticBoundaryUse({source, parent, input, producer, 0, "data"});
    graph.addSemanticBoundaryUse({parent, sink, array, consumer, 0, "data"});
    auto initial = ::wolvrix::lib::transform::semanticConnections(graph);
    require(initial.complete && initial.connections.size() == 2, "native boundary snapshot lost an actual connection");
    ::wolvrix::lib::transform::writeSemanticSnapshot(graph, output / "static");
    require(!std::filesystem::exists(output / "static" / "evolution.tsv"), "static export unexpectedly requires trace");
    {
        ::wolvrix::lib::transform::SemanticExchangeOptions options;
        options.directory = output / "trace";
        ::wolvrix::lib::transform::SemanticNodeExchange exchange(graph, options);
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
    const auto consumer = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::bitNot);
    graph.addOperand(consumer, input);
    graph.addResult(consumer, result);
    const auto source = graph.addSemanticNode({0, tree.root(), "source", {}, {input}});
    const auto competingOwner = graph.addSemanticNode({0, tree.root(), "other", {}, {unused}});
    const auto target = graph.addSemanticNode({0, tree.root(), "target", {consumer}, {result}});

    const auto before = ::wolvrix::lib::transform::semanticConnections(graph, {&target, 1});
    require(before.complete && before.connections.size() == 1 &&
            before.connections.front().source == source,
            "single value owner did not produce one resolved consumer edge");
    ::wolvrix::lib::transform::SemanticExchangeOptions options;
    options.directory = output;
    options.pass = "owner-mutation-test";
    ::wolvrix::lib::transform::SemanticNodeExchange exchange(graph, options);
    exchange.begin("owner-mutation-test", "owner-added-to-consumed-value");
    const std::array owners{source, competingOwner};
    graph.setValueSemanticIds(input, owners);
    exchange.commit();
    exchange.finish("after-owner-mutation");

    const auto after = ::wolvrix::lib::transform::semanticConnections(graph, {&target, 1});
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
    ::wolvrix::lib::transform::SemanticNodeExchange cached(graph, options);
    cached.finish("after-owner-mutation");
    std::ifstream cachedStream(options.directory / "after.connections.tsv");
    const std::string cachedInventory((std::istreambuf_iterator<char>(cachedStream)), std::istreambuf_iterator<char>());
    require(inventory.substr(inventory.find("#footer\t")) ==
                cachedInventory.substr(cachedInventory.find("#footer\t")),
            "cached ambiguous connection coverage differs from native verification");
}

void testPublicExchangeCandidatePrunedByNodeDeletion(bool resolve = false) {
    const auto output = std::filesystem::path(WOLVRIX_SEMANTIC_ARTIFACT_DIR) /
        (resolve ? "public-exchange-candidate-resolved" : "public-exchange-candidate-pruned");
    Design design;
    auto& graph = design.createGraph("CandidatePrune");
    auto& tree = graph.getOrCreateSemanticTree("unit", "circuit", "CandidatePrune");
    const auto input = graph.createTemporaryValue(1, false);
    const auto result = graph.createTemporaryValue(1, false);
    const auto consumer = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::bitNot);
    graph.addOperand(consumer, input);
    graph.addResult(consumer, result);
    const auto retired = graph.addSemanticNode({0, tree.root(), "retired", {}, {}});
    const auto survivorA = graph.addSemanticNode({0, tree.root(), "survivor_a", {}, {}});
    const auto survivorB = graph.addSemanticNode({0, tree.root(), "survivor_b", {}, {}});
    const auto target = graph.addSemanticNode({0, tree.root(), "target", {consumer}, {result}});
    const auto owners = resolve ? std::vector<SemanticId>{retired, survivorA} :
                                 std::vector<SemanticId>{retired, survivorA, survivorB};
    graph.setValueSemanticIds(input, owners);
    const auto before = ::wolvrix::lib::transform::semanticConnections(graph, {&target, 1});
    require(!before.complete && before.connections.size() == 1 &&
            before.connections.front().target == target &&
            before.connections.front().candidates == owners,
            "candidate-prune fixture did not begin with three ambiguous sources");

    ::wolvrix::lib::transform::SemanticExchangeOptions options;
    options.directory = output;
    options.pass = "dead-code-elim";
    options.passInstance = "dead-code-elim#0";
    ::wolvrix::lib::transform::SemanticNodeExchange exchange(graph, options);
    exchange.begin("dead-code-elim", "retire-one-ambiguous-source");
    graph.eraseSemanticNode(retired);
    exchange.commitFinal();
    exchange.finish("after-dead-code-elim");

    const auto after = ::wolvrix::lib::transform::semanticConnections(graph, {&target, 1});
    require(after.connections.size() == 1 && after.connections.front().target == target &&
            (resolve ? after.complete && after.connections.front().source == survivorA :
             !after.complete && after.connections.front().candidates == std::vector<SemanticId>{survivorA, survivorB}),
            "candidate-prune fixture did not retain the two live sources");

    std::ifstream stream(output / "evolution.tsv");
    std::string line;
    uint64_t sourceConnection = 0, createdConnection = 0;
    std::string transition;
    bool headerHasTrace = false, footerHasOneTransition = false;
    while (std::getline(stream, line)) {
        std::vector<std::string> cells;
        std::size_t begin = 0;
        while (true) {
            const auto end = line.find('\t', begin);
            cells.push_back(line.substr(begin, end == std::string::npos ? end : end - begin));
            if (end == std::string::npos) break;
            begin = end + 1;
        }
        if (cells.size() != 9) continue;
        if (cells[0] == "header")
            headerHasTrace = cells[8].find("\"connection_transition_trace\":\"candidate-prune.v1\"") !=
                std::string::npos;
        else if (cells[0] == "edit" && cells[1] == "1" && cells[5] == "connection") {
            if (cells[6] == "before") sourceConnection = std::stoull(cells[7]);
            else if (cells[6] == "after") createdConnection = std::stoull(cells[7]);
        } else if (cells[0] == "evidence" && cells[1] == "1" &&
                   cells[4] == "candidate_pruned_by_node_deletion") {
            transition = cells[8];
        } else if (cells[0] == "footer")
            footerHasOneTransition = cells[8].find("\"connectionTransitionEvidenceCount\":1") !=
                std::string::npos;
    }
    require(headerHasTrace && footerHasOneTransition && sourceConnection && createdConnection &&
            transition.find("\"phase\":\"pass-transition\"") != std::string::npos &&
            transition.find("\"cause\":\"candidate_pruned_by_node_deletion\"") != std::string::npos &&
            transition.find("\"event_sequence\":1") != std::string::npos &&
            transition.find("\"source_connection_id\":" + std::to_string(sourceConnection)) != std::string::npos &&
            transition.find("\"deleted_node_ids\":[" + std::to_string(retired) + "]") != std::string::npos &&
            std::filesystem::exists(output / "after.connections.tsv"),
            "native candidate-prune evidence did not link the exact deleted candidate and connection transition");
    valid(graph);
}

void testPublicExchangeDecisionCapture() {
    const auto output = std::filesystem::path(WOLVRIX_SEMANTIC_ARTIFACT_DIR) / "public-exchange-decisions";
    Design design;
    auto& graph = design.createGraph("DecisionCapture");
    auto& tree = graph.getOrCreateSemanticTree("unit", "circuit", graph.symbol());
    const auto first = graph.addSemanticNode({0, tree.root(), "first", {}, {}});
    const auto second = graph.addSemanticNode({0, tree.root(), "second", {}, {}});
    const auto retired = graph.addSemanticNode({0, tree.root(), "retired", {}, {}});
    const std::array multiple{first, second, first};
    ::wolvrix::lib::transform::SemanticExchangeOptions options;
    options.directory = output;
    ::wolvrix::lib::transform::SemanticNodeExchange exchange(graph, options);
    exchange.begin("first-pass", "capture-native-decisions");
    exchange.decision(first, "retain", "demand:port", {&second, 1}, 0, 9, {11, 12, 13});
    std::string temporaryReason = "temporary-reason";
    exchange.decision(second, "replace", temporaryReason, {}, 7, 0);
    temporaryReason.assign("changed-after-capture");
    exchange.decision(retired, "delete", "native-deletion", multiple);
    graph.eraseSemanticNode(retired);
    exchange.commitFinal();
    exchange.begin("aborted-pass", "abort-native-decisions");
    exchange.decision(first, "retain", "aborted-reason", multiple, 2, 3, {21, 22, 23});
    exchange.abort();
    exchange.begin("second-pass", "capture-after-abort");
    exchange.decision(first, "retain", "demand:port");
    // Exceed the initial inventory and several subsequent capacity limits.
    // Reallocation must preserve records, inline blockers and arena offsets.
    for (uint64_t ordinal = 0; ordinal < 96; ++ordinal)
        exchange.decision(second, "replace", "growth-evidence", multiple, ordinal, 0, {31, 32, 33});
    exchange.commit();
    exchange.finish("after-decisions");
    std::ifstream stream(output / "evolution.tsv");
    const std::string events((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
    const auto decisionRow = [&](unsigned ordinal, std::string reason, SemanticId node, std::string detail) {
        return "decision\t0\t" + std::to_string(ordinal) + "\t\\N\t" + reason +
            "\tnode\tbefore\t" + std::to_string(node) + '\t' + detail + '\n';
    };
    require(events.find(decisionRow(1, "demand:port;anchor_value=11;operation=12;demanded_by_operation=13", first,
                "{\"pass\":\"first-pass\",\"outcome\":\"retain\",\"blocker_node_ids\":[" +
                std::to_string(second) + "],\"update_ordinal\":0,\"axis\":9}")) != std::string::npos &&
            events.find(decisionRow(2, "temporary-reason", second,
                "{\"pass\":\"first-pass\",\"outcome\":\"replace\",\"blocker_node_ids\":[],\"update_ordinal\":7,\"axis\":0}")) != std::string::npos &&
            events.find(decisionRow(3, "native-deletion", retired,
                "{\"pass\":\"first-pass\",\"outcome\":\"delete\",\"blocker_node_ids\":[" +
                std::to_string(first) + ',' + std::to_string(second) + ',' + std::to_string(first) + "]}")) != std::string::npos &&
            events.find(decisionRow(4, "demand:port", first,
                "{\"pass\":\"second-pass\",\"outcome\":\"retain\",\"blocker_node_ids\":[]}")) != std::string::npos &&
            events.find(decisionRow(100, "growth-evidence;anchor_value=31;operation=32;demanded_by_operation=33", second,
                "{\"pass\":\"second-pass\",\"outcome\":\"replace\",\"blocker_node_ids\":[" +
                std::to_string(first) + ',' + std::to_string(second) + ',' + std::to_string(first) +
                "],\"update_ordinal\":95,\"axis\":0}")) != std::string::npos &&
            events.find("\"decisionCount\":100") != std::string::npos &&
            events.find("aborted-") == std::string::npos && events.find("changed-after-capture") == std::string::npos,
            "compact decisions changed reason, blockers, ordinals, ownership or abort semantics");
    require(exchange.finished() && !tree.contains(retired), "decision trace did not validate the actual final graph");
    valid(graph);
}

void testPublicExchangeRetiredBoundaryExposesDependency() {
    for (const bool nativeReference : {false, true}) {
        const auto output = std::filesystem::path(WOLVRIX_SEMANTIC_ARTIFACT_DIR) /
            (nativeReference ? "public-exchange-boundary-retirement" : "public-exchange-owner-retirement");
        Design design;
        auto& graph = design.createGraph("BoundaryRetirement");
        auto& tree = graph.getOrCreateSemanticTree("unit", "circuit", graph.symbol());
        const auto input = graph.createTemporaryValue(1, false);
        const auto intermediate = graph.createTemporaryValue(1, false);
        const auto result = graph.createTemporaryValue(1, false);
        const auto producer = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::bitNot);
        graph.addOperand(producer, input);
        graph.addResult(producer, intermediate);
        const auto consumer = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::bitNot);
        graph.addOperand(consumer, intermediate);
        graph.addResult(consumer, result);
        const auto source = graph.addSemanticNode({0, tree.root(), "source", {}, {input}});
        const auto retired = graph.addSemanticNode({0, tree.root(), "retired", {}, {intermediate}});
        const auto target = graph.addSemanticNode({0, tree.root(), "target", {producer, consumer}, {result}});
        if (nativeReference)
            graph.addSemanticBoundaryUse({retired, target, intermediate, consumer, 0, "data"});
        const auto before = ::wolvrix::lib::transform::semanticConnections(graph, {&target, 1});
        require(before.complete && before.connections.size() == 1 && before.connections[0].source == retired,
                "boundary-retirement fixture did not stop at its original public source");
        ::wolvrix::lib::transform::SemanticExchangeOptions options;
        options.directory = output;
        options.pass = "dead-code-elim";
        options.passInstance = "dead-code-elim#0";
        options.connectionEvidenceAtFinish = true;
        ::wolvrix::lib::transform::SemanticNodeExchange exchange(graph, options);
        exchange.begin("dead-code-elim", "retire-public-source");
        graph.eraseSemanticNode(retired);
        exchange.commitFinal();
        exchange.finish("after-dead-code-elim");
        const auto after = ::wolvrix::lib::transform::semanticConnections(graph, {&target, 1});
        require(after.complete && after.connections.size() == 1 && after.connections[0].source == source,
                "retiring the public source did not expose the existing upstream dependency");
        std::ifstream stream(output / "evolution.tsv");
        const std::string events((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
        require(events.find("\"boundary_retirement_trace\":\"boundary-retirement.v1\"") != std::string::npos &&
                events.find("\tretired_node_boundary\tboundary\tbefore\t1\t") != std::string::npos &&
                events.find("\"boundary_kind\":\"" + std::string(nativeReference ? "data" : "value_owner") + "\"") != std::string::npos &&
                events.find("\tdependency_exposed_by_boundary_retirement\tconnection\tafter\t") != std::string::npos &&
                events.find("\"boundary_id\":1,\"supporting_node_id\":" + std::to_string(source)) != std::string::npos &&
                events.find("\"start_context\":{\"operation_id\":" + std::to_string(consumer.index)) != std::string::npos &&
                events.find("\"path\":[{\"value_id\":" + std::to_string(intermediate.index) +
                    ",\"value_generation\":0,\"definition_operation_id\":" + std::to_string(producer.index)) != std::string::npos &&
                events.find("\"connectionTransitionEvidenceCount\":1") != std::string::npos &&
                events.find("\"boundaryRetirementRecordCount\":1") != std::string::npos,
                "boundary-retirement proof lost its native mutation, operand path or exact consumer context");
        valid(graph);
    }
}

void testPublicExchangeRetiredBoundaryExposesSameUse() {
    for (const bool ambiguous : {false, true}) {
        for (unsigned contextKind = 0; contextKind != 3; ++contextKind) {
            const bool exact = contextKind == 0;
            const auto output = std::filesystem::path(WOLVRIX_SEMANTIC_ARTIFACT_DIR) /
                ("public-exchange-zero-step-" + std::string(ambiguous ? "candidates-" : "resolved-") +
                 (exact ? "exact" : contextKind == 1 ? "named" : "wildcard"));
            Design design;
            auto& graph = design.createGraph("SameUseBoundaryRetirement");
            auto& tree = graph.getOrCreateSemanticTree("unit", "circuit", graph.symbol());
            const auto input = graph.createTemporaryValue(1, false);
            const auto result = graph.createTemporaryValue(1, false);
            const auto consumer = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::bitNot);
            graph.addOperand(consumer, input);
            graph.addResult(consumer, result);
            const auto source = graph.addSemanticNode({0, tree.root(), "source", {}, {input}});
            std::vector<SemanticId> sources{source};
            if (ambiguous)
                sources.push_back(graph.addSemanticNode({0, tree.root(), "other-source", {}, {input}}));
            const auto retired = graph.addSemanticNode({0, tree.root(), "retired", {}, {}});
            const auto target = graph.addSemanticNode({0, tree.root(), "target", {consumer}, {result}});
            graph.addSemanticBoundaryUse({retired, target, input,
                contextKind == 1 ? OperationId{} : consumer,
                exact ? 0 : std::numeric_limits<uint32_t>::max(), "data"});
            const auto before = ::wolvrix::lib::transform::semanticConnections(graph, {&target, 1});
            require(before.complete && before.connections.size() == 1 && before.connections.front().source == retired,
                    "same-use fixture did not stop at its original exact public boundary");
            ::wolvrix::lib::transform::SemanticExchangeOptions options;
            options.directory = output;
            options.connectionEvidenceAtFinish = true;
            ::wolvrix::lib::transform::SemanticNodeExchange exchange(graph, options);
            exchange.begin("dead-code-elim", "retire-same-use-boundary");
            graph.eraseSemanticNode(retired);
            exchange.commitFinal();
            exchange.finish("after-dead-code-elim");
            const auto after = ::wolvrix::lib::transform::semanticConnections(graph, {&target, 1});
            require(after.complete == !ambiguous && after.connections.size() == 1 &&
                    (ambiguous ? after.connections.front().candidates == sources :
                                 after.connections.front().source == source) &&
                    graph.opOperands(consumer).size() == 1 && graph.opOperands(consumer).front() == input,
                    "same-use boundary retirement changed its physical operand or native owners");
            std::ifstream stream(output / "evolution.tsv");
            const std::string events((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
            const bool transition = events.find("\tdependency_exposed_by_boundary_retirement\tconnection\tafter\t") !=
                std::string::npos;
            require(transition == exact &&
                    events.find("\"connectionTransitionEvidenceCount\":" + std::string(exact ? "1" : "0")) != std::string::npos &&
                    events.find("\"boundaryRetirementRecordCount\":1") != std::string::npos &&
                    (!exact || (events.find("\"start_context\":{\"operation_id\":" + std::to_string(consumer.index) +
                        ",\"operation_generation\":0,\"operand_index\":0},\"path\":[]") != std::string::npos &&
                        events.find("\"connectionEvidenceRecordCount\":" + std::to_string(sources.size())) != std::string::npos)),
                    "zero-step evidence did not require exact same value/user/slot support for every owner");
            valid(graph);
        }
    }
}

void testPublicExchangePrunedOperandBoundary() {
    enum class Mode {
        Exact, Candidates, Fallback, Named, Wildcard, PartialCandidates,
        RetainedEdge, DeletedSource, DeletedTarget, WrongUse, WrongUser,
        AbortedCapture, SlotOnly, UnknownReason, RenamedSource, ForcedSourceTouch,
        SelectedRead, DeleteOperand, MixedCandidates
    };
    struct Case {
        const char* name;
        Mode mode;
        const char* kind = "data";
        bool explained = false;
    };
    const std::array cases{
        Case{"resolved-data", Mode::Exact, "data", true},
        Case{"resolved-clock", Mode::Exact, "clock", true},
        Case{"resolved-reset", Mode::Exact, "reset", true},
        Case{"resolved-predicate", Mode::Exact, "predicate", true},
        Case{"candidates", Mode::Candidates, "data", true},
        Case{"aborted-capture", Mode::AbortedCapture, "data", true},
        Case{"forced-source-touch", Mode::ForcedSourceTouch, "data", true},
        Case{"fallback", Mode::Fallback, "data", true},
        Case{"named", Mode::Named, "data", true},
        Case{"wildcard", Mode::Wildcard, "data", true},
        Case{"partial-candidates", Mode::PartialCandidates},
        Case{"mixed-candidates", Mode::MixedCandidates, "data", true},
        Case{"selected-read", Mode::SelectedRead, "data", true},
        Case{"delete-operand", Mode::DeleteOperand, "data", true},
        Case{"retained-edge", Mode::RetainedEdge},
        Case{"deleted-source", Mode::DeletedSource},
        Case{"deleted-target", Mode::DeletedTarget},
        Case{"renamed-source", Mode::RenamedSource},
        Case{"wrong-use", Mode::WrongUse},
        Case{"wrong-user", Mode::WrongUser},
        Case{"slot-only", Mode::SlotOnly},
        Case{"unknown-reason", Mode::UnknownReason},
        Case{"unsupported-kind", Mode::Exact, "dependency"}
    };
    for (const auto& item : cases) {
        const auto output = std::filesystem::path(WOLVRIX_SEMANTIC_ARTIFACT_DIR) /
            ("public-exchange-pruned-operand-" + std::string(item.name));
        Design design;
        auto& graph = design.createGraph("PrunedOperandBoundary");
        auto& tree = graph.getOrCreateSemanticTree("unit", "circuit", graph.symbol());
        const auto oldValue = graph.createTemporaryValue(1, false);
        const auto newValue = graph.createTemporaryValue(1, false);
        const auto otherValue = graph.createTemporaryValue(1, false);
        const auto result = graph.createTemporaryValue(1, false);
        OperationId oldDefinition;
        if (item.mode == Mode::SelectedRead || item.mode == Mode::WrongUse) {
            const auto constant = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::constant);
            graph.setAttr(constant, "constValue", std::string("0"));
            graph.addResult(constant, item.mode == Mode::SelectedRead ? oldValue : otherValue);
            if (item.mode == Mode::SelectedRead) oldDefinition = constant;
        }
        const bool twoOperands = item.mode == Mode::WrongUse || item.mode == Mode::SlotOnly;
        const auto operation = graph.createTemporaryOperation(twoOperands ? ::wolvrix::lib::dialect::grh::op::bitOr : ::wolvrix::lib::dialect::grh::op::bitNot);
        graph.addOperand(operation, oldValue);
        if (twoOperands) graph.addOperand(operation, item.mode == Mode::WrongUse ? otherValue : newValue);
        graph.addResult(operation, result);
        const auto source = graph.addSemanticNode({0, tree.root(), "source", {},
            item.mode == Mode::SlotOnly ? std::vector<ValueId>{} : std::vector<ValueId>{oldValue}});
        const bool ambiguous = item.mode == Mode::Candidates || item.mode == Mode::PartialCandidates ||
            item.mode == Mode::MixedCandidates;
        SemanticId otherSource = 0;
        if (ambiguous || item.mode == Mode::SlotOnly)
            otherSource = graph.addSemanticNode({0, tree.root(), "other-source", {}, {oldValue}});
        const auto replacement = graph.addSemanticNode({0, tree.root(), "replacement", {}, {newValue}});
        std::vector<OperationId> targetOperations{operation};
        std::vector<ValueId> targetAnchors{result};
        OperationId retainedOperation;
        if (item.mode == Mode::RetainedEdge) {
            const auto retainedResult = graph.createTemporaryValue(1, false);
            retainedOperation = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::bitNot);
            graph.addOperand(retainedOperation, oldValue);
            graph.addResult(retainedOperation, retainedResult);
            targetOperations.push_back(retainedOperation);
            targetAnchors.push_back(retainedResult);
        }
        const auto target = graph.addSemanticNode({0, tree.root(), "target", targetOperations, targetAnchors});
        constexpr auto noSlot = std::numeric_limits<uint32_t>::max();
        if (item.mode != Mode::Fallback) {
            graph.addSemanticBoundaryUse({source, target, oldValue,
                item.mode == Mode::Named ? OperationId{} : item.mode == Mode::SelectedRead ? oldDefinition : operation,
                item.mode == Mode::Named || item.mode == Mode::Wildcard || item.mode == Mode::SelectedRead ? noSlot : 0,
                item.kind});
            if (ambiguous)
                graph.addSemanticBoundaryUse({otherSource, target, oldValue, operation,
                    item.mode == Mode::MixedCandidates ? noSlot : 0,
                    item.mode == Mode::PartialCandidates ? "dependency" : item.kind});
            if (retainedOperation)
                graph.addSemanticBoundaryUse({source, target, oldValue, retainedOperation, 0, item.kind});
        }
        OperationId unrelatedOperation;
        if (item.mode == Mode::WrongUser) {
            const auto unusedResult = graph.createTemporaryValue(1, false);
            unrelatedOperation = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::bitNot);
            graph.addOperand(unrelatedOperation, oldValue);
            graph.addResult(unrelatedOperation, unusedResult);
        }
        const auto before = ::wolvrix::lib::transform::semanticConnections(graph, {&target, 1});
        require(before.complete == !ambiguous && before.connections.size() == (item.mode == Mode::SlotOnly ? 2 : 1) &&
                (ambiguous ? before.connections.front().candidates == std::vector<SemanticId>{source, otherSource} :
                             before.connections.front().source == source),
                "pruned-operand fixture did not expose its original source or candidate set");
        ::wolvrix::lib::transform::SemanticExchangeOptions options;
        options.directory = output;
        options.pass = "dead-code-elim";
        options.passInstance = "dead-code-elim#0";
        options.connectionEvidenceAtFinish = true;
        ::wolvrix::lib::transform::SemanticNodeExchange exchange(graph, options);
        if (item.mode == Mode::AbortedCapture) {
            exchange.begin("dead-code-elim", "aborted-boundary-capture");
            graph.semanticExchangeObserver()->prepareOperandRewrites(operation);
            exchange.operandRewritten(operation, 0, oldValue, 0, newValue, "undemanded_operand_defined_zero");
            exchange.abort();
        }
        exchange.begin("dead-code-elim", "prune-original-operand-boundary");
        const auto reason = item.mode == Mode::UnknownReason ? "unproven_rewrite" :
            item.mode == Mode::Candidates ? "array_update_group_pruning" : "undemanded_operand_defined_zero";
        if (item.mode == Mode::Candidates)
            graph.semanticExchangeObserver()->prepareOperandRewrites(operation);
        if (item.mode == Mode::WrongUser) {
            exchange.operandRewritten(unrelatedOperation, 0, oldValue, 0, newValue, reason);
            graph.replaceOperands(unrelatedOperation, {&newValue, 1});
        } else if (item.mode == Mode::WrongUse) {
            // A valid mutation of a constant at another native slot/value
            // cannot explain the original boundary on slot zero.
            exchange.operandRewritten(operation, 1, otherValue, 1, newValue, reason);
        } else if (item.mode == Mode::DeleteOperand) {
            exchange.prepareOperandRewrites(operation);
            exchange.operandRewritten(operation, noSlot, {}, 0, newValue, reason);
            exchange.operandRewritten(operation, 0, oldValue, noSlot, {}, reason);
        } else {
            exchange.operandRewritten(operation, 0, oldValue,
                item.mode == Mode::SlotOnly ? 1 : 0, item.mode == Mode::SlotOnly ? oldValue : newValue, reason);
        }
        if (twoOperands) {
            const std::array replacements{newValue, item.mode == Mode::SlotOnly ? oldValue : newValue};
            graph.replaceOperands(operation, replacements);
        } else graph.replaceOperands(operation, {&newValue, 1});
        if (item.mode == Mode::DeletedSource) graph.eraseSemanticNode(source);
        if (item.mode == Mode::DeletedTarget) graph.eraseSemanticNode(target);
        if (item.mode == Mode::RenamedSource) graph.renameSemanticNode(source, "renamed-source");
        if (item.mode == Mode::ForcedSourceTouch) exchange.touch(source, true);
        exchange.commitFinal();
        exchange.finish("after-dead-code-elim");
        const auto after = ::wolvrix::lib::transform::semanticConnections(graph);
        require(after.complete &&
                after.connections.size() == (item.mode == Mode::DeletedTarget ? 0 :
                    item.mode == Mode::RetainedEdge || item.mode == Mode::SlotOnly ? 2 : 1) &&
                (item.mode == Mode::DeletedTarget ||
                 std::any_of(after.connections.begin(), after.connections.end(), [&](const auto& edge) {
                     return edge.source == replacement && edge.target == target;
                 })), "pruned-operand fixture changed an unexpected physical or public dependency");
        std::ifstream stream(output / "evolution.tsv");
        std::string line;
        std::string sourceBeforeBody, sourceAfterBody;
        std::size_t records = 0;
        bool sourceEvidence = false, otherEvidence = false;
        while (std::getline(stream, line)) {
            require(line.find("aborted-boundary-capture") == std::string::npos,
                    "aborted pruned-boundary facts leaked into committed export");
            if (line.starts_with("edit\t") &&
                line.find("\tnode\tbefore\t" + std::to_string(source) + '\t') != std::string::npos)
                sourceBeforeBody = line.substr(line.rfind('\t') + 1);
            if (line.starts_with("edit\t") &&
                line.find("\tnode\tafter\t" + std::to_string(source) + '\t') != std::string::npos)
                sourceAfterBody = line.substr(line.rfind('\t') + 1);
            if (line.find("\tpruned_operand_boundary\tconnection\tbefore\t") == std::string::npos) continue;
            ++records;
            require(line.find("\tpruned_operand_boundary\tconnection\tbefore\t1\t") != std::string::npos &&
                    line.find("\"cause\":\"pruned_operand_boundary\"") != std::string::npos &&
                    line.find("\"connection_id\":1") != std::string::npos &&
                    line.find("\"mutation_id\":" + std::string(item.mode == Mode::DeleteOperand ? "2" : "1")) != std::string::npos &&
                    line.find("\"target_node_id\":" + std::to_string(target)) != std::string::npos &&
                    line.find("\"value_id\":" + std::to_string(oldValue.index)) != std::string::npos &&
                    line.find("\"value_generation\":" + std::to_string(oldValue.generation)) != std::string::npos &&
                    line.find("\"operation_id\":" + std::to_string(operation.index)) != std::string::npos &&
                    line.find("\"operation_generation\":" + std::to_string(operation.generation)) != std::string::npos &&
                    line.find("\"operand_index\":0") != std::string::npos &&
                    line.find("\"support_kind\":\"" + std::string(item.mode == Mode::Fallback ?
                        "fallback_value_owner" : "boundary_use") + "\"") != std::string::npos &&
                    line.find("\"boundary_kind\":" + std::string(item.mode == Mode::Fallback ?
                        "null" : "\"" + std::string(item.kind) + "\"")) != std::string::npos &&
                    line.find("\"reference_target_node_id\":" + std::to_string(item.mode == Mode::Fallback ? 0 : target)) != std::string::npos &&
                    line.find("\"value_definition_operation_id\":" + std::to_string(oldDefinition.index)) != std::string::npos &&
                    line.find("\"value_definition_operation_generation\":0") != std::string::npos,
                    "pruned-operand evidence lost its original connection, mutation or exact native use");
            const bool otherSupport = otherSource &&
                line.find("\"source_node_id\":" + std::to_string(otherSource) + ',') != std::string::npos;
            const auto referenceOperation = item.mode == Mode::Fallback || item.mode == Mode::Named ? OperationId{} :
                item.mode == Mode::SelectedRead ? oldDefinition : operation;
            const bool unspecifiedReferenceSlot = item.mode == Mode::Fallback || item.mode == Mode::Named ||
                item.mode == Mode::SelectedRead || item.mode == Mode::Wildcard ||
                (item.mode == Mode::MixedCandidates && otherSupport);
            require(line.find("\"reference_operation_id\":" + std::to_string(referenceOperation.index) + ',') != std::string::npos &&
                    line.find("\"reference_operation_generation\":0") != std::string::npos &&
                    line.find("\"reference_operand_index\":" + std::string(unspecifiedReferenceSlot ? "null" : "0")) != std::string::npos,
                    "pruned-operand support changed its actual selected native reference context");
            require(line.find("\"path\":[]") != std::string::npos,
                    "direct pruned-operand support gained an unrelated native path");
            sourceEvidence |= line.find("\"source_node_id\":" + std::to_string(source)) != std::string::npos;
            otherEvidence |= otherSource && line.find("\"source_node_id\":" + std::to_string(otherSource)) != std::string::npos;
        }
        std::ifstream completeStream(output / "evolution.tsv");
        const std::string events((std::istreambuf_iterator<char>(completeStream)), std::istreambuf_iterator<char>());
        const auto expectedRecords = item.explained ? (ambiguous ? 2 : 1) : 0;
        require(records == expectedRecords &&
                events.find("\"connection_removal_trace\":\"pruned-operand-support.v2\"") != std::string::npos &&
                events.find("\"connectionRemovalEvidenceRecordCount\":" + std::to_string(expectedRecords)) != std::string::npos &&
                events.find("\"connectionRemovalEvidenceConnectionCount\":" + std::string(item.explained ? "1" : "0")) != std::string::npos &&
                events.find("\"mutationRecordCount\":" + std::string(item.mode == Mode::DeleteOperand ? "2" : "1")) != std::string::npos &&
                (!item.explained || (sourceEvidence && (!ambiguous || otherEvidence))),
                "pruned-operand proof ignored missing candidate support, exact use, retirement, reason or abort state");
        if (item.mode == Mode::RenamedSource || item.mode == Mode::ForcedSourceTouch)
            require(!sourceBeforeBody.empty() && !sourceAfterBody.empty() &&
                    (sourceBeforeBody == sourceAfterBody) == (item.mode == Mode::ForcedSourceTouch),
                    "pruned-operand endpoint fixture lost its renamed or identical public Node edits");
        valid(graph);
        require(graph.validateUseLists().empty(), "pruned-operand fixture corrupted physical use lists");
    }
}

void testPublicExchangePrunedOperandBoundarySelection() {
    enum class Mode { Unreachable, UnreachableNamed, UnreachableFallback, UnreachableGroups, ReachableGroups, StaleBatch };
    for (const auto mode : {Mode::Unreachable, Mode::UnreachableNamed, Mode::UnreachableFallback,
                           Mode::UnreachableGroups, Mode::ReachableGroups, Mode::StaleBatch}) {
        const bool groups = mode == Mode::UnreachableGroups || mode == Mode::ReachableGroups;
        const bool reachable = mode == Mode::ReachableGroups;
        const bool stale = mode == Mode::StaleBatch;
        const auto output = std::filesystem::path(WOLVRIX_SEMANTIC_ARTIFACT_DIR) /
            ("public-exchange-pruned-operand-" + std::string(stale ? "stale-batch" :
                mode == Mode::UnreachableNamed ? "unreachable-named" :
                mode == Mode::UnreachableFallback ? "unreachable-fallback" : !groups ? "unreachable-owner" :
                reachable ? "overlapping-groups" : "unreachable-groups"));
        Design design;
        auto& graph = design.createGraph("PrunedBoundarySelection");
        auto& tree = graph.getOrCreateSemanticTree("unit", "circuit", graph.symbol());
        const std::array oldValues{graph.createTemporaryValue(1, false), graph.createTemporaryValue(1, false),
            graph.createTemporaryValue(1, false), graph.createTemporaryValue(1, false)};
        const auto replacementValue = graph.createTemporaryValue(1, false);
        const auto firstResult = graph.createTemporaryValue(1, false);
        const auto first = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::bitNot);
        graph.addOperand(first, oldValues[0]);
        graph.addResult(first, firstResult);
        OperationId second;
        ValueId secondResult;
        if (groups) {
            secondResult = graph.createTemporaryValue(1, false);
            second = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::bitNot);
            graph.addOperand(second, oldValues[1]);
            graph.addResult(second, secondResult);
        }
        const auto reportedResult = graph.createTemporaryValue(1, false);
        const auto reported = graph.createTemporaryOperation(groups ? ::wolvrix::lib::dialect::grh::op::bitOr : ::wolvrix::lib::dialect::grh::op::bitNot);
        graph.addOperand(reported, oldValues[2]);
        if (groups) graph.addOperand(reported, oldValues[3]);
        graph.addResult(reported, reportedResult);
        const auto sourceA = graph.addSemanticNode({0, tree.root(), "source-a", {}, {oldValues[0], oldValues[2]}});
        SemanticId sourceB = 0, sourceC = 0;
        if (groups) {
            sourceB = graph.addSemanticNode({0, tree.root(), "source-b", {},
                {oldValues[0], oldValues[1], oldValues[3]}});
            sourceC = graph.addSemanticNode({0, tree.root(), "source-c", {}, {oldValues[1], oldValues[2]}});
        } else if (stale)
            sourceB = graph.addSemanticNode({0, tree.root(), "source-b", {}, {oldValues[2]}});
        const auto replacement = graph.addSemanticNode({0, tree.root(), "replacement", {}, {replacementValue}});
        std::vector<OperationId> operations{first, reported};
        std::vector<ValueId> anchors{firstResult};
        if (groups) {
            operations.push_back(second);
            anchors.push_back(secondResult);
        }
        if (reachable || stale) anchors.push_back(reportedResult);
        const auto target = graph.addSemanticNode({0, tree.root(), "target", operations, anchors});
        graph.addSemanticBoundaryUse({sourceA, target, oldValues[0], first, 0, "data"});
        if (mode != Mode::UnreachableFallback)
            graph.addSemanticBoundaryUse({sourceA, target, oldValues[2],
                mode == Mode::UnreachableNamed ? OperationId{} : reported,
                mode == Mode::UnreachableNamed ? std::numeric_limits<uint32_t>::max() : 0, "data"});
        if (groups) {
            graph.addSemanticBoundaryUse({sourceB, target, oldValues[0], first, 0, "data"});
            graph.addSemanticBoundaryUse({sourceB, target, oldValues[1], second, 0, "data"});
            graph.addSemanticBoundaryUse({sourceC, target, oldValues[1], second, 0, "data"});
            graph.addSemanticBoundaryUse({sourceC, target, oldValues[2], reported, 0, "data"});
            graph.addSemanticBoundaryUse({sourceB, target, oldValues[3], reported, 1, "data"});
        }
        const auto before = ::wolvrix::lib::transform::semanticConnections(graph, {&target, 1});
        require(before.complete == !groups && before.connections.size() == (!groups ? 1 : reachable ? 4 : 2),
                "pruned-boundary selection fixture reached an unanchored result or lost candidate groups");
        ::wolvrix::lib::transform::SemanticExchangeOptions options;
        options.directory = output;
        options.pass = "dead-code-elim";
        options.passInstance = "dead-code-elim#0";
        options.connectionEvidenceAtFinish = true;
        ::wolvrix::lib::transform::SemanticNodeExchange exchange(graph, options);
        const auto oldConnectionId = [&](SemanticId source, const std::vector<SemanticId>& candidates) {
            std::string candidateText = "[";
            for (const auto candidate : candidates) {
                if (candidateText.size() != 1) candidateText += ',';
                candidateText += std::to_string(candidate);
            }
            candidateText += ']';
            const auto match = '\t' + (source ? std::to_string(source) : std::string("\\N")) + '\t' +
                std::to_string(target) + "\tdependency\t" + (source ? "resolved" : "unresolved") + '\t' +
                candidateText + '\t';
            std::ifstream snapshot(output / "before.connections.tsv");
            std::string row;
            while (std::getline(snapshot, row))
                if (row.find(match) != std::string::npos)
                    return std::stoull(row.substr(0, row.find('\t')));
            throw std::runtime_error("pruned-boundary fixture lost its immutable before connection ID");
        };
        const auto originalFirst = groups ? oldConnectionId(0, {sourceA, sourceB}) : oldConnectionId(sourceA, {});
        const auto originalSecond = groups ? oldConnectionId(0, {sourceB, sourceC}) : 0;
        const auto reportedGroup = reachable ? oldConnectionId(0, {sourceA, sourceC}) : 0;
        const auto reportedSingle = reachable ? oldConnectionId(sourceB, {}) : 0;
        exchange.begin("dead-code-elim", "rewrite-only-selected-native-uses");
        graph.semanticExchangeObserver()->prepareOperandRewrites(reported);
        if (stale) {
            const std::array redirected{
                SemanticBoundaryUse{sourceA, target, oldValues[0], first, 0, "data"},
                SemanticBoundaryUse{sourceB, target, oldValues[2], reported, 0, "data"}};
            graph.replaceSemanticBoundaryUsesForNode(target, redirected);
            const auto changed = ::wolvrix::lib::transform::semanticConnections(graph, {&target, 1});
            require(changed.complete && changed.connections.size() == 2 &&
                    std::any_of(changed.connections.begin(), changed.connections.end(), [&](const auto& edge) {
                        return edge.source == sourceB && edge.target == target;
                    }), "stale batch fixture did not change the selected source before its mutation callback");
        }
        exchange.operandRewritten(reported, 0, oldValues[2], 0, replacementValue, "undemanded_operand_defined_zero");
        if (groups)
            exchange.operandRewritten(reported, 1, oldValues[3], 1, replacementValue, "undemanded_operand_defined_zero");
        if (groups) {
            const std::array replacements{replacementValue, replacementValue};
            graph.replaceOperands(reported, replacements);
        } else graph.replaceOperands(reported, {&replacementValue, 1});
        // These independent edits deliberately have no mutation witness. A
        // different owned operation cannot explain their disappearing edges.
        graph.replaceOperands(first, {&replacementValue, 1});
        if (groups) graph.replaceOperands(second, {&replacementValue, 1});
        exchange.commitFinal();
        exchange.finish("after-dead-code-elim");
        const auto after = ::wolvrix::lib::transform::semanticConnections(graph);
        require(after.complete && after.connections.size() == 1 && after.connections.front().source == replacement &&
                after.connections.front().target == target,
                "pruned-boundary selection fixture did not remove its actual old public edges");
        std::ifstream stream(output / "evolution.tsv");
        std::string row;
        std::size_t records = 0, groupRecords = 0, singleRecords = 0;
        const std::string evidenceMarker = "\tpruned_operand_boundary\tconnection\tbefore\t";
        while (std::getline(stream, row)) {
            const auto evidence = row.find(evidenceMarker);
            if (evidence == std::string::npos) continue;
            ++records;
            const auto start = evidence + evidenceMarker.size();
            const auto connection = std::stoull(row.substr(start, row.find('\t', start) - start));
            require(reachable && row.find("\"path\":[]") != std::string::npos &&
                    connection != originalFirst && connection != originalSecond &&
                    (connection == reportedGroup || connection == reportedSingle) &&
                    row.find("\"operation_id\":" + std::to_string(reported.index)) != std::string::npos,
                    "unreachable or differently selected native use claimed an unrelated old candidate edge");
            if (connection == reportedGroup) {
                ++groupRecords;
                require(row.find("\"mutation_id\":1") != std::string::npos &&
                        row.find("\"operand_index\":0") != std::string::npos &&
                        row.find("\"value_id\":" + std::to_string(oldValues[2].index)) != std::string::npos,
                        "overlapping candidate proof lost its actual consumer context");
            } else {
                ++singleRecords;
                require(row.find("\"mutation_id\":2") != std::string::npos &&
                        row.find("\"operand_index\":1") != std::string::npos &&
                        row.find("\"value_id\":" + std::to_string(oldValues[3].index)) != std::string::npos,
                        "resolved proof was inferred from another candidate group");
            }
        }
        std::ifstream completeStream(output / "evolution.tsv");
        const std::string events((std::istreambuf_iterator<char>(completeStream)), std::istreambuf_iterator<char>());
        require(records == (reachable ? 3 : 0) && groupRecords == (reachable ? 2 : 0) &&
                singleRecords == (reachable ? 1 : 0) &&
                events.find("\"connectionRemovalEvidenceRecordCount\":" + std::string(reachable ? "3" : "0")) != std::string::npos &&
                events.find("\"connectionRemovalEvidenceConnectionCount\":" + std::string(reachable ? "2" : "0")) != std::string::npos &&
                events.find("\"mutationRecordCount\":" + std::string(groups ? "2" : "1")) != std::string::npos,
                "pruned-boundary evidence crossed native use reachability or complete connection identities");
        valid(graph);
        require(graph.validateUseLists().empty(), "pruned-boundary selection corrupted physical use lists");
    }
}

void testPublicExchangePrunedOperandBoundaryPath() {
    enum class Mode { OneStep, TwoStep, Unreachable, WrongUse, WrongKey, DuplicatePrefix };
    for (const auto mode : {Mode::OneStep, Mode::TwoStep, Mode::Unreachable,
                           Mode::WrongUse, Mode::WrongKey, Mode::DuplicatePrefix}) {
        const bool twoSteps = mode == Mode::TwoStep;
        const bool unreachable = mode == Mode::Unreachable;
        const bool wrongKey = mode == Mode::WrongKey;
        const bool explained = mode == Mode::OneStep || twoSteps || mode == Mode::DuplicatePrefix;
        const auto name = twoSteps ? "path-two-step" : unreachable ? "path-unreachable" :
            mode == Mode::WrongUse ? "path-wrong-use" : wrongKey ? "path-wrong-key" :
            mode == Mode::DuplicatePrefix ? "path-duplicate-prefix" : "path-one-step";
        const auto output = std::filesystem::path(WOLVRIX_SEMANTIC_ARTIFACT_DIR) /
            ("public-exchange-pruned-operand-" + std::string(name));
        Design design;
        auto& graph = design.createGraph("PrunedOperandBoundaryPath");
        auto& tree = graph.getOrCreateSemanticTree("unit", "circuit", graph.symbol());
        const auto sourceValue = graph.createTemporaryValue(1, false);
        const auto replacementValue = graph.createTemporaryValue(1, false);
        const auto zeroValue = graph.createTemporaryValue(1, false);
        const auto zero = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::constant);
        graph.setAttr(zero, "constValue", std::string("0"));
        graph.addResult(zero, zeroValue);
        const auto forwarded = graph.createTemporaryValue(1, false);
        const auto forward = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::assign);
        graph.addOperand(forward, sourceValue);
        graph.addResult(forward, forwarded);
        ValueId oldValue = forwarded;
        OperationId outer;
        if (twoSteps) {
            oldValue = graph.createTemporaryValue(1, false);
            outer = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::assign);
            graph.addOperand(outer, forwarded);
            graph.addResult(outer, oldValue);
        }
        const auto result = graph.createTemporaryValue(2, false);
        const auto operation = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::concat);
        graph.addOperand(operation, oldValue);
        graph.addOperand(operation, zeroValue);
        graph.addResult(operation, result);
        const auto source = graph.addSemanticNode({0, tree.root(), "source", {}, {sourceValue}});
        SemanticId secondSource = 0, thirdSource = 0;
        ValueId directValue, directResult;
        OperationId direct;
        if (unreachable || wrongKey) {
            directValue = graph.createTemporaryValue(1, false);
            directResult = graph.createTemporaryValue(1, false);
            direct = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::bitNot);
            graph.addOperand(direct, directValue);
            graph.addResult(direct, directResult);
            graph.setValueSemanticIds(directValue, {&source, 1});
            if (wrongKey) {
                secondSource = graph.addSemanticNode({0, tree.root(), "second-source", {}, {directValue}});
                thirdSource = graph.addSemanticNode({0, tree.root(), "third-source", {}, {sourceValue}});
            }
        }
        const auto replacement = graph.addSemanticNode({0, tree.root(), "replacement", {}, {replacementValue}});
        std::vector<OperationId> operations{zero, forward, operation};
        if (outer) operations.push_back(outer);
        if (direct) operations.push_back(direct);
        std::vector<ValueId> anchors{unreachable || wrongKey ? directResult : result};
        if (mode == Mode::DuplicatePrefix) {
            anchors.clear();
            for (unsigned i = 0; i < 2; ++i) {
                const auto aliasValue = graph.createTemporaryValue(2, false);
                const auto alias = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::assign);
                graph.addOperand(alias, result);
                graph.addResult(alias, aliasValue);
                operations.push_back(alias);
                anchors.push_back(aliasValue);
            }
        }
        const auto target = graph.addSemanticNode({0, tree.root(), "target", operations, anchors});
        graph.addSemanticBoundaryUse({source, target, sourceValue, forward, 0, "data"});
        if (direct) graph.addSemanticBoundaryUse({source, target, directValue, direct, 0, "data"});
        if (wrongKey) {
            graph.addSemanticBoundaryUse({secondSource, target, directValue, direct, 0, "data"});
            graph.addSemanticBoundaryUse({thirdSource, target, sourceValue, forward, 0, "data"});
        }
        const auto before = ::wolvrix::lib::transform::semanticConnections(graph, {&target, 1});
        require(before.connections.size() == 1 && before.complete == !wrongKey &&
                (wrongKey ? before.connections.front().candidates == std::vector<SemanticId>{source, secondSource} :
                            before.connections.front().source == source),
                "native path fixture exposed an unreachable path or changed its immutable before key");
        ::wolvrix::lib::transform::SemanticExchangeOptions options;
        options.directory = output;
        options.pass = "dead-code-elim";
        options.passInstance = "dead-code-elim#0";
        options.connectionEvidenceAtFinish = true;
        ::wolvrix::lib::transform::SemanticNodeExchange exchange(graph, options);
        exchange.begin("dead-code-elim", "prune-only-reported-native-path");
        if (wrongKey) {
            graph.addValueSemanticIds(result, {&target, 1});
            const auto current = ::wolvrix::lib::transform::semanticConnections(graph, {&target, 1});
            require(current.connections.size() == 2 &&
                    std::any_of(current.connections.begin(), current.connections.end(), [&](const auto& edge) {
                        return edge.candidates == std::vector<SemanticId>{source, thirdSource};
                    }), "native path key fixture did not expose its different current candidate group");
        }
        exchange.prepareOperandRewrites(operation);
        const uint32_t reportedSlot = mode == Mode::WrongUse ? 1 : 0;
        exchange.operandRewritten(operation, reportedSlot, mode == Mode::WrongUse ? zeroValue : oldValue,
                                  reportedSlot, replacementValue, "undemanded_operand_defined_zero");
        const std::array replacements{replacementValue, mode == Mode::WrongUse ? replacementValue : zeroValue};
        graph.replaceOperands(operation, replacements);
        if (direct) graph.replaceOperands(direct, {&replacementValue, 1});
        exchange.commitFinal();
        exchange.finish("after-dead-code-elim");
        const auto after = ::wolvrix::lib::transform::semanticConnections(graph, {&target, 1});
        require(after.complete && after.connections.size() == 1 && after.connections.front().source == replacement,
                "native path fixture did not remove the original surviving-endpoint dependency");
        const auto stepJson = [](ValueId value, OperationId definition, ValueId operand) {
            return "{\"value_id\":" + std::to_string(value.index) +
                ",\"value_generation\":" + std::to_string(value.generation) +
                ",\"definition_operation_id\":" + std::to_string(definition.index) +
                ",\"definition_operation_generation\":" + std::to_string(definition.generation) +
                ",\"operand_index\":0,\"operand_value_id\":" + std::to_string(operand.index) +
                ",\"operand_value_generation\":" + std::to_string(operand.generation) + '}';
        };
        std::string expectedPath = "\"path\":[";
        if (twoSteps) expectedPath += stepJson(oldValue, outer, forwarded) + ',';
        expectedPath += stepJson(forwarded, forward, sourceValue) + ']';
        std::ifstream stream(output / "evolution.tsv");
        std::string line;
        std::size_t records = 0;
        while (std::getline(stream, line)) {
            if (line.find("\tpruned_operand_boundary\tconnection\tbefore\t") == std::string::npos) continue;
            ++records;
            require(explained && line.find(expectedPath) != std::string::npos &&
                    line.find("\"connection_id\":1,") != std::string::npos &&
                    line.find("\"mutation_id\":1,") != std::string::npos &&
                    line.find("\"source_node_id\":" + std::to_string(source) + ',') != std::string::npos &&
                    line.find("\"target_node_id\":" + std::to_string(target) + ',') != std::string::npos &&
                    line.find("\"operation_id\":" + std::to_string(operation.index) + ',') != std::string::npos &&
                    line.find("\"operation_generation\":" + std::to_string(operation.generation) + ',') != std::string::npos &&
                    line.find("\"operand_index\":0,") != std::string::npos &&
                    line.find("\"value_id\":" + std::to_string(oldValue.index) + ',') != std::string::npos &&
                    line.find("\"value_generation\":" + std::to_string(oldValue.generation) + ',') != std::string::npos &&
                    line.find("\"support_kind\":\"boundary_use\"") != std::string::npos &&
                    line.find("\"boundary_kind\":\"data\"") != std::string::npos &&
                    line.find("\"reference_target_node_id\":" + std::to_string(target) + ',') != std::string::npos &&
                    line.find("\"reference_operation_id\":" + std::to_string(forward.index) + ',') != std::string::npos &&
                    line.find("\"reference_operation_generation\":" + std::to_string(forward.generation) + ',') != std::string::npos &&
                    line.find("\"reference_operand_index\":0") != std::string::npos &&
                    line.find("\"value_definition_operation_id\":0,") != std::string::npos &&
                    line.find("\"value_definition_operation_generation\":0") != std::string::npos,
                    "native path proof lost its mutation prefix, exact terminal support or canonical path suffix");
        }
        std::ifstream completeStream(output / "evolution.tsv");
        const std::string events((std::istreambuf_iterator<char>(completeStream)), std::istreambuf_iterator<char>());
        require(records == (explained ? 1 : 0) &&
                events.find("\"connection_removal_trace\":\"pruned-operand-support.v2\"") != std::string::npos &&
                events.find("\"connectionRemovalEvidenceRecordCount\":" + std::string(explained ? "1" : "0")) != std::string::npos &&
                events.find("\"connectionRemovalEvidenceConnectionCount\":" + std::string(explained ? "1" : "0")) != std::string::npos,
                "native path evidence crossed reachability, actual mutation context, old key or duplicate prefixes");
        valid(graph);
        require(graph.validateUseLists().empty(), "native pruned-operand path corrupted physical use lists");
    }
}

void testPublicExchangeDeadAnchorCone() {
    enum class Mode {
        Resolved, Candidates, Fallback, SelectedRead, Unprepared, RenamedSource,
        RenamedTarget, DeletedSource, DeletedTarget, AbortedCapture, WrongKey
    };
    for (const auto mode : {Mode::Resolved, Mode::Candidates, Mode::Fallback, Mode::SelectedRead,
                           Mode::Unprepared, Mode::RenamedSource, Mode::RenamedTarget,
                           Mode::DeletedSource, Mode::DeletedTarget, Mode::AbortedCapture, Mode::WrongKey}) {
        const auto name = mode == Mode::Candidates ? "candidates" : mode == Mode::Fallback ? "fallback" :
            mode == Mode::SelectedRead ? "selected-read" : mode == Mode::Unprepared ? "unprepared" :
            mode == Mode::RenamedSource ? "renamed-source" : mode == Mode::RenamedTarget ? "renamed-target" :
            mode == Mode::DeletedSource ? "deleted-source" : mode == Mode::DeletedTarget ? "deleted-target" :
            mode == Mode::AbortedCapture ? "aborted-capture" : mode == Mode::WrongKey ? "wrong-key" : "resolved";
        const bool wrongKey = mode == Mode::WrongKey;
        const bool explained = mode == Mode::Resolved || mode == Mode::Candidates || mode == Mode::Fallback ||
            mode == Mode::SelectedRead || mode == Mode::AbortedCapture;
        const auto output = std::filesystem::path(WOLVRIX_SEMANTIC_ARTIFACT_DIR) /
            ("public-exchange-dead-anchor-" + std::string(name));
        Design design;
        auto& graph = design.createGraph("DeadAnchorCone");
        auto& tree = graph.getOrCreateSemanticTree("unit", "circuit", graph.symbol());
        const auto sourceValue = graph.createTemporaryValue(1, false);
        const auto storageValue = mode == Mode::SelectedRead ? graph.createTemporaryValue(1, false) : sourceValue;
        OperationId sourceDefinition;
        if (mode == Mode::SelectedRead) {
            sourceDefinition = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::registerReadArrayPort);
            graph.setAttr(sourceDefinition, "regSymbol", std::string("storage"));
            graph.addResult(sourceDefinition, sourceValue);
        }
        const auto helperValue = graph.createTemporaryValue(1, false);
        const auto helper = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::assign);
        graph.addOperand(helper, sourceValue);
        graph.addResult(helper, helperValue);
        // This helper remains independently observable after its owner's
        // original anchor computation is removed.
        graph.bindOutputPort("helper", helperValue);
        const auto anchorValue = graph.createTemporaryValue(1, false);
        const auto anchorOperation = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::assign);
        graph.addOperand(anchorOperation, helperValue);
        graph.addResult(anchorOperation, anchorValue);
        const auto source = graph.addSemanticNode({0, tree.root(), "source", {}, {storageValue}});
        SemanticId secondSource = 0, thirdSource = 0;
        ValueId oldAnchorValue, oldSourceValue;
        OperationId oldAnchorOperation;
        if (mode == Mode::Candidates || wrongKey) {
            if (wrongKey) oldSourceValue = graph.createTemporaryValue(1, false);
            secondSource = graph.addSemanticNode({0, tree.root(), "second-source", {},
                {wrongKey ? oldSourceValue : sourceValue}});
            if (wrongKey) {
                graph.addValueSemanticIds(oldSourceValue, {&source, 1});
                thirdSource = graph.addSemanticNode({0, tree.root(), "third-source", {}, {sourceValue}});
                oldAnchorValue = graph.createTemporaryValue(1, false);
                oldAnchorOperation = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::assign);
                graph.addOperand(oldAnchorOperation, oldSourceValue);
                graph.addResult(oldAnchorOperation, oldAnchorValue);
            }
        }
        std::vector<OperationId> operations{helper, anchorOperation};
        if (sourceDefinition) operations.push_back(sourceDefinition);
        if (oldAnchorOperation) operations.push_back(oldAnchorOperation);
        const auto target = graph.addSemanticNode({0, tree.root(), "target", operations,
            {wrongKey ? oldAnchorValue : anchorValue}});
        constexpr auto noSlot = std::numeric_limits<uint32_t>::max();
        if (mode != Mode::Fallback) {
            graph.addSemanticBoundaryUse({source, target, sourceValue,
                sourceDefinition ? sourceDefinition : helper, sourceDefinition ? noSlot : 0, "data"});
            if (mode == Mode::Candidates)
                graph.addSemanticBoundaryUse({secondSource, target, sourceValue, helper, 0, "data"});
        }
        if (wrongKey) {
            graph.addSemanticBoundaryUse({source, target, oldSourceValue, oldAnchorOperation, 0, "data"});
            graph.addSemanticBoundaryUse({secondSource, target, oldSourceValue, oldAnchorOperation, 0, "data"});
            graph.addSemanticBoundaryUse({thirdSource, target, sourceValue, helper, 0, "data"});
        }
        const auto before = ::wolvrix::lib::transform::semanticConnections(graph, {&target, 1});
        const bool ambiguous = mode == Mode::Candidates || wrongKey;
        require(before.complete == !ambiguous && before.connections.size() == 1 &&
                (ambiguous ? before.connections.front().candidates == std::vector<SemanticId>{source, secondSource} :
                             before.connections.front().source == source),
                "dead-anchor fixture lost its exact original native dependency key");
        ::wolvrix::lib::transform::SemanticExchangeOptions options;
        options.directory = output;
        options.pass = "dead-code-elim";
        options.passInstance = "dead-code-elim#0";
        options.connectionEvidenceAtFinish = true;
        ::wolvrix::lib::transform::SemanticNodeExchange exchange(graph, options);
        const std::array deadOperations{anchorOperation};
        if (mode == Mode::AbortedCapture) {
            exchange.begin("dead-code-elim", "aborted-anchor-capture");
            exchange.prepareOperationRemovals(deadOperations, {});
            exchange.abort();
        }
        exchange.begin("dead-code-elim", "remove-original-anchor-definition");
        if (wrongKey) {
            graph.addValueSemanticIds(anchorValue, {&target, 1});
            const auto current = ::wolvrix::lib::transform::semanticConnections(graph, {&target, 1});
            require(current.connections.size() == 2 &&
                    std::any_of(current.connections.begin(), current.connections.end(), [&](const auto& edge) {
                        return edge.candidates == std::vector<SemanticId>{source, thirdSource};
                    }), "dead-anchor key control did not expose its differently selected current dependency");
        }
        if (mode != Mode::Unprepared) exchange.prepareOperationRemovals(deadOperations, {});
        require(graph.eraseOpUnchecked(anchorOperation) && graph.eraseValueUnchecked(anchorValue),
                "dead-anchor fixture could not erase its reported definition and anchor");
        if (wrongKey)
            require(graph.eraseOpUnchecked(oldAnchorOperation) && graph.eraseValueUnchecked(oldAnchorValue),
                    "dead-anchor key control could not erase its independently removed old cone");
        if (mode == Mode::RenamedTarget) graph.renameSemanticNode(target, "renamed-target");
        if (mode == Mode::DeletedSource) graph.eraseSemanticNode(source);
        if (mode == Mode::DeletedTarget) graph.eraseSemanticNode(target);
        exchange.commitFinal();
        if (mode == Mode::RenamedSource) {
            exchange.begin("dead-code-elim", "rename-source-after-anchor-removal");
            graph.renameSemanticNode(source, "renamed-source");
            exchange.commitFinal();
        }
        exchange.finish("after-dead-code-elim");
        require((mode == Mode::DeletedTarget ||
                    (tree.contains(target) && graph.semanticNodeAnchors(target).empty() &&
                     graph.semanticNodeOperations(target).size() >= 1)) &&
                graph.valueDef(helperValue) == helper && graph.valueIsOutput(helperValue) &&
                ::wolvrix::lib::transform::semanticConnections(graph).connections.empty(),
                "dead-anchor fixture erased its surviving implementation or retained the old dependency");
        const auto stepJson = [](ValueId value, OperationId definition, ValueId operand) {
            return "{\"value_id\":" + std::to_string(value.index) +
                ",\"value_generation\":" + std::to_string(value.generation) +
                ",\"definition_operation_id\":" + std::to_string(definition.index) +
                ",\"definition_operation_generation\":" + std::to_string(definition.generation) +
                ",\"operand_index\":0,\"operand_value_id\":" + std::to_string(operand.index) +
                ",\"operand_value_generation\":" + std::to_string(operand.generation) + '}';
        };
        const auto path = "\"path\":[" + stepJson(anchorValue, anchorOperation, helperValue) + ',' +
            stepJson(helperValue, helper, sourceValue) + ']';
        std::ifstream stream(output / "evolution.tsv");
        std::string row;
        std::size_t facts = 0, records = 0;
        bool sourceSupport = false, secondSupport = false;
        while (std::getline(stream, row)) {
            require(row.find("aborted-anchor-capture") == std::string::npos,
                    "aborted native anchor-removal capture leaked into committed export");
            if (row.find("\tdead_anchor_definition\tanchor\tbefore\t") != std::string::npos) {
                ++facts;
                require(row.starts_with("mutation\t0\t") &&
                        row.find("\tdelete\tdead_anchor_definition\tanchor\tbefore\t" + std::to_string(target) + '\t') != std::string::npos &&
                        row.find("{\"anchor_removal_id\":1,\"pass\":\"dead-code-elim\",\"operation_id\":" +
                            std::to_string(anchorOperation.index) + ",\"operation_generation\":" +
                            std::to_string(anchorOperation.generation) + ",\"value_id\":" +
                            std::to_string(anchorValue.index) + ",\"value_generation\":" +
                            std::to_string(anchorValue.generation) + '}') != std::string::npos,
                        "anchor removal fact lost its original definition, generation, value or target");
            }
            if (row.find("\tdead_anchor_cone\tconnection\tbefore\t") == std::string::npos) continue;
            ++records;
            require(explained && row.find("\"cause\":\"dead_anchor_cone\"") != std::string::npos &&
                    row.find("\"connection_id\":1,") != std::string::npos &&
                    row.find("\"anchor_removal_id\":1,") != std::string::npos &&
                    row.find("\"target_node_id\":" + std::to_string(target) + ',') != std::string::npos &&
                    row.find(path) != std::string::npos &&
                    row.find("\"support_kind\":\"" + std::string(mode == Mode::Fallback ?
                        "fallback_value_owner" : "boundary_use") + "\"") != std::string::npos &&
                    row.find("\"boundary_kind\":" + std::string(mode == Mode::Fallback ? "null" : "\"data\"")) != std::string::npos &&
                    row.find("\"reference_target_node_id\":" + std::to_string(mode == Mode::Fallback ? 0 : target) + ',') != std::string::npos &&
                    row.find("\"reference_operation_id\":" + std::to_string(mode == Mode::Fallback ? 0 :
                        sourceDefinition ? sourceDefinition.index : helper.index) + ',') != std::string::npos &&
                    row.find("\"reference_operation_generation\":" + std::to_string(mode == Mode::Fallback ? 0 :
                        sourceDefinition ? sourceDefinition.generation : helper.generation) + ',') != std::string::npos &&
                    row.find("\"reference_operand_index\":" + std::string(mode == Mode::Fallback || sourceDefinition ? "null" : "0")) != std::string::npos &&
                    row.find("\"value_definition_operation_id\":" + std::to_string(sourceDefinition.index) + ',') != std::string::npos &&
                    row.find("\"value_definition_operation_generation\":" + std::to_string(sourceDefinition.generation)) != std::string::npos,
                    "dead-anchor evidence lost its full before key, exact root path or terminal native support");
            sourceSupport |= row.find("\"source_node_id\":" + std::to_string(source) + ',') != std::string::npos;
            secondSupport |= secondSource && row.find("\"source_node_id\":" + std::to_string(secondSource) + ',') != std::string::npos;
        }
        std::ifstream completeStream(output / "evolution.tsv");
        const std::string events((std::istreambuf_iterator<char>(completeStream)), std::istreambuf_iterator<char>());
        const auto expectedRecords = explained ? mode == Mode::Candidates ? 2 : 1 : 0;
        const auto expectedFacts = mode == Mode::Unprepared || wrongKey ||
            mode == Mode::RenamedTarget || mode == Mode::DeletedTarget ? 0 : 1;
        require(facts == expectedFacts && records == expectedRecords &&
                (!explained || (sourceSupport && (mode != Mode::Candidates || secondSupport))) &&
                events.find("\"connection_anchor_removal_trace\":\"dead-anchor-cone.v1\"") != std::string::npos &&
                events.find("\"anchorRemovalRecordCount\":" + std::to_string(expectedFacts)) != std::string::npos &&
                events.find("\"connectionAnchorRemovalEvidenceRecordCount\":" + std::to_string(expectedRecords)) != std::string::npos &&
                events.find("\"connectionAnchorRemovalEvidenceConnectionCount\":" + std::string(explained ? "1" : "0")) != std::string::npos &&
                events.find("\"connectionRemovalEvidenceRecordCount\":" + std::to_string(expectedRecords)) != std::string::npos &&
                events.find("\"connectionRemovalEvidenceConnectionCount\":" + std::string(explained ? "1" : "0")) != std::string::npos &&
                events.find("\"mutationRecordCount\":0") != std::string::npos,
                "dead-anchor proof ignored endpoint survival, exact old selection, preparation or abort state");
        valid(graph);
        require(graph.validateUseLists().empty(), "dead-anchor fixture corrupted physical use lists");
    }
}

void testPublicExchangeFailedOperationErase() {
    const auto output = std::filesystem::path(WOLVRIX_SEMANTIC_ARTIFACT_DIR) /
        "public-exchange-failed-operation-erase";
    Design design;
    auto& graph = design.createGraph("FailedOperationErase");
    auto& tree = graph.getOrCreateSemanticTree("unit", "circuit", graph.symbol());
    const auto sourceValue = graph.createTemporaryValue(1, false);
    const auto targetValue = graph.createTemporaryValue(1, false);
    const auto producer = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::assign);
    graph.addOperand(producer, sourceValue);
    graph.addResult(producer, targetValue);
    const auto consumerValue = graph.createTemporaryValue(1, false);
    const auto consumer = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::bitNot);
    graph.addOperand(consumer, targetValue);
    graph.addResult(consumer, consumerValue);
    const auto source = graph.addSemanticNode({0, tree.root(), "source", {}, {sourceValue}});
    const auto target = graph.addSemanticNode({0, tree.root(), "target", {producer}, {targetValue}});
    require(::wolvrix::lib::transform::semanticConnections(graph, {&target, 1}).connections.size() == 1,
            "failed-erase fixture lost its source-to-target dependency");

    ::wolvrix::lib::transform::SemanticExchangeOptions options;
    options.directory = output;
    options.pass = "dead-code-elim";
    options.connectionEvidenceAtFinish = true;
    ::wolvrix::lib::transform::SemanticNodeExchange exchange(graph, options);
    exchange.begin("dead-code-elim", "failed-producer-erase");
    const std::array removals{producer};
    exchange.prepareOperationRemovals(removals, {});
    require(!graph.eraseOp(producer), "Graph::eraseOp unexpectedly erased a producer with a live user");
    exchange.commitFinal();
    exchange.finish("after-dead-code-elim");

    require(graph.valueDef(targetValue) == producer && graph.validateUseLists().empty(),
            "failed erase changed the producer definition or use lists");
    std::ifstream stream(output / "evolution.tsv");
    const std::string events((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
    require(events.find("\\tremoved_operation_path\\t") == std::string::npos &&
            events.find("operation_removal_count") == std::string::npos &&
            events.find("dead_anchor_definition") == std::string::npos,
            "failed Graph::eraseOp published operation-removal callback evidence");
    (void)source;
    (void)consumer;
    valid(graph);
}

void testPublicExchangeDeadAnchorFactRemap() {
    const auto output = std::filesystem::path(WOLVRIX_SEMANTIC_ARTIFACT_DIR) /
        "public-exchange-dead-anchor-remapped-fact";
    Design design;
    auto& graph = design.createGraph("DeadAnchorFactRemap");
    auto& tree = graph.getOrCreateSemanticTree("unit", "circuit", graph.symbol());
    struct Cone {
        ValueId sourceValue, helperValue, anchorValue;
        OperationId helper, anchorOperation;
        SemanticId source = 0, target = 0;
    };
    const auto addCone = [&](std::string_view prefix) {
        Cone cone;
        cone.sourceValue = graph.createTemporaryValue(1, false);
        cone.helperValue = graph.createTemporaryValue(1, false);
        cone.helper = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::assign);
        graph.addOperand(cone.helper, cone.sourceValue);
        graph.addResult(cone.helper, cone.helperValue);
        graph.bindOutputPort(std::string(prefix) + "-helper", cone.helperValue);
        cone.anchorValue = graph.createTemporaryValue(1, false);
        cone.anchorOperation = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::assign);
        graph.addOperand(cone.anchorOperation, cone.helperValue);
        graph.addResult(cone.anchorOperation, cone.anchorValue);
        cone.source = graph.addSemanticNode({0, tree.root(), std::string(prefix) + "-source", {}, {cone.sourceValue}});
        cone.target = graph.addSemanticNode({0, tree.root(), std::string(prefix) + "-target",
            {cone.helper, cone.anchorOperation}, {cone.anchorValue}});
        graph.addSemanticBoundaryUse({cone.source, cone.target, cone.sourceValue, cone.helper, 0, "data"});
        return cone;
    };
    const auto filtered = addCone("filtered");
    const auto retained = addCone("retained");
    const auto before = ::wolvrix::lib::transform::semanticConnections(graph);
    require(before.complete && before.connections.size() == 2,
            "dead-anchor remap fixture did not expose both original dependency keys");
    ::wolvrix::lib::transform::SemanticExchangeOptions options;
    options.directory = output;
    options.pass = "dead-code-elim";
    options.passInstance = "dead-code-elim#0";
    options.connectionEvidenceAtFinish = true;
    ::wolvrix::lib::transform::SemanticNodeExchange exchange(graph, options);
    exchange.begin("dead-code-elim", "remove-two-original-anchor-definitions");
    const std::array deadOperations{filtered.anchorOperation, retained.anchorOperation};
    exchange.prepareOperationRemovals(deadOperations, {});
    // Removal callback order assigns the filtered fact ID 1 and retained ID 2.
    for (const auto& cone : {filtered, retained})
        require(graph.eraseOpUnchecked(cone.anchorOperation) && graph.eraseValueUnchecked(cone.anchorValue),
                "dead-anchor remap fixture could not remove both original definitions");
    exchange.commitFinal();
    exchange.begin("dead-code-elim", "rename-first-target-after-anchor-removals");
    graph.renameSemanticNode(filtered.target, "renamed-filtered-target");
    exchange.commitFinal();
    exchange.finish("after-dead-code-elim");
    require(::wolvrix::lib::transform::semanticConnections(graph).connections.empty() &&
            graph.valueDef(filtered.helperValue) == filtered.helper &&
            graph.valueDef(retained.helperValue) == retained.helper,
            "dead-anchor remap fixture lost its surviving helpers or retained a dependency");
    const auto stepJson = [](ValueId value, OperationId definition, ValueId operand) {
        return "{\"value_id\":" + std::to_string(value.index) +
            ",\"value_generation\":" + std::to_string(value.generation) +
            ",\"definition_operation_id\":" + std::to_string(definition.index) +
            ",\"definition_operation_generation\":" + std::to_string(definition.generation) +
            ",\"operand_index\":0,\"operand_value_id\":" + std::to_string(operand.index) +
            ",\"operand_value_generation\":" + std::to_string(operand.generation) + '}';
    };
    const auto retainedPath = "\"path\":[" +
        stepJson(retained.anchorValue, retained.anchorOperation, retained.helperValue) + ',' +
        stepJson(retained.helperValue, retained.helper, retained.sourceValue) + ']';
    std::ifstream stream(output / "evolution.tsv");
    std::string row;
    std::size_t facts = 0, records = 0;
    while (std::getline(stream, row)) {
        if (row.find("\tdead_anchor_definition\tanchor\tbefore\t") != std::string::npos) {
            ++facts;
            require(row.starts_with("mutation\t0\t") &&
                    row.find("\tdead_anchor_definition\tanchor\tbefore\t" +
                        std::to_string(retained.target) + '\t') != std::string::npos &&
                    row.find("{\"anchor_removal_id\":1,\"pass\":\"dead-code-elim\",\"operation_id\":" +
                        std::to_string(retained.anchorOperation.index) + ",\"operation_generation\":" +
                        std::to_string(retained.anchorOperation.generation) + ",\"value_id\":" +
                        std::to_string(retained.anchorValue.index) + ",\"value_generation\":" +
                        std::to_string(retained.anchorValue.generation) + '}') != std::string::npos,
                    "filtered anchor fact left a gap or changed the surviving fact's native identity");
        }
        if (row.find("\tdead_anchor_cone\tconnection\tbefore\t") == std::string::npos) continue;
        ++records;
        require(row.find("\"connection_id\":2,") != std::string::npos &&
                row.find("\"anchor_removal_id\":1,") != std::string::npos &&
                row.find("\"source_node_id\":" + std::to_string(retained.source) + ',') != std::string::npos &&
                row.find("\"target_node_id\":" + std::to_string(retained.target) + ',') != std::string::npos &&
                row.find(retainedPath) != std::string::npos,
                "dead-anchor proof did not remap its surviving fact reference from ID 2 to ID 1");
    }
    std::ifstream completeStream(output / "evolution.tsv");
    const std::string events((std::istreambuf_iterator<char>(completeStream)), std::istreambuf_iterator<char>());
    require(facts == 1 && records == 1 && events.find("\"anchor_removal_id\":2") == std::string::npos &&
            events.find("\"anchorRemovalRecordCount\":1") != std::string::npos &&
            events.find("\"connectionAnchorRemovalEvidenceRecordCount\":1") != std::string::npos &&
            events.find("\"connectionAnchorRemovalEvidenceConnectionCount\":1") != std::string::npos &&
            events.find("\"connectionRemovalEvidenceRecordCount\":1") != std::string::npos &&
            events.find("\"connectionRemovalEvidenceConnectionCount\":1") != std::string::npos &&
            events.find("\"mutationRecordCount\":0") != std::string::npos,
            "dead-anchor fact filtering lost contiguous IDs or counted the filtered target's proof");
    valid(graph);
    require(graph.validateUseLists().empty(), "dead-anchor fact remap corrupted physical use lists");
}

void testPublicExchangeSharedResultfulEdits() {
    const auto output = std::filesystem::path(WOLVRIX_SEMANTIC_ARTIFACT_DIR) / "public-exchange-shared-resultful";
    Design design;
    auto& graph = design.createGraph("SharedResultful");
    auto& tree = graph.getOrCreateSemanticTree("unit", "circuit", "SharedResultful");
    const std::array inputs{graph.createTemporaryValue(1, false), graph.createTemporaryValue(1, false)};
    const std::array sources{
        graph.addSemanticNode({0, tree.root(), "first", {}, {inputs[0]}}),
        graph.addSemanticNode({0, tree.root(), "second", {}, {inputs[1]}})};
    const auto inputDefinition = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::constant);
    graph.addResult(inputDefinition, inputs[1]);
    const std::array sharedOwners{
        graph.addSemanticNode({0, tree.root(), "shared-first", {}, {}}),
        graph.addSemanticNode({0, tree.root(), "shared-second", {}, {}})};
    const auto intermediate = graph.createTemporaryValue(1, false);
    const auto producer = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::bitNot);
    graph.addOperand(producer, inputs[0]);
    graph.addResult(producer, intermediate);
    graph.setOpSemanticIds(producer, sharedOwners);
    const auto result = graph.createTemporaryValue(1, false);
    const auto consumer = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::bitNot);
    graph.addOperand(consumer, intermediate);
    graph.addResult(consumer, result);
    const auto target = graph.addSemanticNode({0, tree.root(), "target", {consumer}, {result}});
    const auto unused = graph.createTemporaryValue(1, false);
    const auto dead = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::bitNot);
    graph.addOperand(dead, inputs[0]);
    graph.addResult(dead, unused);
    graph.setOpSemanticIds(dead, sharedOwners);

    const auto before = ::wolvrix::lib::transform::semanticConnections(graph);
    require(before.complete && before.connections.size() == 1 && before.connections.front().source == sources[0] &&
            before.connections.front().target == target,
            "shared resultful fixture exposed op membership as a public boundary");
    ::wolvrix::lib::transform::SemanticExchangeOptions options;
    options.directory = output;
    options.connectionEvidenceAtFinish = true;
    ::wolvrix::lib::transform::SemanticNodeExchange exchange(graph, options);
    struct MembershipObserver final : SemanticNodeMutationObserver {
        std::vector<SemanticId> changed;
        void beforeNodeChange(SemanticId id) override { changed.push_back(id); }
        void afterNodeAdded(SemanticId) override {}
    } membership;
    graph.setSemanticNodeMutationObserver(&membership);
    exchange.begin("dead-code-elim", "remove-shared-resultful-implementation");
    require(graph.eraseOp(dead) && graph.eraseValue(unused), "shared dead implementation could not be removed");
    // The edited result has no anchor; its actual target is two operations
    // away and differs from both implementation owners.
    exchange.operandRewritten(producer, 0, inputs[0], 0, inputs[1], "test_operand_rewrite");
    graph.replaceOperand(producer, 0, inputs[1]);
    graph.setSemanticNodeMutationObserver(nullptr);
    require(std::all_of(sharedOwners.begin(), sharedOwners.end(), [&](auto owner) {
                return std::find(membership.changed.begin(), membership.changed.end(), owner) != membership.changed.end();
            }), "resultful edits stopped notifying private membership observers");
    exchange.commitFinal();
    // finish() independently walks the actual graph and rejects any missed
    // target notification, including the transitive fallback reader above.
    exchange.finish("after-shared-resultful-edit");
    std::ifstream evidenceStream(output / "evolution.tsv");
    std::string evidenceLine;
    bool foundConnectionEvidence = false;
    bool foundMutationOwners = false;
    const auto mutationOwners = "\"owner_node_ids\":[" + std::to_string(sharedOwners[0]) + "," +
        std::to_string(sharedOwners[1]) + "]";
    while (std::getline(evidenceStream, evidenceLine))
        if (evidenceLine.starts_with("mutation\t0\t") &&
            evidenceLine.find("\toperand\ttransition\t" + std::to_string(producer.index) + "\t") != std::string::npos &&
            evidenceLine.find(mutationOwners) != std::string::npos)
            foundMutationOwners = true;
        else if (evidenceLine.starts_with("evidence\t0\t") &&
            evidenceLine.find("\tconnection\tafter\t") != std::string::npos &&
            evidenceLine.find("fallback_value_owner") != std::string::npos &&
            evidenceLine.find("\"supporting_node_id\":" + std::to_string(sources[1])) != std::string::npos &&
            evidenceLine.find("\"value_id\":" + std::to_string(inputs[1].index)) != std::string::npos &&
            evidenceLine.find("\"operation_id\":" + std::to_string(producer.index)) != std::string::npos &&
            evidenceLine.find("\"value_definition_operation_id\":" + std::to_string(inputDefinition.index)) != std::string::npos &&
            evidenceLine.find("\"operand_index\":0") != std::string::npos &&
            evidenceLine.find("\"mutation_id\":1") != std::string::npos &&
            evidenceLine.find("\"mutation_match\":\"exact_consumer_operand_value\"") != std::string::npos)
            foundConnectionEvidence = true;
    const auto after = ::wolvrix::lib::transform::semanticConnections(graph);
    require(exchange.finished() && foundConnectionEvidence && foundMutationOwners &&
            after.complete && after.connections.size() == 1 &&
            after.connections.front().source == sources[1] && after.connections.front().target == target &&
            graph.semanticNodeOperations(sharedOwners[0]) == std::vector<OperationId>{producer} &&
            graph.semanticNodeOperations(sharedOwners[1]) == std::vector<OperationId>{producer},
            "shared resultful edits lost membership or the actual consumer connection");
    valid(graph);
    require(graph.validateUseLists().empty(), "shared resultful edits corrupted physical use lists");
}

void testPublicExchangeTransitiveOwnershipMutation() {
    const auto output = std::filesystem::path(WOLVRIX_SEMANTIC_ARTIFACT_DIR) / "public-exchange-transitive-ownership";
    Design design;
    auto& graph = design.createGraph("TransitiveOwnership");
    auto& tree = graph.getOrCreateSemanticTree("unit", "circuit", "TransitiveOwnership");
    const auto input = graph.createTemporaryValue(1, false);
    const auto unused = graph.createTemporaryValue(1, false);
    const auto source = graph.addSemanticNode({0, tree.root(), "source", {}, {input}});
    const auto competing = graph.addSemanticNode({0, tree.root(), "competing", {}, {unused}});
    const auto implementation = graph.addSemanticNode({0, tree.root(), "implementation", {}, {}});
    const auto intermediate = graph.createTemporaryValue(1, false);
    const auto producer = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::bitNot);
    graph.addOperand(producer, input);
    graph.addResult(producer, intermediate);
    graph.setOpSemanticIds(producer, {&implementation, 1});
    const auto addConsumer = [&](std::string name, ValueId operand) {
        const auto value = graph.createTemporaryValue(1, false);
        const auto operation = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::bitNot);
        graph.addOperand(operation, operand);
        graph.addResult(operation, value);
        return std::pair{graph.addSemanticNode({0, tree.root(), std::move(name), {operation}, {value}}), operation};
    };
    const auto [fallbackTarget, fallbackOp] = addConsumer("fallback", intermediate);
    const auto [exactTarget, exactOp] = addConsumer("exact", input);
    graph.addSemanticBoundaryUse({source, exactTarget, input, exactOp, 0, "data"});
    ::wolvrix::lib::transform::SemanticExchangeOptions options;
    options.directory = output;
    ::wolvrix::lib::transform::SemanticNodeExchange exchange(graph, options);
    exchange.begin("owner-edit", "make-transitive-fallback-ambiguous");
    const std::array owners{source, competing};
    graph.setValueSemanticIds(input, owners);
    exchange.commit();
    const auto ambiguous = ::wolvrix::lib::transform::semanticConnections(graph, {&fallbackTarget, 1});
    require(!ambiguous.complete && ambiguous.connections.size() == 1 &&
            ambiguous.connections.front().candidates == std::vector<SemanticId>{source, competing},
            "transitive ownership mutation did not expose both fallback candidates");
    exchange.begin("owner-edit", "resolve-transitive-fallback-to-new-owner");
    graph.setValueSemanticIds(input, {&competing, 1});
    exchange.commitFinal();
    exchange.finish("after-transitive-ownership-edit");
    const auto after = ::wolvrix::lib::transform::semanticConnections(graph);
    require(exchange.finished() && after.complete && after.connections.size() == 2 &&
            std::any_of(after.connections.begin(), after.connections.end(), [&](const auto& edge) {
                return edge.source == competing && edge.target == fallbackTarget;
            }) && std::any_of(after.connections.begin(), after.connections.end(), [&](const auto& edge) {
                return edge.source == source && edge.target == exactTarget;
            }), "ownership edits lost a transitive reader or changed an exact native boundary");
    valid(graph);
    require(graph.validateUseLists().empty(), "ownership edits corrupted physical use lists");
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
        const auto operation = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::bitXor);
        graph.addOperand(operation, lhs);
        graph.addOperand(operation, rhs);
        graph.addResult(operation, result);
        return graph.addSemanticNode({0, tree.root(), std::move(name), {operation}, {result}});
    };
    const auto firstTarget = addTarget("ambiguous", ambiguousInput, secondInput);
    const auto secondTarget = addTarget("resolved", firstInput, secondInput);
    const auto retired = graph.addSemanticNode({0, tree.root(), "retired", {}, {}});
    graph.eraseSemanticNode(retired);
    const auto complete = ::wolvrix::lib::transform::semanticConnections(graph);
    require(!complete.complete && complete.connections.size() == 4 &&
            std::count_if(complete.connections.begin(), complete.connections.end(), [&](const auto& edge) {
                return !edge.resolved() && edge.target == firstTarget &&
                    edge.candidates == std::vector<SemanticId>{firstSource, secondSource};
            }) == 1,
            "target-selection fixture lost its native ambiguous dependency");
    const std::array ordered{firstTarget, secondTarget};
    const std::array reordered{secondTarget, firstTarget, secondTarget, retired, firstTarget};
    const auto selected = ::wolvrix::lib::transform::semanticConnections(graph, ordered);
    const auto repeated = ::wolvrix::lib::transform::semanticConnections(graph, reordered);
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
        const auto operation = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::bitXor);
        graph.addOperand(operation, inputs[selections[index][0]]);
        graph.addOperand(operation, inputs[selections[index][1]]);
        const auto result = graph.createTemporaryValue(1, false);
        graph.addResult(operation, result);
        graph.addSemanticNode({0, tree.root(), "target" + std::to_string(index), {operation}, {result}});
        operations.push_back(operation);
    }
    ::wolvrix::lib::transform::SemanticExchangeOptions options;
    options.directory = output;
    ::wolvrix::lib::transform::SemanticNodeExchange exchange(graph, options);
    exchange.begin("rewire", "defer-indexes-with-multiple-incoming-edges");
    graph.replaceOperand(operations[1], 0, inputs[0]);
    exchange.commitFinal();
    // Resuming must rebuild sorted incoming buckets from the unordered cache.
    exchange.begin("rewire", "rebuild-indexes-and-change-two-targets");
    graph.replaceOperand(operations[0], 0, inputs[1]);
    graph.replaceOperand(operations[1], 1, inputs[0]);
    exchange.commit();
    exchange.finish("after-rewire");
    const auto actual = ::wolvrix::lib::transform::semanticConnections(graph);
    require(exchange.finished() && actual.complete && actual.connections.size() == 5,
            "resumed multi-target exchange did not deduplicate the final native dependencies");
    ::wolvrix::lib::transform::writeSemanticSnapshot(graph, output / "actual", "", "after-rewire");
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
    const auto consumer = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::bitNot);
    graph.addOperand(consumer, inputs[0]);
    graph.addResult(consumer, result);
    const std::array sources{
        graph.addSemanticNode({0, tree.root(), "first", {}, {inputs[0]}}),
        graph.addSemanticNode({0, tree.root(), "second", {}, {inputs[1]}})};
    const auto target = graph.addSemanticNode({0, tree.root(), "target", {consumer}, {result}});
    ::wolvrix::lib::transform::SemanticExchangeOptions options;
    options.directory = output;
    ::wolvrix::lib::transform::SemanticNodeExchange exchange(graph, options);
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
    const auto actual = ::wolvrix::lib::transform::semanticConnections(graph);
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
    ::wolvrix::lib::transform::SemanticNodeExchange cached(graph, options);
    cached.finish("after-rewire");
    std::ifstream cachedStream(options.directory / "after.connections.tsv");
    const std::string cachedInventory((std::istreambuf_iterator<char>(cachedStream)), std::istreambuf_iterator<char>());
    require(inventory.substr(inventory.find("#footer\t")) ==
                cachedInventory.substr(cachedInventory.find("#footer\t")),
            "cached resolved connection coverage differs from native verification");
    valid(graph);
}

void testPublicExchangeRemovalFromNewNode() {
    const auto output = std::filesystem::path(WOLVRIX_SEMANTIC_ARTIFACT_DIR) / "public-exchange-new-node-removal";
    Design design;
    auto& graph = design.createGraph("NewNodeRemoval");
    auto& tree = graph.getOrCreateSemanticTree("unit", "circuit", "NewNodeRemoval");
    const auto input = graph.createTemporaryValue(1, false);
    const auto dead = graph.createTemporaryValue(1, false);
    const auto operation = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::bitNot);
    graph.addOperand(operation, input);
    graph.addResult(operation, dead);
    const auto original = graph.addSemanticNode({0, tree.root(), "original", {operation}, {input}});

    ::wolvrix::lib::transform::SemanticExchangeOptions options;
    options.directory = output;
    options.pass = "split-static-array";
    ::wolvrix::lib::transform::SemanticNodeExchange exchange(graph, options);
    exchange.begin("split", "remove-replaced-operation");
    const auto introduced = graph.addSemanticNode({0, tree.root(), "introduced", {operation}, {input}});
    const auto temporary = graph.addSemanticNode({0, tree.root(), "temporary-member", {}, {}});
    const std::array<int64_t, 1> first{0}, second{1};
    exchange.lineage(original, introduced, first);
    exchange.lineage(original, temporary, second);
    graph.eraseSemanticNode(temporary);
    require(graph.eraseOp(operation) && graph.eraseValue(dead), "could not remove the replaced operation");
    exchange.commitFinal();
    exchange.finish("after-split");
    require(tree.contains(original) && tree.contains(introduced), "retired operation unexpectedly erased a Node");

    std::ifstream journal(output / "evolution.tsv");
    const std::string contents{std::istreambuf_iterator<char>(journal), {}};
    require(contents.find("\"replayComplete\":true") != std::string::npos &&
            contents.find("introduced") != std::string::npos &&
            contents.find("temporary-member") == std::string::npos &&
            contents.find("\"operation_removal_count\":1") != std::string::npos,
            "trace lost the introduced Node or the existing owner's operation-removal decision");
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
    const auto operation = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::bitNot);
    graph.addOperand(operation, input);
    graph.addResult(operation, result);
    const auto target = graph.addSemanticNode({0, tree.root(), "deleted-target", {operation}, {result}});
    const auto before = ::wolvrix::lib::transform::semanticConnections(graph);
    require(tree.size() == 1 && before.connections.size() == 1 &&
            !before.connections.front().resolved() && before.connections.front().target == target &&
            before.connections.front().reason == "missing-native-input-boundary",
            "deleted-fallback fixture lacks an unowned input reader");
    ::wolvrix::lib::transform::SemanticExchangeOptions options;
    options.directory = output;
    ::wolvrix::lib::transform::SemanticNodeExchange exchange(graph, options);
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
    const auto actual = ::wolvrix::lib::transform::semanticConnections(graph);
    require(exchange.finished() && tree.nodeIds() == std::vector<SemanticId>{source} &&
            graph.semanticNodeAnchors(source) == std::vector<ValueId>{input} &&
            actual.complete && actual.connections.empty(),
            "deleted fallback reader leaked into the next transaction's graph");
    ::wolvrix::lib::transform::writeSemanticSnapshot(graph, output / "actual", "", "after-replacement");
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

void testPublicExchangeLivenessCommitFailure() {
    const auto output = std::filesystem::path(WOLVRIX_SEMANTIC_ARTIFACT_DIR) /
        "public-exchange-liveness-commit-failure";
    Design design;
    auto& graph = design.createGraph("LivenessCommitFailure");
    auto& tree = graph.getOrCreateSemanticTree("unit", "circuit", graph.symbol());
    const auto value = graph.createTemporaryValue(1, false);
    const auto constant = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::constant);
    graph.setAttr(constant, "constValue", std::string("0"));
    graph.addResult(constant, value);
    graph.bindOutputPort("output", value);
    const auto node = graph.addSemanticNode({0, tree.root(), "output", {constant}, {value}});
    ::wolvrix::lib::transform::SemanticExchangeOptions options;
    options.directory = output;
    options.pass = "dead-code-elim";
    ::wolvrix::lib::transform::SemanticNodeExchange exchange(graph, options);
    exchange.begin("dead-code-elim", "force-native-evidence-write-failure");
    exchange.livenessRoot({SemanticLivenessRootKind::OutputPort, value.index, value.generation});
    graph.renameSemanticNode(node, "renamed-output");
    const auto pending = output / ".liveness.pending";
    require(std::filesystem::create_directory(pending), "could not inject liveness spool open failure");
    bool commitRejected = false;
    try { exchange.commitFinal(); }
    catch (const std::runtime_error&) { commitRejected = true; }
    require(commitRejected, "native evidence write failure did not reject the commit");
    exchange.abort();
    bool beginRejected = false;
    try { exchange.begin("dead-code-elim", "resume-after-failed-evidence-commit"); }
    catch (const std::logic_error&) { beginRejected = true; }
    bool finishRejected = false;
    try { exchange.finish("after-failed-commit"); }
    catch (const std::logic_error&) { finishRejected = true; }
    require(beginRejected && finishRejected && !exchange.finished() &&
            !std::filesystem::exists(output / "evolution.tsv"),
            "failed evidence commit published a complete journal or allowed another transaction");
    std::filesystem::remove(pending);
    valid(graph);
}

void testPublicBoundaryAmbiguity() {
    Design design;
    auto& graph = design.createGraph("Ambiguous");
    auto& tree = graph.getOrCreateSemanticTree("unit", "circuit", "Ambiguous");
    const auto shared = graph.createTemporaryValue(1, false);
    const auto result = graph.createTemporaryValue(1, false);
    const auto op = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::bitNot);
    graph.addOperand(op, shared); graph.addResult(op, result);
    const auto first = graph.addSemanticNode({0, tree.root(), "a", {}, {shared}});
    const auto second = graph.addSemanticNode({0, tree.root(), "b", {}, {shared}});
    const auto sink = graph.addSemanticNode({0, tree.root(), "out", {op}, {result}});
    auto snapshot = ::wolvrix::lib::transform::semanticConnections(graph, {&sink, 1});
    require(!snapshot.complete && snapshot.connections.size() == 1 && !snapshot.connections.front().resolved() &&
            snapshot.connections.front().candidates == std::vector<SemanticId>{first, second},
            "shared anchor fabricated a resolved source");
    graph.addSemanticBoundaryUse({first, sink, shared, op, 0, "data"});
    snapshot = ::wolvrix::lib::transform::semanticConnections(graph, {&sink, 1});
    require(snapshot.complete && snapshot.connections.size() == 1 && snapshot.connections.front().source == first,
            "exact native use evidence did not disambiguate shared anchor");
}

void testPublicSelfBoundary() {
    Design design;
    auto& graph = design.createGraph("SelfBoundary");
    auto& tree = graph.getOrCreateSemanticTree("unit", "circuit", "SelfBoundary");
    const auto input = graph.createTemporaryValue(8, false);
    const auto value = graph.createTemporaryValue(8, false);
    const auto producer = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::assign);
    graph.addOperand(producer, input); graph.addResult(producer, value);
    const auto writer = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::registerWritePort);
    graph.addOperand(writer, value);
    const auto source = graph.addSemanticNode({0, tree.root(), "input", {}, {input}});
    const auto target = graph.addSemanticNode({0, tree.root(), "state$NEXT", {producer, writer}, {value}});
    graph.addSemanticNode({0, tree.root(), "peer$NEXT", {}, {value}});
    graph.addSemanticBoundaryUse({source, target, input, producer, 0, "data"});
    auto snapshot = ::wolvrix::lib::transform::semanticConnections(graph, {&target, 1});
    require(snapshot.complete && snapshot.connections.size() == 1 &&
            snapshot.connections.front().source == source && snapshot.connections.front().target == target,
            "writer consuming its own shared anchor fabricated a dependency on another owner");
    // A true source-language self reference has exact native use evidence.
    graph.addSemanticBoundaryUse({target, target, value, writer, 0, "data"});
    snapshot = ::wolvrix::lib::transform::semanticConnections(graph, {&target, 1});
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
    const auto read = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::registerReadArrayPort);
    graph.addOperand(read, index); graph.addResult(read, selected);
    const auto combine = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::bitXor);
    graph.addOperand(combine, selected); graph.addOperand(combine, input); graph.addResult(combine, result);
    const auto current = graph.addSemanticNode({0, tree.root(), "state", {}, {state}});
    const auto indexNode = graph.addSemanticNode({0, tree.root(), "index", {}, {index}});
    const auto source = graph.addSemanticNode({0, tree.root(), "input", {}, {input}});
    const auto target = graph.addSemanticNode({0, tree.root(), "out", {read, combine}, {result}});
    graph.addSemanticBoundaryUse({current, target, selected, read, std::numeric_limits<uint32_t>::max(), "data"});
    graph.addSemanticBoundaryUse({source, target, input, combine, 1, "data"});
    const auto snapshot = ::wolvrix::lib::transform::semanticConnections(graph, {&target, 1});
    require(snapshot.complete && snapshot.connections.size() == 3 &&
            std::any_of(snapshot.connections.begin(), snapshot.connections.end(), [&](const auto& edge) {
                return edge.source == current && edge.target == target;
            }), "nested state-read result lost its native producer boundary");
    require(std::any_of(snapshot.connections.begin(), snapshot.connections.end(), [&](const auto& edge) {
                return edge.source == indexNode;
            }), "nested state-read lost its actual index dependency");
    // An exact consumer use takes priority over producer-level provenance.
    graph.addSemanticBoundaryUse({source, target, selected, combine, 0, "data"});
    const auto exact = ::wolvrix::lib::transform::semanticConnections(graph, {&target, 1});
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
    const auto external = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::blackbox);
    graph.addOperand(external, firstInput); graph.addOperand(external, secondInput);
    graph.addResult(external, firstOutput); graph.addResult(external, secondOutput);
    graph.addSemanticNode({0, tree.root(), "x", {external}, {firstOutput}});
    graph.addSemanticNode({0, tree.root(), "y", {external}, {secondOutput}});
    const auto snapshot = ::wolvrix::lib::transform::semanticConnections(graph);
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
    const auto op = missing.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::bitNot);
    missing.addOperand(op, unowned); missing.addResult(op, result);
    missing.addSemanticNode({0, missingTree.root(), "out", {op}, {result}});
    const auto incomplete = ::wolvrix::lib::transform::semanticConnections(missing);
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
    const auto op = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::bitNot);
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
        const auto operation = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::bitNot);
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

void testPublicLivenessBinarySpoolLifecycle() {
    const auto output = std::filesystem::path(WOLVRIX_SEMANTIC_ARTIFACT_DIR) / "public-liveness-spool";
    Design design;
    auto& graph = design.createGraph("LivenessSpool");
    auto& tree = graph.getOrCreateSemanticTree("unit", "circuit", "LivenessSpool");
    const auto input = graph.createTemporaryValue(1, false);
    const auto result = graph.createTemporaryValue(1, false);
    const auto assign = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::assign);
    graph.addOperand(assign, input);
    graph.addResult(assign, result);
    graph.bindInputPort("in", input);
    graph.bindOutputPort("out", result);
    const auto source = graph.addSemanticNode({0, tree.root(), "source", {}, {input}});
    const auto target = graph.addSemanticNode({0, tree.root(), "target", {assign}, {}});
    ::wolvrix::lib::transform::SemanticExchangeOptions options;
    options.directory = output;
    options.pass = "dead-code-elim";
    ::wolvrix::lib::transform::SemanticNodeExchange exchange(graph, options);
    SemanticBinding binding;
    binding.semantic = source;
    binding.sourceWidth = 0;
    binding.shape = {0};
    binding.shapeFieldDepths = {0};
    binding.projection = {-1};
    constexpr uint64_t crossing = 16385;
    exchange.begin("dead-code-elim", "capture-rooted-facts");
    exchange.livenessRoot({SemanticLivenessRootKind::OutputPort, result.index, result.generation});
    for (uint64_t index = 0; index < crossing; ++index)
        exchange.livenessEdge({SemanticLivenessEdgeKind::OperationOperand, assign.index, assign.generation,
            input.index, input.generation, 0});
    exchange.livenessBinding(binding);
    std::array residualOwners{target};
    exchange.livenessResidual({assign, residualOwners});
    // The observer owns the captured variable-length metadata.
    binding.shape = {999};
    residualOwners[0] = source;
    exchange.commitFinal();
    const auto pending = output / ".liveness.pending";
    const auto committedBytes = std::filesystem::file_size(pending);
    require(committedBytes == (crossing + 3) * 40,
            "liveness pass commit did not flush complete compact records");
    for (const auto abortedCount : {uint64_t{1}, crossing}) {
        exchange.begin("dead-code-elim", "abort-liveness-facts");
        for (uint64_t index = 0; index < abortedCount; ++index)
            exchange.livenessEdge({SemanticLivenessEdgeKind::StateFamily, 999, 0, 998, 0,
                {}, "aborted-storage"});
        binding.sourceWidth = -123;
        exchange.livenessBinding(binding);
        exchange.livenessResidual({assign, graph.opSemanticIds(assign)});
        exchange.abort();
        require(std::filesystem::file_size(pending) == committedBytes,
                "liveness abort failed to truncate flushed records or discard buffered records");
    }
    exchange.begin("dead-code-elim", "capture-final-facts");
    exchange.livenessStart({SemanticLivenessStartKind::OwnedOperation, target,
        assign.index, assign.generation, 1});
    exchange.livenessBoundary({source, target, input, assign, 0, "data"});
    binding.sourceWidth = 0;
    binding.shape = {0, 2};
    exchange.livenessBinding(binding);
    exchange.livenessStart({SemanticLivenessStartKind::Anchor, source, input.index, input.generation});
    exchange.livenessStart({SemanticLivenessStartKind::Unresolved, source});
    exchange.decision(target, "retain", "residual:binary_spool", {}, {}, {}, {0, assign.index, 0});
    exchange.commit();
    exchange.finish("post-dead-code-elim");
    require(!std::filesystem::exists(pending), "finished liveness spool was not removed");
    std::ifstream evolution(output / "evolution.tsv");
    std::string line;
    uint64_t records = 0;
    bool firstBinding = false, finalBinding = false, membership = false, boundary = false, residual = false;
    while (std::getline(evolution, line)) {
        require(line.find("aborted-storage") == std::string::npos && line.find("-123") == std::string::npos &&
                line.find("[999]") == std::string::npos, "aborted or mutated binding facts leaked into export");
        if (!line.starts_with("provenance\t")) continue;
        ++records;
        require(line.starts_with("provenance\t0\t" + std::to_string(records + 1) + "\t") &&
                line.find("\tliveness\tbefore\t" + std::to_string(records) + "\t") != std::string::npos,
                "compact liveness export lost record IDs or contiguous ordinals");
        firstBinding = firstBinding || line.find("\"shape\":[0],") != std::string::npos;
        finalBinding = finalBinding || line.find("\"shape\":[0,2],") != std::string::npos;
        membership = membership || line.find("\"owner_count\":1") != std::string::npos;
        boundary = boundary || line.find("\"boundary\":{\"source\":" + std::to_string(source)) != std::string::npos;
        residual = residual || line.find("\"owner_ids\":[" + std::to_string(target) +
            "],\"ordinary_retained_owner_count\":0,\"retention_rule\":\"preserve_original_owner_set\"") != std::string::npos;
    }
    require(records == crossing + 8 && firstBinding && finalBinding && membership && boundary && residual,
            "compact liveness export lost committed records, snapshots, boundary facts or residual owners");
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
        testForwardMembershipDiagnostics();
        testInvalidForwardMemberDiagnostics();
        testNodeEdits();
        testNativeNodeTrace();
        testNativeErasePreflight();
        testPublicSemanticExchange();
        testPublicExchangeOwnerMutationRecomputesConsumers();
        testPublicExchangeCandidatePrunedByNodeDeletion();
        testPublicExchangeCandidatePrunedByNodeDeletion(true);
        testPublicExchangeDecisionCapture();
        testPublicExchangeRetiredBoundaryExposesDependency();
        testPublicExchangeRetiredBoundaryExposesSameUse();
        testPublicExchangePrunedOperandBoundary();
        testPublicExchangePrunedOperandBoundarySelection();
        testPublicExchangePrunedOperandBoundaryPath();
        testPublicExchangeDeadAnchorCone();
        testPublicExchangeFailedOperationErase();
        testPublicExchangeDeadAnchorFactRemap();
        testPublicExchangeSharedResultfulEdits();
        testPublicExchangeTransitiveOwnershipMutation();
        testPublicConnectionTargetSelection();
        testPublicExchangeRebuiltIncomingBuckets();
        testPublicExchangeTransactionLifecycle();
        testPublicExchangeRemovalFromNewNode();
        testPublicExchangeDeletedFallbackTarget();
        testPublicExchangeLivenessCommitFailure();
        testPublicBoundaryAmbiguity();
        testPublicSelfBoundary();
        testPublicNestedReadBoundary();
        testPublicExternalBoundary();
        testNativeBoundaryLifecycle();
        testNativeBoundaryIndexHighFanoutRemoval();
        testPublicLivenessBinarySpoolLifecycle();
        std::cout << "semantic tree tests passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
