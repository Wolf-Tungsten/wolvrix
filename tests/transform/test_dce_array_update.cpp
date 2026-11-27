#include "dialect/grh/comb_array_update.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "transform/semantic_exchange.hpp"
#include "core/transform.hpp"
#include "transform/dead_code_elim.hpp"
#include "transform/verify.hpp"
#include "grhsim_oracle.hpp"

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using namespace wolvrix::lib::core;
using namespace wolvrix::lib::transform;
using Inputs = std::map<std::string, uint64_t>;
using Outputs = std::map<std::string, std::string>;
const char *activeCase = "initialization";
bool activeNodes = false;

void require(bool condition, const std::string &message) {
    if (!condition) throw std::runtime_error(message);
}

bool alive(const Graph &graph, OperationId operation) {
    const auto operations = graph.operations();
    return std::find(operations.begin(), operations.end(), operation) != operations.end();
}

struct Fixture {
    Design design;
    Graph &graph;
    bool annotated;
    explicit Fixture(const char *name, bool nodes)
        : graph(design.createGraph(name)), annotated(nodes) {
        activeCase = name;
        activeNodes = nodes;
        design.markAsTop(name);
    }

    SemanticId own(const std::string &name, ValueId value) {
        if (!annotated) return 0;
        auto &tree = graph.getOrCreateSemanticTree("test", "test", graph.symbol());
        const auto producer = graph.valueDef(value);
        return graph.addSemanticNode({0, tree.root(), name,
            producer ? std::vector<OperationId>{producer} : std::vector<OperationId>{}, {value}});
    }
    ValueId constant(const char *name, const char *literal, std::vector<int64_t> shape = {}) {
        const auto bits = slang::SVInt::fromString(literal);
        const auto result = graph.createValue(graph.internSymbol(name),
            {ValueType::Logic, static_cast<int32_t>(bits.getBitWidth()), false,
             LogicDomain::FourState, std::move(shape)});
        const auto operation = graph.createOperation(::wolvrix::lib::dialect::grh::op::constant,
                                                      graph.internSymbol(std::string(name) + "_op"));
        graph.setAttr(operation, "constValue", std::string(literal));
        graph.addResult(operation, result);
        own(name, result);
        return result;
    }
    ValueId input(const char *name, int32_t width, std::vector<int64_t> shape = {}) {
        const auto value = graph.createValue(graph.internSymbol(name),
            {ValueType::Logic, width, false, LogicDomain::FourState, std::move(shape)});
        graph.bindInputPort(name, value);
        own(name, value);
        return value;
    }
    ValueId array(const char *name, std::span<const ValueId> elements) {
        const auto value = ::wolvrix::lib::dialect::grh::createArray(graph, elements);
        own(name, value);
        return value;
    }
    ValueId update(const char *name, ValueId base, std::span<const ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry> groups) {
        const auto value = ::wolvrix::lib::dialect::grh::createCombArrayUpdate(graph, base, groups);
        own(name, value);
        return value;
    }
    ValueId assign(const char *name, ValueId source) {
        const auto value = graph.createValue(graph.internSymbol(name), graph.valueLogicalType(source));
        const auto operation = graph.createOperation(::wolvrix::lib::dialect::grh::op::assign,
            graph.internSymbol(std::string(name) + "_op"));
        graph.addOperand(operation, source);
        graph.addResult(operation, value);
        own(name, value);
        return value;
    }
    ValueId slice(const char *name, ValueId source, int64_t start, int32_t width, bool output = true) {
        auto type = graph.valueLogicalType(source);
        type.width = width;
        type.shape.clear();
        const auto value = graph.createValue(graph.internSymbol(name), type);
        const auto operation = graph.createOperation(::wolvrix::lib::dialect::grh::op::sliceStatic,
            graph.internSymbol(std::string(name) + "_op"));
        graph.addOperand(operation, source);
        graph.addResult(operation, value);
        graph.setAttr(operation, "sliceStart", start);
        graph.setAttr(operation, "sliceEnd", start + width - 1);
        if (output) graph.bindOutputPort(name, value);
        own(name, value);
        return value;
    }
};

bool dce(Fixture &fixture) {
    std::vector<OperationId> originallyOwned;
    for (const auto operation : fixture.graph.operations())
        if (!fixture.graph.opSemanticIds(operation).empty()) originallyOwned.push_back(operation);
    PassManager manager;
    manager.options().keepDeclaredSymbols = false;
    manager.addPass(std::make_unique<DeadCodeElimPass>());
    manager.addPass(std::make_unique<GrhVerifyPass>());
    PassDiagnostics diagnostics;
    const auto result = manager.run(fixture.design, diagnostics);
    require(result.success && !diagnostics.hasError(), "DCE or grh.verify failed");
    require(fixture.graph.validateUseLists().empty(), "DCE corrupted operand/use lists");
    require(fixture.graph.validateSemanticTree().empty(), "DCE corrupted Node ownership");
    for (const auto operation : originallyOwned)
        require(!alive(fixture.graph, operation) || !fixture.graph.opSemanticIds(operation).empty(),
                "DCE left a surviving originally owned operation without any semantic owner");
    // Every retained AU operand is structurally defined. In particular a
    // fully overwritten base may not hide an erased producer from the oracle.
    for (const auto operation : fixture.graph.operations()) {
        if (fixture.graph.opKind(operation) != ::wolvrix::lib::dialect::grh::op::combArrayUpdate) continue;
        require(::wolvrix::lib::dialect::grh::verifyCombArrayUpdate(fixture.graph, operation).empty(), "DCE left malformed CombArrayUpdate");
        for (const auto operand : fixture.graph.opOperands(operation))
            require(fixture.graph.valueDef(operand).valid() || fixture.graph.valueIsInput(operand) ||
                    fixture.graph.valueIsInout(operand), "retained CombArrayUpdate operand lost its producer");
    }
    return result.changed;
}

// Oracle interprets leaf-wise four-state muxes independently of CombArrayUpdateView,
// the production evaluator, and the optimizer's demand/coverage computation.
std::vector<Outputs> observations(const Graph &graph, const std::vector<Inputs> &samples) {
    grhsim_test::Oracle oracle(graph, {}, nullptr, true);
    std::vector<Outputs> outputs;
    for (const auto &sample : samples) outputs.push_back(oracle.eval(sample).outputs);
    return outputs;
}

void compareAndIdempotent(Fixture &fixture, const std::vector<Inputs> &samples,
                          const std::vector<Outputs> &expected) {
    require(observations(fixture.graph, samples) == expected, "DCE changed observable values");
    require(!dce(fixture), "second DCE changed the graph");
    require(observations(fixture.graph, samples) == expected, "second DCE changed observable values");
}

void disabledOobDisjoint(bool nodes) {
    Fixture f("DisabledOobDisjoint", nodes);
    const auto base = f.constant("base", "48'h605040302010", {2, 3});
    const auto no = f.constant("no", "1'b0"), yes = f.constant("yes", "1'b1");
    const auto zero = f.constant("zero", "1'b0"), one = f.constant("one", "1'b1");
    const auto huge = f.constant("huge", "65'h10000000000000000");
    const auto disabled = f.constant("disabled", "8'haa");
    const auto outside = f.constant("outside", "8'hbb");
    const auto disjoint = f.constant("disjoint", "24'habcdef", {3});
    const auto result = f.update("updated", base, std::array{
        ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{no, std::array{zero, zero}, disabled},
        ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{yes, std::array{zero, huge}, outside},
        ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{yes, std::array{one}, disjoint}});
    const auto operation = f.graph.valueDef(result);
    const auto deadDefs = std::array{f.graph.valueDef(disabled), f.graph.valueDef(outside),
                                    f.graph.valueDef(disjoint), f.graph.valueDef(huge)};
    f.slice("out", result, 0, 24);
    const std::vector<Inputs> samples{{}};
    const auto expected = observations(f.graph, samples);
    // Exercise the frozen-view thaw boundary before physical group rewriting.
    f.graph.freeze();
    require(dce(f), "inactive group pruning reported no change");
    require(f.graph.opKind(operation) == ::wolvrix::lib::dialect::grh::op::assign &&
            f.graph.opOperands(operation).size() == 1 && f.graph.opOperands(operation)[0] == base &&
            !f.graph.opAttrRange(operation).find("indexCounts"),
            "all removed groups did not become a legal in-place Assign");
    for (const auto def : deadDefs) require(!alive(f.graph, def), "inactive group retained its producer");
    compareAndIdempotent(f, samples, expected);
}

void reverseOverlapAndLocalRegion(bool nodes, bool trace) {
    Fixture f("ReverseOverlap", nodes);
    const auto b0 = f.constant("b0", "8'h10"), b1 = f.constant("b1", "8'h20");
    const auto b2 = f.constant("b2", "8'h30"), b3 = f.constant("b3", "8'h40");
    const auto b4 = f.constant("b4", "8'h50"), b5 = f.constant("b5", "8'h60");
    const auto row0 = f.array("row0", std::array{b0, b1, b2});
    const auto row1 = f.array("row1", std::array{b3, b4, b5});
    const auto base = f.array("base", std::array{row0, row1});
    const auto p0 = f.constant("p0", "8'ha1"), p1 = f.constant("p1", "8'hb2");
    const auto p2 = f.constant("p2", "8'hc3");
    const auto row = f.array("payloadRow", std::array{p0, p1, p2});
    const auto stale = f.constant("stale", "8'hff"), last = f.constant("last", "8'h7z");
    const auto yes = f.constant("yes", "1'b1"), one = f.constant("one", "1'b1");
    const auto result = f.update("updated", base, std::array{
        ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{yes, std::array{one, one}, stale},
        ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{yes, std::array{one}, row},
        ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{yes, std::array{one, one}, last}});
    const auto operation = f.graph.valueDef(result);
    const auto staleDef = f.graph.valueDef(stale), p0Def = f.graph.valueDef(p0);
    const auto p1Def = f.graph.valueDef(p1), p2Def = f.graph.valueDef(p2);
    const auto baseDef = f.graph.valueDef(base);
    const auto ownerIds = f.graph.opSemanticIds(operation);
    const std::vector<SemanticId> owners(ownerIds.begin(), ownerIds.end());
    f.slice("middle", result, 32, 8);
    const auto high = f.slice("high", result, 42, 5, false);
    const auto delayed = f.assign("delayed", f.assign("delay1", high));
    f.graph.bindOutputPort("delayed", delayed);
    const std::vector<Inputs> samples{{}};
    const auto expected = observations(f.graph, samples);
    if (nodes) require(::wolvrix::lib::transform::semanticConnections(f.graph).complete, "reverse fixture starts with unresolved dependencies");
    std::unique_ptr<::wolvrix::lib::transform::SemanticNodeExchange> exchange;
    if (trace) {
        require(nodes, "trace case requires native Nodes");
        ::wolvrix::lib::transform::SemanticExchangeOptions options;
        options.directory = std::filesystem::path(WOLVRIX_DCE_ARRAY_UPDATE_ARTIFACT_DIR) / "reverse-overlap";
        options.pass = "dead-code-elim";
        options.initialStage = "split-static-array";
        exchange = std::make_unique<::wolvrix::lib::transform::SemanticNodeExchange>(f.graph, options);
    }
    f.graph.freeze();
    require(dce(f), "reverse coverage reported no change");
    if (exchange) { exchange->finish("dead-code-elim"); exchange.reset(); }
    const ::wolvrix::lib::dialect::grh::CombArrayUpdateView view(f.graph, operation);
    require(view.size() == 2, "earlier fully overwritten group survived");
    require(!alive(f.graph, staleDef) && !alive(f.graph, p0Def) && !alive(f.graph, p1Def) &&
            alive(f.graph, p2Def), "row payload demand was not translated to local coordinates");
    require(!alive(f.graph, baseDef) && view.base() != base &&
            f.graph.opKind(f.graph.valueDef(view.base())) == ::wolvrix::lib::dialect::grh::op::constant,
            "fully overwritten base was not replaced by a defined zero");
    if (nodes) require(::wolvrix::lib::transform::semanticConnections(f.graph).complete, "partial row pruning introduced unresolved dependencies");
    for (const auto owner : owners) {
        require(f.graph.semanticTree()->contains(owner), "update owner was retired during in-place rewrite");
        const auto zeroOwners = f.graph.opSemanticIds(f.graph.valueDef(view.base()));
        require(std::find(zeroOwners.begin(), zeroOwners.end(), owner) != zeroOwners.end(),
                "synthetic zero lost the surviving update's ownership");
    }
    compareAndIdempotent(f, samples, expected);
    if (trace) {
        std::ifstream input(std::filesystem::path(WOLVRIX_DCE_ARRAY_UPDATE_ARTIFACT_DIR) /
                            "reverse-overlap" / "evolution.tsv");
        const std::string evolution{std::istreambuf_iterator<char>(input), {}};
        require(evolution.find("array_update_group_pruning") != std::string::npos &&
                evolution.find("group=0:overwritten") != std::string::npos &&
                evolution.find(";operation=" + std::to_string(operation.index)) != std::string::npos,
                "native trace omitted the precise group-pruning operation evidence");
    }
}

void lateWholeOverwrite(bool nodes, bool conditional) {
    Fixture f(conditional ? "ConditionalWhole" : "LateWhole", nodes);
    const auto base = f.constant("base", "16'h1234", {2});
    const auto dynamic = f.assign("index", f.input("inputIndex", 2));
    const auto yes = f.constant("yes", "1'b1");
    const auto early = f.constant("early", "8'hzz");
    const auto whole = f.constant("whole", "16'haxcd", {2});
    const auto enable = conditional ? f.constant("enable", "1'bx") : yes;
    const auto result = f.update("updated", base, std::array{
        ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{yes, std::array{dynamic}, early}, ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{enable, {}, whole}});
    f.graph.bindOutputPort("out", result);
    const auto operation = f.graph.valueDef(result), baseDef = f.graph.valueDef(base);
    const auto earlyDef = f.graph.valueDef(early), indexDef = f.graph.valueDef(dynamic);
    const std::vector<Inputs> samples{{{"inputIndex", 0}}, {{"inputIndex", 1}}, {{"inputIndex", 2}}, {{"inputIndex", 3}}};
    const auto expected = observations(f.graph, samples);
    dce(f);
    if (conditional) {
        require(f.graph.opKind(operation) == ::wolvrix::lib::dialect::grh::op::combArrayUpdate &&
                ::wolvrix::lib::dialect::grh::CombArrayUpdateView(f.graph, operation).size() == 2 && alive(f.graph, baseDef) &&
                alive(f.graph, earlyDef) && alive(f.graph, indexDef),
                "unknown whole enable incorrectly killed earlier snapshot dependencies");
    } else {
        require(f.graph.opKind(operation) == ::wolvrix::lib::dialect::grh::op::assign &&
                f.graph.opOperands(operation).size() == 1 && f.graph.opOperands(operation)[0] == whole,
                "late definite whole write did not rebase to its immutable payload");
        require(!alive(f.graph, baseDef) && !alive(f.graph, earlyDef) && !alive(f.graph, indexDef),
                "late definite whole write retained its old base or dynamic prefix");
    }
    compareAndIdempotent(f, samples, expected);
}

void dynamicAndFourState(bool nodes, const char *enableLiteral, const char *indexLiteral) {
    Fixture f("ConservativeUnknowns", nodes);
    const auto base = f.constant("base", "16'h31a5", {2});
    const auto data = f.constant("data", "8'hz7");
    const auto enable = enableLiteral ? f.constant("enable", enableLiteral) : f.input("enable", 1);
    const auto index = indexLiteral ? f.constant("index", indexLiteral) : f.input("index", 2);
    const auto result = f.update("updated", base, std::array{::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{enable, std::array{index}, data}});
    const auto operation = f.graph.valueDef(result), baseDef = f.graph.valueDef(base);
    const auto dataDef = f.graph.valueDef(data);
    f.graph.bindOutputPort("out", result);
    std::vector<Inputs> samples;
    for (uint64_t e = 0; e != 2; ++e)
        for (uint64_t i = 0; i != 4; ++i) samples.push_back({{"enable", e}, {"index", i}});
    const auto expected = observations(f.graph, samples);
    dce(f);
    require(f.graph.opKind(operation) == ::wolvrix::lib::dialect::grh::op::combArrayUpdate &&
            ::wolvrix::lib::dialect::grh::CombArrayUpdateView(f.graph, operation).size() == 1 &&
            alive(f.graph, baseDef) && alive(f.graph, dataDef),
            "dynamic or four-state controls were treated as a definite overwrite/no-op");
    compareAndIdempotent(f, samples, expected);
}

void fullCoverageAndSnapshot(bool nodes) {
    Fixture f("CoverageSnapshot", nodes);
    const auto base = f.constant("base", "16'hb2a1", {2});
    const auto low = f.slice("oldLow", base, 0, 8, false);
    const auto high = f.slice("oldHigh", base, 8, 8, false);
    const auto zero = f.constant("zero", "1'b0"), one = f.constant("one", "1'b1");
    const auto yes = f.constant("yes", "1'b1");
    const auto result = f.update("updated", base, std::array{
        ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{yes, std::array{zero}, high}, ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{yes, std::array{one}, low}});
    const auto operation = f.graph.valueDef(result), baseDef = f.graph.valueDef(base);
    f.graph.bindOutputPort("out", result);
    const std::vector<Inputs> samples{{}};
    const auto expected = observations(f.graph, samples);
    dce(f);
    require(::wolvrix::lib::dialect::grh::CombArrayUpdateView(f.graph, operation).size() == 2 &&
            ::wolvrix::lib::dialect::grh::CombArrayUpdateView(f.graph, operation).base() != base && alive(f.graph, baseDef),
            "complete coverage did not separate old RHS snapshots from the unused base operand");
    compareAndIdempotent(f, samples, expected);
}

void partialBaseAndRebasedSuffix(bool nodes, bool wholePrefix) {
    Fixture f(wholePrefix ? "WholeRebasedSuffix" : "PartiallyCoveredBase", nodes);
    const auto base = f.constant("base", "24'h302010", {3});
    const auto snapshot = f.constant("snapshot", "24'h7z5x33", {3});
    const auto yes = f.constant("yes", "1'b1"), zero = f.constant("zero", "1'b0");
    const auto two = f.constant("two", "2'd2");
    const auto data = f.constant("data", "8'hab");
    const auto stale = f.constant("stale", "8'hff");
    const auto dynamic = f.input("index", 2);
    std::vector<::wolvrix::lib::dialect::grh::CombArrayUpdateEntry> updates;
    const std::array dynamicIndices{dynamic}, zeroIndices{zero}, lastIndices{two};
    if (wholePrefix) {
        updates.push_back({yes, dynamicIndices, stale});
        updates.push_back({yes, {}, snapshot});
    }
    updates.push_back({yes, zeroIndices, data});
    updates.push_back({yes, lastIndices, data});
    const auto result = f.update("updated", base, updates);
    const auto operation = f.graph.valueDef(result), baseDef = f.graph.valueDef(base);
    const auto snapshotDef = f.graph.valueDef(snapshot), staleDef = f.graph.valueDef(stale);
    f.graph.bindOutputPort("out", result);
    const std::vector<Inputs> samples{{{"index", 0}}, {{"index", 1}}, {{"index", 3}}};
    const auto expected = observations(f.graph, samples);
    dce(f);
    const ::wolvrix::lib::dialect::grh::CombArrayUpdateView view(f.graph, operation);
    require(view.size() == 2 && view.base() == (wholePrefix ? snapshot : base),
            "partial coverage lost the uncovered base interval or retained an overwritten prefix");
    require(alive(f.graph, baseDef) == !wholePrefix && alive(f.graph, snapshotDef) == wholePrefix &&
            !alive(f.graph, staleDef), "rebase retained the wrong initial snapshot's producer");
    compareAndIdempotent(f, samples, expected);
}

void sizeOneAxes(bool nodes) {
    Fixture f("SizeOneAxes", nodes);
    const auto base = f.constant("base", "16'h1234", {1, 2, 1});
    const auto payload = f.constant("payload", "8'hz5", {1});
    const auto zero = f.constant("zero", "1'b0"), one = f.constant("one", "1'b1");
    const auto result = f.update("updated", base, std::array{
        ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{one, std::array{zero, one}, payload}});
    const auto operation = f.graph.valueDef(result);
    f.slice("out", result, 8, 8);
    const std::vector<Inputs> samples{{}};
    const auto expected = observations(f.graph, samples);
    dce(f);
    const ::wolvrix::lib::dialect::grh::CombArrayUpdateView view(f.graph, operation);
    require((*view.begin()).indices.size() == 2 &&
            f.graph.valueShape((*view.begin()).data).size() == 1 &&
            f.graph.valueShape(view.base()).size() == 3,
            "DCE collapsed size-one axes or changed the retained prefix rank");
    compareAndIdempotent(f, samples, expected);
}

void zeroBaseOwnership(bool ownerlessUpdate) {
    Fixture f(ownerlessUpdate ? "OwnerlessUpdateZeroBase" : "ZeroBaseOwnership", true);
    const auto base = f.constant("base", "16'h0000", {2});
    const auto payload = f.constant("payload", "8'hc5");
    const auto zero = f.constant("zero", "1'b0"), one = f.constant("one", "1'b1");
    const auto result = f.update("updated", base,
        std::array{::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{one, std::array{one}, payload}});
    const auto operation = f.graph.valueDef(result);
    if (ownerlessUpdate) f.graph.setOpSemanticIds(operation, {});
    f.slice("out", result, 8, 8);
    const auto baseOwners = f.graph.valueSemanticIds(base);
    require(baseOwners.size() == 1, "fixture omitted the original base owner");
    const auto baseOwner = baseOwners.front();
    const std::vector<Inputs> samples{{}};
    const auto expected = observations(f.graph, samples);
    dce(f);
    require(!f.graph.semanticTree()->contains(baseOwner), "zero-demand original base owner survived");
    const auto replacement = ::wolvrix::lib::dialect::grh::CombArrayUpdateView(f.graph, operation).base();
    require(replacement != base && f.graph.opSemanticIds(f.graph.valueDef(replacement)).empty() == ownerlessUpdate,
            "zero-base reuse left a structural constant owned only by a retired Node");
    compareAndIdempotent(f, samples, expected);
    (void)zero;
}

void partialPackedOperands(bool nodes, bool array) {
    Fixture f(array ? "PartialArrayOperands" : "PartialConcatOperands", nodes);
    const auto high = f.constant("high", array ? "5'bx1101" : "7'bx101011");
    const auto middle = f.constant("middle", "5'b10z11");
    const auto low = f.constant("low", array ? "5'bz0010" : "3'bz01");
    ValueId packed;
    if (array) packed = f.array("packed", std::array{low, middle, high});
    else {
        packed = f.graph.createValue({ValueType::Logic, 15, false, LogicDomain::FourState, {}});
        const auto operation = f.graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::concat);
        for (const auto value : {high, middle, low}) f.graph.addOperand(operation, value);
        f.graph.addResult(operation, packed);
        f.own("packed", packed);
    }
    const auto producer = f.graph.valueDef(packed);
    const auto highDef = f.graph.valueDef(high), lowDef = f.graph.valueDef(low);
    const auto middleDef = f.graph.valueDef(middle);
    f.slice("out", packed, array ? 6 : 4, 3);
    const std::vector<Inputs> samples{{}};
    const auto expected = observations(f.graph, samples);
    if (nodes) require(::wolvrix::lib::transform::semanticConnections(f.graph).complete, "packed fixture starts unresolved");
    f.graph.freeze();
    require(dce(f), "partial packed demand did not remove unused producers");
    require(!alive(f.graph, highDef) && !alive(f.graph, lowDef) && alive(f.graph, middleDef),
            "partial packed demand retained the wrong producer");
    for (const auto operand : f.graph.opOperands(producer))
        require(f.graph.valueDef(operand).valid(), "partial packed op retained an undriven placeholder");
    if (nodes) require(::wolvrix::lib::transform::semanticConnections(f.graph).complete, "partial packed pruning introduced unresolved dependencies");
    compareAndIdempotent(f, samples, expected);
}

void sharedPlaceholderOwnership(bool ownerlessUsers) {
    Fixture f(ownerlessUsers ? "OwnerlessUsersZeroPlaceholder" : "SharedPlaceholderOwnership", true);
    const auto discarded = f.constant("discarded", ownerlessUsers ? "8'h00" : "8'hx7");
    const auto payload = f.constant("payload", "8'hz9");
    const auto discardedDef = f.graph.valueDef(discarded);
    if (ownerlessUsers) f.graph.setValueSemanticIds(discarded, {});
    std::vector<OperationId> arrays;
    for (unsigned index = 0; index != 16; ++index) {
        const auto name = "array" + std::to_string(index);
        const auto value = f.array(name.c_str(), std::array{discarded, payload});
        arrays.push_back(f.graph.valueDef(value));
        if (ownerlessUsers) f.graph.setOpSemanticIds(arrays.back(), {});
        const auto output = "out" + std::to_string(index);
        f.slice(output.c_str(), value, 8, 8);
    }
    const std::vector<Inputs> samples{{}};
    const auto expected = observations(f.graph, samples);
    dce(f);
    const auto placeholder = f.graph.opOperands(arrays.front()).front();
    for (const auto operation : arrays)
        require(f.graph.opOperands(operation).front() == placeholder,
                "one unused value was replaced by duplicated per-user zeros");
    require(!alive(f.graph, discardedDef) &&
            f.graph.opSemanticIds(f.graph.valueDef(placeholder)).size() == (ownerlessUsers ? 0 : arrays.size()),
            "shared zero did not inherit every live user's ownership");
    require(::wolvrix::lib::transform::semanticConnections(f.graph).complete, "shared internal zero introduced false dependencies");
    compareAndIdempotent(f, samples, expected);
}

void placeholderDropsOnlyItsNativeReference() {
    Fixture f("PlaceholderNativeReferences", true);
    const auto discarded = f.constant("discarded", "8'hx1");
    const auto source = f.graph.valueSemanticIds(discarded).front();
    const auto witness = f.constant("witness", "8'h63");
    f.graph.setValueSemanticIds(witness, std::span<const SemanticId>(&source, 1));
    f.graph.setOpSemanticIds(f.graph.valueDef(witness), std::span<const SemanticId>(&source, 1));
    f.graph.bindOutputPort("witness", witness);
    const auto payload = f.constant("payload", "8'hz5");
    const auto payloadOwner = f.graph.valueSemanticIds(payload).front();
    const auto packed = f.array("packed", std::array{discarded, payload});
    const auto target = f.graph.valueSemanticIds(packed).front();
    const auto operation = f.graph.valueDef(packed);
    f.graph.addSemanticBoundaryUse({source, target, discarded, operation, 0, "data"});
    f.graph.addSemanticBoundaryUse({payloadOwner, target, payload, operation, 1, "data"});
    f.slice("out", packed, 8, 8);
    const std::vector<Inputs> samples{{}};
    const auto expected = observations(f.graph, samples);
    dce(f);
    require(f.graph.semanticTree()->contains(source), "fixture's named source did not remain independently observable");
    const auto uses = f.graph.semanticBoundaryUsesForOperation(operation);
    require(std::none_of(uses.begin(), uses.end(), [&](const auto &use) { return use.source == source; }) &&
            std::any_of(uses.begin(), uses.end(), [&](const auto &use) {
                return use.source == payloadOwner && use.operandIndex == 1 && use.value == payload;
            }), "placeholder rewrite retained a false old source or erased an unaffected native reference");
    require(::wolvrix::lib::transform::semanticConnections(f.graph).complete, "placeholder native reference rewrite lost dependency coverage");
    compareAndIdempotent(f, samples, expected);
}

void arrayUpdateRemapsNativeReferences() {
    Fixture f("CombArrayUpdateNativeReferences", true);
    const auto base = f.constant("base", "16'h1234", {2});
    const auto no = f.constant("no", "1'b0"), yes = f.constant("yes", "1'b1");
    const auto zero = f.constant("zero", "1'b0"), index = f.input("index", 2);
    const auto stale = f.constant("stale", "8'hbb"), payload = f.constant("payload", "8'hz5");
    const auto source = f.graph.valueSemanticIds(payload).front();
    const auto alias = f.own("payloadAlias", payload);
    require(alias != source, "fixture failed to provide ambiguous fallback ownership");
    const auto result = f.update("updated", base, std::array{
        ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{no, std::array{zero}, stale}, ::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{yes, std::array{index}, payload}});
    const auto target = f.graph.valueSemanticIds(result).front();
    const auto operation = f.graph.valueDef(result);
    f.graph.addSemanticBoundaryUse({source, target, payload, operation, 6, "data"});
    const auto indexNode = f.graph.valueSemanticIds(index).front();
    f.graph.addSemanticBoundaryUse({indexNode, target, index, operation, 5, "data"});
    f.graph.bindOutputPort("out", result);
    const std::vector<Inputs> samples{{{"index", 0}}, {{"index", 1}}, {{"index", 3}}};
    const auto expected = observations(f.graph, samples);
    ::wolvrix::lib::transform::SemanticExchangeOptions options;
    options.directory = std::filesystem::path(WOLVRIX_DCE_ARRAY_UPDATE_ARTIFACT_DIR) / "native-boundary-remap";
    options.pass = "dead-code-elim";
    ::wolvrix::lib::transform::SemanticNodeExchange exchange(f.graph, options);
    dce(f);
    exchange.finish("dead-code-elim");
    const auto uses = f.graph.semanticBoundaryUsesForOperation(operation);
    require(::wolvrix::lib::dialect::grh::CombArrayUpdateView(f.graph, operation).size() == 1 &&
            std::any_of(uses.begin(), uses.end(), [&](const auto &use) {
                return use.source == source && use.operandIndex == 3 && use.value == payload;
            }), "group compaction lost or misnumbered a retained native source reference");
    require(::wolvrix::lib::transform::semanticConnections(f.graph).complete, "group compaction fell back to ambiguous payload owners");
    compareAndIdempotent(f, samples, expected);
}

void unusedStateReadLane(bool nodes, bool array, unsigned stateKind) {
    const char *name = stateKind == 0 ? (array ? "RegisterArrayLane" : "RegisterConcatLane") :
        stateKind == 1 ? (array ? "IndexedStateArrayLane" : "IndexedStateConcatLane") :
        (array ? "LatchArrayLane" : "LatchConcatLane");
    Fixture f(name, nodes);
    const auto declaration = f.graph.createOperation(stateKind == 2 ? ::wolvrix::lib::dialect::grh::op::latch :
        ::wolvrix::lib::dialect::grh::op::registerDecl, f.graph.internSymbol("unusedState"));
    const LogicalType scalar{ValueType::Logic, 8, false, LogicDomain::FourState, {}};
    auto storage = scalar;
    if (stateKind == 1) { storage.width = 16; storage.shape = {2}; }
    ::wolvrix::lib::dialect::grh::setStateLogicalType(f.graph, declaration, storage);
    ::wolvrix::lib::dialect::grh::InitStep init;
    init.value = stateKind == 1 ? "16'h37d5" : "8'hd5";
    ::wolvrix::lib::dialect::grh::setStateInitSpec(f.graph, declaration, {init});
    const auto read = f.graph.createValue(scalar);
    const auto readOp = f.graph.createTemporaryOperation(stateKind == 0 ? ::wolvrix::lib::dialect::grh::op::registerReadPort :
        stateKind == 1 ? ::wolvrix::lib::dialect::grh::op::registerReadArrayPort : ::wolvrix::lib::dialect::grh::op::latchReadPort);
    f.graph.setAttr(readOp, stateKind == 2 ? "latchSymbol" : "regSymbol", std::string("unusedState"));
    if (stateKind == 1) f.graph.addOperand(readOp, f.constant("index", "1'b1"));
    f.graph.addResult(readOp, read);
    const auto stateOwner = f.own("unusedState", read);
    if (nodes) f.graph.setOpSemanticIds(declaration, std::span<const SemanticId>(&stateOwner, 1));
    const auto payload = f.constant("payload", "8'hz9");
    ValueId packed;
    if (array) packed = f.array("packed", std::array{read, payload});
    else {
        auto packedType = scalar;
        packedType.width = 16;
        packed = f.graph.createValue(packedType);
        const auto concat = f.graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::concat);
        f.graph.addOperand(concat, payload);
        f.graph.addOperand(concat, read);
        f.graph.addResult(concat, packed);
        f.own("packed", packed);
    }
    const auto packedOp = f.graph.valueDef(packed);
    f.slice("out", packed, 8, 8);
    const std::vector<Inputs> samples(6);
    const auto expected = observations(f.graph, samples);
    std::unique_ptr<::wolvrix::lib::transform::SemanticNodeExchange> exchange;
    if (nodes) {
        require(::wolvrix::lib::transform::semanticConnections(f.graph).complete, "state-read lane fixture starts with unresolved dependencies");
        ::wolvrix::lib::transform::SemanticExchangeOptions options;
        options.directory = std::filesystem::path(WOLVRIX_DCE_ARRAY_UPDATE_ARTIFACT_DIR) / name;
        options.pass = "dead-code-elim";
        exchange = std::make_unique<::wolvrix::lib::transform::SemanticNodeExchange>(f.graph, options);
    }
    f.graph.freeze();
    dce(f);
    if (exchange) { exchange->finish("dead-code-elim"); exchange.reset(); }
    require(!alive(f.graph, declaration) && !alive(f.graph, readOp),
            "replacing an unused read lane incorrectly protected its original state family");
    for (const auto operand : f.graph.opOperands(packedOp))
        require(f.graph.valueDef(operand).valid(), "unused state-read lane became an undriven packed operand");
    if (nodes) require(!f.graph.semanticTree()->contains(stateOwner) && ::wolvrix::lib::transform::semanticConnections(f.graph).complete,
                       "unused state-read lane retained its Node or introduced unresolved dependencies");
    compareAndIdempotent(f, samples, expected);
}

void stateDemandAcrossCycles(bool nodes) {
    Fixture f("CombArrayUpdateStateDemand", nodes);
    const auto base = f.constant("base", "48'h605040302010", {2, 3});
    const auto p0 = f.constant("p0", "8'h12"), p1 = f.constant("p1", "8'h34");
    const auto payload = f.input("payload", 8);
    const auto row = f.array("row", std::array{p0, p1, payload});
    const auto yes = f.constant("yes", "1'b1"), index = f.constant("index", "1'b1");
    const auto result = f.update("updated", base,
        std::array{::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{yes, std::array{index}, row}});
    const auto state = f.graph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl, f.graph.internSymbol("state"));
    ::wolvrix::lib::dialect::grh::setStateLogicalType(f.graph, state, f.graph.valueLogicalType(result));
    const auto clock = f.input("clock", 1);
    const auto writer = f.graph.createOperation(::wolvrix::lib::dialect::grh::op::registerWritePort, f.graph.internSymbol("write"));
    for (const auto argument : {yes, result, clock}) f.graph.addOperand(writer, argument);
    f.graph.setAttr(writer, "regSymbol", std::string("state"));
    f.graph.setAttr(writer, "eventEdge", std::vector<std::string>{"posedge"});
    f.graph.setAttr(writer, "writerOrder", int64_t{0});
    const auto read = f.graph.createValue(f.graph.valueLogicalType(result));
    const auto reader = f.graph.createOperation(::wolvrix::lib::dialect::grh::op::registerReadPort, f.graph.internSymbol("read"));
    f.graph.addResult(reader, read);
    f.graph.setAttr(reader, "regSymbol", std::string("state"));
    if (nodes) {
        f.own("state", read);
        const auto ids = f.graph.valueSemanticIds(read);
        f.graph.setOpSemanticIds(state, ids);
        f.graph.setOpSemanticIds(writer, ids);
    }
    f.slice("out", read, 40, 8);
    const auto p0Def = f.graph.valueDef(p0), p1Def = f.graph.valueDef(p1);
    std::vector<Inputs> samples;
    for (uint64_t cycle = 0; cycle != 12; ++cycle)
        samples.push_back({{"clock", cycle % 2}, {"payload", 7 + cycle * 13}});
    const auto expected = observations(f.graph, samples);
    dce(f);
    require(!alive(f.graph, p0Def) && !alive(f.graph, p1Def) && alive(f.graph, writer),
            "state output demand was not mapped into row-local payload coordinates");
    compareAndIdempotent(f, samples, expected);
}
} // namespace

int main() {
    try {
        for (const bool nodes : {false, true}) {
            disabledOobDisjoint(nodes);
            reverseOverlapAndLocalRegion(nodes, false);
            lateWholeOverwrite(nodes, false);
            lateWholeOverwrite(nodes, true);
            dynamicAndFourState(nodes, nullptr, nullptr);
            dynamicAndFourState(nodes, "1'bx", "1'b1");
            dynamicAndFourState(nodes, "1'bz", "1'b1");
            dynamicAndFourState(nodes, "1'b1", "2'bx1");
            dynamicAndFourState(nodes, "1'b1", "2'bz0");
            fullCoverageAndSnapshot(nodes);
            partialBaseAndRebasedSuffix(nodes, false);
            partialBaseAndRebasedSuffix(nodes, true);
            sizeOneAxes(nodes);
            stateDemandAcrossCycles(nodes);
            partialPackedOperands(nodes, false);
            partialPackedOperands(nodes, true);
            for (unsigned stateKind = 0; stateKind != 3; ++stateKind) {
                unusedStateReadLane(nodes, false, stateKind);
                unusedStateReadLane(nodes, true, stateKind);
            }
        }
        for (const bool ownerless : {false, true}) {
            zeroBaseOwnership(ownerless);
            sharedPlaceholderOwnership(ownerless);
        }
        placeholderDropsOnlyItsNativeReference();
        arrayUpdateRemapsNativeReferences();
        reverseOverlapAndLocalRegion(true, true);
    } catch (const std::exception &error) {
        std::cerr << "[dce-array-update-tests] " << activeCase << " nodes=" << activeNodes
                  << ": " << error.what() << '\n';
        return 1;
    }
    return 0;
}
