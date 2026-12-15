#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "emit/system_verilog.hpp"
#include "firrtl_four_state_fixture.hpp"
#include "firrtl_grhsim_fixture.hpp"
#include "slang/numeric/SVInt.h"
#include "transform/pass_factory.hpp"
#include "transform/semantic_exchange.hpp"

namespace {
using namespace firrtl_test;

std::vector<::wolvrix::lib::core::OperationId> updates(const ::wolvrix::lib::core::Graph& graph) {
    std::vector<::wolvrix::lib::core::OperationId> result;
    for (const auto operation : graph.operations())
        if (graph.opKind(operation) == ::wolvrix::lib::dialect::grh::op::combArrayUpdate) result.push_back(operation);
    return result;
}

std::vector<int64_t> indexCounts(const ::wolvrix::lib::core::Graph& graph, ::wolvrix::lib::core::OperationId operation) {
    return std::get<std::vector<int64_t>>(*graph.getOperation(operation).attr("indexCounts"));
}

void mixedRanksAndFinalConnectivity() {
    auto result = text("array-update-mixed-ranks", R"FIR(    input base : UInt<4>[3][2]
    input other : UInt<4>[3][2]
    input rowData : UInt<4>[3]
    input i : UInt<3>
    input j : UInt<3>
    input en : UInt<1>
    input whole : UInt<1>
    input data : UInt<4>
    output out : UInt<4>[3][2]
    output first : UInt<4>
    wire w : UInt<4>[3][2]
    node observed = w[0][0]
    connect w, base
    connect w[0][1], UInt<4>(14)
    when en : connect w, other
    connect w[0][0], UInt<4>(12)
    connect w[i][j], data
    when en : connect w[i], rowData
    when whole : connect w, other
    connect w[1][2], UInt<4>(9)
    connect out, w
    connect first, observed
)FIR");
    require(result.success(), diagnostics(result));
    auto& graph = *result.design->findGraph("top");
    const auto operations = updates(graph);
    require(operations.size() == 1, "one driver did not publish one multi-update operation");
    require(indexCounts(graph, operations[0]) == std::vector<int64_t>({2, 1, 0, 2}),
            "mixed-rank update order or whole-array group was lost");
    require(count(graph, ::wolvrix::lib::dialect::grh::op::shl) == 0 && count(graph, ::wolvrix::lib::dialect::grh::op::mul) == 0,
            "dynamic array write still lowered to packed offset/shift operations");
    const auto owners = graph.opSemanticIds(operations[0]);
    require(owners.size() == 1 && graph.semanticTree()->path(owners[0]) ==
            std::vector<std::string>({"top", "w"}), "batched update has the wrong Node owner");
    require(graph.validateSemanticTree().empty(), "batched update invalidated Node membership");
    run(*result.design, std::make_unique<tx::GrhVerifyPass>());
    auto restored = roundTrip(*result.design);
    constexpr std::string_view driver = R"CPP(
#include <array>
#include <cassert>
int main() {
    GrhSIM_top model;
    model.init();
    model.base = 0x654321;
    model.other = 0x987654;
    model.rowData = 0xfed;
    model.data = 11;
    for (unsigned i = 0; i < 4; ++i) for (unsigned j = 0; j < 5; ++j)
        for (unsigned en = 0; en < 2; ++en) for (unsigned whole = 0; whole < 2; ++whole) {
            std::array<std::array<unsigned, 3>, 2> expected{{{1, 14, 3}, {4, 5, 6}}};
            if (en) expected = {{{4, 5, 6}, {7, 8, 9}}};
            expected[0][0] = 12;
            if (i < 2 && j < 3) expected[i][j] = 11;
            if (en && i < 2) expected[i] = {13, 14, 15};
            if (whole) expected = {{{4, 5, 6}, {7, 8, 9}}};
            expected[1][2] = 9;
            unsigned packed = 0;
            for (unsigned row = 0; row < 2; ++row)
                for (unsigned cell = 0; cell < 3; ++cell)
                    packed |= expected[row][cell] << (4 * (3 * row + cell));
            model.i = i;
            model.j = j;
            model.en = en;
            model.whole = whole;
            model.eval();
            assert(model.out == packed);
            assert(model.first == expected[0][0]);
        }
}
)CPP";
    const auto output = artifact("firrtl-array-update");
    simulate(*result.design, output / "mixed-ranks", driver);
    simulate(restored, output / "mixed-ranks-json", driver);
}

void staticWritesPackOnce() {
    constexpr unsigned lanes = 256;
    std::string body = "    input data : UInt<1>\n    output y : UInt<1>[" +
        std::to_string(lanes) + "]\n";
    for (unsigned i = 0; i < lanes; ++i)
        body += "    connect y[" + std::to_string(i) + "], data\n";
    auto result = text("array-update-static-writes", body);
    require(result.success(), diagnostics(result));
    const auto& graph = *result.design->findGraph("top");
    std::size_t concats = 0, operands = 0;
    for (const auto operation : graph.operations()) {
        if (graph.opKind(operation) != ::wolvrix::lib::dialect::grh::op::concat) continue;
        ++concats;
        operands += graph.opOperands(operation).size();
    }
    require(concats == 1 && operands == lanes, "static writes retained intermediate packed vectors");
    run(*result.design, std::make_unique<tx::GrhVerifyPass>());
}

void wideIndexAndSingleBatch() {
    auto wide = text("array-update-wide-index", R"FIR(    input a : UInt<4>[2]
    input i : UInt<80>
    input d : UInt<4>
    output y : UInt<4>[2]
    connect y, a
    connect y[i], d
)FIR");
    require(wide.success(), diagnostics(wide));
    auto& graph = *wide.design->findGraph("top");
    const auto operations = updates(graph);
    require(operations.size() == 1, "a single update did not use the common operation");
    const auto operands = graph.opOperands(operations[0]);
    require(graph.valueWidth(operands[2]) == 80 && !graph.valueSigned(operands[2]),
            "dynamic update truncated or signed its index");
    run(*wide.design, std::make_unique<tx::GrhVerifyPass>());

    std::string body = "    input a : UInt<4>[2]\n    input i : UInt<1>\n"
        "    input d : UInt<4>\n    output y : UInt<4>[2]\n    connect y, a\n";
    for (unsigned update = 0; update < 128; ++update) body += "    connect y[i], d\n";
    auto many = text("array-update-one-batch", body);
    require(many.success(), diagnostics(many));
    const auto& batched = *many.design->findGraph("top");
    const auto batches = updates(batched);
    require(batches.size() == 1 && indexCounts(batched, batches[0]).size() == 128,
            "consecutive updates materialized intermediate array values");
    require(batched.opOperands(batches[0]).size() == 1 + 128 * 3,
            "batched operands contain copied update prefixes");

    auto overwritten = text("array-update-whole-overwrite", R"FIR(    input a : UInt<4>[2]
    input b : UInt<4>[2]
    input i : UInt<2>
    input d : UInt<4>
    output y : UInt<4>[2]
    connect y, a
    connect y[i], d
    connect y, b
)FIR");
    require(overwritten.success(), diagnostics(overwritten));
    const auto& replaced = *overwritten.design->findGraph("top");
    require(updates(replaced).empty(), "whole overwrite retained an obsolete dynamic-write boundary");
    simulate(*overwritten.design, artifact("firrtl-array-update") / "whole-overwrite", R"CPP(
#include <cassert>
int main() {
    GrhSIM_top model;
    model.init();
    model.a = 0x21;
    model.b = 0x43;
    model.i = 0;
    model.d = 15;
    model.eval();
    assert(model.y == model.b);
}
)CPP");
}

void chirrtlLaneWriters() {
    auto result = text("array-update-mport-lane", R"FIR(    input clk : Clock
    input addr : UInt<1>
    input lane : UInt<3>
    input en : UInt<1>
    input fixed : UInt<1>
    input data : UInt<4>
    output y : UInt<4>[3]
    cmem m : UInt<4>[3][2]
    write mport w = m[addr], clk
    when en : connect w[lane], data
    when fixed : connect w[1], UInt<4>(7)
    read mport r = m[addr], clk
    connect y, r
)FIR");
    require(result.success(), diagnostics(result));
    run(*result.design, std::make_unique<tx::GrhVerifyPass>());
    auto restored = roundTrip(*result.design);
    const auto& graph = *restored.findGraph("top");
    require(updates(graph).empty(), "mport lane writes rebuilt row-shaped data or mask values");
    unsigned writerCount = 0;
    bool hasDynamicLane = false;
    for (const auto writer : graph.operations()) {
        if (!::wolvrix::lib::dialect::grh::isRegisterWritePortKind(graph.opKind(writer))) continue;
        ++writerCount;
        require(::wolvrix::lib::dialect::grh::arrayPortIndexCount(graph, writer) == 2,
                "mport writer must carry row and lane indices");
        const auto operands = graph.opOperands(writer);
        require(graph.valueWidth(operands[3]) == 4 && graph.valueShape(operands[3]).empty(),
                "mport payload must be one leaf");
        hasDynamicLane |= operands[2] == graph.inputPortValue("lane");
    }
    require(writerCount == 2 && hasDynamicLane, "mport lost its dynamic or static lane writer");
    simulate(restored, artifact("firrtl-array-update") / "mport-lane", R"CPP(
#include <cassert>
int main() {
    GrhSIM_top model;
    model.init();
    const auto cycle = [&](unsigned row, unsigned lane, bool enable, bool fixed, unsigned data) {
        model.clk = 0;
        model.addr = row;
        model.lane = lane;
        model.en = enable;
        model.fixed = fixed;
        model.data = data;
        model.eval();
        model.clk = 1;
        model.eval();
        return model.y;
    };
    assert(cycle(0, 0, true,  true,  11) == 0x07b);
    assert(cycle(0, 1, true,  true,  15) == 0x07b);
    assert(cycle(0, 2, true,  false,  6) == 0x67b);
    assert(cycle(0, 3, true,  false, 15) == 0x67b);
    assert(cycle(1, 5, true,  false, 15) == 0x000);
    assert(cycle(1, 1, true,  false, 12) == 0x0c0);
    assert(cycle(0, 0, false, false, 15) == 0x67b);
}
)CPP");
}

void systemVerilogRejectsArrayUpdate() {
    for (const bool annotations : {false, true}) {
        const auto name = std::string("array-update-conversion-") + (annotations ? "tree" : "plain");
        auto result = text(name, R"FIR(    input a : UInt<4>[2]
    input i : UInt<2>
    input d : UInt<4>
    output y : UInt<4>[2]
    connect y, a
    connect y[i], d
)FIR", ingest::FirrtlInvalidPolicy::Zero, annotations);
        require(result.success(), diagnostics(result));
        auto& design = *result.design;
        const auto& graph = *design.findGraph("top");
        require(bool(graph.semanticTree()) == annotations && updates(graph).size() == 1,
                "array-update fixture has the wrong tree/operation boundary");
        run(design, std::make_unique<tx::GrhVerifyPass>());
        const auto before = wolvrix::lib::core::StoreJson{}.storeToString(design);
        require(before.has_value(), "unsupported-consumer snapshot failed");
        {
            const auto output = artifact("firrtl-array-update") / name / "sv";
            std::filesystem::remove_all(output);
            ::wolvrix::lib::core::EmitOptions options;
            ::wolvrix::lib::core::EmitDiagnostics diagnostics;
            wolvrix::lib::emit::EmitSystemVerilog emitter(&diagnostics);
            options.outputDir = output.string();
            const auto emitted = emitter.emit(design, options);
            require(!emitted.success && emitted.artifacts.empty() && !std::filesystem::exists(output),
                    "unsupported emitter wrote an artifact before rejecting grh.combArrayUpdate");
            require(std::any_of(diagnostics.messages().begin(), diagnostics.messages().end(), [](const auto& entry) {
                return entry.message.find("emission does not support grh.combArrayUpdate") != std::string::npos;
            }), "unsupported emitter lacks the grh.combArrayUpdate diagnostic");
            require(wolvrix::lib::core::StoreJson{}.storeToString(design) == before,
                    "unsupported emitter changed the source graph");
        }
        const auto operations = updates(graph);
        auto scheduled = design.clone();
        wolvrix::lib::core::SessionStore session;
        pass(scheduled, session, "activity-schedule", {"-path", "top"});
        require(updates(*scheduled.findGraph("top")) == operations,
                "activity scheduling changed the ordinary array update identity");
        simulate(design, artifact("firrtl-array-update") / name / "grhsim", R"CPP(
#include <cassert>
int main() {
    GrhSIM_top model;
    model.init();
    model.a = 0x43;
    model.d = 12;
    for (unsigned index = 0; index < 4; ++index) {
        model.i = index;
        model.eval();
        const auto offset = index * 4;
        const auto expected = index < 2 ? (0x43 & ~(15U << offset)) | (12U << offset) : 0x43;
        assert(model.y == expected);
    }
}
)CPP");
    }
}

void unknownWritePayload() {
    auto result = text("array-update-unknown-neighbors", R"FIR(    input i : UInt<2>
    output y : UInt<24>[3]
    connect y[0], UInt<24>(1193046)
    connect y[1], UInt<24>(11259375)
    connect y[2], UInt<24>(6636321)
    invalidate y[i]
)FIR", ingest::FirrtlInvalidPolicy::Unknown);
    require(result.success(), diagnostics(result));
    run(*result.design, std::make_unique<tx::GrhVerifyPass>());
    auto restored = roundTrip(*result.design);
    constexpr std::string_view driver = R"CPP(
#include <array>
#include <cassert>
#include <cstdint>
int main() {
    GrhSIM_top model;
    model.init();
    for (unsigned index = 0; index < 4; ++index) {
        model.i = index;
        model.eval();
        std::array<std::uint64_t, 3> lanes{0x123456, 0xabcdef, 0x654321};
        if (index < lanes.size()) lanes[index] = 0;
        const decltype(model.y) expected{lanes[0] | (lanes[1] << 24) | (lanes[2] << 48), lanes[2] >> 16};
        assert(model.y == expected);
    }
}
)CPP";
    const auto output = artifact("firrtl-array-update");
    const auto base = slang::SVInt::fromString("72'h654321abcdef123456");
    for (const auto& [source, variant] : {std::pair{&*result.design, "original"},
                                          std::pair{&restored, "json"}}) {
        auto* graph = source->findGraph("top");
        require(updates(*graph).size() == 1, "unknown-write fixture lost its update operation");
        const auto operation = updates(*graph)[0];
        const auto payload = graph->valueDef(graph->opOperands(operation).back());
        require(graph->opKind(payload) == ::wolvrix::lib::dialect::grh::op::constant, "invalid write payload is not an explicit constant");
        const FourStateFixture trace(*graph);
        const auto input = graph->inputPortValue("i");
        const auto outputValue = graph->outputPortValue("y");
        require(input && outputValue, "four-state array fixture has a missing port");
        for (const bool highImpedance : {false, true}) {
            if (highImpedance) graph->setAttr(payload, "constValue", std::string("24'bz"));
            const auto unknown = highImpedance ? slang::SVInt::createFillZ(24, false)
                                               : slang::SVInt::createFillX(24, false);
            const auto name = std::string("unknown-") + variant + (highImpedance ? "-z" : "-x");
            for (unsigned index = 0; index <= 3; ++index) {
                const auto actual = trace.evaluate(outputValue, {{input, index}});
                for (int32_t lane = 0; lane < 3; ++lane) {
                    const auto low = lane * 24;
                    const auto expected = index == static_cast<unsigned>(lane) ? unknown
                                                                               : base.slice(low + 23, low);
                    require(exactlyEqual(actual.slice(low + 23, low), expected),
                            name + ": wrong bit pattern at index " + std::to_string(index) +
                                ", lane " + std::to_string(lane));
                }
            }
            // The generated model checks the corresponding two-state projection.
            simulate(*source, output / name, driver);
        }
    }
}

::wolvrix::lib::core::SemanticId semanticNode(const ::wolvrix::lib::core::Graph& graph, std::string_view suffix) {
    const auto* tree = graph.semanticTree();
    require(tree != nullptr, "split projection lost its SemanticTree");
    ::wolvrix::lib::core::SemanticId found = 0;
    for (const auto id : tree->nodeIds()) {
        const auto name = tree->name(id);
        if (name != suffix && !name.ends_with("." + std::string(suffix))) continue;
        require(found == 0, "split projection name is ambiguous");
        found = id;
    }
    return found;
}

void runPrefixPass(::wolvrix::lib::core::Design& design, std::string_view name, bool keepDeclared = false) {
    ::wolvrix::lib::core::PassManager manager;
    manager.options().keepDeclaredSymbols = keepDeclared;
    std::string error;
    auto pass = tx::makePass(name, {}, error);
    require(bool(pass), error);
    manager.addPass(std::move(pass));
    ::wolvrix::lib::core::PassDiagnostics diagnostics;
    const auto result = manager.run(design, diagnostics);
    std::string messages;
    for (const auto& diagnostic : diagnostics.messages()) messages += diagnostic.message + '\n';
    require(result.success && !diagnostics.hasError(), messages);
}

void rawIngestStaticProjectionsAndStateRanges() {
    const auto fixture = std::filesystem::path(WOLVRIX_FIRRTL_TEST_DATA_DIR) / "f30-split-projections.fir";
    std::optional<std::string> plain;
    for (const bool traced : {false, true}) {
        auto result = read(fixture);
        require(result.success(), diagnostics(result));
        auto& design = *result.design;
        runPrefixPass(design, "xmr-resolve", true);
        runPrefixPass(design, "hier-flatten", true);
        runPrefixPass(design, "comb-loop-elim");
        auto before = roundTrip(design);
        auto& graph = *design.findGraph("F30SplitProjections");
        const auto source = semanticNode(graph, "source");
        const auto alias = semanticNode(graph, "alias");
        const auto current = semanticNode(graph, "r");
        const auto next = semanticNode(graph, "r$NEXT");
        const auto wholeCurrent = semanticNode(graph, "q");
        const auto wholeNext = semanticNode(graph, "q$NEXT");
        const auto target = semanticNode(graph, "target");
        require(source && alias && current && next && wholeCurrent && wholeNext && target,
                "raw projection fixture lacks original Nodes");
        std::unique_ptr<::wolvrix::lib::transform::SemanticNodeExchange> exchange;
        if (traced) {
            ::wolvrix::lib::transform::SemanticExchangeOptions options;
            options.directory = artifact("firrtl-array-update") / "split-projections";
            options.pass = "split-static-array";
            exchange = std::make_unique<::wolvrix::lib::transform::SemanticNodeExchange>(graph, options);
        }
        runPrefixPass(design, "split-static-array");
        if (exchange) exchange->finish();
        run(design, std::make_unique<tx::GrhVerifyPass>());
        require(graph.validateSemanticTree().empty() && graph.validateUseLists().empty(),
                "raw projection split corrupted ownership or users");
        for (const auto parent : {source, alias, current, next, wholeCurrent, wholeNext})
            require(!graph.semanticTree()->contains(parent), "static view or prefix register parent was retained");
        require(graph.semanticTree()->contains(target), "true dynamic target was incorrectly split");
        for (unsigned row = 0; row < 2; ++row) for (unsigned column = 0; column < 3; ++column) {
            const auto coordinate = std::to_string(row) + "_" + std::to_string(column);
            require(semanticNode(graph, "source_" + coordinate) && semanticNode(graph, "r_" + coordinate) &&
                    semanticNode(graph, "r$NEXT_" + coordinate) && semanticNode(graph, "q_" + coordinate) &&
                    semanticNode(graph, "q$NEXT_" + coordinate), "raw multidimensional member was not published");
        }
        for (unsigned column = 0; column < 3; ++column)
            require(semanticNode(graph, "alias_" + std::to_string(column)), "static row view did not split");
        constexpr std::string_view driver = R"CPP(
#include <cassert>
#include <fstream>
int main() {
    GrhSIM_F30SplitProjections model;
    model.init();
    std::ofstream trace("trace.txt");
    for (unsigned cycle = 0; cycle < 16; ++cycle) {
        const auto row = (0x123 + 0x135 * cycle) & 0xfff;
        const auto whole = (0x123456 + 0x13579 * cycle) & 0xffffff;
        const auto data = cycle & 15;
        const auto index = cycle % 4;
        const bool patch = (cycle / 4) % 2;
        model.rowData = row;
        model.wholeData = whole;
        model.index = index;
        model.patch = patch;
        model.data = data;
        for (const bool clock : {false, true}) {
            model.clk = clock;
            model.eval();
            const auto stateRow = model.stateRow;
            const auto state = model.state;
            const auto wholeState = model.wholeState;
            const auto updated = model.updated;
            if (clock) {
                const auto expectedRow = patch ? ((row & 0xff) | (data << 8)) : row;
                const auto highRow = (row & 0xf0f) | (data << 4);
                const auto expectedWhole = patch ? ((whole & 0xfff) | (highRow << 12)) : whole;
                assert(stateRow == expectedRow && state == (0x876000 | expectedRow));
                assert(wholeState == expectedWhole);
            }
            const auto expectedUpdate = index < 3
                ? (0x654 & ~(15U << (index * 4))) | (data << (index * 4)) : 0x654;
            assert(updated == expectedUpdate && model.fixed == 5);
            trace << stateRow << ' ' << state << ' ' << wholeState << ' '
                  << updated << ' ' << unsigned(model.fixed) << '\n';
        }
    }
    trace.close();
    assert(trace);
}
)CPP";
        const auto output = artifact("firrtl-array-update") / (traced ? "projection-traced" : "projection-plain");
        simulate(before, output / "before", driver, "F30SplitProjections");
        simulate(design, output / "after", driver, "F30SplitProjections");
        std::ifstream beforeTrace(output / "before" / "trace.txt");
        std::ifstream afterTrace(output / "after" / "trace.txt");
        require(bool(beforeTrace) && bool(afterTrace) && std::ranges::equal(
                    std::istreambuf_iterator<char>{beforeTrace}, std::istreambuf_iterator<char>{},
                    std::istreambuf_iterator<char>{afterTrace}, std::istreambuf_iterator<char>{}),
                "raw prefix split changed observable simulation results");
        const auto stored = wolvrix::lib::core::StoreJson{}.storeToString(design);
        require(stored.has_value(), "raw split projection serialization failed");
        if (plain) require(stored == plain, "semantic trace changed the raw split projection IR");
        else plain = stored;
    }
}
}

int main() {
    try {
        mixedRanksAndFinalConnectivity();
        staticWritesPackOnce();
        wideIndexAndSingleBatch();
        chirrtlLaneWriters();
        systemVerilogRejectsArrayUpdate();
        unknownWritePayload();
        rawIngestStaticProjectionsAndStateRanges();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
