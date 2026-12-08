#include "core/op_definition.hpp"
#include "../../lib/transform/grhsim-event-session.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim-partition/local.hpp"
#include "transform/grhsim-simplify/simplify.hpp"
#include "transform/grhsim-partition/partition.hpp"
#include "transform/pass_factory.hpp"

#include <algorithm>
#include <bit>
#include <cstdlib>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>

namespace {
using namespace wolvrix::lib::core;
namespace grh = wolvrix::lib::dialect::grh;
namespace sim = wolvrix::lib::dialect::grhsim;
namespace transform = wolvrix::lib::transform;
namespace simplify = transform::simplify;
namespace partition = transform::partition;

void require(bool condition, std::string_view message)
{
    if (!condition)
        throw std::runtime_error(std::string(message));
}

class ScopedEnvironment {
public:
    ScopedEnvironment(const char* name, const char* value) : name_(name)
    {
        if (const auto* previous = std::getenv(name))
            previous_ = previous;
        require(setenv(name, value, 1) == 0, "Cannot set test environment");
    }

    ScopedEnvironment(const ScopedEnvironment&) = delete;
    ScopedEnvironment& operator=(const ScopedEnvironment&) = delete;

    ~ScopedEnvironment()
    {
        if (previous_)
            setenv(name_, previous_->c_str(), 1);
        else
            unsetenv(name_);
    }

private:
    const char* name_;
    std::optional<std::string> previous_;
};

struct Fixture {
    Design design;
    Graph& graph = design.createGraph("top");
    const LogicalType bit{ValueType::Logic, 1, false, LogicDomain::TwoState, {}};

    Fixture()
    {
        design.markAsTop("top");
        graph.setMetadata(simplify::importMetadata, true);
        graph.setMetadata("grhsim.model", std::string("event-staged"));
    }

    ValueId input(std::string_view name)
    {
        const auto value = graph.createValue(graph.internSymbol(name), bit);
        graph.bindInputPort(name, value);
        return value;
    }

    OperationId add(OperationKind kind, std::string_view name, std::initializer_list<ValueId> operands,
                    bool result = true)
    {
        const auto op = graph.createOperation(kind, graph.internSymbol(name));
        for (auto value : operands)
            graph.addOperand(op, value);
        if (result)
            graph.addResult(op, graph.createTemporaryValue(bit));
        return op;
    }

    ValueId value(OperationId op) const { return graph.opResults(op).front(); }

    void pass(std::string_view name, std::string_view threads = "-threads=4",
              std::string_view capacity = "-capacity=1", std::string_view fixedCost = "-fixed-cost=0")
    {
        const std::string_view arguments[] = {threads, capacity, fixedCost};
        const auto count = name == "grhsim-partition-merge" ? 3u : 1u;
        runPass(name, std::span(arguments, count));
    }

    void runPass(std::string_view name, std::span<const std::string_view> arguments)
    {
        std::string error;
        auto pass = transform::makePass(name, arguments, error);
        require(static_cast<bool>(pass), error);
        PassManager manager;
        manager.addPass(std::move(pass));
        PassDiagnostics diagnostics;
        if (manager.run(design, diagnostics).success)
            return;
        for (const auto& diag : diagnostics.messages())
            std::cerr << diag.context << ' ' << diag.message << '\n';
        throw std::runtime_error("Pass failed: " + std::string(name));
    }
};

void testCones()
{
    Fixture f;
    auto& g = f.graph;
    const auto in = f.input("in");
    const auto shared = f.add(grh::op::bitNot, "shared", {in});
    const auto edge = f.add(sim::op::edgeDetect, "edge", {f.value(shared)});
    const auto calc = f.add(grh::op::bitXor, "display_arg", {in, f.value(shared)});
    const auto port = f.add(grh::op::bitNot, "make_port", {f.value(shared)});
    g.bindOutputPort("out", f.value(port));
    const auto strobe = f.add(sim::op::systemTask, "strobe", {f.value(edge), f.value(shared), f.value(calc)}, false);
    g.setAttr(strobe, "name", std::string("$strobe"));
    g.setAttr(strobe, "eventDriven", true);
    const auto cones = partition::classifyCones(g, 4);
    require(cones.event == std::vector<OperationId>{shared, edge}, "wrong Event evaluation order");
    require(cones.output == std::vector<OperationId>{shared, calc, port}, "wrong Output evaluation order");
    require(cones.operations.at(shared) == partition::Cone::Compute, "shared condition must be in Compute");
    require(cones.operations.at(strobe) == partition::Cone::Compute, "strobe condition must be in Compute");
    require(cones.operations.at(calc) == partition::Cone::Output, "display argument must be in Output");
    require(cones.visible == std::vector<ValueId>{f.value(shared)}, "wrong visible values");

    partition::Schedule schedule;
    schedule.cones = partition::classifyCones(g, 4, true);
    require(schedule.cones.event == cones.event && schedule.cones.output.empty(),
            "activity-driven outputs must preserve Event and empty Output");
    require(schedule.cones.operations.at(calc) == partition::Cone::Compute &&
            schedule.cones.operations.at(port) == partition::Cone::Compute,
            "display arguments and output-only operations must be in Compute");
    require(schedule.cones.visible == std::vector<ValueId>{f.value(shared), f.value(calc), f.value(port)},
            "activity-driven outputs must be visible across phases");
    const auto serial = partition::classifyCones(g, 1, true);
    require(serial.operations == schedule.cones.operations && serial.visible == schedule.cones.visible,
            "activity-driven cones changed with thread count");
    partition::publishSchedule(g, schedule);
    const auto reloaded = partition::readSchedule(g);
    require(reloaded.cones.activityDrivenOutputs && reloaded.cones.output.empty() &&
            reloaded.cones.operations == schedule.cones.operations && reloaded.cones.visible == schedule.cones.visible,
            "activity-driven cones must survive checkpoint reload");
    schedule.cones = cones;
    partition::publishSchedule(g, schedule);
    require(!partition::readSchedule(g).cones.activityDrivenOutputs, "legacy cones must clear the mode");
}

void testPartitionStatsAndRegistration()
{
    Fixture f;
    auto& g = f.graph;
    const auto in = f.input("in");
    const auto first = f.add(grh::op::bitNot, "first", {in});
    const auto second = f.add(grh::op::bitOr, "second", {f.value(first), f.value(first)});
    for (const auto name : {"grhsim-partition-cones", "grhsim-partition-coarsen", "grhsim-partition-merge",
                            "grhsim-partition-duplicate", "grhsim-partition-order", "grhsim-partition-verify"})
        f.pass(name);
    constexpr std::string_view statsArgs[]{"-threads=4", "-part=partition"};
    f.runPass("grhsim-stats", statsArgs);
    const auto schedule = partition::readSchedule(g);
    require(schedule.capacity == 1 && schedule.nodes.size() == 2, "capacity should create two nodes");
    require(schedule.nodes[0].members == std::vector<OperationId>{first} &&
            schedule.nodes[1].members == std::vector<OperationId>{second}, "wrong members");
    require(schedule.compute == std::vector<partition::NodeId>{0, 1}, "wrong Compute order");
    require(schedule.copies.empty() && schedule.epsilon == 0.0, "unexpected copies");
    const auto stats = partition::collectStats(g, schedule);
    require(stats.edges == 1 && stats.combinational == 2, "wrong edge or node count");
    require(stats.sizes.size() == 1 && stats.sizes.at(1) == 2 && stats.nbaStates == 0,
            "wrong members histogram or NBA count");

    constexpr std::string_view local = "grhsim-partition-local";
    require(std::ranges::count(transform::availableTransformPasses(), local) == 1,
            "local pass registration missing");
    constexpr std::string_view arguments[]{"-top=top", "-threads=2", "-widths=0", "-cse=0",
        "-dead=0", "-selects=0", "-loads=0", "-known-bits=0", "-wide-slices=0", "-aggregates=0",
        "-effect-nodes=0"};
    std::string error;
    auto pass = transform::makePass(local, arguments, error);
    require(static_cast<bool>(pass), error);
    constexpr std::string_view shape = "grhsim-partition-shape";
    require(std::ranges::count(transform::availableTransformPasses(), shape) == 1,
            "shape pass registration missing");
    constexpr std::string_view shapeArguments[]{"-top=top", "-threads=2", "-max-function-ops=1",
        "-dynamic-counts=0", "-round-continuation=legacy", "-activity-word-registers=0",
        "-elide-perf-counters=0", "-segment-large-supernodes=1"};
    auto shapePass = transform::makePass(shape, shapeArguments, error);
    require(static_cast<bool>(shapePass), error);
    constexpr std::string_view skeleton = "grhsim-partition-skeleton";
    require(std::ranges::count(transform::availableTransformPasses(), skeleton) == 1,
            "skeleton pass registration missing");
    constexpr std::string_view skeletonArguments[]{"-top=top", "-threads=2", "-max-function-ops=1",
        "-max-tu-functions=1", "-max-eval-rounds=2", "-max-fixed-point-rounds=2", "-dispatch=straight",
        "-dynamic-counts=0", "-activity-word-registers=0", "-elide-perf-counters=0", "-inline-limits=0"};
    constexpr std::string_view verify = "grhsim-partition-verify-plan";
    require(std::ranges::count(transform::availableTransformPasses(), verify) == 1,
            "plan verification pass registration missing");
    auto verifyPass = transform::makePass(verify, {}, error);
    require(static_cast<bool>(verifyPass), error);
    for (const auto name : {"grhsim-emit-verify", "grhsim-emit-emit", "grhsim-guide-model",
                            "grhsim-partition-partition", "grhsim-simplify-eliminate",
                            "grhsim-simplify-project-two-state"}) {
        require(!transform::makePass(name, {}, error) &&
                (error.starts_with("unknown pass: ") || error.starts_with("Unknown stage-one pass: ") ||
                 error.starts_with("Unknown stage-two pass: ")),
                "obsolete name must report an unknown pass: " + std::string(name));
    }
    auto skeletonPass = transform::makePass(skeleton, skeletonArguments, error);
    require(static_cast<bool>(skeletonPass), error);
    SessionStore session;
    PassManager manager(PassManagerOptions{.session = &session});
    manager.addPass(std::move(pass));
    manager.addPass(std::move(shapePass));
    manager.addPass(std::move(verifyPass));
    manager.addPass(std::move(skeletonPass));
    PassDiagnostics diagnostics;
    require(manager.run(f.design, diagnostics).success, "stage-three plan rejected the serialized schedule");
    const auto& plan = requireSessionValue<transform::event_staged::SessionPlan>(
        &session, transform::event_staged::planSessionKey(g));
    require(plan.skeleton.has_value(), "skeleton pass did not publish a skeleton");
    const auto& model = *plan.skeleton;
    require(!model.functions.empty() && model.functionGroups.size() == model.functions.size(),
            "the skeleton plan must put one function in each translation unit");
    for (std::size_t i = 0; i < model.functionGroups.size(); ++i) {
        const auto& group = model.functionGroups[i];
        require(group.first == i && group.count == 1, "function translation units changed function order");
    }
    require(model.tableGroups.size() == model.tables.size(),
            "the skeleton plan must put one activity table in each translation unit");
    for (std::size_t i = 0; i < model.tableGroups.size(); ++i) {
        const auto& group = model.tableGroups[i];
        require(group.first == i && group.count == 1, "activity table translation units changed table order");
    }
}

void testFixedPointCapacity()
{
    Fixture f;
    auto& graph = f.graph;
    auto& body = f.design.createGraph("feedback");
    for (int i = 0; i < 3; ++i)
        body.createTemporaryOperation(grh::op::bitNot);
    const auto in = f.input("in");
    const auto before = f.add(grh::op::bitNot, "before", {in});
    const auto fixed = f.add(simplify::fixedPoint, "fixed", {f.value(before)});
    graph.setAttr(fixed, "bodyGraph", body.symbol());
    const auto after = f.add(grh::op::bitNot, "after", {f.value(fixed)});
    partition::Schedule schedule;
    schedule.capacity = 2;
    schedule.cones = partition::classifyCones(graph, 4);
    partition::coarsenGraph(graph, schedule, 4);
    partition::partitionGraph(graph, schedule, 4);
    require(schedule.nodes.size() == 3 && std::ranges::any_of(schedule.nodes, [&](const auto& node) {
        return node.members == std::vector{fixed};
    }), "oversized fixed point must remain intact");
}

void testWakeSources()
{
    Fixture f;
    const auto a = f.input("a");
    const auto b = f.input("b");
    const auto c = f.input("c");
    const auto d = f.input("d");
    const auto left = f.add(grh::op::bitAnd, "left", {a, b});
    const auto unrelated = f.add(grh::op::bitAnd, "unrelated", {c, d});
    const auto same = f.add(grh::op::bitXor, "same", {b, a, a});
    const auto right = f.add(grh::op::bitOr, "right", {f.value(left), f.value(unrelated), a});
    const auto rightPeer = f.add(grh::op::bitXor, "right_peer", {a, b, c, d});
    const auto sink = f.add(grh::op::bitNot, "sink", {f.value(right)});
    // The two side uses prevent the private-producer rule from masking the
    // cost check while the different-source groups share one boundary value.
    f.add(grh::op::bitOr, "left_side", {f.value(left), f.value(same)});
    f.add(grh::op::bitNot, "unrelated_side", {f.value(unrelated)});
    auto make = [&](std::size_t threads) {
        partition::Schedule result;
        result.cones = partition::classifyCones(f.graph, threads);
        partition::coarsenGraph(f.graph, result, threads);
        partition::partitionGraph(f.graph, result, threads);
        partition::orderGraph(f.graph, result, threads);
        partition::optimizeOrderedGraph(f.graph, result, threads);
        const auto issues = partition::verifySchedule(f.graph, result, threads);
        require(issues.empty(), issues.empty() ? "" : issues.front());
        return result;
    };
    const auto serial = make(1);
    const auto parallel = make(4);
    require(serial.nodes.size() == parallel.nodes.size(), "wake partition must be deterministic");
    for (std::size_t i = 0; i < serial.nodes.size(); ++i)
        require(serial.nodes[i].members == parallel.nodes[i].members, "wake partition changed with thread count");
    const auto owner = [&](OperationId operation) {
        return std::ranges::find_if(serial.nodes, [&](const auto& node) {
            return std::ranges::find(node.members, operation) != node.members.end();
        });
    };
    require(owner(left) == owner(same), "equal sources must share a node");
    require(owner(right) == owner(rightPeer) && owner(right) == owner(sink), "equal-source dependents must share a node");
    require(owner(left) != owner(right) && owner(unrelated) != owner(right),
            "expensive different-source nodes must stay separate");
}

void testFixedWakeCost()
{
    const auto make = [](bool shared, std::string_view fixedCost, std::string_view threads) {
        Fixture f;
        const auto a = f.input("a");
        const auto b = f.input("b");
        const auto c = f.input("c");
        const auto d = f.input("d");
        const auto e = f.input("e");
        const auto left = f.add(grh::op::bitAnd, "left", {a, b});
        const auto right = f.add(grh::op::bitOr, "right", {shared ? a : d, shared ? b : e, c});
        for (const auto name : {"grhsim-partition-cones", "grhsim-partition-coarsen", "grhsim-partition-merge",
                                "grhsim-partition-duplicate", "grhsim-partition-order", "grhsim-partition-verify"})
            f.pass(name, threads, "-capacity=4", fixedCost);
        const auto schedule = partition::readSchedule(f.graph);
        std::vector<std::vector<uint32_t>> members;
        for (const auto& node : schedule.nodes) {
            auto& row = members.emplace_back();
            for (const auto operation : node.members) {
                require(operation == left || operation == right, "unexpected fixed-cost schedule member");
                row.push_back(operation == left ? 0 : 1);
            }
        }
        return members;
    };
    require(make(true, "-fixed-cost=0", "-threads=4").size() == 2,
            "zero fixed cost must leave unconnected neighbors separate");
    const auto serial = make(true, "-fixed-cost=8", "-threads=1");
    require(serial == std::vector<std::vector<uint32_t>>{{0, 1}},
            "fixed cost must merge high-overlap small neighbors");
    require(serial == make(true, "-fixed-cost=8", "-threads=4"),
            "fixed-cost schedule changed with thread count");
    require(make(false, "-fixed-cost=64", "-threads=4").size() == 2,
            "sources with low overlap must keep unconnected neighbors separate");
}

partition::NodeId ownerOf(const partition::Schedule& schedule, OperationId operation)
{
    for (partition::NodeId node = 0; node < schedule.nodes.size(); ++node)
        if (std::ranges::find(schedule.nodes[node].members, operation) != schedule.nodes[node].members.end())
            return node;
    throw std::runtime_error("Operation has no partition owner");
}

void testTopoMinCut()
{
    // Exercise packing on the same shared input in both topology modes.
    const ScopedEnvironment split("GRHSIM_PARTITION_SPLIT_SHARED", "0");
    Fixture f;
    auto& graph = f.graph;
    const auto a = f.input("a");
    const auto b = f.input("b");
    const auto c = f.input("c");
    const auto d = f.input("d");
    const auto e = f.input("e");
    const auto tail = f.input("tail");
    const auto edge = f.add(sim::op::edgeDetect, "edge", {f.input("clock")});
    graph.setAttr(edge, "edge", std::string("posedge"));
    graph.setAttr(edge, "prevInit", std::string("1'h0"));
    graph.setAttr(edge, "sampleScope", std::string("event-round"));
    graph.setAttr(edge, "historyUpdate", std::string("unconditional"));

    // Strictly growing wake-source sets keep the combination nodes in this order.
    const auto concatenate = [&](std::string_view name, std::initializer_list<ValueId> bits) {
        const auto operation = f.add(grh::op::concat, name, bits);
        auto type = f.bit;
        type.width = static_cast<int32_t>(bits.size());
        graph.setValueLogicalType(f.value(operation), type);
        return operation;
    };
    const auto first = f.add(grh::op::bitNot, "first", {a});
    const auto producer = f.add(grh::op::bitOr, "producer", {a, b});
    const auto shared = f.value(producer);
    const auto spacer = concatenate("spacer", {a, b, c});
    const auto use1 = concatenate("use1", {shared, shared, c, d});
    const auto use2 = concatenate("use2", {shared, c, d, e});
    const auto last = concatenate("last", {a, b, c, d, e, tail});
    const auto call = f.add(sim::op::systemTask, "call",
                           {f.value(edge), a, f.value(first), f.value(spacer), f.value(use1),
                            f.value(use2), f.value(last)}, false);
    graph.setAttr(call, "name", std::string("$display"));
    graph.setAttr(call, "procKind", std::string("always"));
    graph.setAttr(call, "hasTiming", true);
    graph.setAttr(call, "eventDriven", true);
    const auto after = f.add(grh::op::bitNot, "after", {a});
    const std::vector tailMembers{
        concatenate("after2", {a, b}),
        concatenate("after3", {a, b, c}),
        concatenate("after4", {a, b, c, d}),
        concatenate("after5", {a, b, c, d, e}),
    };
    const auto state = f.add(grh::op::registerDecl, "state", {}, false);
    grh::setStateLogicalType(graph, state, f.bit);
    const auto write = f.add(sim::op::registerWritePort, "write", {f.value(edge), a, b}, false);
    graph.setAttr(write, "regSymbol", std::string("state"));
    graph.setAttr(write, "writerOrder", int64_t{0});
    const auto afterWrite = concatenate("after_write", {a, b, c, d, e, tail});

    const auto run = [&](std::string_view threads, bool enabled) {
        f.pass("grhsim-partition-cones", threads);
        f.pass("grhsim-partition-coarsen", threads);
        const std::string_view options[]{threads, "-capacity=4", "-partition-mode=equal", "-topo-mincut"};
        f.runPass("grhsim-partition-merge", std::span(options).first(enabled ? 4 : 3));
        f.pass("grhsim-partition-order", threads);
        f.pass("grhsim-partition-verify", threads);
        return partition::readSchedule(graph);
    };
    const auto publishesShared = [&](const partition::Schedule& schedule) {
        return std::ranges::any_of(schedule.boundaries, [&](const auto& boundary) {
            return boundary.value == shared && !boundary.consumers.empty();
        });
    };
    const auto baseline = run("-threads=1", false);
    require(baseline.nodes.size() == 14 && publishesShared(baseline),
            "fixture must start with separate nodes and a shared publication");
    const auto serial = run("-threads=1", true);
    const std::vector middle{producer, spacer, use1, use2};
    require(serial.nodes.size() == 8 && !publishesShared(serial) &&
            std::ranges::is_permutation(serial.nodes[ownerOf(serial, producer)].members, middle),
            "mincut must keep all users of the shared value together within capacity");
    require(serial.nodes[ownerOf(serial, call)].members == std::vector{call} &&
            ownerOf(serial, last) != ownerOf(serial, after),
            "mincut must respect the call boundary");
    require(serial.nodes[ownerOf(serial, after)].members == std::vector{after} &&
            std::ranges::is_permutation(serial.nodes[ownerOf(serial, tailMembers.front())].members, tailMembers),
            "equivalent cuts must use the earlier predecessor");
    require(serial.nodes[ownerOf(serial, write)].members == std::vector{write} &&
            serial.nodes[ownerOf(serial, afterWrite)].members == std::vector{afterWrite},
            "mincut must respect the write boundary");
    const auto parallel = run("-threads=4", true);
    require(serial.compute == parallel.compute && serial.nodes.size() == parallel.nodes.size(),
            "mincut compute order changed with thread count");
    for (partition::NodeId i = 0; i < serial.nodes.size(); ++i)
        require(serial.nodes[i].members == parallel.nodes[i].members,
                "mincut membership changed with thread count");
}

void testSplitSharedValues()
{
    const ScopedEnvironment split("GRHSIM_PARTITION_SPLIT_SHARED", "1");
    Fixture f;
    auto& graph = f.graph;
    const auto a = f.input("a");
    const auto b = f.input("b");
    const auto c = f.input("c");
    const auto d = f.input("d");
    const auto upstream = f.add(grh::op::bitNot, "upstream", {a});
    const auto producer = f.add(grh::op::bitAnd, "producer", {f.value(upstream), b});
    const auto first = f.add(grh::op::bitOr, "first", {f.value(producer), c});
    const auto second = f.add(grh::op::bitXor, "second", {f.value(producer), d});
    const auto run = [&](const char* ratio) {
        const ScopedEnvironment budget("GRHSIM_PARTITION_SPLIT_SHARED_BUDGET", ratio);
        for (const auto name : {"grhsim-partition-cones", "grhsim-partition-coarsen", "grhsim-partition-merge",
                                "grhsim-partition-duplicate", "grhsim-partition-order", "grhsim-partition-verify"})
            f.pass(name, "-threads=4", "-capacity=3");
        return partition::readSchedule(graph);
    };

    run("0.25");
    require(graph.operations().size() == 4 && graph.valueUsers(f.value(producer)).size() == 2,
            "One-operation budget must leave the two-operation cone shared");
    const auto schedule = run("0.50");
    const auto replicaValue = graph.opOperands(second).front();
    const auto replica = graph.valueDef(replicaValue);
    require(graph.operations().size() == 6 && replica && replica != producer &&
            graph.opKind(replica) == graph.opKind(producer) && graph.opOperands(replica)[1] == b &&
            graph.opOperands(first).front() == f.value(producer),
            "Two-operation budget must give each reader a separate producer");
    const auto copiedUpstream = graph.valueDef(graph.opOperands(replica).front());
    require(copiedUpstream && copiedUpstream != upstream &&
            graph.opKind(copiedUpstream) == graph.opKind(upstream) && graph.opOperands(copiedUpstream).front() == a,
            "Replica must include the private upstream calculation");
    require(ownerOf(schedule, upstream) == ownerOf(schedule, first) &&
            ownerOf(schedule, producer) == ownerOf(schedule, first) &&
            ownerOf(schedule, copiedUpstream) == ownerOf(schedule, second) &&
            ownerOf(schedule, replica) == ownerOf(schedule, second) &&
            ownerOf(schedule, first) != ownerOf(schedule, second),
            "Private-producer merging must place each cone with its reader");
}

void testInlineCapacity()
{
    Fixture f;
    auto& graph = f.graph;
    const auto input = f.input("in");
    auto makeCopy = [&](ValueId source) {
        const auto operation = graph.createTemporaryOperation(grh::op::assign);
        graph.addOperand(operation, source);
        graph.addResult(operation, graph.createTemporaryValue(f.bit));
        return operation;
    };
    const auto first = makeCopy(input);
    const auto second = makeCopy(f.value(first));
    const auto named = makeCopy(f.value(second));
    const auto namedValue = f.value(named);
    const auto symbol = graph.internSymbol("named");
    graph.setValueSymbol(namedValue, symbol);
    graph.addDeclaredSymbol(symbol);
    const auto reader = f.add(grh::op::bitXor, "reader", {namedValue, f.value(second)});
    graph.bindOutputPort("out", f.value(reader));

    const auto run = [&](bool enabled) {
        partition::Schedule schedule;
        schedule.capacity = 1;
        schedule.partitionMode = partition::PartitionMode::Equal;
        schedule.topoMinCut = true;
        schedule.inlineCapacity = enabled;
        schedule.cones = partition::classifyCones(graph, 1, true);
        partition::coarsenGraph(graph, schedule, 1);
        partition::partitionGraph(graph, schedule, 1);
        partition::orderGraph(graph, schedule, 1);
        const auto issues = partition::verifySchedule(graph, schedule, 1);
        require(issues.empty(), issues.empty() ? "" : issues.front());
        return schedule;
    };
    const auto baseline = run(false);
    const auto enabled = run(true);
    require(ownerOf(baseline, first) != ownerOf(baseline, second) &&
            ownerOf(enabled, first) == ownerOf(enabled, second),
            "a private same-type copy must be free once it shares its reader's node");
    require(ownerOf(enabled, second) != ownerOf(enabled, named) &&
            ownerOf(enabled, named) != ownerOf(enabled, reader),
            "multi-reader and named copies must retain their capacity weight");
    const auto local = partition::buildLocalPlan(graph, enabled, {}, 1);
    const auto owner = ownerOf(enabled, first);
    const auto& members = enabled.nodes[owner].members;
    const auto position = std::ranges::find(members, first) - members.begin();
    require(local.nodes[owner].members[position].omit,
            "the local plan must omit a private copy exempted from capacity");
}

void testExactWakeSources()
{
    Fixture f;
    std::vector<ValueId> inputs;
    partition::WakeSources legacySources{};
    for (int i = 0; i < 64; ++i) {
        const auto value = f.input("in_" + std::to_string(i));
        inputs.push_back(value);
        partition::addSource(legacySources, value.index, false);
    }
    require(std::ranges::any_of(legacySources, [](uint64_t lane) { return std::popcount(lane) > 20; }),
            "wake-source regression must exceed the legacy equality limit");

    const auto combine = [&](std::string_view name, std::span<const ValueId> operands) {
        const auto op = f.add(grh::op::bitOr, name, {});
        for (const auto operand : operands)
            f.graph.addOperand(op, operand);
        f.graph.bindOutputPort(name, f.value(op));
        return op;
    };
    const auto first = combine("first", inputs);
    const auto half = combine("half", std::span(inputs).first(32));
    std::vector<ValueId> rest(inputs.rbegin(), inputs.rbegin() + 32);
    rest.push_back(f.value(half));
    rest.push_back(inputs.front());
    const auto equivalent = combine("equivalent", rest);
    inputs.back() = f.input("different_input");
    const auto different = combine("different", inputs);

    const auto run = [&](bool exact) {
        constexpr std::string_view cones[] = {"-activity-driven-outputs=1"};
        constexpr std::string_view merge[] = {"-partition-mode=equal", "-exact-wake-sources"};
        f.runPass("grhsim-partition-cones", cones);
        f.pass("grhsim-partition-coarsen");
        f.runPass("grhsim-partition-merge", std::span(merge).first(exact ? 2 : 1));
        f.pass("grhsim-partition-order");
        f.pass("grhsim-partition-verify");
        return partition::readSchedule(f.graph);
    };
    const auto legacy = run(false);
    require(ownerOf(legacy, first) != ownerOf(legacy, equivalent), "legacy source limit must stay in force");
    const auto exact = run(true);
    require(ownerOf(exact, first) == ownerOf(exact, equivalent), "equal broad source sets must share a node");
    require(ownerOf(exact, first) != ownerOf(exact, different), "distinct broad source sets must remain separate");
}

partition::Schedule buildPartition(Fixture& fixture, partition::PartitionMode mode, std::size_t threads,
                                   bool unboundedSameSource = false, bool unboundedWrites = false)
{
    auto& graph = fixture.graph;
    partition::Schedule schedule;
    schedule.unboundedSameSource = unboundedSameSource;
    schedule.unboundedWrites = unboundedWrites;
    schedule.partitionMode = mode;
    schedule.boundaryCost = partition::costPartitionBoundaryCost;
    schedule.fixedCost = partition::costPartitionFixedCost;
    schedule.cones = partition::classifyCones(graph, threads, true);
    partition::coarsenGraph(graph, schedule, threads);
    partition::partitionGraph(graph, schedule, threads);
    partition::orderGraph(graph, schedule, threads);
    partition::optimizeOrderedGraph(graph, schedule, threads);
    const auto errors = partition::verifySchedule(graph, schedule, threads);
    require(errors.empty(), errors.empty() ? "" : errors.front());
    return schedule;
}

void testUnlimitedSameSources()
{
    Fixture fixture;
    auto value = fixture.input("in");
    for (int i = 0; i < 137; ++i)
        value = fixture.value(fixture.add(grh::op::bitNot, "op_" + std::to_string(i), {value}));
    fixture.graph.bindOutputPort("out", value);
    const auto unlimited = buildPartition(fixture, partition::PartitionMode::Equal, 4, true);
    require(unlimited.nodes.size() == 1 && unlimited.nodes.front().members.size() == 137,
            "same-source group must exceed the legacy capacity");
    partition::publishSchedule(fixture.graph, unlimited);
    const auto reloaded = partition::readSchedule(fixture.graph);
    require(reloaded.capacity == 64 && reloaded.nodes.front().members == unlimited.nodes.front().members,
            "unlimited capacity failed the checkpoint round trip");
    const auto limited = buildPartition(fixture, partition::PartitionMode::Equal, 1, false, true);
    require(limited.nodes.size() == 3 && std::ranges::all_of(limited.nodes, [](const auto& node) {
        return node.members.size() <= 64;
    }), "explicit hard capacity must continue splitting same-source groups");
}

void testIndependentWriteCapacity()
{
    Fixture fixture;
    auto& graph = fixture.graph;
    const auto enable = fixture.input("enable");
    const auto data = fixture.input("data");
    const auto edge = fixture.add(sim::op::edgeDetect, "edge", {fixture.input("clock")});
    graph.setAttr(edge, "edge", std::string("posedge"));
    graph.setAttr(edge, "prevInit", std::string("1'h0"));
    graph.setAttr(edge, "sampleScope", std::string("event-round"));
    graph.setAttr(edge, "historyUpdate", std::string("unconditional"));
    for (int i = 0; i < 3; ++i) {
        const auto name = "state_" + std::to_string(i);
        const auto storage = fixture.add(grh::op::registerDecl, name, {}, false);
        grh::setStateLogicalType(graph, storage, fixture.bit);
        const auto write = fixture.add(sim::op::registerWritePort, name + "_write",
                                       {fixture.value(edge), enable, data}, false);
        graph.setAttr(write, "regSymbol", name);
        graph.setAttr(write, "writerOrder", int64_t{0});
        graph.setAttr(write, simplify::writeGroupAttr, int64_t{1});
    }
    const auto writeNodes = [&](std::string_view option) {
        fixture.pass("grhsim-partition-cones");
        fixture.pass("grhsim-partition-coarsen");
        const std::string_view partitionOptions[] = {"-capacity=2", option};
        fixture.runPass("grhsim-partition-merge", partitionOptions);
        fixture.pass("grhsim-partition-order");
        fixture.pass("grhsim-partition-verify");
        const auto schedule = partition::readSchedule(graph);
        return partition::collectStats(graph, schedule).writes;
    };
    require(writeNodes("-unbounded-same-source") == 2, "same-source option removed the write capacity");
    require(writeNodes("-unbounded-writes") == 1, "unbounded writes did not survive checkpointing");
}

void testCostAbsorbsSmallNode()
{
    Fixture fixture;
    const auto a = fixture.input("a");
    const auto b = fixture.input("b");
    const auto left = fixture.add(grh::op::bitNot, "left", {a});
    const auto right = fixture.add(grh::op::bitOr, "right", {a, b});
    fixture.graph.bindOutputPort("out_left", fixture.value(left));
    fixture.graph.bindOutputPort("out_right", fixture.value(right));
    const auto equal = buildPartition(fixture, partition::PartitionMode::Equal, 1);
    const auto adjacent = buildPartition(fixture, partition::PartitionMode::Adjacent, 4);
    require(ownerOf(equal, left) != ownerOf(equal, right), "different-source groups started merged");
    require(ownerOf(adjacent, left) == ownerOf(adjacent, right),
            "entering separately should cost more than running a small node on an extra wake");
}

void testGraphContraction()
{
    Fixture fixture;
    std::vector<ValueId> inputs;
    for (int i = 0; i < 8; ++i)
        inputs.push_back(fixture.input("in_" + std::to_string(i)));
    const auto sortedInput = [](ValueId value) {
        partition::WakeSources sources{};
        partition::addSource(sources, value.index, false);
        return sources;
    };
    std::ranges::sort(inputs, {}, sortedInput);
    const auto first = fixture.add(grh::op::bitNot, "first", {inputs[0]});
    const auto unrelated = fixture.add(grh::op::bitNot, "unrelated", {inputs[1]});
    const auto next = fixture.add(grh::op::bitOr, "next", {fixture.value(first), inputs.back()});
    fixture.graph.bindOutputPort("first_out", fixture.value(first));
    fixture.graph.bindOutputPort("unrelated_out", fixture.value(unrelated));
    fixture.graph.bindOutputPort("next_out", fixture.value(next));
    const auto adjacent = buildPartition(fixture, partition::PartitionMode::Adjacent, 1);
    const auto serial = buildPartition(fixture, partition::PartitionMode::Graph, 1);
    const auto parallel = buildPartition(fixture, partition::PartitionMode::Graph, 4);
    require(ownerOf(adjacent, first) != ownerOf(adjacent, next), "adjacent mode crossed an independent node");
    require(ownerOf(serial, first) == ownerOf(serial, next) &&
            ownerOf(serial, first) != ownerOf(serial, unrelated), "graph mode missed a nonconsecutive dependency");
    require(serial.compute == parallel.compute && serial.nodes.size() == parallel.nodes.size(),
            "graph contraction order changed with thread count");
    for (partition::NodeId i = 0; i < serial.nodes.size(); ++i)
        require(serial.nodes[i].members == parallel.nodes[i].members,
                "graph contraction membership changed with thread count");
}

void testWriteGroupDependency()
{
    Fixture f;
    auto& graph = f.graph;
    const auto enable = f.input("enable");
    const auto data = f.input("data");
    const auto edge = [&](std::string_view clock, std::string_view name) {
        const auto detector = f.add(sim::op::edgeDetect, name, {f.input(clock)});
        graph.setAttr(detector, "edge", std::string("posedge"));
        graph.setAttr(detector, "prevInit", std::string("1'h0"));
        graph.setAttr(detector, "sampleScope", std::string("event-round"));
        graph.setAttr(detector, "historyUpdate", std::string("unconditional"));
        return f.value(detector);
    };
    const auto fire0 = edge("clock0", "edge0");
    const auto fire1 = edge("clock1", "edge1");
    for (const auto name : {"x", "y"}) {
        const auto decl = f.add(grh::op::registerDecl, name, {}, false);
        grh::setStateLogicalType(graph, decl, f.bit);
    }
    const auto write = [&](std::string_view name, std::string target, ValueId fire, int64_t order, int64_t group) {
        const auto op = f.add(sim::op::registerWritePort, name, {fire, enable, data}, false);
        graph.setAttr(op, "regSymbol", std::move(target));
        graph.setAttr(op, "writerOrder", order);
        graph.setAttr(op, simplify::writeGroupAttr, group);
    };
    // Contracting both clock groups would require each to execute first.
    write("x_first", "x", fire0, 0, 1);
    write("y_first", "y", fire1, 0, 2);
    write("x_last", "x", fire1, 1, 2);
    write("y_last", "y", fire0, 1, 1);
    for (const auto name : {"grhsim-partition-cones", "grhsim-partition-coarsen", "grhsim-partition-merge",
                            "grhsim-partition-duplicate", "grhsim-partition-order", "grhsim-partition-verify"})
        f.pass(name, "-threads=4", "-capacity=8");
    const auto schedule = partition::readSchedule(graph);
    const auto stats = partition::collectStats(graph, schedule);
    require(stats.writes == 3 && stats.writeGroups == 1 && stats.groupedWrites == 2 &&
            stats.singletonGroupWrites == 2 && stats.nbaStates == 0,
            "Grouping did not preserve opposite writer orders without deferring state");
}
} // namespace

int main()
{
    try {
        testCones();
        testPartitionStatsAndRegistration();
        testFixedPointCapacity();
        testWakeSources();
        testExactWakeSources();
        testFixedWakeCost();
        testTopoMinCut();
        testSplitSharedValues();
        testInlineCapacity();
        testUnlimitedSameSources();
        testIndependentWriteCapacity();
        testCostAbsorbsSmallNode();
        testGraphContraction();
        testWriteGroupDependency();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
