#include "core/transform.hpp"
#include "grhsim-test-options.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim-partition/commit-plan.hpp"
#include "transform/grhsim-partition/events.hpp"
#include "transform/grhsim-partition/mode-order.hpp"
#include "transform/grhsim-partition/mtask.hpp"
#include "transform/grhsim-partition/partition.hpp"
#include "transform/grhsim-partition/scenario-balance.hpp"
#include "transform/grhsim-partition/shape.hpp"
#include "transform/pass_factory.hpp"
#include "../../lib/transform/grhsim-partition/effect-census.hpp"
#include "../../lib/transform/grhsim-partition/shape-decisions.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <numeric>
#include <set>
#include <span>
#include <stdexcept>
#include <unordered_map>

namespace {
using namespace wolvrix::lib::core;
using namespace wolvrix::lib::transform::partition;
namespace transform = wolvrix::lib::transform;
namespace grh = wolvrix::lib::dialect::grh;
namespace sim = wolvrix::lib::dialect::grhsim;
namespace fs = std::filesystem;

void require(bool condition, std::string_view message) {
    if (!condition)
        throw std::runtime_error(std::string(message));
}

struct Fixture {
    Design design;
    SessionStore session;
    Graph& graph = design.createGraph("top");
    const LogicalType bit{ValueType::Logic, 1, false, LogicDomain::TwoState};
    std::vector<OperationId> stateful;

    ValueId input(std::string_view name) {
        auto value = graph.createValue(graph.internSymbol(name), bit);
        graph.bindInputPort(name, value);
        return value;
    }

    OperationId add(OperationKind kind, std::string_view name, std::initializer_list<ValueId> args = {}) {
        auto op = graph.createOperation(kind, graph.internSymbol(name));
        for (auto arg : args)
            graph.addOperand(op, arg);
        return op;
    }

    ValueId result(OperationId op) {
        auto value = graph.createTemporaryValue(bit);
        graph.addResult(op, value);
        return value;
    }

    ValueId edge(std::string name) {
        auto op = add(sim::op::edgeDetect, name + "_edge", {input(name)});
        graph.setAttr(op, "edge", std::string("posedge"));
        graph.setAttr(op, "prevInit", std::string("1'h0"));
        graph.setAttr(op, "sampleScope", std::string("event-round"));
        graph.setAttr(op, "historyUpdate", std::string("unconditional"));
        return result(op);
    }

    explicit Fixture(bool populate = true) {
        design.markAsTop("top");
        graph.setMetadata(transform::simplify::importMetadata, true);
        graph.setMetadata("grhsim.model", std::string("event-staged"));
        if (!populate) return;
        const auto clk = edge("clk"), reset = edge("reset");
        const auto one = add(grh::op::constant, "one");
        graph.setAttr(one, "constValue", std::string("1'h1"));
        const auto always = result(one);
        for (std::string name : {"pure_func", "other_func", "stateful_func"}) {
            auto op = add(grh::op::dpicImport, name);
            graph.setAttr(op, "argsName", std::vector<std::string>{"d"});
            graph.setAttr(op, "argsDirection", std::vector<std::string>{"input"});
            graph.setAttr(op, "argsWidth", std::vector<int64_t>{1});
            graph.setAttr(op, "argsSigned", std::vector<bool>{false});
            graph.setAttr(op, "hasReturn", true);
            graph.setAttr(op, "returnWidth", int64_t{1});
            graph.setAttr(op, "returnSigned", false);
            if (name == "pure_func")
                graph.setAttr(op, "grhsim.stateless", true);
        }
        for (int i = 0; i < 8; ++i) {
            const auto id = std::to_string(i), state = "q" + id;
            const auto enable = input("en" + id), data = input("data" + id);
            grh::setStateLogicalType(graph, add(grh::op::registerDecl, state), bit);
            auto read = add(grh::op::registerReadPort, "read" + id);
            graph.setAttr(read, "regSymbol", state);
            auto value = result(read);
            for (int j = 0; j < 48; ++j)
                value = result(add(grh::op::bitXor, "x" + id + "_" + std::to_string(j), {value, data}));
            auto pure = add(sim::op::dpicCall, "pure" + id, {always, enable, value});
            graph.setAttr(pure, "targetImportSymbol", std::string(i % 2 ? "pure_func" : "other_func"));
            if (!(i % 2))
                graph.setAttr(pure, "grhsim.stateless", true);
            graph.setAttr(pure, "eventDriven", false);
            graph.setAttr(pure, "hasTiming", false);
            graph.setAttr(pure, "procKind", std::string("always_comb"));
            const auto output = result(pure);
            auto task = add(sim::op::systemTask, "check" + id, {clk, enable, output});
            graph.setAttr(task, "name", std::string("$error"));
            auto call = add(sim::op::dpicCall, "call" + id, {clk, enable, output});
            graph.setAttr(call, "targetImportSymbol", std::string("stateful_func"));
            stateful.push_back(call);
            for (auto op : {task, call}) {
                graph.setAttr(op, "eventDriven", true);
                graph.setAttr(op, "hasTiming", true);
                graph.setAttr(op, "procKind", std::string("always"));
            }
            auto first = add(sim::op::registerWritePort, "write" + id, {clk, enable, result(call)});
            auto second = add(sim::op::registerWritePort, "clear" + id, {reset, enable, data});
            for (auto op : {first, second}) {
                graph.setAttr(op, "regSymbol", state);
                graph.setAttr(op, "writerOrder", int64_t{op == second});
            }
        }
    }

    void run(std::string_view name, std::initializer_list<std::string_view> args = {}, bool success = true) {
        std::string message;
        auto pass = TestGeneration::makePass(name, {args.begin(), args.size()}, message);
        require(bool(pass), message);
        PassManager manager(PassManagerOptions{.session = &session});
        manager.addPass(std::move(pass));
        PassDiagnostics diagnostics;
        const auto status = manager.run(design, diagnostics);
        for (auto& entry : diagnostics.messages())
            message += entry.message + "\n";
        require(status.success == success, std::string(name) + ": " + message);
    }
};

void checkStatelessDemand() {
    Fixture f;
    auto& graph = f.graph;
    const auto call = graph.findOperation("pure0");
    const auto args = graph.opOperands(call);
    const auto one = args.front();
    graph.setAttr(call, "procKind", std::string("always"));
    const auto demand = [&](bool local = true) {
        const auto cones = classifyConesForAnalysis(graph, 1, false, local);
        const auto analysis = analyzeEvents(graph, cones);
        return analysis.event(analysis.find(call)->selfEvent);
    };
    require(demand().kind == EventKind::Top, "conditionally held DPI result was deferred");
    graph.replaceOperand(call, 1, one);
    const auto gate = demand();
    require(gate.kind == EventKind::Gate && gate.detectors == Gate{graph.findOperation("clk_edge")},
            "unconditional stateless DPI lost its finite consumer event");
    require(demand(false).kind == EventKind::Top, "changed the nonlocal analysis");
    graph.setAttr(call, "grhsim.stateless", false);
    require(demand().kind == EventKind::Top, "deferred an observable DPI effect");
    graph.setAttr(call, "grhsim.stateless", true);
    graph.setAttr(call, "procKind", std::string("initial"));
    require(demand().kind == EventKind::Top, "deferred an initial call");
    graph.setAttr(call, "procKind", std::string("always"));
    const auto value = graph.opResults(call).front();
    graph.replaceOperand(graph.findOperation("clear0"), 2, value);
    require(demand().detectors.size() == 2, "did not join both consumer clocks");
    graph.bindOutputPort("visible", value);
    require(demand().kind == EventKind::Top, "deferred an observed DPI result");
}

using Edges = std::set<std::pair<NodeId, NodeId>>;

void checkPlan(const Schedule& schedule, const Edges& edges, std::size_t maxPerLane = 32) {
    const auto& plan = schedule.mtasks.value();
    require(plan.simThreads == schedule.simThreads && plan.tasks.size() <= maxPerLane * plan.simThreads,
            "task count " + std::to_string(plan.tasks.size()) + " for " + std::to_string(schedule.nodes.size()) +
            " nodes, " + std::to_string(edges.size()) + " edges");
    std::vector<NodeId> taskOf(schedule.nodes.size(), noNode), position(schedule.nodes.size());
    std::vector<std::vector<NodeId>> threads(plan.simThreads);
    std::vector<uint64_t> work(plan.simThreads);
    std::vector<std::set<NodeId>> ancestors(plan.tasks.size());
    std::size_t slot = 0, waits = 0;
    uint64_t total = 0;
    for (const auto& task : plan.tasks) {
        auto& sequence = threads.at(task.thread);
        require(task.step == sequence.size() + 1 && task.slotBegin == slot && task.slotCount, "task layout");
        bool top = false;
        for (std::size_t i = 0; i < task.slotCount; ++i) {
            const auto u = schedule.compute.at(slot++);
            require(taskOf.at(u) == noNode, "duplicate slot");
            position[u] = slot;
            taskOf[u] = task.id;
            top |= schedule.nodes[u].snEvent->kind == EventKind::Top;
        }
        require(task.hasTop == top, "top event");
        std::vector<NodeId> sources;
        if (!sequence.empty())
            sources.push_back(sequence.back());
        for (const auto& wait : task.waits) {
            require(wait.thread != task.thread && wait.step, "invalid wait");
            sources.push_back(threads.at(wait.thread).at(wait.step - 1));
            ++waits;
        }
        auto& seen = ancestors.at(task.id);
        for (auto p : sources) {
            require(p < task.id && seen.insert(p).second, "duplicate or future predecessor");
            seen.insert(ancestors[p].begin(), ancestors[p].end());
        }
        for (auto wait : task.waits) {
            const auto p = threads[wait.thread][wait.step - 1];
            for (auto q : sources)
                require(!ancestors[q].contains(p), "transitively redundant wait");
        }
        sequence.push_back(task.id);
        total += task.cost;
        work[task.thread] += task.cost;
    }
    require(slot == schedule.nodes.size() && waits == plan.crossThreadWaits && total == plan.totalCost, "summary");
    require(plan.maxThreadCost == std::ranges::max(work), "thread load");
    Edges projected;
    for (auto [u, v] : edges) {
        if (u == v)
            continue;
        require(position[u] < position[v], "backward dependency");
        auto a = taskOf[u], b = taskOf[v];
        if (a != b) {
            projected.emplace(a, b);
            require(ancestors.at(b).contains(a), "missing happens-before path");
        }
    }
    require(projected.size() == plan.dagEdges, "incorrect DAG edges");
    std::vector<uint64_t> depth(plan.tasks.size());
    for (const auto& task : plan.tasks) {
        depth[task.id] += task.cost;
        for (auto [a, b] : projected)
            if (a == task.id)
                depth[b] = std::max(depth[b], depth[a]);
    }
    require(plan.criticalPathCost == std::ranges::max(depth), "incorrect critical path");
}

std::string readFile(const fs::path& path) {
    std::ifstream stream(path, std::ios::binary);
    require(bool(stream), path.string());
    return {std::istreambuf_iterator<char>(stream), {}};
}

const fs::path root = WOLVRIX_GRHSIM_MTASK_ARTIFACT_DIR;

void checkSharedStorageOrder() {
    Schedule schedule;
    schedule.simThreads = 4;
    schedule.cacheGroups = 2;
    schedule.partitionMode = PartitionMode::EventTwoLayer;
    schedule.nodes.resize(8);
    schedule.compute = {0, 1, 2, 3, 4, 5, 6, 7};
    auto& plan = schedule.mtasks.emplace();
    plan.simThreads = schedule.simThreads;
    plan.tasks = {
        {.id = 0, .thread = 0, .slotBegin = 0, .slotCount = 5},
        {.id = 1, .thread = 0, .slotBegin = 5, .slotCount = 1},
        {.id = 2, .thread = 1, .slotBegin = 6, .slotCount = 1},
        {.id = 3, .thread = 2, .slotBegin = 7, .slotCount = 1},
    };
    schedule.boundaries = {
        {.producer = 0, .consumers = {3, 6}},
        {.producer = 0, .consumers = {7}},
        {.producer = 1, .consumers = {6}},
        {.producer = 2, .consumers = {5}},
        {.producer = 3, .consumers = {4}},
        {.producer = 4, .output = true},
        {.consumers = {0}},
    };
    schedule.states.resize(7);
    schedule.states[0].writers = {0};
    schedule.states[0].readers = {7};
    schedule.states[1].writers = {0};
    schedule.states[1].readers = {6};
    schedule.states[2].writers = {1};
    schedule.states[2].readers = {5};
    schedule.states[3].writers = {1};
    schedule.states[3].readers = {2};
    schedule.states[4].writers = {0, 5};
    schedule.states[5].writers = {6};
    const auto grouped = storageOrder(schedule);
    require(grouped.nodes == std::vector<NodeId>{3, 5, 2, 1, 0, 4, 6, 7},
            "Compute storage lost thread, reach or stable order");
    require(grouped.states == std::vector<std::size_t>{3, 2, 4, 1, 0, 5, 6},
            "State storage ignored readers, prior writers or last writer ownership");

    const auto checkOriginal = [&] {
        const auto original = storageOrder(schedule);
        require(original.nodes == schedule.compute &&
                original.states == std::vector<std::size_t>{0, 1, 2, 3, 4, 5, 6},
                "Shared storage order leaked into another layout");
    };
    schedule.cacheGroups = 1;
    checkOriginal();
    schedule.cacheGroups = 2;
    schedule.demand = std::make_shared<DemandPlan>();
    checkOriginal();
    schedule.demand.reset();
    schedule.stateCut = std::make_shared<StateCut>();
    schedule.stateCut->owner.resize(schedule.states.size());
    schedule.stateCut->exported.resize(schedule.states.size());
    checkOriginal();
    schedule.stateCut->hierarchical = true;
    schedule.stateCut->lanesPerIsland = 4;
    schedule.stateCut->commitOwner.resize(schedule.states.size());
    checkOriginal();
    plan.freezeSchedule = true;
    require(storageOrder(schedule).nodes == std::vector<NodeId>{2, 3, 4, 5, 1, 0, 6, 7},
            "Frozen storage did not group each writer's private and shared values");
}

void checkStorageOrder() {
    Schedule schedule;
    schedule.nodes.resize(4);
    schedule.compute = {2, 0, 3, 1};
    schedule.states.resize(5);
    schedule.states[0].writers = {2, 1};
    schedule.states[1].readers = {1, 2};
    schedule.states[2].writers = {0};
    schedule.states[4].readers = {0};
    const auto order = storageOrder(schedule);
    require(order.nodes == schedule.compute, "single-thread storage ignored Compute order");
    require(order.states == std::vector<std::size_t>{1, 2, 4, 0, 3}, "unstable state storage order");
    require(schedule.states.front().writers.back() == 1, "logical state order changed");

    Schedule repeated;
    repeated.partitionMode = PartitionMode::EventTwoLayer;
    repeated.nodes.resize(12);
    repeated.states.resize(24);
    repeated.simThreads = 2;
    auto& tasks = repeated.mtasks.emplace().tasks;
    tasks.resize(2);
    for (unsigned t = 0; t < 2; ++t) {
        tasks[t].thread = t;
        tasks[t].slotBegin = 6 * t;
        tasks[t].slotCount = 6;
        for (unsigned j = 0; j < 6; ++j) {
            const auto n = 6 * t + (j % 3) * 2 + j / 3;
            repeated.compute.push_back(n);
            for (unsigned k = 0; k < 2; ++k) repeated.states[n + 12 * k].writers = {n};
        }
    }
    const auto rows = storageOrder(repeated);
    require(rows.nodes == std::vector<std::size_t>{0, 2, 4, 1, 3, 5, 6, 8, 10, 7, 9, 11},
            "Producer cohorts crossed task boundaries");
    for (unsigned i = 0; i < rows.nodes.size(); ++i)
        require(rows.states[2 * i] == rows.nodes[i] && rows.states[2 * i + 1] == rows.nodes[i] + 12,
                "Owned state fields lost their common stride");
}

auto exercise(std::size_t threads, bool all, std::string name) {
    Fixture f;
    auto& graph = f.graph;
    const auto count = "-sim-threads=" + std::to_string(threads);
    const auto dpi = all ? "-threads-dpi=all" : "-threads-dpi=none";
    constexpr auto mode = "-partition-mode=event-two-layer";
    const auto path = root / name;
    fs::create_directories(path);
    if (threads == 8) {
        f.run("grhsim-partition-cones", {mode, "-in-memory"});
        f.run("grhsim-partition-coarsen", {"-in-memory"});
        // Request the original semantic ownership for the checkpoint DAG.
        // Replicated state cuts have no inter-task predecessor waits.
        f.run("grhsim-partition-merge", {count, dpi, "-in-memory",
                                        "-semantic-ownership-output=" + (path / "owners.tsv").string()});
        f.run("grhsim-partition-verify-events", {"-in-memory", "-checkpoint=" + (path / "schedule.json").string()});
    } else {
        if (name == "default")
            f.run("grhsim-partition-cones", {mode});
        else
            f.run("grhsim-partition-cones", {mode, count, dpi, threads == 4 ? "-cache-groups=2" : "-cache-groups=1"});
        f.run("grhsim-partition-coarsen");
        f.run("grhsim-partition-merge");
        f.run("grhsim-partition-verify-events");
    }
    const auto schedule = readSchedule(graph);
    require(schedule.cacheGroups == (threads == 4 ? 2 : 1), "lost cache topology");
    require(schedule.simThreads == threads && (schedule.threadsDpi == ThreadsDpi::All) == all, "settings lost");
    require(verifyScheduleEvents(graph, schedule).diagnostics.empty(), "invalid event order");
    if (threads == 1) {
        require(!schedule.mtasks, "unexpected single-thread plan");
    } else {
        Edges edges;
        std::unordered_map<OperationId, NodeId, OperationIdHash> owner;
        for (auto u : schedule.compute)
            for (auto op : schedule.nodes[u].members)
                owner.emplace(op, u);
        for (auto [op, u] : owner)
            for (auto value : graph.opOperands(op))
                if (const auto p = owner.find(graph.valueDef(value)); p != owner.end())
                    edges.emplace(p->second, u);
        for (const auto& state : schedule.states) {
            require(state.writers.size() == 2 && !state.readers.empty(), "missing multi-writer state");
            for (auto r : state.readers)
                for (auto w : state.writers)
                    edges.emplace(r, w);
            edges.emplace(state.writers[0], state.writers[1]);
        }
        if (!all)
            for (std::size_t i = 1; i < f.stateful.size(); ++i)
                edges.emplace(owner.at(f.stateful[i - 1]), owner.at(f.stateful[i]));
        checkPlan(schedule, edges);
        if (threads == 8) {
            const auto& cached = requireSessionValue<SessionSchedule>(&f.session, scheduleSessionKey(graph));
            require(cached.schedule.mtasks == schedule.mtasks, "in-memory and v2 plans differ");
        }
        const auto& plan = *schedule.mtasks;
        std::cout << name << " W/CP " << plan.totalCost << "/" << plan.criticalPathCost
                  << ", waits " << plan.crossThreadWaits << '\n';
        require(plan.totalCost >= 5 * plan.criticalPathCost, "insufficient static parallelism");
        require(plan.crossThreadWaits > 0, "fixture did not exercise cross-thread waits");
        auto replay = schedule;
        std::ranges::reverse(replay.compute);
        const auto report = verifyScheduleEvents(graph, replay);
        require(report.reasons.contains({EventCheck::Rule3, "external-effect-order"}) == !all,
                "verifier used the wrong DPI policy");
        std::iota(replay.compute.begin(), replay.compute.end(), NodeId{0});
        replay.mtasks.reset();
        planMTasks(graph, replay);
        require(replay.mtasks == schedule.mtasks && replay.compute == schedule.compute, "checkpoint mismatch");
    }
    const auto stats = path / "stats.json";
    f.run("grhsim-stats", {"-part=partition", "-model-output=" + stats.string()});
    const auto report = readFile(stats);
    require((report.find("\"mtask_schedule\"") != std::string::npos) == (threads > 1), "stats");
    require((report.find("\"cross_group_raw_blockers\"") != std::string::npos) == (threads == 4),
            "incorrect remote producer diagnostics");
    f.run("grhsim-partition-local");
    if (threads > 1)
        f.run("grhsim-partition-shape", {"-dispatch=straight"}, false);
    f.run("grhsim-partition-shape", {"-dispatch=gsim-byte"});
    f.run("grhsim-partition-verify-plan");
    f.run("grhsim-partition-skeleton", {"-dispatch=gsim-byte"});
    if (threads == 4)
        f.run("grhsim-emit", {"-output=" + (path / "model").string(), "-cache-groups=1"}, false);
    f.run("grhsim-emit", {"-output=" + (path / "model").string(),
                           "-cache-groups=" + std::to_string(schedule.cacheGroups),
                           "-group-cores=" + std::to_string(threads / schedule.cacheGroups)});
    require(fs::exists(path / "model/manifest.json"), "missing model");
    return graph.metadata(checkpointMetadata);
}

void sharedCone(std::size_t threads, bool keepDeclared) {
    Fixture f(false);
    auto& graph = f.graph;
    const auto edge = f.edge("clk");
    const auto x = f.input("x"), y = f.input("y");
    const auto root = f.add(grh::op::bitAnd, "shared", {x, y});
    const auto value = f.result(root);
    graph.addDeclaredSymbol(graph.operationSymbol(root));
    graph.bindOutputPort("out", value);
    for (int i = 0; i < 64; ++i) {
        const auto id = std::to_string(i);
        const auto name = "reg" + id;
        grh::setStateLogicalType(graph, f.add(grh::op::registerDecl, name), f.bit);
        auto write = f.add(sim::op::registerWritePort, "write" + id, {edge, f.input("enable" + id), value});
        graph.setAttr(write, "regSymbol", name);
        graph.setAttr(write, "writerOrder", int64_t{0});
    }
    Schedule schedule;
    schedule.partitionMode = PartitionMode::EventTwoLayer;
    schedule.capacity = 1;
    schedule.simThreads = threads;
    schedule.cones = classifyCones(graph, 1);
    coarsenGraph(graph, schedule, 1);
    partitionGraph(graph, schedule, 1, {}, nullptr, keepDeclared);
    require(verifyScheduleEvents(graph, schedule).diagnostics.empty(), "invalid shared cone");
    require(graph.outputPorts().front().value == value, "public definition changed");
    require(schedule.copies.empty(), "parallel placement duplicated shared logic");
    require(std::ranges::any_of(schedule.nodes, [&](const auto& node) {
        return node.snEvent->kind == EventKind::Top && std::ranges::find(node.members, root) != node.members.end();
    }), "lost shared output event");
}

void checkWarContraction(bool mixed) {
    Fixture fixture(false);
    auto& graph = fixture.graph;
    const auto clock = fixture.edge("clk");
    for (auto name : {"first", "second", "saved"})
        grh::setStateLogicalType(graph, fixture.add(grh::op::registerDecl, name), fixture.bit);
    const auto read = [&](const std::string& state) {
        const auto port = fixture.add(grh::op::registerReadPort, "read_" + state);
        graph.setAttr(port, "regSymbol", state);
        return fixture.result(port);
    };
    const auto write = [&](const std::string& state, ValueId enable, ValueId data) {
        const auto port = fixture.add(sim::op::registerWritePort, "write_" + state, {clock, enable, data});
        graph.setAttr(port, "regSymbol", state);
        graph.setAttr(port, "writerOrder", int64_t{0});
        return port;
    };
    const auto first = read("first");
    const auto second = read("second");
    const auto save = write("saved", fixture.input("save"), first);
    const auto update = write("first", mixed ? first : fixture.input("enable"), second);
    const auto reload = write("second", fixture.input("reload"), fixture.input("data"));
    for (auto [threads, groups] : {std::pair{1u, 1u}, {8u, 1u}, {16u, 2u}, {16u, 4u}}) {
        Schedule schedule;
        schedule.partitionMode = PartitionMode::EventTwoLayer;
        schedule.capacity = 1;
        schedule.eventContract = true;
        schedule.simThreads = threads;
        schedule.cacheGroups = groups;
        schedule.cones = classifyCones(graph, 1);
        coarsenGraph(graph, schedule, 1);
        partitionGraph(graph, schedule, 1);
        require(verifyScheduleEvents(graph, schedule).diagnostics.empty(), "invalid WAR contraction");
        std::unordered_map<OperationId, NodeId, OperationIdHash> owner;
        for (auto node : schedule.compute)
            for (auto op : schedule.nodes[node].members)
                owner.emplace(op, node);
        const auto readFirst = owner.at(graph.valueDef(first));
        const auto readSecond = owner.at(graph.valueDef(second));
        require((readSecond != owner.at(update)) == (groups == 2 && !mixed),
                "only dual-cluster B1 should separate two pure WAR edges");
        if (threads > 1) {
            checkPlan(schedule, {{readFirst, owner.at(save)}, {readFirst, owner.at(update)},
                                 {readSecond, owner.at(update)}, {readSecond, owner.at(reload)}});
            if (groups == 2 && !mixed) {
                schedule.capacity = schedule.units.size();
                schedule.fixedCost = costPartitionFixedCost;
                partitionGraph(graph, schedule, 1);
                require(schedule.partitionMetrics.eventContraction.value().supernodes > 1 &&
                        schedule.compute.size() == 1, "B1 WAR filter leaked into B3 packing");
                require(verifyScheduleEvents(graph, schedule).diagnostics.empty(), "invalid WAR box");
            }
        } else {
            require(!schedule.mtasks, "single-thread WAR plan created tasks");
            schedule.stateCut = std::make_shared<StateCut>();
            bool rejected = false;
            try {
                partitionGraph(graph, schedule, 1);
            } catch (const std::invalid_argument& error) {
                rejected = std::string_view(error.what()) == "State cuts require multiple simulation threads";
            }
            require(rejected, "single-thread plan accepted stale state cuts");
        }
    }
}

void checkClusterPlacement() {
    Fixture f(false);
    auto& graph = f.graph;
    const auto edge = f.edge("clk");
    const auto x = f.input("x");
    const auto shared = f.result(f.add(grh::op::bitNot, "invert", {x}));
    std::vector<ValueId> reads;
    for (int i = 0; i < 96; ++i) {
        const auto id = std::to_string(i);
        grh::setStateLogicalType(graph, f.add(grh::op::registerDecl, "q" + id), f.bit);
        const auto port = f.add(grh::op::registerReadPort, "read" + id);
        graph.setAttr(port, "regSymbol", "q" + id);
        reads.push_back(f.result(port));
    }
    for (int i = 0; i < 96; ++i) {
        const auto id = std::to_string(i);
        const auto mix = f.result(f.add(grh::op::mux, "select" + id, {x, reads[i], reads[(i + 13) % 96]}));
        const auto data = f.result(f.add(grh::op::bitXor, "xor" + id, {mix, shared}));
        const auto write = f.add(sim::op::registerWritePort, "write" + id, {edge, f.input("enable" + id), data});
        graph.setAttr(write, "regSymbol", "q" + id);
        graph.setAttr(write, "writerOrder", int64_t{0});
    }
    Schedule schedule;
    schedule.partitionMode = PartitionMode::EventTwoLayer;
    schedule.capacity = 1;
    schedule.simThreads = 8;
    schedule.cacheGroups = 4;
    schedule.exactWakeSources = true;
    schedule.sameActivity = true;
    schedule.cones = classifyCones(graph, 1);
    coarsenGraph(graph, schedule, 1);
    partitionGraph(graph, schedule, 1);
    require(verifyScheduleEvents(graph, schedule).diagnostics.empty(), "invalid clustered schedule");
    require(schedule.states.size() == reads.size(), "missing clustered register");
    std::vector<std::size_t> groups(schedule.nodes.size());
    const auto cores = schedule.simThreads / schedule.cacheGroups;
    for (const auto& task : schedule.mtasks->tasks) {
        require(task.homeCcd == task.thread / cores, "fallback task lost its cache group");
        for (auto node : std::span(schedule.compute).subspan(task.slotBegin, task.slotCount))
            groups[node] = task.thread / cores;
    }
    auto flat = schedule;
    flat.simThreads = 16;
    flat.cacheGroups = 1;
    planMTasks(graph, flat);
    require(flat.mtasks->spanAudit.empty(), "explicit 1x16 was split into multiple groups");
    bool remoteEdge = false;
    Edges edges;
    for (const auto& row : schedule.boundaries)
        if (row.producer != noNode)
            for (auto reader : row.consumers) {
                remoteEdge |= groups[row.producer] != groups[reader];
                edges.emplace(row.producer, reader);
            }
    for (const auto& state : schedule.states) {
        require(state.nba.empty() && state.writers.size() == 1, "acyclic writer left Compute");
        const auto writer = state.writers.front();
        for (auto reader : state.readers) {
            remoteEdge |= groups[reader] != groups[writer];
            edges.emplace(reader, writer);
        }
    }
    require(remoteEdge, "fixture lacks a cross-group dependency");
    checkPlan(schedule, edges);
    require(replicateClusterInputs(graph, schedule, 1, 1, false) == 1, "cluster copy budget");
    partitionGraph(graph, schedule, 1);
    require(verifyScheduleEvents(graph, schedule).diagnostics.empty(), "invalid cluster copy");
}

void checkProjectedOrder() {
    // Cross a bitmap word boundary and remove the middle publisher.
    MTaskOrder order;
    std::vector<bool> keep(66, true);
    std::vector<std::vector<NodeId>> pred(keep.size());
    pred[63] = {0};
    pred[64] = {63};
    pred[65] = {64};
    order.include(pred, keep);
    require(order.ordered(0, 65) && order.ordered(65, 63), "missing transitive order");
    require(!order.ordered(1, 65), "independent publisher treated as ordered");
    keep[64] = false;
    pred[64].clear();
    pred[65] = {0};
    order.include(pred, keep);
    require(order.ordered(63, 64) && order.ordered(64, 65), "absent task constrained another mode");
    require(!order.ordered(63, 65), "adjacent checks missed a gap in a projected chain");
    require(order.ordered(0, 65), "lost a surviving dependency");
    pred[65] = {63};
    order.include(pred, keep);
    require(!order.ordered(65, 63), "later projection erased a conflict");
}

void checkShortRows() {
    Design design;
    auto& graph = design.createGraph("short_rows");
    Schedule rows;
    rows.partitionMode = PartitionMode::EventTwoLayer;
    rows.simThreads = 4;
    rows.cacheGroups = 2;
    Edges edges;
    constexpr NodeId width = 48, count = 43 * width;
    for (NodeId source = 0; source < count; ++source) {
        rows.compute.push_back(source);
        rows.nodes.push_back(Node{.snEvent = Event{EventKind::Top, {}}});
        if (source + width >= count) continue;
        auto& net = rows.boundaries.emplace_back();
        net.producer = source;
        const NodeId fanout = source % 24 == 0 ? 16 : 2;
        for (NodeId offset = 0; offset < fanout; ++offset) {
            const auto dest = source - source % width + width + (source + offset) % width;
            net.consumers.push_back(dest);
            edges.emplace(source, dest);
        }
    }
    auto reversed = rows;
    std::ranges::reverse(reversed.boundaries);
    planMTasks(graph, rows);
    planMTasks(graph, reversed);
    checkPlan(rows, edges, 128);
    require(rows.mtasks->tasks.size() < 6 * width, "unpacked short tasks between broadcasts");
    require(rows.compute == reversed.compute && rows.mtasks == reversed.mtasks, "unstable short task packing");
}

void synthetic() {
    Design design;
    auto& graph = design.createGraph("synthetic");
    Schedule empty;
    empty.partitionMode = PartitionMode::EventTwoLayer;
    empty.simThreads = 256;
    planMTasks(graph, empty);
    require(empty.mtasks && empty.mtasks->tasks.empty() && !empty.mtasks->criticalPathCost, "empty plan");
    Schedule wide;
    wide.partitionMode = PartitionMode::EventTwoLayer;
    wide.simThreads = 8;
    Edges pipeline;
    constexpr NodeId lanes = 6, width = 8 * lanes, levels = 12;
    for (NodeId u = 0; u < levels * width; ++u) {
        wide.compute.push_back(u);
        auto& node = wide.nodes.emplace_back();
        node.snEvent = Event{EventKind::Top, {}};
        auto op = graph.createOperation(grh::op::constant, graph.internSymbol("v" + std::to_string(u)));
        graph.addResult(op, graph.createTemporaryValue({ValueType::Logic, 513, false, LogicDomain::TwoState}));
        node.members.push_back(op);
        auto& row = wide.boundaries.emplace_back();
        row.producer = u;
        if (u + width >= levels * width) continue;
        for (NodeId v : {u + width, u + width - u % lanes + (u + 1) % lanes}) {
            row.consumers.push_back(v);
            pipeline.emplace(u, v);
        }
    }

    // A broadcast still orders every reader. Parallel narrow nets carry
    // separate votes but must not create duplicate scheduling edges.
    auto bus = wide;
    auto dependencies = pipeline;
    for (unsigned i = 0; i < 16; ++i)
        bus.boundaries.push_back(wide.boundaries.at(1));
    auto& broadcast = bus.boundaries.emplace_back();
    broadcast.producer = 0;
    for (NodeId u = width; u < 2 * width; ++u) {
        broadcast.consumers.push_back(u);
        dependencies.emplace(0, u);
    }
    auto permuted = bus;
    std::ranges::reverse(permuted.boundaries);
    for (auto& row : permuted.boundaries)
        std::ranges::reverse(row.consumers);
    auto paired = bus;
    auto reversedBus = permuted;
    paired.cacheGroups = reversedBus.cacheGroups = 2;
    planMTasks(graph, paired);
    planMTasks(graph, reversedBus);
    checkPlan(paired, dependencies, 128);
    require(paired.compute == reversedBus.compute && paired.mtasks == reversedBus.mtasks,
            "dual-group placement depends on repeated net or broadcast pin order");
    planMTasks(graph, bus);
    planMTasks(graph, permuted);
    checkPlan(bus, dependencies);
    require(bus.compute == permuted.compute && bus.mtasks == permuted.mtasks, "net order changed schedule");

    // Both hubs exceed the component degree limit. All paths through
    // independent pairs of sources and sinks must still be ordered.
    auto hubs = wide;
    hubs.boundaries.clear();
    Edges band;
    const auto half = hubs.nodes.size() / 2;
    for (NodeId u = 0; u < half; ++u) {
        auto& row = hubs.boundaries.emplace_back();
        row.producer = u;
        for (NodeId v = 0; v < half; ++v) {
            if (u && v && u / 2 != v / 2) continue;
            row.consumers.push_back(half + v);
            band.emplace(u, half + v);
        }
    }
    planMTasks(graph, hubs);
    checkPlan(hubs, band);

    auto tiny = wide;
    for (auto& node : tiny.nodes) node.members.clear();
    planMTasks(graph, tiny);
    checkPlan(tiny, pipeline);
    require(2 * tiny.mtasks->totalCost >= 11 * tiny.mtasks->criticalPathCost, "collapsed cheap pipelines");
    planMTasks(graph, wide);
    checkPlan(wide, pipeline);
    const auto& plan = *wide.mtasks;
    std::cout << "wide W/CP " << plan.totalCost << "/" << plan.criticalPathCost << '\n';
    require(2 * plan.totalCost >= 11 * plan.criticalPathCost, "collapsed independent pipelines");
    for (int variant = 0; variant < 4; ++variant) {
        Schedule schedule;
        schedule.partitionMode = PartitionMode::EventTwoLayer;
        schedule.simThreads = 2;
        constexpr NodeId n = 512;
        Edges edges;
        for (NodeId u = 0; u < n; ++u) {
            schedule.compute.push_back(u);
            schedule.nodes.push_back(Node{.snEvent = Event{EventKind::Top, {}}});
            auto& row = schedule.boundaries.emplace_back();
            row.producer = u;
            for (auto distance : {1u, 2u, 9u, 17u}) {
                if (u + distance >= n || variant == 0 || (variant == 1 && distance > 1) ||
                    (variant == 3 && (u * 71 + distance * 17) % 5 > 1))
                    continue;
                row.consumers.push_back(u + distance);
                row.consumers.push_back(u + distance);
                edges.emplace(u, u + distance);
            }
        }
        planMTasks(graph, schedule);
        checkPlan(schedule, edges);
        for (const auto& task : schedule.mtasks->tasks)
            require(task.cost <= schedule.mtasks->totalCost / 8, "cluster cap exceeded");
    }

    // Exercise critical-span bounded coarsening on graphs above 16 * 32 * T.
    Schedule largeWide;
    largeWide.partitionMode = PartitionMode::EventTwoLayer;
    largeWide.simThreads = 4;
    Edges largeEdges;
    constexpr NodeId largeWidth = 64, largeLevels = 36;
    for (NodeId u = 0; u < largeLevels * largeWidth; ++u) {
        largeWide.compute.push_back(u);
        largeWide.nodes.push_back(Node{.snEvent = Event{EventKind::Top, {}}});
        auto& row = largeWide.boundaries.emplace_back();
        row.producer = u;
        if (u + largeWidth >= largeLevels * largeWidth) continue;
        for (NodeId v : {u + largeWidth, u + largeWidth - u % 8 + (u + 1) % 8}) {
            row.consumers.push_back(v);
            largeEdges.emplace(u, v);
        }
    }
    auto clustered = largeWide;
    clustered.simThreads = 16;
    clustered.cacheGroups = 4;
    planMTasks(graph, clustered);
    checkPlan(clustered, largeEdges, 48);
    require(clustered.mtasks->tasks.size() < clustered.nodes.size(), "multi-group graph was not coarsened");
    for (const auto& task : clustered.mtasks->tasks)
        require(task.homeCcd == task.thread / 4, "coarsening lost the assigned cache group");

    planMTasks(graph, largeWide);
    const auto& largePlan = largeWide.mtasks.value();
    require(largePlan.tasks.size() <= 48 * largePlan.simThreads &&
            largePlan.totalCost >= 8 * largePlan.criticalPathCost, "large critical-span plan");
    std::vector<NodeId> pos(largeWide.nodes.size());
    for (std::size_t i = 0; i < largeWide.compute.size(); ++i)
        pos.at(largeWide.compute[i]) = static_cast<NodeId>(i);
    for (auto [u, v] : largeEdges)
        require(pos[u] < pos[v], "large backward dependency");

    // Two cache groups with repeated nets and independent read-before-write
    // constraints. Reordering pins must preserve the entire schedule.
    Schedule dual;
    dual.partitionMode = PartitionMode::EventTwoLayer;
    dual.simThreads = 16;
    dual.cacheGroups = 2;
    Edges ordered;
    constexpr NodeId stride = 1024, count = 10 * stride;
    for (NodeId u = 0; u < count; ++u) {
        dual.compute.push_back(u);
        dual.nodes.push_back(Node{.snEvent = Event{EventKind::Top, {}}});
        if (u + stride >= count) continue;
        const auto next = u + stride;
        const auto near = next - u % 8 + (u + 1) % 8;
        const auto far = next - u % stride + (u + 19) % stride;
        dual.boundaries.push_back(Boundary{.producer = u, .consumers = {next, near, near}});
        dual.states.push_back(State{.readers = {u}, .writers = {far}});
        ordered.emplace(u, next);
        ordered.emplace(u, near);
        ordered.emplace(u, far);
    }
    auto reversed = dual;
    auto values = dual;
    for (const auto& state : dual.states)
        values.boundaries.push_back(Boundary{.producer = state.readers.front(), .consumers = state.writers});
    auto mixed = values;
    values.states.clear();
    auto repeated = values;
    for (const auto& state : dual.states)
        repeated.boundaries.push_back(Boundary{.producer = state.readers.front(), .consumers = state.writers});
    std::ranges::reverse(reversed.states);
    std::ranges::reverse(reversed.boundaries);
    for (auto& row : reversed.boundaries) std::ranges::reverse(row.consumers);
    planMTasks(graph, dual);
    planMTasks(graph, reversed);
    planMTasks(graph, values);
    checkPlan(dual, ordered, 128);
    checkPlan(values, ordered, 128);
    require(dual.mtasks->tasks.size() > values.mtasks->tasks.size(), "independent WAR links not separated");
    planMTasks(graph, mixed);
    planMTasks(graph, repeated);
    require(mixed.mtasks == repeated.mtasks, "mixed value and WAR links treated as pure WAR");
    require(dual.compute == reversed.compute && dual.mtasks == reversed.mtasks, "cache cut depends on pin order");
    require(dual.mtasks->maxThreadCost * 8 < dual.mtasks->totalCost, "cache cut overloaded a lane");
    std::vector<std::size_t> cacheGroup(dual.nodes.size());
    const auto coresPerGroup = dual.simThreads / dual.cacheGroups;
    for (const auto& task : dual.mtasks->tasks)
        for (auto node : std::span(dual.compute).subspan(task.slotBegin, task.slotCount))
            cacheGroup[node] = task.thread / coresPerGroup;
    const auto remoteEdges = std::ranges::count_if(ordered, [&](const auto& edge) {
        return cacheGroup[edge.first] != cacheGroup[edge.second];
    });
    require(3 * remoteEdges < std::ssize(ordered),
            "dual-cluster placement scattered dependent nodes: " + std::to_string(remoteEdges));

    auto shortcuts = dual;
    shortcuts.mtasks.reset();
    std::ranges::sort(shortcuts.compute);
    auto withShortcuts = ordered;
    for (NodeId source = 0; source + 2 * stride < count; ++source) {
        const auto dest = source + 2 * stride;
        shortcuts.boundaries.push_back(Boundary{.producer = source, .consumers = {dest, dest}});
        withShortcuts.emplace(source, dest);
    }
    auto permutedShortcuts = shortcuts;
    std::ranges::reverse(permutedShortcuts.boundaries);
    planMTasks(graph, shortcuts);
    planMTasks(graph, permutedShortcuts);
    checkPlan(shortcuts, withShortcuts, 128);
    require(shortcuts.compute == permutedShortcuts.compute && shortcuts.mtasks == permutedShortcuts.mtasks,
            "transitive box edges depend on input order");

    Schedule relay;
    relay.partitionMode = PartitionMode::EventTwoLayer;
    relay.simThreads = 16;
    relay.cacheGroups = 2;
    Edges relayEdges;
    constexpr NodeId columns = 256, boxes = 8 * columns;
    for (NodeId source = 0; source < boxes; ++source) {
        relay.compute.push_back(source);
        relay.nodes.push_back(Node{.snEvent = Event{EventKind::Top, {}}});
        const auto next = source + columns;
        if (next >= boxes) continue;
        const auto across = next - source % columns + (source + 11) % columns;
        relay.boundaries.push_back(Boundary{.producer = source, .consumers = {next, across}});
        relayEdges.emplace(source, next);
        relayEdges.emplace(source, across);
    }
    planMTasks(graph, relay);
    checkPlan(relay, relayEdges, 128);
    require(4 * relay.simThreads * relay.mtasks->criticalPathCost <= 3 * relay.mtasks->totalCost,
            "cross-cluster relay chained unrelated inputs");

    Schedule bridge;
    bridge.partitionMode = PartitionMode::EventTwoLayer;
    bridge.simThreads = 4;
    bridge.cacheGroups = 2;
    Edges bridgeEdges;
    constexpr NodeId layer = 96;
    for (NodeId source = 0; source < 3 * layer; ++source) {
        bridge.compute.push_back(source);
        bridge.nodes.push_back(Node{.snEvent = Event{EventKind::Top, {}}});
        if (source >= 2 * layer) continue;
        auto& row = bridge.boundaries.emplace_back();
        row.producer = source;
        const auto first = (source / layer + 1) * layer;
        for (NodeId dest = first; dest < first + layer; ++dest) {
            row.consumers.push_back(dest);
            bridgeEdges.emplace(source, dest);
        }
    }
    planMTasks(graph, bridge);
    checkPlan(bridge, bridgeEdges, 64);
    for (const auto& task : bridge.mtasks->tasks) {
        const auto first = bridge.compute[task.slotBegin];
        if (first >= layer && first < 2 * layer)
            require(task.slotCount <= 2, "wide intermediate task not split");
    }

    // Verify P0.26 planNbaOwnerThreads (compact / distributed / serial) on 16T (2x8).
    {
        Schedule nbaSched;
        nbaSched.partitionMode = PartitionMode::EventTwoLayer;
        nbaSched.simThreads = 16;
        nbaSched.cacheGroups = 2;
        nbaSched.nodes.resize(16);
        nbaSched.compute.resize(16);
        std::iota(nbaSched.compute.begin(), nbaSched.compute.end(), NodeId{0});
        auto& mplan = nbaSched.mtasks.emplace();
        mplan.simThreads = 16;
        for (uint32_t t = 0; t < 16; ++t) {
            MTask tk;
            tk.id = t;
            tk.thread = t;
            tk.step = 1;
            tk.homeCcd = t / 8;
            tk.slotBegin = t;
            tk.slotCount = 1;
            tk.cost = 10;
            mplan.tasks.push_back(tk);
        }
        nbaSched.states.resize(4);
        for (std::size_t s = 0; s < 4; ++s) {
            auto op = graph.createOperation(grh::op::constant, graph.internSymbol("nba_stub_" + std::to_string(s)));
            nbaSched.states[s].nba.push_back(op);
            nbaSched.states[s].readers.push_back(s < 2 ? 0 : 12); // CCD 0 vs CCD 1 affinity.
        }
        auto withPlacement = [&](std::string_view mode) {
            const TestGeneration generation{"-gen-commit-placement=" + std::string(mode)};
            return planNbaOwnerThreads(graph, nbaSched);
        };
        const auto compact = withPlacement("compact");
        require(compact.size() == 4, "compact nba owners size");
        for (auto lane : compact) require(lane < 8, "compact must stay on CCD 0");
        const auto distributed = withPlacement("distributed");
        require(distributed.size() == 4, "distributed nba owners size");
        require(distributed[0] < 8 && distributed[1] < 8 && distributed[2] >= 8 && distributed[3] >= 8,
                "distributed must route states to affinity CCD");
        const auto serial = withPlacement("serial");
        for (auto lane : serial) require(lane == 0, "serial must route all states to lane 0");
        require(withPlacement("auto") == compact, "auto should compact small NBA batches");
        require(planNbaOwnerThreads(graph, nbaSched) == compact, "unset placement should use auto");
    }
    // Phase-3 P3C SparseCommitPlan & P3B Spine adversarial checks.
    {
        Design d;
        auto& g = d.createGraph("p3_sparse_adv");
        const auto clk = g.createValue(g.internSymbol("clk"), 1, false);
        const auto en = g.createValue(g.internSymbol("en"), 1, false);
        const auto d8 = g.createValue(g.internSymbol("d8"), 8, false);
        const auto d64 = g.createValue(g.internSymbol("d64"), 64, false);
        const auto d128 = g.createValue(g.internSymbol("d128"), 128, false);
        const auto prod0 = g.createOperation(grh::op::constant, g.internSymbol("p0"));
        g.addResult(prod0, d8);
        const auto prod1 = g.createOperation(grh::op::constant, g.internSymbol("p1"));
        g.addResult(prod1, d64);
        const auto prod2 = g.createOperation(grh::op::constant, g.internSymbol("p2"));
        g.addResult(prod2, d128);
        const auto fireOp = g.createOperation(grh::op::constant, g.internSymbol("fire"));
        g.addResult(fireOp, clk);
        const auto enOp = g.createOperation(grh::op::constant, g.internSymbol("enop"));
        g.addResult(enOp, en);

        auto makeReg = [&](std::string name, int64_t width, std::vector<int64_t> shape = {}) {
            auto decl = g.createOperation(grh::op::registerDecl, g.internSymbol(name));
            grh::setStateLogicalType(g, decl, {ValueType::Logic, width, false, LogicDomain::TwoState, std::move(shape)});
            return decl;
        };
        auto makeWrite = [&](std::string name, OperationId decl, ValueId dataVal, int64_t ord) {
            auto w = g.createOperation(sim::op::registerWritePort, g.internSymbol(name));
            g.addOperand(w, clk);
            g.addOperand(w, en);
            g.addOperand(w, dataVal);
            g.setAttr(w, "regSymbol", std::string(g.symbolText(g.operationSymbol(decl))));
            g.setAttr(w, "writerOrder", ord);
            return w;
        };

        const auto regScalar = makeReg("r_scalar", 8);
        const auto regMulti = makeReg("r_multi", 8);
        const auto regWide = makeReg("r_wide", 128);
        const auto regArr = makeReg("r_arr", 8, {4});
        const auto regDemand = makeReg("r_demand", 64);

        const auto wScalar = makeWrite("w_scalar", regScalar, d8, 0);
        const auto wMulti0 = makeWrite("w_multi0", regMulti, d8, 0);
        const auto wMulti1 = makeWrite("w_multi1", regMulti, d8, 1);
        const auto wWide = makeWrite("w_wide", regWide, d128, 0);
        const auto wArr = makeWrite("w_arr", regArr, d8, 0);
        const auto wDemand = makeWrite("w_demand", regDemand, d64, 0);

        Schedule sc;
        sc.partitionMode = PartitionMode::EventTwoLayer;
        sc.simThreads = 16;
        sc.cacheGroups = 2;
        sc.demand = std::make_shared<DemandPlan>();
        sc.demand->writers.push_back(wDemand);
        // 3 Fast tasks: t0(node 0: reader) -> t1(node 1: prod0) -> t2(node 2: prod1/prod2)
        sc.nodes.resize(3);
        sc.nodes[0] = Node{.members = {fireOp, enOp}, .snEvent = Event{EventKind::Gate, {fireOp}}};
        sc.nodes[1] = Node{.members = {prod0}, .snEvent = Event{EventKind::Gate, {fireOp}}};
        sc.nodes[2] = Node{.members = {prod1, prod2}, .snEvent = Event{EventKind::Gate, {fireOp}}};
        sc.compute = {0, 1, 2};
        sc.boundaries.push_back(Boundary{.value = clk, .producer = 0, .consumers = {1}});
        sc.boundaries.push_back(Boundary{.value = d8, .producer = 1, .consumers = {2}});
        auto& mp = sc.mtasks.emplace();
        mp.simThreads = 16;
        for (uint32_t t = 0; t < 3; ++t) {
            MTask tk;
            tk.id = t;
            tk.thread = t == 1 ? 3u : (t == 2 ? 11u : 0u);
            tk.step = 1;
            tk.homeCcd = tk.thread / 8;
            tk.slotBegin = t;
            tk.slotCount = 1;
            tk.cost = 10;
            mp.tasks.push_back(tk);
        }
        sc.states.push_back(State{.declaration = regScalar, .readers = {0}, .writers = {}, .nba = {wScalar}});
        sc.states.push_back(State{.declaration = regMulti, .readers = {0}, .writers = {}, .nba = {wMulti0, wMulti1}});
        sc.states.push_back(State{.declaration = regWide, .readers = {0}, .writers = {}, .nba = {wWide}});
        sc.states.push_back(State{.declaration = regArr, .readers = {0}, .writers = {}, .nba = {wArr}});
        sc.states.push_back(State{.declaration = regDemand, .readers = {0}, .writers = {}, .nba = {wDemand}});

        const auto sp = buildSparseCommitPlan(g, sc);
        std::string verr;
        require(verifySparseCommitPlan(g, sc, sp, &verr), "verifySparseCommitPlan failed: " + verr);
        require(sp.enabled && sp.fireValue == clk && sp.states.size() == 1,
                "only single-writer native scalar with certified fireValue should be sparse");
        // Verify P0 directed check rejects a tampered reverse-ordered anchor (pt=1 > anchor=0).
        {
            auto badSp = sp;
            badSp.states[0].anchorTask = 0;
            badSp.states[0].ownerLane = sc.mtasks->tasks[0].thread;
            badSp.fixedWorkers[0] = 1;
            std::string badErr;
            require(!verifySparseCommitPlan(g, sc, badSp, &badErr),
                    "verifySparseCommitPlan must reject reverse-ordered producer pt > anchor");
            auto badFire = sp;
            badFire.fireValue = en;
            require(!verifySparseCommitPlan(g, sc, badFire, &badErr),
                    "verifySparseCommitPlan must reject mismatched certified fireValue");
        }
        require(sp.isSparseState[0] == 1 && sp.isSparseState[1] == 0 && sp.isSparseState[2] == 0 &&
                sp.isSparseState[3] == 0 && sp.isSparseState[4] == 0, "disjoint sparse/legacy partition");
        require(sp.states[0].anchorTask == 1 && sp.states[0].ownerLane == 3, "certified anchor & owner lane");
        require(sp.states[0].inlineCommitLegal, "reader t0 strictly precedes anchor t1");
        require(sp.fixedWorkers[1] == 1, "anchor task must be fixedWorker pinned");
        require(sp.fallbackMultiWriter == 1 && sp.fallbackNonScalar == 3, "fallback accounting");

        applySparseCommitAnchors(sc, sp);
        require(sc.mtasks->tasks[1].fixedWorker && !sc.mtasks->tasks[0].fixedWorker, "applySparseCommitAnchors");

        // Single-CCD (8T 1x8) must leave SparseCommitPlan strictly OFF.
        auto sc8 = sc;
        sc8.simThreads = 8;
        sc8.cacheGroups = 1;
        const auto sp8 = buildSparseCommitPlan(g, sc8);
        require(!sp8.enabled && sp8.states.empty(), "8T single-CCD must keep SparseCommitPlan OFF");
        sc8.simThreads = 16;
        require(!buildSparseCommitPlan(g, sc8).enabled, "1x16 must not infer multiple CCDs");

        // Common-descendant anchor adversary: two concurrent producers t0, t1 converge at t2.
        {
            Schedule scJoin;
            scJoin.partitionMode = PartitionMode::EventTwoLayer;
            scJoin.simThreads = 16;
            scJoin.cacheGroups = 2;
            scJoin.nodes.resize(3);
            scJoin.nodes[0] = Node{.members = {fireOp, prod0}, .snEvent = Event{EventKind::Gate, {fireOp}}};
            scJoin.nodes[1] = Node{.members = {enOp}, .snEvent = Event{EventKind::Gate, {fireOp}}};
            scJoin.nodes[2] = Node{.members = {prod1}, .snEvent = Event{EventKind::Gate, {fireOp}}};
            scJoin.compute = {0, 1, 2};
            // t0 -> t2 and t1 -> t2 (t0 and t1 are concurrent; t2 is their common descendant).
            scJoin.boundaries.push_back(Boundary{.value = d8, .producer = 0, .consumers = {2}});
            scJoin.boundaries.push_back(Boundary{.value = en, .producer = 1, .consumers = {2}});
            auto& mpj = scJoin.mtasks.emplace();
            mpj.simThreads = 16;
            for (uint32_t t = 0; t < 3; ++t) {
                MTask tk;
                tk.id = t;
                tk.thread = t == 2 ? 9u : t;
                tk.step = 1;
                tk.homeCcd = tk.thread / 8;
                tk.slotBegin = t;
                tk.slotCount = 1;
                tk.cost = 10;
                mpj.tasks.push_back(tk);
            }
            scJoin.states.push_back(State{.declaration = regScalar, .readers = {0}, .writers = {}, .nba = {wScalar}});
            const auto spj = buildSparseCommitPlan(g, scJoin);
            std::string verrj;
            require(verifySparseCommitPlan(g, scJoin, spj, &verrj), "common-descendant verify failed: " + verrj);
            require(spj.states.size() == 1 && spj.states[0].anchorTask == 2 && spj.states[0].ownerLane == 9,
                    "common-descendant anchor must select converging Fast task t2");
            require(spj.states[0].inlineCommitLegal, "reader t0 strictly precedes common anchor t2");

            // Remove t2 convergence edge -> no common descendant -> must safely fall back to legacy NBA.
            auto scNoAnchor = scJoin;
            scNoAnchor.boundaries.clear();
            const auto spNo = buildSparseCommitPlan(g, scNoAnchor);
            require(spNo.states.empty() && spNo.fallbackNoAnchor == 1 && spNo.isSparseState[0] == 0,
                    "disconnected operand producers without common anchor must fall back cleanly");
        }
    }
}

void checkPhase4VectorBalanceAndModeOrder() {
    // 1. Exact integer __int128 ratio certificate tests (23/20 = 1.15x).
    require(exactRatioLe(23, 20, 23, 20), "exact 1.15 boundary must pass");
    require(!exactRatioLe(23001, 20000, 23, 20), "1.15005 must fail exact 23/20 test");
    require(!exactRatioLe(10, 0, 23, 20), "zero min with positive max must fail");
    require(exactRatioLe(0, 0, 23, 20), "all-zero dimension must trivially pass");

    // 2. Opposing-workload skew adversary: CCD 0 heavy on WL0 / light on WL1, CCD 1 vice versa,
    //    with IDENTICAL scalar mean! Verify Stage-A 4D Vector FM cures BOTH dims <= 1.10x
    //    within the <= +5% KM1 cut budget!
    {
        constexpr std::size_t nv = 16;
        constexpr std::size_t C = 2;
        std::vector<Load4> loads(nv);
        std::vector<uint64_t> stat(nv, 100);
        std::vector<uint32_t> ccd(nv, 0);
        for (std::size_t i = 0; i < 8; ++i) {
            ccd[i] = 0;
            loads[i].v = {4000, 1000, 2500, 2500}; // Heavy WL0, light WL1
        }
        for (std::size_t i = 8; i < 16; ++i) {
            ccd[i] = 1;
            loads[i].v = {1000, 4000, 2500, 2500}; // Light WL0, heavy WL1
        }
        // Add a few cross-CCD nets so km1Before > 0 and KM1 budget is exercised.
        std::vector<std::size_t> offsets{0};
        std::vector<uint32_t> pins;
        std::vector<int32_t> edgeW;
        for (uint32_t i = 0; i < 8; ++i) {
            pins.push_back(i);
            pins.push_back(i + 8);
            offsets.push_back(pins.size());
            edgeW.push_back(100);
        }
        VectorBalanceConfig cfg;
        cfg.targetRatio = 1.10;
        cfg.maxKm1Growth = 1.05;
        const auto st = refineCcdBalance4D(nv, C, offsets, pins, edgeW, loads, 4, stat, ccd, cfg);
        require(st.status == BalanceStatus::Certified, "4D opposing-workload skew must be certified <= 1.10x");
        require(st.swaps > 0, "opposing-workload skew must exercise Phase-2 cross-workload swaps");
        for (std::size_t d = 0; d < 4; ++d)
            require(st.ratiosAfter[d] <= 1.1001, "every workload dimension must satisfy <= 1.10x");
        require(st.km1After <= static_cast<int64_t>(st.km1Before * 1.05) + 1,
                "KM1 cut growth must respect 1.05x hard budget");
    }

    // 3. Topological byte-aware slot packing adversary: verify intra-task dependencies (boundary + WAR)
    //    and protected decodeFamily relative order are NEVER violated.
    {
        Design d;
        Graph& g = d.createGraph("mode_order_adv");
        const LogicalType bit{ValueType::Logic, 1, false, LogicDomain::TwoState};
        auto clk = g.createValue(g.internSymbol("clk"), bit);
        g.bindInputPort("clk", clk);
        auto det = g.createOperation(grh::op::bitNot, g.internSymbol("det"));
        g.addOperand(det, clk);
        auto fire = g.createValue(g.internSymbol("fire"), bit);
        g.addResult(det, fire);
        auto det2 = g.createOperation(grh::op::assign, g.internSymbol("det2"));
        g.addOperand(det2, clk);
        auto fire2 = g.createValue(g.internSymbol("fire2"), bit);
        g.addResult(det2, fire2);

        Schedule sc;
        sc.partitionMode = PartitionMode::EventTwoLayer;
        sc.simThreads = 16;
        sc.cacheGroups = 2;
        const std::size_t N = 16;
        sc.nodes.resize(N);
        sc.compute.resize(N);
        std::vector<uint32_t> origRank(N);
        for (std::size_t i = 0; i < N; ++i) {
            auto op = g.createOperation(grh::op::bitNot, g.internSymbol("n" + std::to_string(i)));
            g.addOperand(op, clk);
            auto res = g.createValue(g.internSymbol("v" + std::to_string(i)), bit);
            g.addResult(op, res);
            // Alternating event signatures so byte-aware Kahn has genuine grouping work to do!
            const auto dOp = (i % 2 == 0) ? det : det2;
            sc.nodes[i] = Node{.members = {op}, .snEvent = Event{EventKind::Gate, {dOp}}};
            sc.compute[i] = i;
            origRank[i] = static_cast<uint32_t>(i);
        }
        // Add intra-task chain dependencies: 0 -> 1 -> 2 and 4 -> 5 -> 6, plus protected decodeFamily on 3 & 11.
        sc.boundaries.push_back(Boundary{.producer = 0, .consumers = {1}});
        sc.boundaries.push_back(Boundary{.producer = 1, .consumers = {2}});
        sc.boundaries.push_back(Boundary{.producer = 4, .consumers = {5}});
        sc.boundaries.push_back(Boundary{.producer = 5, .consumers = {6}});
        sc.nodes[3].decodeFamilies.push_back(0);
        sc.nodes[11].decodeFamilies.push_back(0);

        std::vector<MTask> tasks(1);
        tasks[0].id = 0;
        tasks[0].thread = 0;
        tasks[0].step = 1;
        tasks[0].slotBegin = 0;
        tasks[0].slotCount = N;

        const auto stats = reorderTaskSlotsByteAware(
            g, sc, nullptr, tasks, sc.compute, origRank,
            [](const Graph&, const Schedule& s, auto keep, auto add) {
                for (const auto& b : s.boundaries) {
                    if (b.producer == noNode || !keep(b.producer)) continue;
                    for (auto c : b.consumers)
                        if (keep(c)) add(b.producer, c, b.consumers.size());
                }
            });
        require(stats.sigGroupedPairsAfter >= stats.sigGroupedPairsBefore,
                "byte-aware Kahn ordering must not reduce signature grouping");
        // Verify every intra-task dependency and protected relative order is preserved!
        std::vector<std::size_t> pos(N, N);
        for (std::size_t i = 0; i < N; ++i) pos[sc.compute[i]] = i;
        for (const auto& b : sc.boundaries)
            for (auto c : b.consumers)
                require(pos[b.producer] < pos[c], "mode-order violated intra-task dependency");
        require(pos[3] < pos[11], "mode-order violated protected decodeFamily relative order");
    }

    {
        Design d;
        Graph& g = d.createGraph("war_sparse_only_adv");
        const LogicalType bit{ValueType::Logic, 1, false, LogicDomain::TwoState};
        const LogicalType u8{ValueType::Logic, 8, false, LogicDomain::TwoState};
        const LogicalType wide128{ValueType::Logic, 128, false, LogicDomain::TwoState};
        auto clk = g.createValue(g.internSymbol("clk"), bit);
        auto d8 = g.createValue(g.internSymbol("d8"), u8);
        auto d128 = g.createValue(g.internSymbol("d128"), wide128);
        g.bindInputPort("clk", clk);
        g.bindInputPort("d8", d8);
        g.bindInputPort("d128", d128);

        auto det = g.createOperation(grh::op::bitNot, g.internSymbol("det"));
        g.addOperand(det, clk);
        auto fire = g.createValue(g.internSymbol("fire"), bit);
        g.addResult(det, fire);

        // State 0: single-writer 8-bit scalar (sparse-eligible!).
        auto regScalar = g.createOperation(grh::op::registerDecl, g.internSymbol("r_scalar"));
        g.setAttr(regScalar, "width", int64_t{8});
        auto r0 = g.createOperation(grh::op::registerReadPort, g.internSymbol("rd_scalar"));
        g.setAttr(r0, "regSymbol", std::string("r_scalar"));
        auto rv0 = g.createValue(g.internSymbol("rv0"), u8);
        g.addResult(r0, rv0);
        auto w0 = g.createOperation(sim::op::registerWritePort, g.internSymbol("wr_scalar"));
        g.setAttr(w0, "regSymbol", std::string("r_scalar"));
        g.setAttr(w0, "writerOrder", int64_t{0});
        g.addOperand(w0, fire);
        g.addOperand(w0, d8);

        // State 1: wide 128-bit register (NOT sparse-eligible!).
        auto regWide = g.createOperation(grh::op::registerDecl, g.internSymbol("r_wide"));
        g.setAttr(regWide, "width", int64_t{128});
        auto r1 = g.createOperation(grh::op::registerReadPort, g.internSymbol("rd_wide"));
        g.setAttr(r1, "regSymbol", std::string("r_wide"));
        auto rv1 = g.createValue(g.internSymbol("rv1"), wide128);
        g.addResult(r1, rv1);
        auto w1 = g.createOperation(sim::op::registerWritePort, g.internSymbol("wr_wide"));
        g.setAttr(w1, "regSymbol", std::string("r_wide"));
        g.setAttr(w1, "writerOrder", int64_t{0});
        g.addOperand(w1, fire);
        g.addOperand(w1, d128);

        // State 2: 2-writer 8-bit scalar (NOT single-writer sparse-eligible!).
        auto regMulti = g.createOperation(grh::op::registerDecl, g.internSymbol("r_multi"));
        g.setAttr(regMulti, "width", int64_t{8});
        auto r2 = g.createOperation(grh::op::registerReadPort, g.internSymbol("rd_multi"));
        g.setAttr(r2, "regSymbol", std::string("r_multi"));
        auto rv2 = g.createValue(g.internSymbol("rv2"), u8);
        g.addResult(r2, rv2);
        auto w2a = g.createOperation(sim::op::registerWritePort, g.internSymbol("wr_multi_a"));
        g.setAttr(w2a, "regSymbol", std::string("r_multi"));
        g.setAttr(w2a, "writerOrder", int64_t{0});
        g.addOperand(w2a, fire);
        g.addOperand(w2a, d8);
        auto w2b = g.createOperation(sim::op::registerWritePort, g.internSymbol("wr_multi_b"));
        g.setAttr(w2b, "regSymbol", std::string("r_multi"));
        g.setAttr(w2b, "writerOrder", int64_t{1});
        g.addOperand(w2b, fire);
        g.addOperand(w2b, d8);

        Schedule sc;
        sc.partitionMode = PartitionMode::EventTwoLayer;
        sc.simThreads = 16;
        sc.cacheGroups = 2;
        sc.nodes.resize(5);
        sc.nodes[0] = Node{.members = {r0, r1, r2}, .snEvent = Event{EventKind::Gate, {det}}};
        sc.nodes[1] = Node{.members = {w0}, .snEvent = Event{EventKind::Gate, {det}}};
        sc.nodes[2] = Node{.members = {w1}, .snEvent = Event{EventKind::Gate, {det}}};
        sc.nodes[3] = Node{.members = {w2a}, .snEvent = Event{EventKind::Gate, {det}}};
        sc.nodes[4] = Node{.members = {w2b}, .snEvent = Event{EventKind::Gate, {det}}};
        sc.compute = {0, 1, 2, 3, 4};
        sc.states.push_back(State{.declaration = regScalar, .readers = {0}, .writers = {1}});
        sc.states.push_back(State{.declaration = regWide, .readers = {0}, .writers = {2}});
        sc.states.push_back(State{.declaration = regMulti, .readers = {0}, .writers = {3, 4}});

        MTaskPlanOptions opt;
        opt.selectiveNbaMode = SelectiveNbaMode::CpWeighted;
        opt.selectiveNbaBudget = 16;
        opt.warSparseOnly = true;
        applySelectiveNba(g, sc, 16, nullptr, opt);
        require(sc.states[1].nba.empty(), "warSparseOnly must NOT promote wide 128b state to legacy NBA");
        require(sc.states[2].nba.empty(), "warSparseOnly must NOT promote multi-writer state to legacy NBA");
    }
}

void checkPhase8HierGeometryAndArrayGuard() {
    const auto geometry = [](int threads, int groups, int islands) {
        const TestGeneration layout{"-gen-hier-islands=" + std::to_string(islands)};
        return resolveHierGeometry(threads, groups);
    };
    require(!resolveHierGeometry(64, 8).has_value(), "disabled GRHSIM_HIER_REPCUT must return nullopt");

    const TestGeneration hierarchical{"-gen-hier-repcut=1"};
    require(!resolveHierGeometry(8, 1).has_value(), "8T 1x8 with unset GRHSIM_HIER_ISLANDS must stay flat");
    auto g8x8 = resolveHierGeometry(64, 8);
    require(g8x8 && g8x8->valid() && g8x8->logicalIslands == 8 && g8x8->lanesPerIsland == 8 &&
            g8x8->physicalCcds == 8 && g8x8->lanesPerPhysicalCcd == 8, "64T 8x8 geometry mismatch");

    auto g2x4 = geometry(8, 1, 2);
    require(g2x4 && g2x4->valid() && g2x4->logicalIslands == 2 && g2x4->lanesPerIsland == 4 &&
            g2x4->physicalCcds == 1 && g2x4->lanesPerPhysicalCcd == 8 &&
            g2x4->physicalCcdOfIsland[0] == 0 && g2x4->physicalCcdOfIsland[1] == 0 &&
            g2x4->physicalCcdOfLane(7) == 0 && g2x4->logicalIslandOfLane(7) == 1,
            "8T 2x4 geometry mismatch");

    auto g16x4 = geometry(64, 8, 16);
    require(g16x4 && g16x4->valid() && g16x4->logicalIslands == 16 && g16x4->lanesPerIsland == 4 &&
            g16x4->physicalCcds == 8 && g16x4->lanesPerPhysicalCcd == 8 &&
            g16x4->physicalCcdOfIsland[15] == 7 && g16x4->physicalCcdOfLane(63) == 7 &&
            g16x4->logicalIslandOfLane(63) == 15,
            "64T 16x4 geometry mismatch");

    require(!geometry(64, 8, 3).has_value(), "non-dividing island count must return nullopt");

    // 2. End-to-end 8T 2x4 (P=1, I=2, B=4) and 8T 4x2 (P=2, I=4, B=2) + giant-array DSU hard guard.
    for (auto [cacheGroups, islands] : std::initializer_list<std::pair<int, int>>{{1, 2}, {2, 4}}) {
        const TestGeneration layout{"-gen-hier-islands=" + std::to_string(islands), "-gen-array-no-cut-bits=64"};

        Fixture f(/*populate=*/false);
        auto clk = f.edge("clk");
        auto din = f.input("din");
        // Create 10 independent register chains + 1 protected 128-bit array (4 x 32b) read by two chains.
        const LogicalType elemTy{ValueType::Logic, 32, false, LogicDomain::TwoState};
        const LogicalType arrTy{ValueType::Logic, 128, false, LogicDomain::TwoState, {4}};
        const LogicalType idxTy{ValueType::Logic, 2, false, LogicDomain::TwoState};
        auto arrDecl = f.add(grh::op::registerDecl, "giant_arr");
        grh::setStateLogicalType(f.graph, arrDecl, arrTy);
        auto c0Op = f.add(grh::op::constant, "idx0");
        f.graph.setAttr(c0Op, "constValue", std::string("2'd0"));
        auto idx0 = f.graph.createTemporaryValue(idxTy);
        f.graph.addResult(c0Op, idx0);
        auto c1Op = f.add(grh::op::constant, "idx1");
        f.graph.setAttr(c1Op, "constValue", std::string("2'd1"));
        auto idx1 = f.graph.createTemporaryValue(idxTy);
        f.graph.addResult(c1Op, idx1);
        auto wdataOp = f.add(grh::op::constant, "wdata32");
        f.graph.setAttr(wdataOp, "constValue", std::string("32'd7"));
        auto wdata = f.graph.createTemporaryValue(elemTy);
        f.graph.addResult(wdataOp, wdata);

        // Write array at idx0
        auto arrW = f.add(sim::op::registerWriteArrayPort, "giant_arr_w", {clk, din, idx0, wdata});
        f.graph.setAttr(arrW, "regSymbol", std::string("giant_arr"));
        f.graph.setAttr(arrW, "writerOrder", int64_t{0});
        // Read array at idx1 -> bit0 feeds two registers (must be pulled into array owner's island by DSU guard!)
        auto arrR = f.add(grh::op::registerReadArrayPort, "giant_arr_r", {idx1});
        f.graph.setAttr(arrR, "regSymbol", std::string("giant_arr"));
        auto arrVal = f.graph.createTemporaryValue(elemTy);
        f.graph.addResult(arrR, arrVal);
        auto sliceOp = f.add(grh::op::sliceStatic, "arr_lsb", {arrVal});
        f.graph.setAttr(sliceOp, "sliceStart", int64_t{0});
        f.graph.setAttr(sliceOp, "sliceEnd", int64_t{0});
        auto arrBit = f.result(sliceOp);

        std::vector<ValueId> regs;
        for (int r = 0; r < 16; ++r) {
            const std::string rname = "reg_" + std::to_string(r);
            auto decl = f.add(grh::op::registerDecl, rname);
            grh::setStateLogicalType(f.graph, decl, f.bit);
            auto rd = f.add(grh::op::registerReadPort, rname + "_r");
            f.graph.setAttr(rd, "regSymbol", rname);
            auto rv = f.result(rd);
            ValueId nxt = f.result(f.add(grh::op::bitXor, rname + "_x", {rv, (r < 2) ? arrBit : din}));
            auto wr = f.add(sim::op::registerWritePort, rname + "_w", {clk, din, nxt});
            f.graph.setAttr(wr, "regSymbol", rname);
            f.graph.setAttr(wr, "writerOrder", int64_t{0});
            regs.push_back(rv);
        }
        auto outV = regs[0];
        for (std::size_t r = 1; r < regs.size(); ++r)
            outV = f.result(f.add(grh::op::bitXor, "out_x_" + std::to_string(r), {outV, regs[r]}));
        auto outOp = f.add(grh::op::assign, "dout_drv", {outV});
        auto dout = f.graph.createValue(f.graph.internSymbol("dout"), f.bit);
        f.graph.addResult(outOp, dout);
        f.graph.bindOutputPort("dout", dout);

        const std::string cgArg = "-cache-groups=" + std::to_string(cacheGroups);
        f.run("grhsim-partition-cones",
              {"-in-memory", "-partition-mode=event-two-layer", "-sim-threads=8", cgArg});
        f.run("grhsim-partition-coarsen", {"-in-memory"});
        f.run("grhsim-partition-merge",
              {"-in-memory", "-partition-mode=event-two-layer", "-sim-threads=8", cgArg,
               "-exact-wake-sources", "-same-activity"});
        f.run("grhsim-partition-verify-events", {"-in-memory"});

        const auto& cached = requireSessionValue<SessionSchedule>(&f.session, scheduleSessionKey(f.graph));
        const auto* sched = &cached.schedule;
        require(sched && sched->stateCut && sched->mtasks, "missing hierarchical stateCut/mtasks");
        const auto& cut = *sched->stateCut;
        require(cut.hierarchical && cut.geometry.valid(), "HierGeometry must be valid");
        require(cut.islandCount == static_cast<uint32_t>(islands), "wrong logical islandCount");
        require(cut.physicalCcdCount() == static_cast<uint32_t>(cacheGroups), "wrong physicalCcdCount");
        require(cut.lanesPerIsland == static_cast<uint32_t>(8 / islands), "wrong lanesPerIsland");
        for (uint32_t c = 0; c < cut.islandCount; ++c) {
            for (uint32_t tid = cut.islandTaskBegin[c]; tid < cut.islandTaskEnd[c]; ++tid) {
                const auto& t = sched->mtasks->tasks[tid];
                require(t.homeIsland == c && t.homeCcd == cut.physicalCcdOfIsland(c),
                        "task homeIsland/homeCcd mismatch");
                for (const auto& w : t.waits)
                    require(w.thread / cut.lanesPerIsland == c, "cross-island wait detected");
            }
        }
        bool foundArr = false;
        for (std::size_t s = 0; s < sched->states.size(); ++s) {
            if (sched->states[s].declaration == arrDecl) {
                foundArr = true;
                require(!cut.exported[s], "protected giant array must NEVER be exported across islands");
            }
        }
        require(foundArr, "protected giant array not found in schedule.states");
    }

    // 3. P8C-2 selective intra-island pure critical DATA-edge cloning: pure multi-user hub whose
    //    inputs are already available at consumers is cloned cleanly with verify-events PASS,
    //    and GRHSIM_ISLAND_CLONE=0 cleanly disables it.
    {
        const TestGeneration layout{"-gen-hier-islands=2", "-gen-island-clone-budget=0.03"};
        auto runCloneCase = [&](const char* cloneFlag) -> std::size_t {
            const TestGeneration clone{"-gen-island-clone=" + std::string(cloneFlag)};
            Fixture f(/*populate=*/false);
            auto clk = f.edge("clk");
            auto din = f.input("din");
            auto hub = f.result(f.add(grh::op::bitNot, "shared_pure_hub", {din}));
            std::vector<ValueId> regs;
            for (int r = 0; r < 12; ++r) {
                const std::string rname = "creg_" + std::to_string(r);
                auto decl = f.add(grh::op::registerDecl, rname);
                grh::setStateLogicalType(f.graph, decl, f.bit);
                auto rd = f.add(grh::op::registerReadPort, rname + "_r");
                f.graph.setAttr(rd, "regSymbol", rname);
                auto rv = f.result(rd);
                // First 4 regs use BOTH `din` and `hub` -> `din` is already available at consumer!
                ValueId rhs = (r < 4)
                    ? f.result(f.add(grh::op::bitXor, rname + "_use", {hub, din}))
                    : din;
                ValueId nxt = f.result(f.add(grh::op::bitXor, rname + "_x", {rv, rhs}));
                auto wr = f.add(sim::op::registerWritePort, rname + "_w", {clk, din, nxt});
                f.graph.setAttr(wr, "regSymbol", rname);
                f.graph.setAttr(wr, "writerOrder", int64_t{0});
                regs.push_back(rv);
            }
            auto outV = regs[0];
            for (std::size_t r = 1; r < regs.size(); ++r)
                outV = f.result(f.add(grh::op::bitXor, "cout_" + std::to_string(r), {outV, regs[r]}));
            auto outOp = f.add(grh::op::assign, "cdout_drv", {outV});
            auto dout = f.graph.createValue(f.graph.internSymbol("dout"), f.bit);
            f.graph.addResult(outOp, dout);
            f.graph.bindOutputPort("dout", dout);
            f.run("grhsim-partition-cones",
                  {"-in-memory", "-partition-mode=event-two-layer", "-sim-threads=8", "-cache-groups=1"});
            f.run("grhsim-partition-coarsen", {"-in-memory"});
            f.run("grhsim-partition-merge",
                  {"-in-memory", "-partition-mode=event-two-layer", "-sim-threads=8", "-cache-groups=1",
                   "-exact-wake-sources", "-same-activity"});
            f.run("grhsim-partition-verify-events", {"-in-memory"});
            const auto& cached = requireSessionValue<SessionSchedule>(&f.session, scheduleSessionKey(f.graph));
            return cached.schedule.stateCut ? cached.schedule.stateCut->copies : 0u;
        };
        const auto copiesOff = runCloneCase("0");
        const auto copiesOn = runCloneCase("1");
        require(copiesOn >= copiesOff, "P8C-2 cloning count must be >= baseline copies");
    }

    {
        const TestGeneration layout{"-gen-hier-islands=2", "-gen-p2-commit-balance=1"};

        auto buildWarmFixture = [&](Fixture& f) {
            auto clk = f.edge("clk");
            auto din = f.input("din");
            const LogicalType elemTy{ValueType::Logic, 64, false, LogicDomain::TwoState};
            const LogicalType arrTy{ValueType::Logic, 2097152, false, LogicDomain::TwoState, {32768}}; // 2 Mibit giant array
            const LogicalType idxTy{ValueType::Logic, 15, false, LogicDomain::TwoState};
            auto arrDecl = f.add(grh::op::registerDecl, "ws_giant_mem");
            grh::setStateLogicalType(f.graph, arrDecl, arrTy);
            auto idxOp = f.add(grh::op::constant, "ws_idx0");
            f.graph.setAttr(idxOp, "constValue", std::string("15'd0"));
            auto addr = f.graph.createTemporaryValue(idxTy);
            f.graph.addResult(idxOp, addr);
            auto wdataOp = f.add(grh::op::constant, "ws_wd");
            f.graph.setAttr(wdataOp, "constValue", std::string("64'd1"));
            auto wdata = f.graph.createTemporaryValue(elemTy);
            f.graph.addResult(wdataOp, wdata);
            auto arrWr = f.add(sim::op::registerWriteArrayPort, "ws_giant_w", {clk, din, addr, wdata});
            f.graph.setAttr(arrWr, "regSymbol", std::string("ws_giant_mem"));
            f.graph.setAttr(arrWr, "writerOrder", int64_t{0});
            auto arrRd = f.add(grh::op::registerReadArrayPort, "ws_giant_r", {addr});
            f.graph.setAttr(arrRd, "regSymbol", std::string("ws_giant_mem"));
            auto arrVal = f.graph.createTemporaryValue(elemTy);
            f.graph.addResult(arrRd, arrVal);
            auto sliceOp = f.add(grh::op::sliceStatic, "ws_arr_lsb", {arrVal});
            f.graph.setAttr(sliceOp, "sliceStart", int64_t{0});
            f.graph.setAttr(sliceOp, "sliceEnd", int64_t{0});
            auto arrBit = f.result(sliceOp);

            std::vector<ValueId> regs;
            for (int r = 0; r < 16; ++r) {
                const std::string rname = "ws_reg_" + std::to_string(r);
                auto decl = f.add(grh::op::registerDecl, rname);
                grh::setStateLogicalType(f.graph, decl, f.bit);
                auto rd = f.add(grh::op::registerReadPort, rname + "_r");
                f.graph.setAttr(rd, "regSymbol", rname);
                auto rv = f.result(rd);
                ValueId nxt = f.result(f.add(grh::op::bitXor, rname + "_x", {rv, (r == 0) ? arrBit : din}));
                auto wr = f.add(sim::op::registerWritePort, rname + "_w", {clk, din, nxt});
                f.graph.setAttr(wr, "regSymbol", rname);
                f.graph.setAttr(wr, "writerOrder", int64_t{0});
                regs.push_back(rv);
            }
            auto outV = regs[0];
            for (std::size_t r = 1; r < regs.size(); ++r)
                outV = f.result(f.add(grh::op::bitXor, "ws_out_" + std::to_string(r), {outV, regs[r]}));
            auto outOp = f.add(grh::op::assign, "ws_dout_drv", {outV});
            auto dout = f.graph.createValue(f.graph.internSymbol("dout"), f.bit);
            f.graph.addResult(outOp, dout);
            f.graph.bindOutputPort("dout", dout);
        };

        auto runWarmPipeline = [&](Fixture& f) {
            f.run("grhsim-partition-cones",
                  {"-in-memory", "-partition-mode=event-two-layer", "-sim-threads=8", "-cache-groups=1"});
            f.run("grhsim-partition-coarsen", {"-in-memory"});
            f.run("grhsim-partition-merge",
                  {"-in-memory", "-partition-mode=event-two-layer", "-sim-threads=8", "-cache-groups=1",
                   "-exact-wake-sources", "-same-activity"});
            f.run("grhsim-partition-verify-events", {"-in-memory"});
        };

        const fs::path assignPath = root / "p9_warmstart_assign.tsv";
        fs::create_directories(root);

        // 4a. Save baseline island assignment.
        std::vector<uint32_t> savedOwners;
        std::size_t savedCopies = 0, savedExports = 0;
        uint32_t giantOrigIsl = 0;
        {
            const TestGeneration assignment{"-gen-save-island-assign=" + assignPath.string()};
            Fixture f(/*populate=*/false);
            buildWarmFixture(f);
            runWarmPipeline(f);
            const auto& sched = requireSessionValue<SessionSchedule>(&f.session, scheduleSessionKey(f.graph)).schedule;
            require(sched.stateCut && sched.stateCut->hierarchical, "expected hierarchical StateCut");
            savedOwners = sched.stateCut->owner;
            savedCopies = sched.stateCut->copies;
            savedExports = sched.stateCut->exports;
            for (std::size_t s = 0; s < sched.states.size(); ++s) {
                if (f.graph.symbolText(f.graph.operationSymbol(sched.states[s].declaration)) == "ws_giant_mem")
                    giantOrigIsl = sched.stateCut->owner[s];
            }
        }
        require(fs::exists(assignPath), "GRHSIM_SAVE_ISLAND_ASSIGN file was not written");

        {
            constexpr const char* disabledInputs[] = {
                "GRHSIM_WARMSTART_ISLAND_ASSIGN", "GRHSIM_WARMSTART_STATE_TICKS",
                "GRHSIM_WARMSTART_SCENARIOS", "GRHSIM_WARMSTART_ISLAND_TARGETS",
                "GRHSIM_ISLAND_SCENARIOS", "GRHSIM_ISLAND_TASK_TICKS"
            };
            for (const auto* name : disabledInputs)
                setenv(name, "missing-profile", 1);
            Fixture f(/*populate=*/false);
            buildWarmFixture(f);
            runWarmPipeline(f);
            const auto& sched = requireSessionValue<SessionSchedule>(&f.session, scheduleSessionKey(f.graph)).schedule;
            for (const auto* name : disabledInputs)
                unsetenv(name);
            require(sched.stateCut && sched.stateCut->owner == savedOwners &&
                    sched.stateCut->copies == savedCopies && sched.stateCut->exports == savedExports,
                    "External profile variables must not change static placement");
            for (std::size_t state = 0; state < sched.states.size(); ++state) {
                if (f.graph.symbolText(f.graph.operationSymbol(sched.states[state].declaration)) == "ws_giant_mem")
                    require(sched.stateCut->owner[state] == giantOrigIsl && !sched.stateCut->exported[state],
                            "Giant array must stay pinned without external weights");
            }
            const auto shape4d = planShape(
                f.design, f.graph, sched, /*threads=*/8, /*maxFunctionOps=*/64,
                /*dynamicCounts=*/false, /*local=*/nullptr, /*preciseRoundContinuation=*/false,
                /*activityWordRegisters=*/true, /*elidePerfCounters=*/true,
                /*segmentLargeSupernodes=*/false, /*sampleState=*/false,
                /*segmentMaxOps=*/std::nullopt, /*gsimByteDispatch=*/true);
            const auto issues4d = verifyShape(f.graph, sched, shape4d, /*threads=*/8);
            require(issues4d.empty(), "Static schedule must pass verifyShape");
        }
    }

    // 5. Wave 11 P11C-1: Per-Island L3-Local Imported State Shadows (grh_shadow_*) + ShadowPlan invariants
    //    + grhsim-partition-verify-plan PASS + GRHSIM_HIER_SHADOW=0 clean disable.
    {
        const TestGeneration layout{"-gen-hier-islands=2"};

        auto buildCrossIslandFixture = [&](Fixture& f) {
            auto clk = f.edge("clk");
            auto din = f.input("din");
            // Create 12 registers in a ring so ANY 2-island cut produces cross-island remote reads!
            constexpr int N = 12;
            std::vector<ValueId> rv(N);
            for (int i = 0; i < N; ++i) {
                const std::string nm = "sh_reg_" + std::to_string(i);
                auto decl = f.add(grh::op::registerDecl, nm);
                grh::setStateLogicalType(f.graph, decl, f.bit);
                auto rd = f.add(grh::op::registerReadPort, nm + "_r");
                f.graph.setAttr(rd, "regSymbol", nm);
                rv[i] = f.result(rd);
            }
            for (int i = 0; i < N; ++i) {
                const std::string nm = "sh_reg_" + std::to_string(i);
                auto nxt = f.result(f.add(grh::op::bitXor, nm + "_x", {rv[(i + N - 1) % N], din}));
                auto wr = f.add(sim::op::registerWritePort, nm + "_w", {clk, din, nxt});
                f.graph.setAttr(wr, "regSymbol", nm);
                f.graph.setAttr(wr, "writerOrder", int64_t{0});
            }
            auto outV = rv[0];
            for (int i = 1; i < N; ++i)
                outV = f.result(f.add(grh::op::bitXor, "sh_out_" + std::to_string(i), {outV, rv[i]}));
            auto outOp = f.add(grh::op::assign, "sh_dout_drv", {outV});
            auto dout = f.graph.createValue(f.graph.internSymbol("dout"), f.bit);
            f.graph.addResult(outOp, dout);
            f.graph.bindOutputPort("dout", dout);
        };

        auto runShadowCase = [&](const char* shadowEnv) {
            const TestGeneration shadow{"-gen-hier-shadow=" + std::string(shadowEnv)};
            Fixture f(/*populate=*/false);
            buildCrossIslandFixture(f);
            f.run("grhsim-partition-cones",
                  {"-in-memory", "-partition-mode=event-two-layer", "-sim-threads=8", "-cache-groups=1"});
            f.run("grhsim-partition-coarsen", {"-in-memory"});
            f.run("grhsim-partition-merge",
                  {"-in-memory", "-partition-mode=event-two-layer", "-sim-threads=8", "-cache-groups=1",
                   "-exact-wake-sources", "-same-activity"});
            f.run("grhsim-partition-verify-events", {"-in-memory"});

            const auto& cached = requireSessionValue<SessionSchedule>(&f.session, scheduleSessionKey(f.graph));
            const auto shape = planShape(
                f.design, f.graph, cached.schedule, /*threads=*/8, /*maxFunctionOps=*/64,
                /*dynamicCounts=*/false, /*local=*/nullptr, /*preciseRoundContinuation=*/false,
                /*activityWordRegisters=*/true, /*elidePerfCounters=*/true,
                /*segmentLargeSupernodes=*/false, /*sampleState=*/false,
                /*segmentMaxOps=*/std::nullopt, /*gsimByteDispatch=*/true);
            const auto issues = verifyShape(f.graph, cached.schedule, shape, /*threads=*/8);
            require(issues.empty(), "verifyShape failed with P11C-1 shadowPlan");
            require(shape.activity.transfers != nullptr, "hierarchical shape must populate activity.transfers");
            const auto& sp = shape.activity.transfers->shadowPlan;
            if (std::string_view(shadowEnv) == "1") {
                require(sp.allRemoteReadsShadowed, "P11C-1 must shadow 100% of remote reads");
                require(sp.allExportsHaveAnchor, "P11C-1 must assign rollbackAnchor for every exported state");
                require(!sp.eventWritesShadowed, "P11C-1 ring fixture should have no Event writes to shadowed states");
                require(!sp.copies.empty(), "P11C-1 ring fixture must generate cross-island ShadowCopy entries");
                std::unordered_map<std::size_t, std::size_t> anchorCnt;
                for (const auto& sc : sp.copies) {
                    require(sc.dstIsland != cached.schedule.stateCut->owner[sc.state],
                            "ShadowCopy dstIsland must be remote from state owner");
                    require(sc.writerLane / cached.schedule.stateCut->lanesPerIsland == sc.dstIsland,
                            "ShadowCopy writerLane must belong to dstIsland");
                    if (sc.rollbackAnchor) ++anchorCnt[sc.state];
                }
                for (const auto& [sid, cnt] : anchorCnt) {
                    (void)sid;
                    require(cnt == 1, "each exported state must have exactly one rollbackAnchor");
                }
                bool sawShadowDecl = false;
                for (const auto& decl : shape.members)
                    if (decl.find("grh_shadow_") != std::string::npos) sawShadowDecl = true;
                require(sawShadowDecl, "P11C-1 must declare grh_shadow_ pools in Shape::members");
                bool sawShadowRead = false;
                for (const auto& stmts : shape.nodes)
                    for (const auto& st : stmts)
                        if (st.code.find("grh_shadow_") != std::string::npos) sawShadowRead = true;
                require(sawShadowRead, "P11C-1 remote compute readers must read from grh_shadow_ pools");
            } else {
                require(sp.copies.empty() && !sp.allRemoteReadsShadowed,
                        "GRHSIM_HIER_SHADOW=0 must disable ShadowPlan cleanly");
            }
        };
        runShadowCase("1");
        runShadowCase("0");
    }
}

void checkWave15StaticTreeSplitAndNativeKm1() {
    // 1. Direct public partitionHypergraphKm1 + improvePartitionHypergraphKm1 smoke test.
    {
        constexpr std::size_t nv = 32;
        constexpr std::size_t k = 4;
        std::vector<std::size_t> offsets{0};
        std::vector<uint32_t> pins;
        std::vector<int32_t> edgeWeights;
        std::vector<int32_t> vertexWeights(nv, 10);
        // 4 dense 8-vertex cliques with light bridge edges between cliques.
        for (std::size_t c = 0; c < k; ++c) {
            const uint32_t base = static_cast<uint32_t>(c * 8);
            for (uint32_t i = 0; i < 8; ++i) {
                for (uint32_t j = i + 1; j < 8; ++j) {
                    pins.push_back(base + i);
                    pins.push_back(base + j);
                    offsets.push_back(pins.size());
                    edgeWeights.push_back(50);
                }
            }
            pins.push_back(base + 7);
            pins.push_back(static_cast<uint32_t>(((c + 1) % k) * 8));
            offsets.push_back(pins.size());
            edgeWeights.push_back(1);
        }
        auto evalKm1 = [&](const std::vector<uint32_t>& part) {
            int64_t cut = 0;
            for (std::size_t e = 0; e < edgeWeights.size(); ++e) {
                uint32_t mask = 0;
                for (std::size_t p = offsets[e]; p < offsets[e + 1]; ++p)
                    mask |= (1u << part.at(pins[p]));
                const int blocks = std::popcount(mask);
                if (blocks > 1) cut += int64_t(blocks - 1) * edgeWeights[e];
            }
            return cut;
        };
        std::string err;
        const auto partOpt = partitionHypergraphKm1(
            nv, offsets, pins, edgeWeights, vertexWeights, k, 0.05, 0, 4, err);
        require(partOpt && partOpt->size() == nv && err.empty(), "partitionHypergraphKm1 failed: " + err);
        require(evalKm1(*partOpt) == 4, "native KM1 missed minimum 4-bridge cut");

        // Scramble initial partition and verify warm-start V-cycle improver recovers a lower cut.
        std::vector<uint32_t> scrambled(nv);
        for (std::size_t i = 0; i < nv; ++i) scrambled[i] = static_cast<uint32_t>(i % k);
        const auto beforeCut = evalKm1(scrambled);
        const auto impOpt = improvePartitionHypergraphKm1(
            nv, offsets, pins, edgeWeights, vertexWeights, scrambled, k, 0.06, 2, 0, 4, err);
        require(impOpt && impOpt->size() == nv && evalKm1(*impOpt) < beforeCut,
                "improvePartitionHypergraphKm1 did not improve scrambled partition");
    }

    // 2. Static Wave 15A sink-cone fan-in split + intra-island native-KM1 + branchGroup lane separation
    //    + stochastic augmented-DAG refiner + earlyTicket verification via TestGeneration.
    auto runSinkSplitCase = [&](bool enableSinkSplit) {
        const TestGeneration opts{
            "-gen-hier-repcut=1",
            "-gen-hier-islands=2",
            "-gen-repcut-shadow-cost=1",
            "-gen-early-tickets=1",
            "-gen-island-scenario-sched=1",
            "-gen-early-release-split=1",
            "-gen-w13-tree-split=4",
            "-gen-w13-tree-min-ticks=24",
            enableSinkSplit ? "-gen-w15-sink-split=1" : "-gen-w15-sink-split=0",
        };
        Fixture f(/*populate=*/false);
        auto clk = f.edge("clk");
        auto din = f.input("din");
        const LogicalType word{ValueType::Logic, 64, false, LogicDomain::TwoState, {}};
        auto in64 = f.graph.createValue(f.graph.internSymbol("in64"), word);
        f.graph.bindInputPort("in64", in64);

        auto addWordOp = [&](OperationKind kind, std::string name, std::initializer_list<ValueId> args) {
            auto op = f.add(kind, name, args);
            auto res = f.graph.createTemporaryValue(word);
            f.graph.addResult(op, res);
            return res;
        };

        // 48 independent registers so each of the 2 islands has >= 24..36 supernodes (exercising intra-island KM1),
        // plus one heavy 4-branch 64-bit combinational sink cone feeding a single sink register.
        std::vector<ValueId> regBits;
        std::vector<ValueId> regWords;
        for (int r = 0; r < 48; ++r) {
            const std::string rname = "w15_reg_" + std::to_string(r);
            auto decl = f.add(grh::op::registerDecl, rname);
            grh::setStateLogicalType(f.graph, decl, word);
            auto rd = f.add(grh::op::registerReadPort, rname + "_r");
            f.graph.setAttr(rd, "regSymbol", rname);
            auto rv = f.graph.createTemporaryValue(word);
            f.graph.addResult(rd, rv);
            auto nxt = addWordOp(grh::op::bitXor, rname + "_x", {rv, in64});
            auto wr = f.add(sim::op::registerWritePort, rname + "_w", {clk, din, nxt});
            f.graph.setAttr(wr, "regSymbol", rname);
            f.graph.setAttr(wr, "writerOrder", int64_t{0});
            regWords.push_back(rv);
            auto sl = f.add(grh::op::sliceStatic, rname + "_b0", {rv});
            f.graph.setAttr(sl, "sliceStart", int64_t{0});
            f.graph.setAttr(sl, "sliceEnd", int64_t{0});
            regBits.push_back(f.result(sl));
        }

        // Build 4 balanced heavy pure-combinational branches feeding a single sink register write (0 internal reads!).
        std::array<ValueId, 4> branches{};
        for (int b = 0; b < 4; ++b) {
            const auto inName = "in_br_" + std::to_string(b);
            auto brIn = f.graph.createValue(f.graph.internSymbol(inName), word);
            f.graph.bindInputPort(inName, brIn);
            ValueId acc = brIn;
            for (int step = 0; step < 160; ++step) {
                const auto prefix = "sink_br" + std::to_string(b) + "_" + std::to_string(step);
                acc = addWordOp(grh::op::add, prefix + "_a", {acc, brIn});
                acc = addWordOp(grh::op::bitXor, prefix + "_x", {acc, in64});
            }
            branches[static_cast<std::size_t>(b)] = acc;
        }
        const auto join01 = addWordOp(grh::op::add, "sink_join01", {branches[0], branches[1]});
        const auto join23 = addWordOp(grh::op::add, "sink_join23", {branches[2], branches[3]});
        const auto sinkData = addWordOp(grh::op::bitXor, "sink_root", {join01, join23});
        auto sinkDecl = f.add(grh::op::registerDecl, "w15_sink_reg");
        grh::setStateLogicalType(f.graph, sinkDecl, word);
        auto sinkWr = f.add(sim::op::registerWritePort, "w15_sink_w", {clk, din, sinkData});
        f.graph.setAttr(sinkWr, "regSymbol", std::string("w15_sink_reg"));
        f.graph.setAttr(sinkWr, "writerOrder", int64_t{0});
        auto sinkRd = f.add(grh::op::registerReadPort, "w15_sink_r");
        f.graph.setAttr(sinkRd, "regSymbol", std::string("w15_sink_reg"));
        auto sinkRv = f.graph.createTemporaryValue(word);
        f.graph.addResult(sinkRd, sinkRv);
        auto sinkBitOp = f.add(grh::op::sliceStatic, "w15_sink_b0", {sinkRv});
        f.graph.setAttr(sinkBitOp, "sliceStart", int64_t{0});
        f.graph.setAttr(sinkBitOp, "sliceEnd", int64_t{0});
        regBits.push_back(f.result(sinkBitOp));

        ValueId outV = regBits.front();
        for (std::size_t i = 1; i < regBits.size(); ++i)
            outV = f.result(f.add(grh::op::bitXor, "w15_out_" + std::to_string(i), {outV, regBits[i]}));
        auto outOp = f.add(grh::op::assign, "w15_dout_drv", {outV});
        auto dout = f.graph.createValue(f.graph.internSymbol("dout"), f.bit);
        f.graph.addResult(outOp, dout);
        f.graph.bindOutputPort("dout", dout);

        f.run("grhsim-partition-cones",
              {"-in-memory", "-partition-mode=event-two-layer", "-sim-threads=8", "-cache-groups=1"});
        f.run("grhsim-partition-coarsen", {"-in-memory"});
        f.run("grhsim-partition-merge",
              {"-in-memory", "-partition-mode=event-two-layer", "-sim-threads=8", "-cache-groups=1",
               "-exact-wake-sources", "-same-activity"});
        f.run("grhsim-partition-verify-events", {"-in-memory"});

        const auto& sched = requireSessionValue<SessionSchedule>(&f.session, scheduleSessionKey(f.graph)).schedule;
        require(sched.stateCut && sched.mtasks, "missing Wave 15 hierarchical schedule");
        const auto shape = planShape(
            f.design, f.graph, sched, /*threads=*/8, /*maxFunctionOps=*/64,
            /*dynamicCounts=*/false, /*local=*/nullptr, /*preciseRoundContinuation=*/false,
            /*activityWordRegisters=*/true, /*elidePerfCounters=*/true,
            /*segmentLargeSupernodes=*/false, /*sampleState=*/false,
            /*segmentMaxOps=*/std::nullopt, /*gsimByteDispatch=*/true);
        const auto issues = verifyShape(f.graph, sched, shape, /*threads=*/8);
        require(issues.empty(), "Wave 15 sink-split schedule failed verifyShape");

        std::size_t splitNodes = 0;
        std::unordered_map<uint32_t, std::set<uint32_t>> splitBranchThreads;
        for (const auto& task : sched.mtasks->tasks) {
            for (auto u : std::span(sched.compute).subspan(task.slotBegin, task.slotCount)) {
                const uint32_t sg = sched.nodes[u].splitGroup;
                if (sg != 0) {
                    ++splitNodes;
                    if (task.fixedWorker)
                        splitBranchThreads[sg].insert(task.thread);
                }
            }
        }
        std::size_t maxDistinctLanes = 0;
        for (const auto& [sg, thrs] : splitBranchThreads) {
            (void)sg;
            maxDistinctLanes = std::max(maxDistinctLanes, thrs.size());
        }
        return std::pair{splitNodes, maxDistinctLanes};
    };

    const auto [splitOff, lanesOff] = runSinkSplitCase(false);
    const auto [splitOn, lanesOn] = runSinkSplitCase(true);
    (void)lanesOff;
    require(splitOn > splitOff, "w15-sink-split=1 must split sink-only register fan-in cone");
    require(lanesOn >= 2, "fan-in split branches must be pinned to distinct island lanes");
}

} // namespace

int main() {
    try {
        checkWave15StaticTreeSplitAndNativeKm1();
        checkPhase8HierGeometryAndArrayGuard();
        Fixture f;
        f.run("grhsim-partition-cones", {"-sim-threads=2"}, false);
        f.run("grhsim-partition-cones", {"-partition-mode=event-two-layer", "-sim-threads=8",
                                         "-cache-groups=2", "-group-cores=2"}, false);
        for (auto arg : {"-cache-groups=0", "-cache-groups=65", "-group-cores=257", "-sim-threads=0",
                         "-sim-threads=257", "-threads-dpi=some"}) {
            std::string message;
            const std::string_view args[] = {arg};
            require(!transform::makePass("grhsim-partition-merge", args, message), "accepted invalid option");
        }
        checkStatelessDemand();
        checkWarContraction(false);
        checkWarContraction(true);
        checkClusterPlacement();
        checkStorageOrder();
        checkSharedStorageOrder();
        checkProjectedOrder();
        checkPhase4VectorBalanceAndModeOrder();
        checkShortRows();
        synthetic();
        for (auto threads : {1, 2, 4}) {
            sharedCone(threads, false);
            sharedCone(threads, true);
        }
        const auto baseline = exercise(1, false, "default");
        require(baseline == exercise(1, false, "single"), "single-thread checkpoint changed");
        exercise(1, true, "single-all");
        for (const auto& file : fs::directory_iterator(root / "default/model")) {
            const auto data = readFile(file.path());
            for (auto name : {"single", "single-all"})
                require(data == readFile(root / name / "model" / file.path().filename()), "model changed");
        }
        for (auto count : {4, 8})
            for (bool all : {false, true})
                exercise(count, all, std::to_string(count) + (all ? "-all" : "-none"));
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
