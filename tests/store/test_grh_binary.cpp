#include "core/grh_binary.hpp"
#include "core/load.hpp"
#include "core/store.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"

#include <array>
#include <filesystem>
#include <iostream>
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

} // namespace

int main()
{
    try {
        auto source = makeDesign();
        const auto encoded = binary::serializeDesignBinary(source);
        check(binary::isBinaryGrh(encoded), "GRHB signature was not recognized");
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
        source.findGraph("z_top")->getOrCreateSemanticTree("unit", "z_top", "z_top");
        rejects([&] { binary::serializeDesignBinary(source); }, "semantic ownership was silently dropped");
    } catch (const std::exception &error) {
        std::cerr << "store-grh-binary: " << error.what() << '\n';
        return 1;
    }
}
