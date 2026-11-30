#include "grhsim_partition_fixture.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "transform/pass_factory.hpp"
#include "transform/grhsim/validation.hpp"

#include <algorithm>

namespace {
using namespace partition_test;

void testEventOutputDemand() {
    Fixture fixture;
    auto& graph = fixture.graph;
    const auto a = fixture.input("a"), b = fixture.input("b"), clk = fixture.input("clk");
    const auto enable = fixture.input("enable");
    const auto eventOnly = fixture.compute(::wolvrix::lib::dialect::grh::op::bitAnd, Fixture::type(1), {a, b});
    const auto outputOnly = fixture.compute(::wolvrix::lib::dialect::grh::op::bitXor, Fixture::type(1), {a, b});
    const auto eventOutput = fixture.compute(::wolvrix::lib::dialect::grh::op::bitOr, Fixture::type(1), {a, b});
    const auto allRegions = fixture.compute(::wolvrix::lib::dialect::grh::op::bitNot, Fixture::type(1), {a});
    graph.bindOutputPort("output_only", outputOnly);
    graph.bindOutputPort("two_regions", eventOutput);
    graph.bindOutputPort("three_regions", allRegions);
    const auto q = fixture.state("q", 1);
    fixture.write(::wolvrix::lib::dialect::grh::op::registerWritePort, q, {enable, b, eventOnly, eventOutput, allRegions},
                  {"posedge", "posedge", "posedge"});
    const auto writer = fixture.write(::wolvrix::lib::dialect::grh::op::registerWritePort, q, {enable, allRegions, clk});
    fixture.convert();
    run(fixture.design, "split-event-output", fixture.session);

    using namespace ::wolvrix::lib::dialect::grh;
    require(count(graph, op::bitAnd) == 1 && owner(graph, graph.valueDef(eventOnly)) == Owner{"event"},
            "Event-only calculation was not moved to Event");
    require(count(graph, op::bitXor) == 1 && owner(graph, graph.valueDef(outputOnly)) == Owner{"output"},
            "Output-only calculation was not moved to Output");
    // The fire for the three-edge writer adds Event-only OR operations.
    std::set<Owner> sharedOwners;
    for (const auto candidate : graph.operations()) {
        const auto args = graph.opOperands(candidate);
        if (graph.opKind(candidate) == op::bitOr && args.size() == 2 && args[0] == a && args[1] == b)
            require(sharedOwners.insert(owner(graph, candidate)).second, "Duplicate Event/Output shared calculation in one region");
    }
    require(sharedOwners == std::set<Owner>{{"event"}, {"output"}}, "Event/Output shared calculation leaked into Compute");
    require(count(graph, op::bitNot) == 3 && count(graph, op::bitNot, {"event"}) == 1 &&
            count(graph, op::bitNot, {"output"}) == 1 && count(graph, op::bitNot, {"compute"}) == 1,
            "Three-region calculation did not get one definition per region");
    require(graph.opOperands(writer)[2] == allRegions && owner(graph, graph.valueDef(allRegions)) == Owner{"compute"},
            "Write operand stopped referring to the Compute calculation");
    for (const auto& port : graph.outputPorts())
        require(owner(graph, graph.valueDef(port.value)) == Owner{"output"}, "Output port was not rebound to its extracted definition");
}

void testConesAndRestart() {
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
    run(fixture.design, "split-event-output", fixture.session);
    require(count(graph, ::wolvrix::lib::dialect::grh::op::registerReadArrayPort) == 3, "dynamic-address read cone not extracted into all three regions");
    require(count(graph, ::wolvrix::lib::dialect::grhsim::op::edgeDetect) == detectors && count(graph, ::wolvrix::lib::dialect::grhsim::op::edgeDetect, {"event"}) == detectors, "detector/history was copied");
    require(count(graph, ::wolvrix::lib::dialect::grh::op::registerDecl) == 2 &&
            count(graph, ::wolvrix::lib::dialect::grhsim::op::systemTask, {"compute"}) == 2,
            "Deferred tasks must stay in Compute without introducing design state");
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
        if (op == monitor) {
            const auto members = graph.opSemanticIds(op);
            require(members.size() == 1 && members.front() == monitorNode,
                    "monitor lost its originating Node");
        }
    }
    require(graph.validateSemanticTree().empty() && graph.validateSemanticBindings().empty(),
            "event/output split invalidated the SemanticTree");
    const auto checkpoint = json(fixture.design);
    auto candidate = ::wolvrix::lib::core::Design::fromJsonString(checkpoint);
    std::vector<std::map<std::string, uint64_t>> inputs;
    for (unsigned i = 0; i < 64; ++i) inputs.push_back({{"clk", (i / 2) & 1}, {"enable", i % 7 != 0}, {"address", (i / 4) & 3}, {"data", (i * 3) & 255}});
    inputs.push_back(inputs.back()); inputs.push_back(inputs.back());
    compare(reference, candidate, {"memory", "q"}, inputs, "event-output");
    run(candidate, "activity-partition", fixture.session, {"-max-supernode-nodes=4"});
    require(fixture.session.empty(), "activity cutter published an extra plan");
    const auto activity = json(candidate);
    partition_test::checkpoint(candidate, "activity-partitioned");
    candidate = ::wolvrix::lib::core::Design::fromJsonString(activity);
    run(candidate, "split-compute-commit", fixture.session);
    const auto& schedule = sim::requireCommitSchedule(&fixture.session, *candidate.findGraph("top"));
    compare(reference, candidate, {"memory", "q"}, inputs, "commit-schedule", &schedule);
    auto reloaded = ::wolvrix::lib::core::Design::fromJsonString(json(candidate));
    rejects([&] { sim::requireCommitSchedule(&fixture.session, *reloaded.findGraph("top")); }, "load reused resolved schedule");
    run(reloaded, "split-compute-commit", fixture.session);
    const auto& rebuilt = sim::requireCommitSchedule(&fixture.session, *reloaded.findGraph("top"));
    compare(reference, reloaded, {"memory", "q"}, inputs, "commit-restart", &rebuilt);
}

void testCommitBoundaryAndFailures() {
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
    require(!run(fixture.design, "activity-partition", fixture.session, {}, false) && before == json(fixture.design), "out-of-order pass mutated the graph");
    fixture.split();
    require(!run(fixture.design, "split-compute-commit", fixture.session, {}, false) &&
                owner(fixture.graph, smallWrite) == Owner{"compute"},
            "Commit split before Activity changed writer ownership");
    fixture.partition();
    const auto smallOwner = owner(fixture.graph, smallWrite);
    require(smallOwner.size() == 3 && smallOwner.front() == "commit" &&
            owner(fixture.graph, largeWrite).front() == "commit",
            "Array and scalar writers must use the same Commit phase");
    auto& graph = fixture.graph;
    graph.setAttr(smallWrite, sim::kPartition, Owner{"compute", smallOwner[1], smallOwner[2]});
    require(!sim::verifyGraph(graph).empty(), "Compute accepted a split state writer");
    graph.setAttr(smallWrite, sim::kPartition, smallOwner);
    const auto input = graph.opOperands(largeWrite)[2];
    const auto def = graph.valueDef(input);
    require(def.valid(), "large data has no computation");
    graph.setAttr(def, sim::kPartition, Owner{"output"});
    require(!sim::verifyGraph(graph).empty(), "ordinary Output-to-Commit dependency accepted");
    for (const std::string_view name : {"split-event-output", "activity-partition", "split-compute-commit"}) {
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
    run(fixture.design, "activity-partition", fixture.session, {"-max-supernode-nodes=1"});
    std::set<Owner> owners;
    std::size_t nots = 0;
    for (const auto op : fixture.graph.operations()) if (fixture.graph.opKind(op) == ::wolvrix::lib::dialect::grh::op::bitNot) {
        ++nots; owners.insert(owner(fixture.graph, op));
        require(::wolvrix::lib::core::readAttribute<std::vector<std::string>>(fixture.graph, op, "originModules") == std::vector<std::string>{"top$shared"}, "boundary clone lost source annotation");
    }
    require(nots == 1 && owners.size() == 1, "clone introduced an unavailable input activation");
    require(count(fixture.graph, ::wolvrix::lib::dialect::grh::op::bitNot) == 1, "partition simplify changed bounded sharing");
    run(fixture.design, "split-compute-commit", fixture.session);
    const auto& schedule = sim::requireCommitSchedule(&fixture.session, fixture.graph);
    std::vector<std::map<std::string, uint64_t>> inputs;
    for (unsigned i = 0; i < 128; ++i) inputs.push_back({{"x", i}, {"a", i * 17}, {"b", i * 11}});
    compare(reference, fixture.design, {}, inputs, "activity-clones", &schedule);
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
    require(count(fixture.graph, ::wolvrix::lib::dialect::grhsim::op::dpicCall) == 1 && count(fixture.graph, ::wolvrix::lib::dialect::grhsim::op::systemFunction) == 1, "effectful call/sample cloned for Output");
    const auto& schedule = sim::requireCommitSchedule(&fixture.session, fixture.graph);
    compare(reference, fixture.design, {}, {{{"input", 0}}, {{"input", 1}}, {{"input", 1}}, {{"input", 255}}}, "effect-sampling", &schedule);
}

void testActivityWeightsAndQuotientValidation() {
    Fixture fixture;
    const auto c0 = fixture.input("c0"), c1 = fixture.input("c1"), en = fixture.input("en"), data = fixture.input("data");
    const auto q0 = fixture.state("q0", 1), q1 = fixture.state("q1", 1);
    const auto w0 = fixture.write(::wolvrix::lib::dialect::grh::op::registerWritePort, q0, {en, data, c0});
    const auto w1 = fixture.write(::wolvrix::lib::dialect::grh::op::registerWritePort, q1, {en, data, c1});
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
    // Acyclic ops can still form a cyclic partition quotient: a -> b -> c
    // cannot put a/c in one leaf or supernode while b belongs to another.
    auto& graph = fixture.graph;
    graph.replaceOperand(graph.valueDef(b), 0, a);
    graph.replaceOperand(graph.valueDef(c), 0, b);
    run(fixture.design, "activity-partition", fixture.session);
    graph.setMetadata(sim::kActivityDataEdges, std::vector<int64_t>{});
    graph.setMetadata(sim::kActivityDependencyEdges, std::vector<int64_t>{});
    graph.setAttr(w0, sim::kPartition, Owner{"compute", "s0", "w0"});
    graph.setAttr(w1, sim::kPartition, Owner{"compute", "s0", "w1"});
    graph.setAttr(graph.valueDef(a), sim::kPartition, Owner{"compute", "s0", "n0"});
    graph.setAttr(graph.valueDef(b), sim::kPartition, Owner{"compute", "s1", "n1"});
    graph.setAttr(graph.valueDef(c), sim::kPartition, Owner{"compute", "s0", "n0"});
    require(sim::verifyGraph(graph).find("Cyclic virtual partition") != std::string::npos, "cyclic leaf quotient accepted");
    graph.setAttr(graph.valueDef(c), sim::kPartition, Owner{"compute", "s0", "n2"});
    graph.setMetadata(sim::kComputePartitionOrder, std::vector<std::string>{"s0", "s1"});
    require(sim::verifyGraph(graph).find("contradicts a dependency") != std::string::npos,
            "cyclic supernode quotient accepted");
    graph.setAttr(graph.valueDef(c), sim::kPartition, Owner{"compute", "s2", "n2"});
    graph.setMetadata(sim::kComputePartitionOrder, std::vector<std::string>{"s0", "s1", "s2"});
    require(sim::verifyGraph(graph).empty(), "Compute partition order rejected a dependency chain");
    graph.setMetadata(sim::kComputePartitionOrder, std::vector<std::string>{"s1", "s0", "s2"});
    require(sim::verifyGraph(graph).find("contradicts a dependency") != std::string::npos,
            "Compute partition order accepted an inverted dependency");
}

void testEventFreePartition(bool isolateRisingCalls = false) {
    using namespace ::wolvrix::lib::dialect::grh;
    Fixture fixture;
    auto& graph = fixture.graph;
    graph.setMetadata("firrtl.version", std::string("4.0.0"));
    const auto clock = fixture.input("clock"), reset = fixture.input("reset");
    const auto enable = fixture.input("enable"), one = fixture.constant(1, "1'h1");
    const auto q = fixture.state("q", 1), r = fixture.state("r", 1);
    const auto qRead = fixture.read(q), rRead = fixture.read(r);
    const auto next = fixture.compute(op::bitNot, Fixture::type(1), {rRead});
    graph.bindOutputPort("out", next);
    const auto first = fixture.write(op::registerWritePort, q, {enable, next, clock});
    const auto second = fixture.write(op::registerWritePort, q, {reset, one, clock});
    const auto feedback = fixture.write(op::registerWritePort, r, {one, qRead, clock});
    for (const auto write : {first, second, feedback}) graph.setAttr(write, "firrtl.clockOperand", int64_t{2});
    const auto task = fixture.task("display", {one, next, clock}, {"posedge"});
    const auto secondTask = fixture.task("display", {one, next, clock}, {"posedge"});
    auto& tree = graph.getOrCreateSemanticTree("source", "top", "top");
    graph.addSemanticNode({0, tree.root(), "producer_and_tasks", {graph.valueDef(next), task, secondTask}, {next}});
    run(fixture.design, "event-exemption", fixture.session);
    run(fixture.design, "grh-to-grhsim", fixture.session);
    require(!run(fixture.design, "split-event-output", fixture.session, {}, false),
            "Single-clock graph entered general Event split");
    if (isolateRisingCalls) {
        run(fixture.design, "event-free-activity-partition", fixture.session, {"-isolate-rising-calls=1"});
    } else {
        run(fixture.design, "event-free-activity-partition", fixture.session, {"-max-supernode-nodes=1"});
    }
    const auto owners = owner(graph, first);
    require(sim::simulationStage(graph) == "event-free-activity-partitioned", "Wrong F42 stage");
    require(owners.size() == 3 && owners[0] == "compute" && owner(graph, second) == owners,
            "F42 writes to a shared NEXT slot must share a Compute node");
    require(owner(graph, task).at(0) == "compute" && count(graph, op::bitNot, {"output"}) == 1,
            "Shared output/effect operation must have a post-commit output computation");
    if (isolateRisingCalls) {
        for (const auto call : {task, secondTask}) {
            const auto partition = owner(graph, call).at(1);
            require(std::ranges::count_if(graph.operations(), [&](auto op) {
                const auto path = owner(graph, op);
                return path.size() > 1 && path[0] == "compute" && path[1] == partition;
            }) == 1, "A rising system task shares its Compute partition");
        }
    }
    require(count(graph, ::wolvrix::lib::dialect::grhsim::op::edgeDetect) == 0,
            "Event-free partition retained an edge detector");
    auto restored = ::wolvrix::lib::core::Design::fromJsonString(json(fixture.design));
    require(sim::verifyGraph(*restored.findGraph("top")).empty(), "F42 partition did not survive roundtrip");
    const auto frozen = json(restored);
    run(restored, "event-free-activity-partition", fixture.session);
    require(json(restored) == frozen, "F42 checkpoint restart changed the frozen partition");
    require(!run(restored, "split-compute-commit", fixture.session, {}, false), "F42 graph entered generic Commit");
}

void testEventFreeCycleDiagnostic() {
    using namespace ::wolvrix::lib::core;
    using namespace ::wolvrix::lib::dialect::grh;
    Fixture fixture;
    auto& graph = fixture.graph;
    fixture.input("clock"); fixture.input("reset");
    graph.setMetadata("firrtl.version", std::string("4.0.0"));
    const auto x = fixture.input("x");
    const auto a = fixture.compute(op::bitNot, Fixture::type(1), {x});
    const auto b = fixture.compute(op::bitNot, Fixture::type(1), {a});
    graph.bindOutputPort("out", b);
    run(fixture.design, "event-exemption", fixture.session);
    run(fixture.design, "grh-to-grhsim", fixture.session);
    const auto rejectCycle = [&](std::initializer_list<std::string_view> members) {
        const auto before = json(fixture.design);
        PassManager manager;
        PassDiagnostics diagnostics;
        std::string error;
        manager.addPass(tx::makePass("event-free-activity-partition", {}, error));
        require(!manager.run(fixture.design, diagnostics).success, "F42 accepted combinational cycle");
        const bool reported = std::ranges::any_of(diagnostics.messages(), [&](const auto& entry) {
            return entry.message.find("SCC members:") != std::string::npos &&
                   entry.message.find("cycle edges:") != std::string::npos &&
                   std::ranges::all_of(members, [&](auto member) {
                       return entry.message.find(member) != std::string::npos;
                   });
        });
        require(reported && before == json(fixture.design), "Missing F42 cycle diagnostic or mutated rejected graph");
    };
    const auto aOp = graph.valueDef(a), bOp = graph.valueDef(b);
    const auto aName = graph.operationDisplayName(aOp), bName = graph.operationDisplayName(bOp);
    graph.replaceOperand(aOp, 0, a);
    rejectCycle({aName});
    graph.replaceOperand(aOp, 0, b);
    rejectCycle({aName, bName});
}

void testPulseOutputAndFourStateTaskArguments() {
    Fixture pulse;
    const auto clock = pulse.input("clock"), enable = pulse.input("enable"), data = pulse.input("data");
    const auto q = pulse.state("q", 1);
    pulse.write(::wolvrix::lib::dialect::grh::op::registerWritePort, q, {enable, data, clock});
    pulse.convert();
    for (const auto op : pulse.graph.operations()) if (pulse.graph.opKind(op) == ::wolvrix::lib::dialect::grhsim::op::edgeDetect)
        pulse.graph.bindOutputPort("pulse", pulse.graph.opResults(op)[0]);
    const auto reference = pulse.design.clone();
    pulse.split(); pulse.partition();
    const auto& schedule = sim::requireCommitSchedule(&pulse.session, pulse.graph);
    compare(reference, pulse.design, {"q"}, {{{"clock", 1}, {"enable", 1}, {"data", 1}},
        {{"clock", 0}}, {{"clock", 1}}, {{"clock", 1}}}, "pulse-output", &schedule);

    Fixture fourState;
    const auto cond = fourState.input("cond");
    const auto x = fourState.constant(8, "8'hx");
    const auto real = fourState.graph.createValue(::wolvrix::lib::core::LogicalType{::wolvrix::lib::core::ValueType::Real, 64, false, ::wolvrix::lib::core::LogicDomain::FourState, {}});
    const auto string = fourState.graph.createValue(::wolvrix::lib::core::LogicalType{::wolvrix::lib::core::ValueType::String, 0, false, ::wolvrix::lib::core::LogicDomain::FourState, {}});
    fourState.graph.bindInputPort("real", real); fourState.graph.bindInputPort("string", string);
    const auto monitor = fourState.task("monitor", {cond, x, real, string});
    run(fourState.design, "grh-to-grhsim", fourState.session, {"-logic-domain=4state"});
    fourState.split(); fourState.partition();
    require(fourState.graph.opOperands(monitor).size() == 5 &&
            fourState.graph.opOperands(monitor)[2] == x &&
            fourState.graph.opOperands(monitor)[3] == real &&
            fourState.graph.opOperands(monitor)[4] == string, "Mixed-type monitor lost an argument");
    require(count(fourState.graph, ::wolvrix::lib::dialect::grh::op::registerDecl) == 0,
            "Monitor introduced design state");
    require(fourState.graph.valueDomain(x) == ::wolvrix::lib::core::LogicDomain::FourState, "partitioning projected four-state values");
    auto restored = ::wolvrix::lib::core::Design::fromJsonString(json(fourState.design));
    run(restored, "split-compute-commit", fourState.session);
}
}

int main() {
    try {
        testEventOutputDemand(); testConesAndRestart(); testCommitBoundaryAndFailures(); testActivityAndCloneIsolation();
        testEffectSampling(); testActivityWeightsAndQuotientValidation();
        testPulseOutputAndFourStateTaskArguments(); testEventFreePartition(); testEventFreePartition(true);
        testEventFreeCycleDiagnostic();
    }
    catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
