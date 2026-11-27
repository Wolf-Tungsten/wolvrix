#include "dialect/grh/comb_array_update.hpp"
#include "dialect/grh/ops.hpp"
#include "transform/semantic_exchange.hpp"
#include "core/transform.hpp"
#include "transform/dead_code_elim.hpp"
#include "transform/verify.hpp"
#include "grhsim_oracle.hpp"

#include <algorithm>
#include <array>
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

void require(bool condition, const char *message) {
    if (!condition) throw std::runtime_error(message);
}

bool alive(const Graph &graph, ValueId value) {
    const auto values = graph.values();
    return std::find(values.begin(), values.end(), value) != values.end();
}

struct Fixture {
    Design design;
    Graph &graph;
    std::vector<std::string> inputNames;
    std::vector<int64_t> inputNodes;
    explicit Fixture(const char *name) : graph(design.createGraph(name)) {
        design.markAsTop(name);
        graph.getOrCreateSemanticTree("test", "test", name);
    }

    SemanticId own(const std::string &name, ValueId value) {
        const auto producer = graph.valueDef(value);
        return graph.addSemanticNode({0, graph.semanticTree()->root(), name,
            producer ? std::vector<OperationId>{producer} : std::vector<OperationId>{}, {value}});
    }

    ValueId constant(const std::string &name, const char *literal, std::vector<int64_t> shape = {}) {
        const auto bits = slang::SVInt::fromString(literal);
        const auto value = graph.createValue(graph.internSymbol(name),
            {ValueType::Logic, static_cast<int32_t>(bits.getBitWidth()), false,
             LogicDomain::FourState, std::move(shape)});
        const auto operation = graph.createOperation(::wolvrix::lib::dialect::grh::op::constant,
            graph.internSymbol(name + "_op"));
        graph.setAttr(operation, "constValue", std::string(literal));
        graph.addResult(operation, value);
        own(name, value);
        return value;
    }

    ValueId assign(const std::string &name, ValueId source) {
        const auto value = graph.createValue(graph.internSymbol(name), graph.valueLogicalType(source));
        const auto operation = graph.createOperation(::wolvrix::lib::dialect::grh::op::assign,
            graph.internSymbol(name + "_op"));
        graph.addOperand(operation, source);
        graph.addResult(operation, value);
        own(name, value);
        return value;
    }

    ValueId input(const char *name) {
        const auto value = graph.createValue(graph.internSymbol(name),
            {ValueType::Logic, 1, false, LogicDomain::FourState, {}});
        graph.bindInputPort(name, value);
        const auto node = own(name, value);
        // Match the frontend's exact formal map: an incoming physical Value
        // alone does not establish which named input identity is protected.
        inputNames.emplace_back(name);
        inputNodes.push_back(node);
        graph.setMetadata("firrtl.semanticPortNames", inputNames);
        graph.setMetadata("firrtl.semanticPortNodes", inputNodes);
        return value;
    }

    ValueId update(ValueId base, ValueId enable, ValueId index, ValueId data, const char *name) {
        const auto value = ::wolvrix::lib::dialect::grh::createCombArrayUpdate(graph, base,
            std::array{::wolvrix::lib::dialect::grh::CombArrayUpdateEntry{enable, std::array{index}, data}});
        own(name, value);
        graph.bindOutputPort(name, value);
        return value;
    }
};

struct Observer final : SemanticExchangeObserver {
    struct Rewrite {
        OperationId operation;
        uint32_t beforeSlot;
        ValueId before;
        uint32_t afterSlot;
        ValueId after;
        std::string reason;
    };
    Graph &graph;
    std::vector<Rewrite> rewrites;
    std::vector<OperationId> prepared;
    std::vector<SemanticId> additions;
    explicit Observer(Graph &graph) : graph(graph) { graph.setSemanticExchangeObserver(this); }
    ~Observer() override { graph.setSemanticExchangeObserver(nullptr); }
    void begin(std::string_view, std::string_view) override {}
    void touch(SemanticId, bool) override {}
    void added(SemanticId node) override { additions.push_back(node); }
    void commit() override {}
    void abort() noexcept override {}
    void boundary(std::string_view, std::string_view) override {}
    void lineage(SemanticId, SemanticId, std::span<const int64_t>) override {}
    void prepareOperandRewrites(OperationId operation) override { prepared.push_back(operation); }
    void operandRewritten(OperationId operation, uint32_t beforeSlot, ValueId before,
                          uint32_t afterSlot, ValueId after, std::string_view reason) override {
        rewrites.push_back({operation, beforeSlot, before, afterSlot, after, std::string(reason)});
    }
};

bool dce(Fixture &fixture) {
    PassManager manager;
    manager.options().keepDeclaredSymbols = false;
    manager.addPass(std::make_unique<DeadCodeElimPass>());
    manager.addPass(std::make_unique<GrhVerifyPass>());
    PassDiagnostics diagnostics;
    const auto result = manager.run(fixture.design, diagnostics);
    require(result.success && !diagnostics.hasError(), "DCE or verification failed");
    require(fixture.graph.validateUseLists().empty(), "operand/user lists are inconsistent");
    require(fixture.graph.validateSemanticTree().empty(), "SemanticTree is inconsistent");
    for (const auto operation : fixture.graph.operations()) {
        if (fixture.graph.opKind(operation) != ::wolvrix::lib::dialect::grh::op::combArrayUpdate) continue;
        require(::wolvrix::lib::dialect::grh::verifyCombArrayUpdate(fixture.graph, operation).empty(), "CombArrayUpdate became malformed");
        for (const auto operand : fixture.graph.opOperands(operation))
            require(fixture.graph.valueDef(operand).valid() || fixture.graph.valueIsInput(operand),
                    "a live CombArrayUpdate operand lost its definition");
    }
    return result.changed;
}

std::vector<Outputs> observations(const Graph &graph, const std::vector<Inputs> &samples) {
    grhsim_test::Oracle oracle(graph, {}, nullptr, true);
    std::vector<Outputs> result;
    for (const auto &sample : samples) result.push_back(oracle.eval(sample).outputs);
    return result;
}

void requireCompleteConnections(const Graph &graph) {
    const auto snapshot = ::wolvrix::lib::transform::semanticConnections(graph);
    for (const auto &connection : snapshot.connections)
        if (!connection.resolved())
            std::cerr << "unresolved public dependency: target=" << connection.target
                      << " name=" << graph.semanticTree()->name(connection.target)
                      << " reason=" << connection.reason << '\n';
    require(snapshot.complete, "singleton fixture has unresolved public dependencies");
}

void provenZeroAndSharedPlaceholders() {
    Fixture fixture("SingletonZero");
    auto &graph = fixture.graph;
    const auto base = fixture.constant("base", "8'ha5", {1});
    const auto data = fixture.constant("data", "8'hz3");
    const auto enable = fixture.input("enable");
    const auto zeroA = fixture.constant("zeroA", "1'b0");
    const auto zeroB = fixture.constant("zeroB", "1'b0");
    const auto wideZero = fixture.constant("wideZero", "65'h0");
    const auto indexA = fixture.assign("indexA", zeroA);
    const auto indexB = fixture.assign("indexB", zeroB);
    const auto indexWide = fixture.assign("indexWide", wideZero);
    const auto outA = fixture.update(base, enable, indexA, data, "outA");
    const auto outB = fixture.update(base, enable, indexB, data, "outB");
    const auto outWide = fixture.update(base, enable, indexWide, data, "outWide");
    const auto operation = graph.valueDef(outA);
    const auto enableOwner = graph.valueSemanticIds(enable).front();
    const auto indexOwner = graph.valueSemanticIds(indexA).front();
    const auto dataOwner = graph.valueSemanticIds(data).front();
    const auto updateOwner = graph.valueSemanticIds(outA).front();
    graph.addSemanticBoundaryUse({indexOwner, updateOwner, indexA, operation, 2, "data"});
    graph.addSemanticBoundaryUse({dataOwner, updateOwner, data, operation, 3, "data"});
    const auto nodesBefore = graph.semanticTree()->nodeIds();
    const auto typeBefore = graph.valueLogicalType(indexA);
    const auto wideTypeBefore = graph.valueLogicalType(indexWide);
    const auto baseTypeBefore = graph.valueLogicalType(base);
    const auto resultTypeBefore = graph.valueLogicalType(outA);
    const std::vector<Inputs> samples{{{"enable", 0}}, {{"enable", 1}}};
    const auto expected = observations(graph, samples);
    requireCompleteConnections(graph);
    graph.freeze();
    {
        Observer observer(graph);
        require(dce(fixture), "singleton named indices were not eliminated");
        const auto replacement = graph.opOperands(operation)[2];
        require(replacement != indexA && !alive(graph, indexA) && !alive(graph, zeroA) &&
                !alive(graph, indexB) && !alive(graph, indexWide),
                "an actual index operand still references its old named producer");
        require(graph.valueLogicalType(replacement) == typeBefore &&
                graph.valueLogicalType(graph.opOperands(graph.valueDef(outWide))[2]) == wideTypeBefore,
                "zero replacement changed the actual index LogicalType");
        const ::wolvrix::lib::dialect::grh::CombArrayUpdateView update(graph, operation);
        require(update.size() == 1 && (*update.begin()).indices.size() == 1 &&
                graph.valueLogicalType(update.base()) == baseTypeBefore &&
                graph.valueLogicalType(outA) == resultTypeBefore,
                "singleton repair changed CombArrayUpdate dimensions or operand layout");
        require(graph.valueSemanticIds(replacement).empty() &&
                graph.opOperands(graph.valueDef(outB))[2] == replacement &&
                graph.opOperands(graph.valueDef(outWide))[2] != replacement,
                "same-type placeholders were duplicated or distinct types were merged");
        require(!graph.semanticTree()->contains(indexOwner) && graph.semanticTree()->contains(updateOwner),
                "named index survived or its actual update owner was retired");
        require(graph.semanticTree()->contains(enableOwner), "the exact top input identity was retired");
        for (const auto node : graph.semanticTree()->nodeIds())
            require(std::find(nodesBefore.begin(), nodesBefore.end(), node) != nodesBefore.end(),
                    "DCE introduced a public SemanticTree Node");
        require(observer.additions.empty(), "observer reported a newly added public Node");
        require(std::find(observer.prepared.begin(), observer.prepared.end(), operation) != observer.prepared.end(),
                "observer did not prepare the actual operand rewrite");
        require(std::any_of(observer.rewrites.begin(), observer.rewrites.end(), [&](const auto &rewrite) {
            return rewrite.operation == operation && rewrite.beforeSlot == 2 && rewrite.before == indexA;
        }) && std::any_of(observer.rewrites.begin(), observer.rewrites.end(), [&](const auto &rewrite) {
            return rewrite.operation == operation && rewrite.afterSlot == 2 && rewrite.after == replacement;
        }), "observer omitted the original or replacement index slot");
        const auto uses = graph.semanticBoundaryUsesForOperation(operation);
        require(std::none_of(uses.begin(), uses.end(), [&](const auto &use) { return use.source == indexOwner; }) &&
                std::any_of(uses.begin(), uses.end(), [&](const auto &use) {
                    return use.source == dataOwner && use.value == data && use.operandIndex == 3;
                }), "index repair retained its false native boundary or lost the data boundary");
    }
    require(observations(graph, samples) == expected, "singleton zero rewrite changed observations");
    requireCompleteConnections(graph);
    require(!dce(fixture), "second DCE did not reuse the anonymous zeros");
    require(observations(graph, samples) == expected, "second DCE changed observations");
}

void unknownAndNonSingletonIndices(const char *name, const char *literal, int64_t extent) {
    Fixture fixture(name);
    auto &graph = fixture.graph;
    const auto base = fixture.constant("base", extent == 1 ? "8'ha5" : "16'h3ca5", {extent});
    const auto data = fixture.constant("data", "8'hz3");
    const auto enable = fixture.constant("enable", "1'bx");
    const auto index = fixture.assign("index", fixture.constant("indexBits", literal));
    const auto indexOwner = graph.valueSemanticIds(index).front();
    const auto result = fixture.update(base, enable, index, data, "out");
    const auto operation = graph.valueDef(result);
    const std::vector<Inputs> samples{{}};
    const auto expected = observations(graph, samples);
    dce(fixture);
    require(graph.opKind(operation) == ::wolvrix::lib::dialect::grh::op::combArrayUpdate &&
            graph.opOperands(operation)[2] == index && alive(graph, index) &&
            graph.semanticTree()->contains(indexOwner),
            "an unknown or non-singleton address was replaced by zero");
    require(observations(graph, samples) == expected, "conservative index case changed four-state observations");
    require(!dce(fixture), "conservative index case was not idempotent");
}

void dynamicSingletonIndex() {
    Fixture fixture("SingletonDynamicIndex");
    auto &graph = fixture.graph;
    const auto base = fixture.constant("base", "8'ha5", {1});
    const auto data = fixture.constant("data", "8'hz3");
    const auto enable = fixture.constant("enable", "1'b1");
    const auto index = fixture.assign("index", fixture.input("address"));
    const auto result = fixture.update(base, enable, index, data, "out");
    const auto operation = graph.valueDef(result);
    const std::vector<Inputs> samples{{{"address", 0}}, {{"address", 1}}};
    const auto expected = observations(graph, samples);
    dce(fixture);
    require(graph.opOperands(operation)[2] == index && alive(graph, index),
            "dynamic singleton address lost its out-of-bounds behavior");
    require(observations(graph, samples) == expected,
            "dynamic singleton address changed observations");
    require(!dce(fixture), "dynamic singleton address was not idempotent");
}

void outOfBoundsSingleton() {
    Fixture fixture("SingletonOutOfBounds");
    auto &graph = fixture.graph;
    const auto base = fixture.constant("base", "8'ha5", {1});
    const auto data = fixture.constant("data", "8'h3c");
    const auto enable = fixture.constant("enable", "1'bx");
    const auto index = fixture.constant("index", "1'b1");
    const auto result = fixture.update(base, enable, index, data, "out");
    const std::vector<Inputs> samples{{}};
    const auto expected = observations(graph, samples);
    dce(fixture);
    require(observations(graph, samples) == expected,
            "out-of-bounds singleton index became an enabled zero-index write");
}

void zeroIndexUnknownEnable() {
    Fixture fixture("SingletonUnknownEnable");
    auto &graph = fixture.graph;
    const auto base = fixture.constant("base", "8'h3c", {1});
    const auto data = fixture.constant("data", "8'hz5");
    const auto enable = fixture.constant("enable", "1'bx");
    const auto index = fixture.assign("index", fixture.constant("indexBits", "1'b0"));
    const auto result = fixture.update(base, enable, index, data, "out");
    const auto operation = graph.valueDef(result);
    const std::vector<Inputs> samples{{}};
    const auto expected = observations(graph, samples);
    dce(fixture);
    require(graph.opOperands(operation)[2] != index && !alive(graph, index),
            "a proven zero singleton index still carried a named dependency");
    require(observations(graph, samples) == expected,
            "zero index repair changed unknown-enable four-state merging");
}
} // namespace

int main() {
    try {
        provenZeroAndSharedPlaceholders();
        unknownAndNonSingletonIndices("SingletonUnknownX", "1'bx", 1);
        unknownAndNonSingletonIndices("SingletonUnknownZ", "1'bz", 1);
        unknownAndNonSingletonIndices("NonSingletonZero", "1'b0", 2);
        unknownAndNonSingletonIndices("NonSingletonOne", "1'b1", 2);
        dynamicSingletonIndex();
        outOfBoundsSingleton();
        zeroIndexUnknownEnable();
    } catch (const std::exception &error) {
        std::cerr << "F31 singleton index test failed: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
