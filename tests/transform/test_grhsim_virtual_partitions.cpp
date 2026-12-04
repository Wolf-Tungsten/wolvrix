#include "grhsim_partition_fixture.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "ingest/firrtl.hpp"
#include "transform/pass_factory.hpp"
#include "transform/grhsim/validation.hpp"

#include <algorithm>
#include <sstream>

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
    require(!sim::findNbaSchedule(&fixture.session, graph), "Conversion published an NBA schedule");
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
    require(!sim::findNbaSchedule(&fixture.session, *candidate.findGraph("top")),
            "Activity partitioning published an NBA schedule");
    const auto activity = json(candidate);
    partition_test::checkpoint(candidate, "activity-partitioned");
    candidate = ::wolvrix::lib::core::Design::fromJsonString(activity);
    run(candidate, "split-compute-nba", fixture.session);
    const auto& schedule = sim::requireNbaSchedule(&fixture.session, *candidate.findGraph("top"));
    compare(reference, candidate, {"memory", "q"}, inputs, "commit-schedule", &schedule);
    auto reloaded = ::wolvrix::lib::core::Design::fromJsonString(json(candidate));
    rejects([&] { sim::requireNbaSchedule(&fixture.session, *reloaded.findGraph("top")); }, "load reused resolved schedule");
    run(reloaded, "split-compute-nba", fixture.session);
    const auto& rebuilt = sim::requireNbaSchedule(&fixture.session, *reloaded.findGraph("top"));
    compare(reference, reloaded, {"memory", "q"}, inputs, "commit-restart", &rebuilt);
}

void testNbaBoundaryAndFailures() {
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
    require(!run(fixture.design, "split-compute-nba", fixture.session, {}, false) &&
                owner(fixture.graph, smallWrite) == Owner{"compute"},
            "NBA split before Activity changed writer ownership");
    fixture.partition();
    const auto smallOwner = owner(fixture.graph, smallWrite);
    require(smallOwner.size() == 3 && smallOwner.front() == "compute" &&
            owner(fixture.graph, largeWrite).front() == "compute",
            "Independent array and scalar writes must stay in Compute");
    auto& graph = fixture.graph;
    graph.setAttr(smallWrite, sim::kPartition, Owner{"output"});
    require(!sim::verifyGraph(graph).empty(), "Output accepted an in-place state writer");
    graph.setAttr(smallWrite, sim::kPartition, smallOwner);
    const auto input = graph.opOperands(largeWrite)[2];
    const auto def = graph.valueDef(input);
    require(def.valid(), "large data has no computation");
    graph.setAttr(def, sim::kPartition, Owner{"output"});
    require(!sim::verifyGraph(graph).empty(), "ordinary Output-to-Compute dependency accepted");
    for (const std::string_view name : {"split-event-output", "activity-partition", "split-compute-nba"}) {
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
    run(fixture.design, "split-compute-nba", fixture.session);
    const auto& schedule = sim::requireNbaSchedule(&fixture.session, fixture.graph);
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
    const auto& schedule = sim::requireNbaSchedule(&fixture.session, fixture.graph);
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
    graph.setAttr(w0, sim::kPartition, Owner{"compute", "s3", "w0"});
    graph.setAttr(w1, sim::kPartition, Owner{"compute", "s4", "w1"});
    graph.setAttr(graph.valueDef(a), sim::kPartition, Owner{"compute", "s0", "n0"});
    graph.setAttr(graph.valueDef(b), sim::kPartition, Owner{"compute", "s1", "n1"});
    graph.setAttr(graph.valueDef(c), sim::kPartition, Owner{"compute", "s0", "n0"});
    require(sim::verifyGraph(graph).find("Cyclic virtual partition") != std::string::npos, "cyclic leaf quotient accepted");
    graph.setAttr(graph.valueDef(c), sim::kPartition, Owner{"compute", "s0", "n2"});
    graph.setMetadata(sim::kComputePartitionOrder, std::vector<std::string>{"s0", "s1", "s3", "s4"});
    require(sim::verifyGraph(graph).find("contradicts a dependency") != std::string::npos,
            "cyclic supernode quotient accepted");
    graph.setAttr(graph.valueDef(c), sim::kPartition, Owner{"compute", "s2", "n2"});
    graph.setMetadata(sim::kComputePartitionOrder, std::vector<std::string>{"s0", "s1", "s2", "s3", "s4"});
    graph.setMetadata(sim::kComputePartitionKinds, std::vector<std::string>{"combination", "combination", "combination", "write", "write"});
    graph.setMetadata(sim::kComputePartitionGates, std::vector<std::string>{"", "", "", "s3", "s4"});
    require(sim::verifyGraph(graph).empty(), "Compute partition order rejected a dependency chain");
    graph.setMetadata(sim::kComputePartitionOrder, std::vector<std::string>{"s1", "s0", "s2", "s3", "s4"});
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
    const auto fire = graph.opOperands(first).front();
    const auto fireOp = graph.valueDef(fire);
    require(fire != one && graph.opKind(fireOp) == op::constant && graph.valueUsers(fire).size() == 5,
            "Single-clock conversion did not share the static fire literal");
    require(!run(fixture.design, "split-event-output", fixture.session, {}, false),
            "Single-clock graph entered general Event split");
    if (isolateRisingCalls) {
        run(fixture.design, "event-free-activity-partition", fixture.session, {"-isolate-rising-calls=1"});
    } else {
        run(fixture.design, "event-free-activity-partition", fixture.session, {"-max-supernode-nodes=1"});
    }
    const auto owners = owner(graph, first);
    require(sim::simulationStage(graph) == "event-free-activity-partitioned", "Wrong F42 stage");
    require(owner(graph, fireOp).empty() && graph.valueUsers(fire).size() == 5,
            "Static fire literal acquired a partition owner or lost a consumer");
    require(!owner(graph, graph.valueDef(one)).empty(), "Data literal lost its partition owner");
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
    require(!run(restored, "split-compute-nba", fixture.session, {}, false), "F42 graph entered generic Commit");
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

enum class SharedWriteCondition { Plain, ResetInhibit, ClockGate };

void testEventFreeSharedWriteCondition(SharedWriteCondition condition = SharedWriteCondition::Plain) {
    using namespace ::wolvrix::lib::core;
    using namespace ::wolvrix::lib::dialect::grh;
    Fixture fixture;
    auto& graph = fixture.graph;
    graph.setMetadata("firrtl.version", std::string("4.0.0"));
    const auto clock = fixture.input("clock"), reset = fixture.input("reset");
    const auto a = fixture.input("a"), b = fixture.input("b");
    const auto data = fixture.input("data", 8), other = fixture.input("other", 8);
    const auto guard = fixture.compute(op::bitAnd, Fixture::type(1), {a, b});
    const auto inverse = fixture.compute(op::bitNot, Fixture::type(1), {guard});
    const bool resetInhibit = condition == SharedWriteCondition::ResetInhibit;
    const bool clockGate = condition == SharedWriteCondition::ClockGate;
    const auto gatedClock = clockGate ? fixture.compute(op::bitAnd, Fixture::type(1), {clock, guard}) : clock;
    auto& tree = graph.getOrCreateSemanticTree("shared-write-condition.fir", "top", "top");
    graph.addSemanticNode({0, tree.root(), "guard", {graph.valueDef(guard)}, {guard}});
    graph.addSemanticNode({0, tree.root(), "inverse", {graph.valueDef(inverse)}, {inverse}});
    ValueId resetAllowed;
    if (resetInhibit) {
        resetAllowed = fixture.compute(op::bitNot, Fixture::type(1), {reset});
        graph.setAttr(graph.valueDef(resetAllowed), "firrtl.resetInhibit", true);
        graph.addSemanticNode({0, tree.root(), "reset_allowed", {graph.valueDef(resetAllowed)}, {resetAllowed}});
    }

    const auto write = [&](OperationId state, ValueId enable, ValueId value, ValueId writeClock = {}) {
        const auto writer = fixture.write(op::registerWritePort, state, {enable, value, writeClock ? writeClock : clock});
        graph.setAttr(writer, "firrtl.clockOperand", int64_t{2});
        return writer;
    };
    std::vector<OperationId> writers;
    std::vector<std::string> probes;
    for (unsigned i = 0; i < 6; ++i) {
        const auto name = "saved" + std::to_string(i);
        const auto state = fixture.state(name, 8);
        auto enable = guard;
        if (clockGate) enable = fixture.input("local_enable" + std::to_string(i));
        if (resetInhibit && i >= 3) {
            enable = fixture.compute(op::bitAnd, Fixture::type(1), {guard, resetAllowed});
        }
        const auto writer = write(state, enable, data, gatedClock);
        if (enable == guard || clockGate) {
            graph.addSemanticNode({0, tree.root(), name + "$NEXT", {writer}, {}});
        } else {
            graph.addSemanticNode({0, tree.root(), name + "$NEXT", {graph.valueDef(enable), writer}, {}});
            const auto resetWriter = write(state, reset, fixture.constant(8, "8'h0"));
            graph.setAttr(resetWriter, "firrtl.resetWriter", std::string("sync"));
        }
        writers.push_back(writer);
        probes.push_back(name);
    }
    const auto opposite = write(fixture.state("opposite", 8), inverse, other);
    graph.addSemanticNode({0, tree.root(), "opposite$NEXT", {opposite}, {}});
    const auto multi = fixture.state("multi", 8);
    // Even two writes with the same enable do not meet the single-writer rule.
    const auto first = write(multi, guard, data);
    const auto second = write(multi, guard, data);
    graph.addSemanticNode({0, tree.root(), "multi$NEXT", {first, second}, {}});
    probes.insert(probes.end(), {"opposite", "multi"});
    OperationId gated;
    if (resetInhibit) {
        const auto userCondition = fixture.compute(op::bitNot, Fixture::type(1), {reset});
        const auto enable = fixture.compute(op::bitAnd, Fixture::type(1), {guard, userCondition});
        gated = write(fixture.state("gated", 8), enable, data);
        graph.addSemanticNode({0, tree.root(), "gated$NEXT", {graph.valueDef(userCondition), graph.valueDef(enable), gated}, {}});
        probes.push_back("gated");
    }

    run(fixture.design, "event-exemption", fixture.session);
    run(fixture.design, "grh-to-grhsim", fixture.session);
    const auto reference = fixture.design.clone();
    std::string label = "shared-write-condition";
    if (resetInhibit) label = "shared-write-reset-inhibit";
    if (clockGate) label = "shared-write-clock-gate";
    const auto tracePath = artifact(label + ".tsv");
    const auto traceOption = "-merge-trace=" + tracePath.string();
    run(fixture.design, "event-free-activity-partition", fixture.session,
        {"-max-supernode-nodes=15", traceOption});

    std::ifstream trace(tracePath);
    require(trace.is_open(), "Shared write condition trace missing");
    std::map<uint32_t, uint32_t> writerNodes, conditionGroups;
    std::string line;
    while (std::getline(trace, line)) {
        std::istringstream columns(line);
        std::string kind;
        columns >> kind;
        if (kind == "operation") {
            uint32_t node, operation;
            columns >> node >> operation;
            writerNodes.emplace(operation, node);
        } else if (kind == "super") {
            std::string stage;
            columns >> stage;
            if (stage != "mergeWhenNodes") continue;
            uint32_t ordinal, group, special;
            std::string members;
            columns >> ordinal >> group >> special >> members;
            std::istringstream list(members);
            std::string node;
            while (std::getline(list, node, ','))
                conditionGroups.emplace(std::stoul(node), group);
        }
    }
    const auto nodeOf = [&](OperationId writer) { return writerNodes.at(writer.index); };
    const auto groupOf = [&](OperationId writer) { return conditionGroups.at(nodeOf(writer)); };
    const auto group = groupOf(writers.front());
    std::set<uint32_t> nodes;
    for (const auto writer : writers) {
        require(groupOf(writer) == group, "Shared register write guard did not merge at mergeWhenNodes");
        nodes.insert(nodeOf(writer));
    }
    require(nodes.size() == writers.size(), "Distinct NEXT nodes lost their identities");
    require(groupOf(opposite) != group && groupOf(first) != group,
            "Ineligible write merged with the shared guard group");
    if (gated)
        require(groupOf(gated) != group, "Unmarked condition was treated as reset inhibition");
    require(nodeOf(first) == nodeOf(second), "Multiple writers to one state were split");

    std::vector<std::map<std::string, uint64_t>> inputs;
    for (unsigned i = 0; i < 32; ++i) {
        inputs.push_back({{"a", i & 1}, {"b", (i >> 1) & 1}, {"reset", (i >> 2) & 1},
                          {"data", i * 3}, {"other", i * 7}});
        if (clockGate)
            for (unsigned writer = 0; writer < writers.size(); ++writer)
                inputs.back().emplace("local_enable" + std::to_string(writer), (i >> (writer % 5)) & 1);
    }
    compare(reference, fixture.design, probes, inputs, label);
}

void testEventFreeSharedForwardedWriteConditions() {
    using namespace ::wolvrix::lib::core;
    using namespace ::wolvrix::lib::dialect::grh;
    Fixture fixture;
    auto& graph = fixture.graph;
    graph.setMetadata("firrtl.version", std::string("4.0.0"));
    const auto clock = fixture.input("clock"), reset = fixture.input("reset");
    const auto a = fixture.input("a"), b = fixture.input("b"), c = fixture.input("c");
    const auto data = fixture.input("data", 8);
    const auto resetAllowed = fixture.compute(op::bitNot, Fixture::type(1), {reset});
    graph.setAttr(graph.valueDef(resetAllowed), "firrtl.resetInhibit", true);
    const auto resetData = fixture.constant(8, "8'h0");
    auto& tree = graph.getOrCreateSemanticTree("forwarded-write-conditions.fir", "top", "top");
    graph.addSemanticNode({0, tree.root(), "reset_allowed", {graph.valueDef(resetAllowed)}, {resetAllowed}});
    const auto first = fixture.compute(op::bitAnd, Fixture::type(1), {a, c});
    const auto second = fixture.compute(op::bitAnd, Fixture::type(1), {b, c});
    const auto firstForward = fixture.compute(op::assign, Fixture::type(1), {first});
    const auto secondForward = fixture.compute(op::assign, Fixture::type(1), {second});
    graph.addSemanticNode({0, tree.root(), "first", {graph.valueDef(first)}, {first}});
    graph.addSemanticNode({0, tree.root(), "second", {graph.valueDef(second)}, {second}});
    const std::vector shared{graph.valueDef(firstForward), graph.valueDef(secondForward)};
    graph.addSemanticNode({0, tree.root(), "array_field_a$NEXT", shared, {}});
    graph.addSemanticNode({0, tree.root(), "array_field_b$NEXT", shared, {}});

    const auto write = [&](OperationId state, ValueId enable, ValueId value) {
        const auto writer = fixture.write(op::registerWritePort, state, {enable, value, clock});
        graph.setAttr(writer, "firrtl.clockOperand", int64_t{2});
        return writer;
    };
    std::vector<std::string> probes;
    std::vector<OperationId> writers;
    constexpr unsigned fields = 6;
    for (const auto guard : {firstForward, secondForward}) {
        for (unsigned field = 0; field < fields; ++field) {
            const auto name = "q" + std::to_string(writers.size());
            const auto state = fixture.state(name, 8);
            const auto enable = fixture.compute(op::bitAnd, Fixture::type(1), {guard, resetAllowed});
            const auto writer = write(state, enable, data);
            graph.addSemanticNode({0, tree.root(), name + "$NEXT", {graph.valueDef(enable), writer}, {}});
            graph.setAttr(write(state, reset, resetData), "firrtl.resetWriter", std::string("sync"));
            writers.push_back(writer);
            probes.push_back(name);
        }
    }

    run(fixture.design, "event-exemption", fixture.session);
    run(fixture.design, "grh-to-grhsim", fixture.session);
    const auto reference = fixture.design.clone();
    const auto tracePath = artifact("forwarded-write-conditions.tsv");
    run(fixture.design, "event-free-activity-partition", fixture.session,
        {"-max-supernode-nodes=15", "-merge-trace=" + tracePath.string()});

    std::ifstream trace(tracePath);
    require(trace.is_open(), "Forwarded write condition trace missing");
    std::map<uint32_t, uint32_t> computeNodes, conditionGroups;
    std::string line;
    while (std::getline(trace, line)) {
        std::istringstream columns(line);
        std::string kind;
        columns >> kind;
        if (kind == "operation") {
            uint32_t node, operation;
            columns >> node >> operation;
            computeNodes.emplace(operation, node);
        } else if (kind == "super") {
            std::string stage;
            columns >> stage;
            if (stage != "mergeWhenNodes") continue;
            uint32_t ordinal, group, special;
            std::string members;
            columns >> ordinal >> group >> special >> members;
            std::istringstream list(members);
            std::string node;
            while (std::getline(list, node, ','))
                conditionGroups.emplace(std::stoul(node), group);
        }
    }
    const auto nodeOf = [&](OperationId op) { return computeNodes.at(op.index); };
    const auto groupOf = [&](OperationId op) { return conditionGroups.at(nodeOf(op)); };
    require(nodeOf(graph.valueDef(firstForward)) == nodeOf(graph.valueDef(first)) &&
                nodeOf(graph.valueDef(secondForward)) == nodeOf(graph.valueDef(second)),
            "Forwarded write conditions did not follow their own producers");
    require(groupOf(writers.front()) != groupOf(writers.back()), "Independent write conditions merged together");
    for (std::size_t i = 0; i < writers.size(); ++i)
        require(groupOf(writers[i]) == groupOf(writers[i / fields * fields]),
                "Writes sharing a forwarded condition did not merge together");

    std::vector<std::map<std::string, uint64_t>> inputs;
    for (unsigned i = 0; i < 32; ++i)
        inputs.push_back({{"a", i & 1}, {"b", (i >> 1) & 1}, {"c", (i >> 2) & 1},
                          {"reset", (i >> 3) & 1}, {"data", i * 11}});
    compare(reference, fixture.design, probes, inputs, "forwarded-write-conditions");
}

void testEventFreeComputeOwnership() {
    using namespace ::wolvrix::lib::core;
    using namespace ::wolvrix::lib::dialect::grh;
    Fixture fixture;
    auto& graph = fixture.graph;
    graph.setMetadata("firrtl.version", std::string("4.0.0"));
    const auto clock = fixture.input("clock");
    fixture.input("reset");
    const auto a = fixture.input("a"), b = fixture.input("b"), select = fixture.input("select");
    const auto one = fixture.constant(1, "1'h1");
    const auto guard = fixture.compute(op::bitAnd, Fixture::type(1), {a, b});
    const auto forwarded = fixture.compute(op::assign, Fixture::type(1), {guard});
    const auto firstLane = fixture.compute(op::mux, Fixture::type(1), {select, a, b});
    const auto secondLane = fixture.compute(op::mux, Fixture::type(1), {forwarded, firstLane, a});
    const auto other = fixture.compute(op::mux, Fixture::type(1), {forwarded, b, one});
    const auto guardOp = graph.valueDef(guard), forwardOp = graph.valueDef(forwarded);
    const auto firstOp = graph.valueDef(firstLane), secondOp = graph.valueDef(secondLane);
    graph.setAttr(firstOp, "firrtl.when", true);
    graph.setAttr(secondOp, "firrtl.when", true);
    graph.setAttr(graph.valueDef(other), "firrtl.when", true);
    auto& tree = graph.getOrCreateSemanticTree("compute-ownership.fir", "top", "top");
    const auto guardId = graph.addSemanticNode({0, tree.root(), "guard", {guardOp}, {guard}});
    const auto firstId = graph.addSemanticNode({0, tree.root(), "first_lane", {firstOp}, {firstLane}});
    const auto secondId = graph.addSemanticNode({0, tree.root(), "second_lane", {firstOp, secondOp, forwardOp}, {secondLane}});
    const auto otherId = graph.addSemanticNode({0, tree.root(), "other", {graph.valueDef(other), forwardOp}, {other}});
    const auto write = [&](std::string_view name, ValueId data) {
        const auto writer = fixture.write(op::registerWritePort, fixture.state(name, 1), {one, data, clock});
        graph.setAttr(writer, "firrtl.clockOperand", int64_t{2});
        return writer;
    };
    const auto firstWrite = write("q_first", firstLane);
    write("q_second", secondLane);
    write("q_other", other);
    graph.bindOutputPort("out", other);

    run(fixture.design, "event-exemption", fixture.session);
    run(fixture.design, "grh-to-grhsim", fixture.session);
    const auto reference = fixture.design.clone();
    const auto tracePath = artifact("compute-ownership.tsv");
    const auto traceOption = "-merge-trace=" + tracePath.string();
    run(fixture.design, "event-free-activity-partition", fixture.session, {traceOption});

    std::ifstream trace(tracePath);
    require(trace.is_open(), "Compute ownership trace missing");
    std::map<uint32_t, uint32_t> operations;
    std::map<SemanticId, uint32_t> semantics;
    std::set<std::pair<uint32_t, uint32_t>> dataEdges;
    std::string line;
    while (std::getline(trace, line)) {
        std::istringstream columns(line);
        std::string kind;
        columns >> kind;
        if (kind == "operation") {
            uint32_t node, operation;
            columns >> node >> operation;
            operations.emplace(operation, node);
        } else if (kind == "semantic") {
            uint32_t node;
            SemanticId semantic;
            columns >> node >> semantic;
            semantics.emplace(semantic, node);
        } else if (kind == "edge") {
            std::string stage, type;
            uint32_t from, to;
            columns >> stage >> from >> to >> type;
            if (stage == "entry" && type == "data") dataEdges.emplace(from, to);
        }
    }
    const auto nodeOf = [&](OperationId op) { return operations.at(op.index); };
    require(semantics.contains(firstId) && nodeOf(firstOp) == semantics.at(firstId),
            "Mixed-ownership calculation did not follow its sole result anchor");
    require(nodeOf(forwardOp) == nodeOf(guardOp) && nodeOf(guardOp) == semantics.at(guardId),
            "Shared forwarding did not follow its anchored producer");
    require(dataEdges.contains({nodeOf(firstOp), semantics.at(secondId)}) &&
            dataEdges.contains({nodeOf(firstOp), nodeOf(firstWrite)}) &&
            dataEdges.contains({nodeOf(guardOp), semantics.at(secondId)}) &&
            dataEdges.contains({nodeOf(guardOp), semantics.at(otherId)}),
            "Compute ownership lost a cross-node data dependency");

    std::vector<std::map<std::string, uint64_t>> inputs;
    for (unsigned i = 0; i < 8; ++i)
        inputs.push_back({{"a", i & 1}, {"b", (i >> 1) & 1}, {"select", (i >> 2) & 1}});
    compare(reference, fixture.design, {"q_first", "q_second", "q_other"}, inputs, "compute-ownership");
}

void testEventFreeInitialPartitionOrder() {
    using namespace ::wolvrix::lib::core;
    using namespace ::wolvrix::lib::dialect::grh;
    Fixture fixture;
    auto& graph = fixture.graph;
    graph.setMetadata("firrtl.version", std::string("4.0.0"));
    const auto clock = fixture.input("clock"), reset = fixture.input("reset");
    const auto resetData = fixture.input("reset_data");
    const auto write = [&](OperationId state, ValueId active, ValueId data) {
        const auto writer = fixture.write(op::registerWritePort, state, {active, data, clock});
        graph.setAttr(writer, "firrtl.clockOperand", int64_t{2});
        return writer;
    };
    const std::vector<std::string> probes{"a", "b", "c"};
    std::vector<ValueId> signals;
    for (const auto& name : probes)
        signals.push_back(fixture.compute(op::bitNot, Fixture::type(1), {fixture.input("data_" + name)}));
    // Each signal feeds two writers, and each writer has a distinct input set.
    for (std::size_t i = 0; i < probes.size(); ++i) {
        const auto state = fixture.state(probes[i], 1);
        const auto next = signals[(i + 1) % signals.size()];
        write(state, signals[i], next);
        const auto resetWriter = write(state, reset, resetData);
        graph.setAttr(resetWriter, "firrtl.resetWriter", std::string("sync"));
        // After two signal groups run, LIFO can visit this group before another ready root.
        const auto observation = fixture.compute(op::bitXor, Fixture::type(1), {signals[i], next});
        const auto symbol = graph.internSymbol("observed_" + probes[i]);
        graph.setValueSymbol(observation, symbol);
        graph.addDeclaredSymbol(symbol);
    }
    run(fixture.design, "event-exemption", fixture.session);
    run(fixture.design, "grh-to-grhsim", fixture.session);
    const auto reference = fixture.design.clone();
    const auto tracePath = artifact("initial-partition-order.tsv");
    const auto traceOption = "-merge-trace=" + tracePath.string();
    run(fixture.design, "event-free-activity-partition", fixture.session,
        {"-max-supernode-nodes=1", traceOption});

    std::ifstream trace(tracePath);
    require(trace.is_open(), "Initial partition order trace missing");
    std::vector<uint32_t> coarseOrder, finalOrder;
    std::set<uint32_t> coarseSuccessors;
    std::set<std::pair<uint32_t, uint32_t>> coarseOrderEdges, finalOrderEdges;
    std::string line;
    while (std::getline(trace, line)) {
        std::istringstream columns(line);
        std::string kind, stage;
        columns >> kind >> stage;
        if (kind == "super") {
            uint32_t ordinal, group;
            columns >> ordinal >> group;
            if (stage == "mergeSublings") coarseOrder.push_back(group);
            if (stage == "graphInitPartition") finalOrder.push_back(group);
        } else if (kind == "edge") {
            uint32_t from, to;
            std::string type;
            columns >> from >> to >> type;
            if (stage == "mergeSublings") {
                coarseSuccessors.insert(to);
                if (type == "order") coarseOrderEdges.emplace(from, to);
            }
            if (stage == "graphInitPartition" && type == "order") finalOrderEdges.emplace(from, to);
        }
    }
    std::vector<uint32_t> roots;
    for (const auto group : coarseOrder)
        if (!coarseSuccessors.contains(group)) roots.push_back(group);
    require(finalOrder.size() == coarseOrder.size() && roots.size() >= 2 && roots.size() < coarseOrder.size(),
            "FIFO fixture requires independent roots and unchanged groups at capacity one");
    require(!std::equal(roots.begin(), roots.end(), coarseOrder.begin()) &&
            std::equal(roots.begin(), roots.end(), finalOrder.begin()),
            "FIFO initial partition did not visit all initially ready groups first in queue order");
    require(coarseOrderEdges.size() == probes.size() && finalOrderEdges == coarseOrderEdges,
            "Initial partition lost a write-to-reset order dependency");
    for (const auto& [from, to] : finalOrderEdges)
        require(std::ranges::find(finalOrder, from) < std::ranges::find(finalOrder, to),
                "Initial partition placed a reset before its ordinary write");

    std::vector<std::map<std::string, uint64_t>> inputs;
    for (unsigned i = 0; i < 32; ++i)
        inputs.push_back({{"reset", i & 1}, {"reset_data", (i >> 1) & 1},
                          {"data_a", i & 1 ? 1 : (i >> 2) & 1},
                          {"data_b", i & 1 ? 1 : (i >> 3) & 1},
                          {"data_c", i & 1 ? 1 : (i >> 4) & 1}});
    compare(reference, fixture.design, probes, inputs, "initial-partition-order");
}

void testEventFreeIndependentWindows() {
    using namespace ::wolvrix::lib::core;
    using namespace ::wolvrix::lib::dialect::grh;
    Fixture fixture;
    auto& graph = fixture.graph;
    graph.setMetadata("firrtl.version", std::string("4.0.0"));
    auto& tree = graph.getOrCreateSemanticTree("independent-windows.fir", "top", "top");
    const auto clock = fixture.input("clock");
    fixture.input("reset");
    std::vector<std::string> probes;
    std::vector<OperationId> writers;
    std::vector<std::string> inputNames;
    for (unsigned branch = 0; branch < 2; ++branch) {
        std::array<ValueId, 2> sources;
        for (unsigned i = 0; i < sources.size(); ++i) {
            const auto index = std::to_string(branch * sources.size() + i);
            inputNames.push_back("data_" + index);
            auto value = fixture.input(inputNames.back());
            // Each producer chain fills one partition after mergeOut1.
            for (unsigned stage = 0; stage < 4; ++stage) {
                value = fixture.compute(op::bitNot, Fixture::type(1), {value});
                const auto name = "source_" + index + "_" + std::to_string(stage);
                graph.addSemanticNode({0, tree.root(), name, {graph.valueDef(value)}, {value}});
            }
            sources[i] = value;
        }
        for (unsigned i = 0; i < sources.size(); ++i) {
            const auto name = "state_" + std::to_string(branch * sources.size() + i);
            const auto state = fixture.state(name, 1);
            const auto data = sources[(i + 1) % sources.size()];
            const auto writer = fixture.write(op::registerWritePort, state, {sources[i], data, clock});
            graph.setAttr(writer, "firrtl.clockOperand", int64_t{2});
            graph.addSemanticNode({0, tree.root(), name + "$NEXT", {writer}, {}});
            probes.push_back(name);
            writers.push_back(writer);
        }
    }

    run(fixture.design, "event-exemption", fixture.session);
    run(fixture.design, "grh-to-grhsim", fixture.session);
    auto reference = fixture.design.clone();
    const auto traceOption = "-merge-trace=" + artifact("independent-windows.tsv").string();
    run(fixture.design, "event-free-activity-partition", fixture.session, {"-max-supernode-nodes=4", traceOption});
    const auto groupOf = [&](unsigned i) { return owner(graph, writers[i]).at(1); };
    require(groupOf(0) == groupOf(1) && groupOf(2) == groupOf(3) && groupOf(0) != groupOf(2),
            "Initial partition must split independently triggered writers and keep shared predecessors together");
    const auto dataEdges = graph.metadata(sim::kActivityDataEdges);
    require(dataEdges && std::get<std::vector<int64_t>>(*dataEdges).size() == 8 &&
            graph.metadata(sim::kActivityDependencyEdges) == dataEdges,
            "Splitting independent writers must preserve the four edges from their producer groups");

    std::vector<std::map<std::string, uint64_t>> inputs;
    for (unsigned step = 0; step < (1u << inputNames.size()); ++step) {
        std::map<std::string, uint64_t> input;
        for (unsigned bit = 0; bit < inputNames.size(); ++bit)
            input.emplace(inputNames[bit], (step >> bit) & 1);
        inputs.push_back(std::move(input));
    }
    compare(reference, fixture.design, probes, inputs, "independent-windows");
}

void testEventFreeAdjacentWindows() {
    namespace ingest = ::wolvrix::lib::ingest;
    // Distinct writer inputs survive sibling contraction. Some writer groups
    // on opposite sides of a DP cut can share a predecessor after a re-cut.
    const std::vector<std::vector<unsigned>> writerSources{
        {2, 4, 6, 8}, {2, 4, 5}, {1, 4, 5, 8}, {4, 5}, {0, 2, 6, 8}, {1, 4, 7, 8},
        {0, 1, 5}, {1, 6}, {1, 5}, {2, 3}, {5, 8}, {0, 2, 4, 8}, {0, 3, 7, 8},
        {0, 7}, {1, 4}, {1, 5, 6}, {1, 4, 8}, {1, 8}, {2, 3, 4, 6}, {1, 2, 3, 5},
        {0, 2, 6, 7}, {4, 5, 6, 8}, {0, 5}, {1, 7}
    };
    constexpr unsigned sourceCount = 9;
    std::ostringstream fir;
    fir << "FIRRTL version 6.0.0\ncircuit top :\n  public module top :\n"
           "    input clock : Clock\n    input reset : UInt<1>\n";
    for (unsigned i = 0; i < sourceCount; ++i) fir << "    input input_" << i << " : UInt<1>\n";
    for (unsigned i = 0; i < writerSources.size(); ++i) fir << "    output out_" << i << " : UInt<1>\n";
    std::array<std::string, sourceCount> sources;
    for (unsigned i = 0; i < sourceCount; ++i) {
        auto value = "input_" + std::to_string(i);
        for (unsigned stage = 0; stage < 4; ++stage) {
            const auto name = "src_" + std::to_string(i) + "_" + std::to_string(stage);
            fir << "    node " << name << " = not(" << value << ")\n";
            value = name;
        }
        sources[i] = value;
    }
    std::vector<std::string> probes;
    for (unsigned i = 0; i < writerSources.size(); ++i) {
        const auto state = "q_" + std::to_string(i);
        const auto& inputs = writerSources[i];
        auto value = sources[inputs.front()];
        for (unsigned input : std::span(inputs).subspan(1))
            value = "xor(" + value + ", " + sources[input] + ")";
        fir << "    reg " << state << " : UInt<1>, clock\n"
            << "    connect " << state << ", " << value << '\n'
            << "    connect out_" << i << ", " << state << '\n';
        probes.push_back(state);
    }
    const auto source = artifact("adjacent-windows.fir");
    std::ofstream(source) << fir.str();
    ingest::IngestRequest request;
    request.sources.push_back({ingest::SourceLanguage::Firrtl, source, "test"});
    request.tops = {"top"};
    request.firrtl.nodeAnnotations = true;
    request.firrtl.initPolicy = ingest::FirrtlInitPolicy::Zero;
    auto parsed = ingest::readSources(request);
    require(parsed.success(), "Could not ingest adjacent window fixture");
    auto& design = *parsed.design;
    ::wolvrix::lib::core::SessionStore session;
    for (std::string_view pass : {"hier-flatten", "event-exemption", "grh-to-grhsim"})
        run(design, pass, session);
    const auto reference = design.clone();
    const auto tracePath = artifact("adjacent-windows.tsv");
    const auto traceOption = "-merge-trace=" + tracePath.string();
    run(design, "event-free-activity-partition", session,
        {"-max-supernode-nodes=4", "-group-next-state=1", traceOption});

    const auto& graph = *design.findGraph("top");
    const auto partitions = std::get<std::vector<std::string>>(*graph.metadata(sim::kComputePartitionOrder));
    const auto edges = std::get<std::vector<int64_t>>(*graph.metadata(sim::kActivityDataEdges));
    require(partitions.size() == 17 && edges.size() == 102 &&
            graph.metadata(sim::kActivityDependencyEdges) == graph.metadata(sim::kActivityDataEdges),
            "Adjacent re-cut must add a group and reduce distinct data edges to 51");
    std::map<std::string, Owner> writers;
    for (const auto op : graph.operations()) {
        if (graph.opKind(op) == ::wolvrix::lib::dialect::grhsim::op::registerWritePort)
            writers.emplace(*::wolvrix::lib::core::readAttribute<std::string>(graph, op, "regSymbol"), owner(graph, op));
    }
    const auto group = [&](std::string_view state) -> const std::string& {
        return writers.at(std::string(state)).at(1);
    };
    require(group("q_23") != group("q_0") && group("q_0") == group("q_18") &&
            group("q_18") != group("q_3") && group("q_3") == group("q_21"),
            "Adjacent re-cut did not move the intended writer between windows");

    std::vector<std::map<std::string, uint64_t>> inputs;
    for (unsigned bits = 0; bits < (1U << sourceCount); ++bits) {
        std::map<std::string, uint64_t> input;
        for (unsigned i = 0; i < sourceCount; ++i)
            input.emplace("input_" + std::to_string(i), (bits >> i) & 1);
        inputs.push_back(std::move(input));
    }
    compare(reference, design, probes, inputs, "adjacent-windows");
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
    const auto& schedule = sim::requireNbaSchedule(&pulse.session, pulse.graph);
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
    run(restored, "split-compute-nba", fourState.session);
}
}

int main() {
    try {
        testEventOutputDemand(); testConesAndRestart(); testNbaBoundaryAndFailures(); testActivityAndCloneIsolation();
        testEffectSampling(); testActivityWeightsAndQuotientValidation();
        testPulseOutputAndFourStateTaskArguments(); testEventFreePartition(); testEventFreePartition(true);
        testEventFreeCycleDiagnostic(); testEventFreeSharedWriteCondition(); testEventFreeComputeOwnership();
        testEventFreeSharedWriteCondition(SharedWriteCondition::ResetInhibit);
        testEventFreeSharedWriteCondition(SharedWriteCondition::ClockGate);
        testEventFreeSharedForwardedWriteConditions();
        testEventFreeInitialPartitionOrder();
        testEventFreeIndependentWindows();
        testEventFreeAdjacentWindows();
    }
    catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
