#include "core/transform.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim-partition/events.hpp"
#include "transform/grhsim-partition/partition.hpp"
#include "transform/pass_factory.hpp"
#include "../../lib/transform/grhsim-partition/effect-census.hpp"
#include "../../lib/transform/grhsim-partition/shape-decisions.hpp"

#include <algorithm>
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
        auto pass = transform::makePass(name, {args.begin(), args.size()}, message);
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
    partitionGraph(graph, schedule, 1, nullptr, {}, nullptr, keepDeclared);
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
    for (const auto& task : schedule.mtasks->tasks)
        for (auto node : std::span(schedule.compute).subspan(task.slotBegin, task.slotCount))
            groups[node] = task.thread / cores;
    bool remoteReader = false;
    Edges edges;
    for (const auto& row : schedule.boundaries)
        if (row.producer != noNode)
            for (auto reader : row.consumers)
                edges.emplace(row.producer, reader);
    for (const auto& state : schedule.states) {
        require(state.nba.empty() && state.writers.size() == 1, "acyclic writer left Compute");
        const auto writer = state.writers.front();
        for (auto reader : state.readers) {
            remoteReader |= groups[reader] != groups[writer];
            edges.emplace(reader, writer);
        }
    }
    require(remoteReader, "fixture lacks a cross-group read-before-write dependency");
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
}

} // namespace

int main() {
    try {
        Fixture f;
        f.run("grhsim-partition-cones", {"-sim-threads=2"}, false);
        f.run("grhsim-partition-cones", {"-partition-mode=event-two-layer", "-sim-threads=8",
                                         "-cache-groups=2", "-group-cores=2"}, false);
        for (auto arg : {"-cache-groups=0", "-group-cores=257", "-sim-threads=0", "-sim-threads=257", "-threads-dpi=some"}) {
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
