#include "grhsim_partition_fixture.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "transform/pass_factory.hpp"
#include "transform/grhsim/validation.hpp"

namespace {
using namespace partition_test;

void testConesHistoriesAndRestart() {
    Fixture fixture;
    auto& graph = fixture.graph;
    const auto clk = fixture.input("clk"), enable = fixture.input("enable");
    const auto address = fixture.input("address", 2), data = fixture.input("data", 8);
    const auto one = fixture.constant(1, "1'h1");
    const auto memory = fixture.state("memory", 32, {4});
    graph.setAttr(memory, "initSpecValues", std::vector<std::string>{"32'h01010101"});
    const auto q = fixture.state("q", 8);
    const auto loaded = fixture.read(memory, {address});
    const auto bit = fixture.compute(::wolvrix::lib::dialect::grh::op::sliceStatic, Fixture::type(1), {loaded});
    graph.setAttr(graph.valueDef(bit), "sliceStart", int64_t{0}); graph.setAttr(graph.valueDef(bit), "sliceEnd", int64_t{0});
    const auto gated = fixture.compute(::wolvrix::lib::dialect::grh::op::bitAnd, Fixture::type(1), {clk, bit});
    fixture.write(::wolvrix::lib::dialect::grh::op::registerWritePort, q, {enable, loaded, gated});
    fixture.write(::wolvrix::lib::dialect::grh::op::registerWriteArrayPort, memory, {enable, address, data, clk});
    graph.bindOutputPort("value", loaded); graph.bindOutputPort("q", fixture.read(q));
    const auto monitor = fixture.task("monitor", {one, loaded});
    fixture.task("strobe", {enable, loaded, gated}, {"posedge"});
    fixture.convert();
    const auto read = graph.valueDef(loaded);
    auto& tree = graph.getOrCreateSemanticTree("source", "top", "top");
    const auto addressNode = graph.addSemanticNode({0, tree.root(), "address", {}, {address}});
    const auto readNode = graph.addSemanticNode({0, tree.root(), "read", {read}, {loaded}});
    const auto monitorNode = graph.addSemanticNode({0, tree.root(), "monitor", {monitor}, {}});
    graph.addSemanticBoundaryUse({addressNode, readNode, address, read, 0, "data"});
    ::wolvrix::lib::core::SemanticBinding readBinding;
    readBinding.semantic = readNode;
    readBinding.role = ::wolvrix::lib::core::SemanticBindingRole::RegisterCurrent;
    readBinding.operation = read;
    readBinding.value = loaded;
    readBinding.sourceWidth = 8;
    graph.addSemanticBinding(readBinding);
    const auto reference = fixture.design.clone();
    const auto detectors = count(graph, ::wolvrix::lib::dialect::grhsim::op::edgeDetect);
    require(fixture.session.empty(), "conversion/simplify published a plan");
    run(fixture.design, "split-event-and-output", fixture.session);
    require(count(graph, ::wolvrix::lib::dialect::grh::op::registerReadArrayPort) == 3, "dynamic-address read cone not extracted into all three regions");
    require(count(graph, ::wolvrix::lib::dialect::grhsim::op::edgeDetect) == detectors && count(graph, ::wolvrix::lib::dialect::grhsim::op::edgeDetect, {"event"}) == detectors, "detector/history was copied");
    require(count(graph, ::wolvrix::lib::dialect::grhsim::op::historyWrite, {"output"}) == 2, "free monitor lacks condition/argument histories");
    for (const auto op : graph.operations()) {
        const auto kind = graph.opKind(op);
        if (kind == ::wolvrix::lib::dialect::grh::op::registerDecl || kind == ::wolvrix::lib::dialect::grh::op::dpicImport) require(owner(graph, op).empty(), "declaration acquired an owner");
        else require(owner(graph, op).size() == 1, "first split prematurely refined a region");
        if (kind == ::wolvrix::lib::dialect::grh::op::registerReadArrayPort) {
            const auto members = graph.opSemanticIds(op);
            const auto result = graph.opResults(op).front();
            require(members.size() == 1 && members.front() == readNode &&
                    graph.semanticBoundaryUsesForOperation(op) ==
                        std::vector<::wolvrix::lib::core::SemanticBoundaryUse>{{addressNode, readNode, address, op, 0, "data"}},
                    "read replica lost its source membership or address boundary");
            auto binding = readBinding;
            binding.operation = op;
            binding.value = result;
            require(graph.semanticBindingsForOperation(op) == std::vector{binding},
                    "read replica lost its register-current endpoint");
        }
        if (kind == ::wolvrix::lib::dialect::grhsim::op::historyWrite) {
            const auto members = graph.opSemanticIds(op);
            require(members.size() == 1 && members.front() == monitorNode,
                    "output history lost the originating monitor Node");
        }
    }
    require(graph.validateSemanticTree().empty() && graph.validateSemanticBindings().empty(),
            "event/output split invalidated the SemanticTree");
    const auto checkpoint = json(fixture.design);
    const auto stamp = ::wolvrix::lib::core::DesignStamp::capture(graph);
    run(fixture.design, "split-event-and-output", fixture.session);
    require(checkpoint == json(fixture.design) && stamp.matches(graph), "event split is not idempotent");
    auto candidate = ::wolvrix::lib::core::Design::fromJsonString(checkpoint);
    std::vector<std::map<std::string, uint64_t>> inputs;
    for (unsigned i = 0; i < 64; ++i) inputs.push_back({{"clk", (i / 2) & 1}, {"enable", i % 7 != 0}, {"address", (i / 4) & 3}, {"data", (i * 3) & 255}});
    inputs.push_back(inputs.back()); inputs.push_back(inputs.back());
    compare(reference, candidate, {"memory", "q"}, inputs, "event-output");
    run(candidate, "split-nonsink-and-sink", fixture.session);
    require(fixture.session.empty(), "split published an extra plan");
    const auto generalCheckpoint = json(candidate);
    const auto generalStamp = ::wolvrix::lib::core::DesignStamp::capture(*candidate.findGraph("top"));
    run(candidate, "split-nonsink-and-sink", fixture.session);
    require(generalCheckpoint == json(candidate) && generalStamp.matches(*candidate.findGraph("top")), "General split is not idempotent");
    candidate = ::wolvrix::lib::core::Design::fromJsonString(json(candidate));
    compare(reference, candidate, {"memory", "q"}, inputs, "nonsink-sink");
    run(candidate, "partition-nonsink", fixture.session, {"-max-supernode-nodes=4"});
    require(fixture.session.empty(), "activity cutter published an extra plan");
    const auto activity = json(candidate);
    const auto activityStamp = ::wolvrix::lib::core::DesignStamp::capture(*candidate.findGraph("top"));
    partition_test::checkpoint(candidate, "nonsink-partitioned");
    run(candidate, "partition-nonsink", fixture.session, {"-max-supernode-nodes=4"});
    require(activity == json(candidate) && activityStamp.matches(*candidate.findGraph("top")), "activity cutter is not idempotent");
    candidate = ::wolvrix::lib::core::Design::fromJsonString(activity);
    run(candidate, "partition-sink", fixture.session);
    const auto& schedule = sim::requireSinkSchedule(&fixture.session, *candidate.findGraph("top"));
    compare(reference, candidate, {"memory", "q"}, inputs, "sink-schedule", &schedule);
    auto reloaded = ::wolvrix::lib::core::Design::fromJsonString(json(candidate));
    rejects([&] { sim::requireSinkSchedule(&fixture.session, *reloaded.findGraph("top")); }, "load reused resolved schedule");
    run(reloaded, "partition-sink", fixture.session);
    const auto& rebuilt = sim::requireSinkSchedule(&fixture.session, *reloaded.findGraph("top"));
    compare(reference, reloaded, {"memory", "q"}, inputs, "sink-restart", &rebuilt);
}

void testSizePolicyAndFailures() {
    Fixture fixture;
    const auto clk = fixture.input("clk"), enable = fixture.input("enable");
    const auto small = fixture.state("smallArray", 32, {4});
    const auto large = fixture.state("largeScalar", 512);
    const auto d32 = fixture.input("d32", 32);
    const auto d512 = fixture.compute(::wolvrix::lib::dialect::grh::op::replicate, Fixture::type(512), {d32});
    fixture.graph.setAttr(fixture.graph.valueDef(d512), "rep", int64_t{16});
    const auto smallWrite = fixture.write(::wolvrix::lib::dialect::grh::op::registerWritePort, small, {enable, d32, clk});
    const auto largeWrite = fixture.write(::wolvrix::lib::dialect::grh::op::registerWritePort, large, {enable, d512, clk});
    fixture.convert();
    const auto before = json(fixture.design);
    require(!run(fixture.design, "partition-nonsink", fixture.session, {}, false) && before == json(fixture.design), "out-of-order pass mutated the graph");
    fixture.split();
    require(owner(fixture.graph, smallWrite) == Owner{"general", "small-sink"}, "small array classified by shape");
    require(owner(fixture.graph, largeWrite) == Owner{"general", "large-sink"}, "large scalar classified by shape");
    const auto split = json(fixture.design);
    require(!run(fixture.design, "split-nonsink-and-sink", fixture.session, {"-mem-min-bytes=128"}, false) && split == json(fixture.design), "threshold changed without restarting from prior stage");
    auto& graph = fixture.graph;
    graph.setAttr(smallWrite, sim::kPartition, Owner{"general"});
    require(!sim::verifyGraph(graph).empty(), "parent container accepted direct member");
    graph.setAttr(smallWrite, sim::kPartition, Owner{"general", "small-sink"});
    const auto input = graph.opOperands(largeWrite)[2];
    const auto def = graph.valueDef(input);
    require(def.valid(), "large data has no computation");
    graph.setAttr(def, sim::kPartition, Owner{"output"});
    require(!sim::verifyGraph(graph).empty(), "ordinary Output-to-General dependency accepted");
    for (const std::string_view name : {"split-event-and-output", "split-nonsink-and-sink", "partition-nonsink", "partition-sink"}) {
        std::string error;
        const std::array<std::string_view, 1> lines{"-max-function-lines=4"};
        require(!tx::makePass(name, lines, error), "chunk parameter accepted by partition pass");
    }
}

void testActivityAndCloneIsolation() {
    Fixture fixture;
    const auto x = fixture.input("x", 8), a = fixture.input("a", 8), b = fixture.input("b", 8);
    const auto one = fixture.constant(1, "1'h1");
    const auto inverted = fixture.compute(::wolvrix::lib::dialect::grh::op::bitNot, Fixture::type(8), {x});
    fixture.graph.setAttr(fixture.graph.valueDef(inverted), "originModules", std::vector<std::string>{"top$shared"});
    const auto left = fixture.compute(::wolvrix::lib::dialect::grh::op::add, Fixture::type(8), {inverted, a});
    const auto right = fixture.compute(::wolvrix::lib::dialect::grh::op::bitXor, Fixture::type(8), {inverted, b});
    fixture.task("display", {one, left}); fixture.task("display", {one, right});
    fixture.convert(); const auto reference = fixture.design.clone(); fixture.split();
    const auto split = json(fixture.design);
    run(fixture.design, "partition-nonsink", fixture.session, {"-max-supernode-nodes=1"});
    std::set<Owner> owners;
    std::size_t nots = 0;
    for (const auto op : fixture.graph.operations()) if (fixture.graph.opKind(op) == ::wolvrix::lib::dialect::grh::op::bitNot) {
        ++nots; owners.insert(owner(fixture.graph, op));
        require(::wolvrix::lib::core::readAttribute<std::vector<std::string>>(fixture.graph, op, "originModules") == std::vector<std::string>{"top$shared"}, "boundary clone lost source annotation");
    }
    require(nots == 1 && owners.size() == 1, "clone introduced an unavailable input activation");
    require(count(fixture.graph, ::wolvrix::lib::dialect::grh::op::bitNot) == 1, "partition simplify changed bounded sharing");
    run(fixture.design, "partition-sink", fixture.session);
    const auto& schedule = sim::requireSinkSchedule(&fixture.session, fixture.graph);
    std::vector<std::map<std::string, uint64_t>> inputs;
    for (unsigned i = 0; i < 128; ++i) inputs.push_back({{"x", i}, {"a", i * 17}, {"b", i * 11}});
    compare(reference, fixture.design, {}, inputs, "activity-clones", &schedule);
    auto noClone = ::wolvrix::lib::core::Design::fromJsonString(split);
    run(noClone, "partition-nonsink", fixture.session, {"-max-supernode-nodes=1", "-clone-shared=0"});
    require(count(*noClone.findGraph("top"), ::wolvrix::lib::dialect::grh::op::bitNot) == 1, "clone disable option ignored");
}

void testEffectSampling() {
    Fixture fixture;
    const auto input = fixture.input("input", 8), one = fixture.constant(1, "1'h1");
    const auto import = fixture.graph.createOperation(::wolvrix::lib::dialect::grh::op::dpicImport, fixture.graph.internSymbol("dpi"));
    fixture.graph.setAttr(import, "argsName", std::vector<std::string>{"in"});
    fixture.graph.setAttr(import, "argsDirection", std::vector<std::string>{"input"});
    fixture.graph.setAttr(import, "argsWidth", std::vector<int64_t>{8}); fixture.graph.setAttr(import, "argsSigned", std::vector<bool>{false});
    fixture.graph.setAttr(import, "hasReturn", true); fixture.graph.setAttr(import, "returnWidth", int64_t{8}); fixture.graph.setAttr(import, "returnSigned", false);
    const auto call = fixture.graph.createOperation(::wolvrix::lib::dialect::grh::op::dpicCall, fixture.graph.internSymbol("call"));
    const auto result = fixture.graph.createValue(Fixture::type(8));
    fixture.graph.addOperand(call, one); fixture.graph.addOperand(call, input); fixture.graph.addResult(call, result);
    fixture.graph.setAttr(call, "targetImportSymbol", std::string("dpi"));
    fixture.graph.bindOutputPort("dpi", result);
    const auto random = fixture.compute(::wolvrix::lib::dialect::grh::op::systemFunction, Fixture::type(32), {});
    fixture.graph.setAttr(fixture.graph.valueDef(random), "name", std::string("random"));
    fixture.graph.bindOutputPort("random", random);
    fixture.convert(); const auto reference = fixture.design.clone(); fixture.split(); fixture.partition();
    require(count(fixture.graph, ::wolvrix::lib::dialect::grhsim::op::dpiCall) == 1 && count(fixture.graph, ::wolvrix::lib::dialect::grhsim::op::systemFunction) == 1, "effectful call/sample cloned for Output");
    const auto& schedule = sim::requireSinkSchedule(&fixture.session, fixture.graph);
    compare(reference, fixture.design, {}, {{{"input", 0}}, {{"input", 1}}, {{"input", 1}}, {{"input", 255}}}, "effect-sampling", &schedule);
}

void testActivityWeightsAndQuotientValidation() {
    Fixture fixture;
    const auto c0 = fixture.input("c0"), c1 = fixture.input("c1"), en = fixture.input("en"), data = fixture.input("data");
    const auto q0 = fixture.state("q0", 1), q1 = fixture.state("q1", 1);
    fixture.write(::wolvrix::lib::dialect::grh::op::registerWritePort, q0, {en, data, c0});
    fixture.write(::wolvrix::lib::dialect::grh::op::registerWritePort, q1, {en, data, c1});
    fixture.convert();
    const auto detectors = [&] {
        std::vector<::wolvrix::lib::core::OperationId> ops;
        for (const auto op : fixture.graph.operations()) if (fixture.graph.opKind(op) == ::wolvrix::lib::dialect::grhsim::op::edgeDetect) ops.push_back(op);
        return ops;
    }();
    require(detectors.size() == 2, "activity fixture lost its two clocks");
    const auto f0 = fixture.graph.opResults(detectors[0])[0], f1 = fixture.graph.opResults(detectors[1])[0];
    const auto a = fixture.compute(::wolvrix::lib::dialect::grh::op::bitNot, Fixture::type(1), {f0});
    const auto b = fixture.compute(::wolvrix::lib::dialect::grh::op::bitXor, Fixture::type(1), {f0, f1});
    const auto c = fixture.compute(::wolvrix::lib::dialect::grh::op::bitNot, Fixture::type(1), {f1});
    for (const auto value : {a, b, c}) fixture.graph.addDeclaredSymbol(fixture.graph.valueSymbol(value));
    fixture.split();
    const auto checkpoint = json(fixture.design);
    const auto sameSupernode = [](const ::wolvrix::lib::core::Graph& graph, ::wolvrix::lib::core::ValueId x, ::wolvrix::lib::core::ValueId y) {
        const auto left = owner(graph, graph.valueDef(x)), right = owner(graph, graph.valueDef(y));
        return left.size() == 4 && right.size() == 4 && left[2] == right[2];
    };
    for (unsigned hot = 0; hot < 2; ++hot) {
        auto candidate = ::wolvrix::lib::core::Design::fromJsonString(checkpoint);
        auto& graph = *candidate.findGraph("top");
        graph.setAttr(detectors[hot], "grhsim.activity", int64_t{100});
        run(candidate, "partition-nonsink", fixture.session,
            {"-max-supernode-nodes=2", "-clone-shared=0"});
        require(sameSupernode(graph, b, hot == 0 ? a : c) && !sameSupernode(graph, a, c),
                "activity weights did not change the cut at the shared input");
    }
    for (const int64_t weight : {int64_t{-1}, INT64_MAX}) {
        auto invalid = ::wolvrix::lib::core::Design::fromJsonString(checkpoint);
        auto& invalidGraph = *invalid.findGraph("top");
        for (const auto detector : detectors) invalidGraph.setAttr(detector, "grhsim.activity", weight);
        const auto unchanged = json(invalid);
        require(!run(invalid, "partition-nonsink", fixture.session,
            {"-max-supernode-nodes=2", "-segment-penalty=2", "-clone-shared=0"}, false) &&
            unchanged == json(invalid), "invalid/overflowing activity cost mutated the graph");
    }
    // Acyclic ops can still form a cyclic partition quotient: a -> b -> c
    // cannot put a/c in one leaf or supernode while b belongs to another.
    auto& graph = fixture.graph;
    graph.replaceOperand(graph.valueDef(b), 0, a);
    graph.replaceOperand(graph.valueDef(c), 0, b);
    graph.setAttr(graph.valueDef(a), sim::kPartition, Owner{"general", "nonsink", "s0", "n0"});
    graph.setAttr(graph.valueDef(b), sim::kPartition, Owner{"general", "nonsink", "s1", "n1"});
    graph.setAttr(graph.valueDef(c), sim::kPartition, Owner{"general", "nonsink", "s0", "n0"});
    graph.setMetadata("grhsim.nonsinkConfig", std::string("fixture"));
    require(sim::verifyGraph(graph).find("Cyclic virtual partition") != std::string::npos, "cyclic leaf quotient accepted");
    graph.setAttr(graph.valueDef(c), sim::kPartition, Owner{"general", "nonsink", "s0", "n2"});
    require(sim::verifyGraph(graph).find("Cyclic virtual partition") != std::string::npos, "cyclic supernode quotient accepted");
}

void testPulseOutputAndFourStateHistories() {
    Fixture pulse;
    const auto clock = pulse.input("clock"), enable = pulse.input("enable"), data = pulse.input("data");
    const auto q = pulse.state("q", 1);
    pulse.write(::wolvrix::lib::dialect::grh::op::registerWritePort, q, {enable, data, clock});
    pulse.convert();
    for (const auto op : pulse.graph.operations()) if (pulse.graph.opKind(op) == ::wolvrix::lib::dialect::grhsim::op::edgeDetect)
        pulse.graph.bindOutputPort("pulse", pulse.graph.opResults(op)[0]);
    const auto reference = pulse.design.clone();
    pulse.split(); pulse.partition();
    const auto& schedule = sim::requireSinkSchedule(&pulse.session, pulse.graph);
    compare(reference, pulse.design, {"q"}, {{{"clock", 1}, {"enable", 1}, {"data", 1}},
        {{"clock", 0}}, {{"clock", 1}}, {{"clock", 1}}}, "pulse-output", &schedule);

    Fixture fourState;
    const auto cond = fourState.input("cond");
    const auto x = fourState.constant(8, "8'hx");
    const auto real = fourState.graph.createValue(::wolvrix::lib::core::LogicalType{::wolvrix::lib::core::ValueType::Real, 64, false, ::wolvrix::lib::core::LogicDomain::FourState, {}});
    const auto string = fourState.graph.createValue(::wolvrix::lib::core::LogicalType{::wolvrix::lib::core::ValueType::String, 0, false, ::wolvrix::lib::core::LogicDomain::FourState, {}});
    fourState.graph.bindInputPort("real", real); fourState.graph.bindInputPort("string", string);
    fourState.task("monitor", {cond, x, real, string});
    run(fourState.design, "grhsim-dialect-translate", fourState.session, {"-logic-domain=4state"});
    fourState.split(); fourState.partition();
    require(count(fourState.graph, ::wolvrix::lib::dialect::grhsim::op::historyWrite) == 4, "mixed-type monitor did not get complete history");
    require(fourState.graph.valueDomain(x) == ::wolvrix::lib::core::LogicDomain::FourState, "partitioning projected four-state values");
    for (const auto op : fourState.graph.operations()) if (fourState.graph.opKind(op) == ::wolvrix::lib::dialect::grhsim::op::historyWrite)
        require(::wolvrix::lib::dialect::grh::stateLogicalType(fourState.graph, ::wolvrix::lib::dialect::grhsim::writerTarget(fourState.graph, op)) ==
            fourState.graph.valueLogicalType(fourState.graph.opOperands(op)[0]), "history lost its complete type");
    auto restored = ::wolvrix::lib::core::Design::fromJsonString(json(fourState.design));
    run(restored, "partition-sink", fourState.session);
}
}

int main() {
    try {
        testConesHistoriesAndRestart(); testSizePolicyAndFailures(); testActivityAndCloneIsolation();
        testEffectSampling(); testActivityWeightsAndQuotientValidation();
        testPulseOutputAndFourStateHistories();
    }
    catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
