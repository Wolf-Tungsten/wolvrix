#include "firrtl_test_fixture.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "../transform/grhsim_oracle.hpp"
#include "transform/pass_factory.hpp"
#include "transform/semantic_exchange.hpp"
#include "emit/grhsim/cpu-st-cpp.hpp"
#include "emit/system_verilog.hpp"

#include <array>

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
    for (const auto* candidate : {&graph, restored.findGraph("top")}) {
        Oracle oracle(*candidate);
        grhsim_test::Oracle sharedOracle(*candidate);
        for (unsigned i = 0; i < 4; ++i) for (unsigned j = 0; j < 5; ++j)
            for (unsigned en = 0; en < 2; ++en) for (unsigned whole = 0; whole < 2; ++whole) {
                constexpr uint64_t base = 0x654321, other = 0x987654, row = 0xfed;
                std::array<unsigned, 6> elements;
                for (unsigned cell = 0; cell < elements.size(); ++cell)
                    elements[cell] = (base >> (4 * cell)) & 15;
                if (i < 2 && j < 3) elements[3 * i + j] = 11;
                if (en && i < 2) for (unsigned cell = 0; cell < 3; ++cell)
                    elements[3 * i + cell] = (row >> (4 * cell)) & 15;
                if (whole) for (unsigned cell = 0; cell < elements.size(); ++cell)
                    elements[cell] = (other >> (4 * cell)) & 15;
                elements[5] = 9;
                uint64_t expected = 0;
                for (unsigned cell = 0; cell < elements.size(); ++cell)
                    expected |= uint64_t(elements[cell]) << (4 * cell);
                const std::map<std::string, uint64_t> inputs{{"base", base}, {"other", other},
                    {"rowData", row}, {"i", i}, {"j", j}, {"en", en}, {"whole", whole}, {"data", 11}};
                require(oracle.output("out", inputs) == expected, "ordered multidimensional updates differ");
                require(oracle.output("first", inputs) == elements[0],
                        "a textual early wire read observed an intermediate update snapshot");
                const auto shared = sharedOracle.eval(inputs);
                require(slang::SVInt::fromString(shared.outputs.at("out")).as<uint64_t>() == expected &&
                        slang::SVInt::fromString(shared.outputs.at("first")).as<uint64_t>() == elements[0],
                        "independent shared oracle disagrees on ordered multidimensional updates");
            }
    }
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
    Oracle replacement(replaced);
    require(replacement.output("y", {{"a", 0x21}, {"b", 0x43}, {"i", 0}, {"d", 15}}) == 0x43,
            "whole overwrite failed to retire earlier pending updates");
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
    grhsim_test::Oracle oracle(graph);
    const auto cycle = [&](unsigned row, unsigned lane, unsigned en, unsigned fixed, unsigned data) {
        oracle.eval({{"clk", 0}, {"addr", row}, {"lane", lane}, {"en", en}, {"fixed", fixed}, {"data", data}});
        const auto bits = oracle.eval({{"clk", 1}}).outputs.at("y");
        return slang::SVInt::fromString(bits).as<uint64_t>();
    };
    require(cycle(0, 0, 1, 1, 11) == 0x07b, "mport lost one of two distinct lane writes");
    require(cycle(0, 1, 1, 1, 15) == 0x07b, "mport did not give the later write priority");
    require(cycle(0, 2, 1, 0, 6) == 0x67b, "mport dynamic lane selected the wrong element");
    require(cycle(0, 3, 1, 0, 15) == 0x67b, "mport accepted an out-of-range lane");
    require(cycle(1, 5, 1, 0, 15) == 0x000, "mport truncated a wide out-of-range lane");
    require(cycle(1, 1, 1, 0, 12) == 0x0c0, "mport dynamic write selected the wrong row");
    require(cycle(0, 0, 0, 0, 15) == 0x67b, "mport modified an inactive row");
}

void unsupportedConsumersRejectBeforeMutation() {
    namespace emit = wolvrix::lib::emit;
    for (const bool annotations : {false, true}) {
        const auto name = std::string("array-update-unsupported-") + (annotations ? "tree" : "plain");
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
                "unsupported-consumer fixture has the wrong tree/operation boundary");
        run(design, std::make_unique<tx::GrhVerifyPass>());
        const auto before = wolvrix::lib::core::StoreJson{}.storeToString(design);
        require(before.has_value(), "unsupported-consumer snapshot failed");
        ::wolvrix::lib::core::PassManager manager;
        std::string error;
        auto conversion = tx::makePass("grhsim-dialect-translate", {}, error);
        require(bool(conversion), error);
        manager.addPass(std::move(conversion));
        ::wolvrix::lib::core::PassDiagnostics rejected;
        const auto outcome = manager.run(design, rejected);
        require(!outcome.success && !outcome.changed && outcome.stages.empty(),
                "unsupported conversion executed before preflight rejection");
        constexpr std::string_view expected = "grh.combArrayUpdate";
        require(std::any_of(rejected.messages().begin(), rejected.messages().end(), [&](const auto& entry) {
            return entry.message.find(expected) != std::string::npos &&
                entry.passName == "grhsim-dialect-translate";
        }), "unsupported conversion lacks its preflight diagnostic");
        require(wolvrix::lib::core::StoreJson{}.storeToString(design) == before,
                "unsupported conversion mutated the source graph");

        const auto rejectEmitter = [&](auto& emitter, auto& diagnostics, std::string_view backend) {
            const auto output = artifact("firrtl-array-update") / name / backend;
            std::filesystem::remove_all(output);
            ::wolvrix::lib::core::EmitOptions options;
            options.outputDir = output.string();
            const auto emitted = emitter.emit(design, options);
            require(!emitted.success && emitted.artifacts.empty() && !std::filesystem::exists(output),
                    "unsupported emitter wrote an artifact before rejecting grh.combArrayUpdate");
            require(std::any_of(diagnostics.messages().begin(), diagnostics.messages().end(), [](const auto& entry) {
                return entry.message.find("emission does not support grh.combArrayUpdate") != std::string::npos;
            }), "unsupported emitter lacks the grh.combArrayUpdate diagnostic");
            require(wolvrix::lib::core::StoreJson{}.storeToString(design) == before,
                    "unsupported emitter changed the source graph");
        };
        ::wolvrix::lib::core::EmitDiagnostics svDiagnostics;
        emit::EmitSystemVerilog sv(&svDiagnostics);
        rejectEmitter(sv, svDiagnostics, "sv");
        ::wolvrix::lib::core::EmitDiagnostics simDiagnostics;
        emit::GrhSimCpuStCpp sim(&simDiagnostics);
        rejectEmitter(sim, simDiagnostics, "grhsim");
    }
}

void sharedOraclePreservesKnownLanesWithUnknownWrites() {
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
    const auto base = slang::SVInt::fromString("72'h654321abcdef123456");
    for (auto* graph : {result.design->findGraph("top"), restored.findGraph("top")}) {
        require(updates(*graph).size() == 1, "unknown-write oracle fixture lost its update operation");
        const auto operation = updates(*graph)[0];
        const auto payload = graph->valueDef(graph->opOperands(operation).back());
        require(graph->opKind(payload) == ::wolvrix::lib::dialect::grh::op::constant, "invalid write payload is not an explicit constant");
        for (const bool highImpedance : {false, true}) {
            // FIRRTL invalidate supplies X; an exact Z literal exercises the
            // same public GRH operation independently of frontend policy.
            graph->setAttr(payload, "constValue", std::string(highImpedance ? "24'bz" : "24'bx"));
            grhsim_test::Oracle oracle(*graph, {}, nullptr, true);
            for (unsigned lane = 0; lane < 4; ++lane) {
                const auto observation = oracle.eval({{"i", lane}});
                const auto actual = slang::SVInt::fromString(observation.outputs.at("y"));
                for (unsigned cell = 0; cell < 3; ++cell) {
                    const auto expected = lane == cell ? (highImpedance ? slang::SVInt::createFillZ(24, false) :
                        slang::SVInt::createFillX(24, false)) : base.slice(24 * cell + 23, 24 * cell);
                    require(exactlyEqual(actual.slice(24 * cell + 23, 24 * cell), expected),
                            "independent oracle damaged known neighbors when a write introduced X/Z");
                }
            }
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
        grhsim_test::Oracle reference(*before.findGraph("F30SplitProjections"));
        grhsim_test::Oracle projected(graph);
        for (unsigned cycle = 0; cycle < 16; ++cycle) {
            const uint64_t row = (0x123 + 0x135 * cycle) & 0xfff;
            const uint64_t whole = (0x123456 + 0x13579 * cycle) & 0xffffff;
            const uint64_t data = cycle & 15;
            const uint64_t index = cycle % 4;
            const uint64_t patch = (cycle / 4) % 2;
            for (const uint64_t clock : {0, 1}) {
                const std::map<std::string, uint64_t> inputs{{"clk", clock}, {"rowData", row},
                    {"wholeData", whole}, {"data", data}, {"index", index}, {"patch", patch}};
                const auto expected = reference.eval(inputs);
                const auto actual = projected.eval(inputs);
                require(actual.outputs == expected.outputs, "raw prefix split changed observable simulation results");
                if (clock) {
                    const auto expectedRow = patch ? ((row & 0xff) | (data << 8)) : row;
                    require(slang::SVInt::fromString(actual.outputs.at("stateRow")).as<uint64_t>() == expectedRow &&
                            slang::SVInt::fromString(actual.outputs.at("state")).as<uint64_t>() == (0x876000 | expectedRow),
                            "static prefix/scalar writer priority or row assembly changed");
                    const auto highRow = (row & 0xf0f) | (data << 4);
                    const auto expectedWhole = patch ? ((whole & 0xfff) | (highRow << 12)) : whole;
                    require(slang::SVInt::fromString(actual.outputs.at("wholeState")).as<uint64_t>() == expectedWhole,
                            "aggregate input snapshot or whole/prefix/scalar write priority changed");
                }
                uint64_t updated = 0x654;
                if (index < 3) updated = (updated & ~(uint64_t{15} << (index * 4))) | (data << (index * 4));
                require(slang::SVInt::fromString(actual.outputs.at("updated")).as<uint64_t>() == updated &&
                        slang::SVInt::fromString(actual.outputs.at("fixed")).as<uint64_t>() == 5,
                        "static source snapshot or dynamic target update changed");
            }
        }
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
        wideIndexAndSingleBatch();
        chirrtlLaneWriters();
        unsupportedConsumersRejectBeforeMutation();
        sharedOraclePreservesKnownLanesWithUnknownWrites();
        rawIngestStaticProjectionsAndStateRanges();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
