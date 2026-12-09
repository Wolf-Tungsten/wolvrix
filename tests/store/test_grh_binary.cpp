#include "core/grh_binary.hpp"
#include "core/load.hpp"
#include "core/store.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"

#include <algorithm>
#include <array>
#include <filesystem>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using namespace wolvrix::lib::core;
namespace grh = wolvrix::lib::dialect::grh;
namespace op = wolvrix::lib::dialect::grh::op;
namespace binary = wolvrix::lib::store;

void check(bool condition, std::string_view message)
{
    if (!condition) {
        throw std::runtime_error(std::string(message));
    }
}

std::string json(const Design &design)
{
    StoreOptions options;
    options.emitDefUsers = true;
    options.emitSourceLocations = true;
    auto result = StoreJson().storeToString(design, options);
    check(result.has_value(), "JSON store failed");
    return std::move(*result);
}

template <typename Action>
void rejects(Action action, std::string_view message)
{
    try {
        action();
    } catch (const std::exception &) {
        return;
    }
    throw std::runtime_error(std::string(message));
}

Design makeDesign()
{
    Design design;
    auto &graph = design.createGraph("z_top");
    design.createGraph("a_other");
    design.markAsTop("z_top");
    design.registerGraphAlias("top_alias", graph);
    design.addDeclaredSymbol(design.internSymbol("design_decl"));
    graph.addDeclaredSymbol(graph.internSymbol("graph_decl"));
    const auto group = graph.addGenerateGroup(graph.internSymbol("scope"), graph.internSymbol("group"));
    graph.addGenerateGroupSymbol(group, graph.internSymbol("member"));
    graph.setMetadata("metadata", std::vector<std::string>{"a", "b"});

    constexpr std::array<int64_t, 2> shape{2, 3};
    const auto input = graph.createValue(graph.internSymbol("source"), 24, true, ValueType::Logic,
                                         shape, LogicDomain::TwoState);
    const auto middle = graph.createTemporaryValue(24, true, ValueType::Logic, shape, LogicDomain::TwoState);
    const auto output = graph.createValue(graph.internSymbol("result"), 24, true, ValueType::Logic,
                                          shape, LogicDomain::TwoState);
    graph.bindInputPort("in", input);
    graph.bindOutputPort("out", output);
    const auto last = graph.createOperation(op::assign, graph.internSymbol("forward_consumer"));
    graph.addOperand(last, middle);
    graph.addResult(last, output);
    const auto first = graph.createTemporaryOperation(op::assign);
    graph.addOperand(first, input);
    graph.addResult(first, middle);

    graph.setAttr(first, "a_bool", true);
    graph.setAttr(first, "b_int", int64_t{-51});
    graph.setAttr(first, "c_double", -3.25);
    graph.setAttr(first, "d_string", std::string("a\0b", 3));
    graph.setAttr(first, "e_bools", std::vector<bool>{true, false, true, true, false, false, false, true, true});
    graph.setAttr(first, "f_ints", std::vector<int64_t>{-2, 0, 42});
    graph.setAttr(first, "g_doubles", std::vector<double>{0.125, -17.5});
    graph.setAttr(first, "h_strings", std::vector<std::string>{"", "scope", "scope"});
    const SrcLoc location{"fixture.sv", 7, 2, 7, 18, "sv", "ingest", "assign"};
    graph.setOpSrcLoc(first, location);
    graph.setValueSrcLoc(middle, location);

    const auto declaration = graph.createOperation(op::registerDecl, graph.internSymbol("memory"));
    grh::setStateLogicalType(graph, declaration, graph.valueLogicalType(input));
    grh::InitStep fill;
    fill.kind = grh::InitKind::Fill;
    fill.start = 1;
    fill.count = 3;
    fill.value = "4'hc";
    grh::setStateInitSpec(graph, declaration, {fill});
    return design;
}

void testSemanticRoundTrip()
{
    auto source = makeDesign();
    auto &graph = *source.findGraph("z_top");
    auto &tree = graph.getOrCreateSemanticTree("design.fir", "Example", "Top");
    tree.importPath(11, tree.root(), "bundle");
    tree.importPath(5, 11, "lane");
    tree.importNode(2, tree.root(), "port");
    tree.importNode(8, 5, "leaf");
    tree.importNode(13, tree.root(), "storage");
    tree.importNode(15, tree.root(), "empty");
    const auto retiredPath = tree.addPath(tree.root(), "temporary");
    tree.pruneEmptyPaths();
    tree.setNextNodeId(24);

    const auto input = graph.inputPortValue("in");
    const auto consumer = graph.findOperation("forward_consumer");
    const auto memory = graph.findOperation("memory");
    const auto removedValue = graph.createTemporaryValue(4, false);
    const auto anchor = graph.createTemporaryValue(4, false);
    const auto removedOp = graph.createTemporaryOperation(op::constant);
    const auto producer = graph.createTemporaryOperation(op::constant);
    graph.addResult(producer, anchor);
    graph.setAttr(producer, "constValue", std::string("4'd3"));
    check(graph.eraseValue(removedValue) && graph.eraseOp(removedOp), "failed to create physical ID holes");
    graph.setValueSemanticIds(input, std::array<SemanticId, 1>{2});
    graph.setValueSemanticIds(anchor, std::array<SemanticId, 2>{8, 2});
    graph.setOpSemanticIds(producer, std::array<SemanticId, 2>{8, 2});
    graph.setOpSemanticIds(consumer, std::array<SemanticId, 1>{8});
    graph.setOpSemanticIds(memory, std::array<SemanticId, 1>{13});
    const auto operand = graph.opOperands(consumer).front();
    graph.addSemanticBoundaryUse({2, 8, operand, consumer, 0, "checkpoint-evidence"});
    graph.addSemanticBoundaryUse({13, 8, {}, {}, std::numeric_limits<uint32_t>::max(), "storage"});
    const auto alias = graph.createTemporaryValue(4, false);
    const auto noOperand = std::numeric_limits<uint32_t>::max();
    graph.addSemanticBoundaryUse({2, 8, alias, {}, noOperand, "redirected"});
    graph.addSemanticBoundaryUse({2, 8, anchor, {}, noOperand, "redirected"});
    graph.replaceAllUses(alias, anchor);
    check(graph.eraseValue(alias), "failed to remove redirected alias");
    graph.addSemanticBinding({.semantic = 8, .role = SemanticBindingRole::Value,
        .value = anchor, .operation = producer, .projection = {1, 2}, .shape = {2, 3},
        .shapeFieldDepths = {0, 1}, .sourceWidth = 8, .sourceSigned = true,
        .sourceBitOffset = 2, .sourceBitWidth = 4});
    graph.addSemanticBinding({.semantic = 2, .role = SemanticBindingRole::Value, .value = input,
        .shape = {2, 3}, .sourceWidth = 4, .sourceSigned = true});
    graph.addSemanticBinding({.semantic = 13, .role = SemanticBindingRole::MemoryStorage,
        .operation = memory, .shape = {2, 3}, .sourceWidth = 4});
    graph.addSemanticBinding({.semantic = 15, .role = SemanticBindingRole::Value, .sourceWidth = 0});

    auto &flat = source.createGraph("flat").getOrCreateSemanticTree("other.fir", "Example", "Flat");
    const auto path = flat.addPath(flat.root(), "bus.port");
    const auto flatNode = flat.addNode(path, "flag[0]");
    flat.flatten();
    source.createGraph("empty").getOrCreateSemanticTree("unit", "Example", "Empty");
    check(graph.validateSemanticTree().empty() && graph.validateSemanticBindings().empty(),
          "invalid semantic fixture");

    const auto encoded = binary::serializeDesignBinary(source);
    check(encoded[8] == 3, "semantic design did not use GRHB v3");
    auto loaded = binary::deserializeDesignBinary(encoded);
    check(json(loaded) == json(source), "semantic member, path or boundary changed canonical JSON");
    check(binary::serializeDesignBinary(loaded) == encoded, "semantic checkpoint reserialization changed bytes");
    const auto &after = *loaded.findGraph("z_top");
    const auto &afterTree = *after.semanticTree();
    check(afterTree.pathEntry(5).parent == 11 && !afterTree.pathContains(6) && afterTree.nextNodeId() == 24 &&
          !afterTree.pathContains(retiredPath) && afterTree.pathCapacity() == retiredPath + 1,
          "sparse Path or Node identity changed");
    const auto orderedOwners = std::array<SemanticId, 2>{8, 2};
    const auto loadedAnchor = after.values().back();
    const auto loadedProducer = after.operations().back();
    check(std::ranges::equal(after.valueSemanticIds(loadedAnchor), orderedOwners) &&
          std::ranges::equal(after.opSemanticIds(loadedProducer), orderedOwners), "owner ordering changed");
    check(loadedAnchor.index != anchor.index && loadedProducer.index != producer.index,
          "test did not exercise dense entity remapping");
    auto expected = std::vector(graph.semanticBindings().begin(), graph.semanticBindings().end());
    expected[0].value = loadedAnchor;
    expected[0].operation = loadedProducer;
    expected[1].value = after.inputPortValue("in");
    expected[2].operation = after.findOperation("memory");
    check(std::ranges::equal(after.semanticBindings(), expected), "exact source endpoint rejoin changed bindings");
    const auto uses = after.semanticBoundaryUsesForNode(8);
    check(uses.size() == 4 && uses[2] == uses[3] && uses[2].value == loadedAnchor,
          "redirected boundary evidence changed");
    check(after.validateSemanticTree().empty() && after.validateSemanticBindings().empty(),
          "restored graph failed semantic validation");
    const auto &afterFlat = *loaded.findGraph("flat")->semanticTree();
    check(afterFlat.namesFlattened() && afterFlat.name(flatNode) == "bus\\.port.flag\\[0\\]", "flat name changed");
    check(!loaded.findGraph("a_other")->semanticTree() && loaded.findGraph("empty")->semanticTree()->size() == 0,
          "mixed graph records lost the distinction between an absent and empty tree");

    for (std::size_t prefix = 0; prefix < encoded.size(); ++prefix) {
        rejects([&] { binary::deserializeDesignBinary(std::string_view(encoded).substr(0, prefix)); },
                "truncated semantic checkpoint was accepted");
    }
    auto cycle = encoded;
    const auto pathParent = cycle.find("bundle") + std::string_view("bundle").size();
    check(pathParent < cycle.size() && cycle[pathParent] == 1, "could not locate Path parent in test checkpoint");
    cycle[pathParent] = 5;
    rejects([&] { binary::deserializeDesignBinary(cycle); }, "semantic Path cycle was accepted");
    auto invalidRole = encoded;
    const auto role = invalidRole.find("memory-storage");
    check(role != std::string::npos, "could not locate semantic binding role in test checkpoint");
    invalidRole[role] = 'x';
    rejects([&] { binary::deserializeDesignBinary(invalidRole); }, "unknown semantic binding role was accepted");

    const auto file = std::filesystem::path(WOLF_SV_EMIT_ARTIFACT_DIR) / "store-grh-semantic-binary.grhb";
    binary::storeDesignBinaryFile(source, file);
    check(binary::serializeDesignBinary(binary::loadDesignBinaryFile(file)) == encoded,
          "semantic binary file path changed the checkpoint");
}

} // namespace

int main()
{
    try {
        auto source = makeDesign();
        const auto encoded = binary::serializeDesignBinary(source);
        check(binary::isBinaryGrh(encoded), "GRHB signature was not recognized");
        check(encoded[8] == 2, "plain design changed its GRHB v2 representation");
        const auto loaded = binary::deserializeDesignBinary(encoded);
        check(loaded.graphOrder() == source.graphOrder(), "graph traversal changed");
        check(loaded.findGraph("top_alias") == loaded.findGraph("z_top"), "graph alias changed");
        const auto sourceJson = json(source);
        check(json(loaded) == sourceJson, "binary round trip changed canonical JSON");
        check(json(LoadJson().load(sourceJson)) == sourceJson, "JSON round trip changed canonical JSON");
        check(binary::serializeDesignBinary(loaded) == encoded, "binary reserialization changed bytes");

        const auto path = std::filesystem::path(WOLF_SV_EMIT_ARTIFACT_DIR) / "store-grh-binary.grhb";
        std::filesystem::create_directories(path.parent_path());
        binary::storeDesignBinaryFile(source, path);
        check(json(binary::loadDesignBinaryFile(path)) == sourceJson, "binary file round trip changed JSON");

        const auto *otherTop = source.findGraph("a_other");
        const std::array<const Graph *, 1> tops{otherTop};
        auto overridden = binary::deserializeDesignBinary(binary::serializeDesignBinary(source, tops));
        check(overridden.topGraphs() == std::vector<std::string>{"a_other"}, "explicit top list was lost");

        for (std::size_t prefix = 0; prefix < encoded.size(); ++prefix) {
            rejects([&] { binary::deserializeDesignBinary(std::string_view(encoded).substr(0, prefix)); },
                    "truncated checkpoint was accepted");
        }
        auto damaged = encoded;
        damaged.erase(18, 1);
        rejects([&] { binary::deserializeDesignBinary(damaged); }, "truncated body with footer was accepted");
        auto legacy = encoded;
        legacy[8] = 1;
        check(binary::isBinaryGrh(legacy), "legacy GRHB signature was not recognized");
        rejects([&] { binary::deserializeDesignBinary(legacy); }, "legacy checkpoint was accepted");
        rejects([&] { binary::deserializeDesignBinary(encoded + "extra"); }, "trailing bytes were accepted");
        testSemanticRoundTrip();
    } catch (const std::exception &error) {
        std::cerr << "store-grh-binary: " << error.what() << '\n';
        return 1;
    }
}
