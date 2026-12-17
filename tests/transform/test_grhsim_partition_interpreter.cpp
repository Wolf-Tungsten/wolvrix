#include "../../lib/transform/grhsim-event-session.hpp"
#include "core/load.hpp"
#include "core/store.hpp"
#include "transform/grhsim-partition/decode.hpp"
#include "transform/grhsim-partition/local.hpp"
#include "transform/grhsim-partition/shape.hpp"
#include "transform/grhsim-partition/skeleton.hpp"
#include "transform/pass_factory.hpp"

#include "grhsim_emit_trace.hpp"

#include "grhsim_partition_interpreter.hpp"

#include <array>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <set>
#include <sstream>
#include <stdexcept>
#include <tuple>
#include <unordered_set>

namespace {

using namespace wolvrix::lib::core;
using grhsim_test::Observation;
using grhsim_test::Oracle;
using grhsim_test::ScheduleInterpreter;
namespace grh = wolvrix::lib::dialect::grh;
namespace staged = wolvrix::lib::transform::partition;
namespace simplify = wolvrix::lib::transform::simplify;
using Inputs = std::map<std::string, uint64_t>;

void require(bool passed, std::string message) {
    if (!passed) throw std::runtime_error(std::move(message));
}

LogicalType logic(int32_t width = 1, std::vector<int64_t> shape = {}) {
    return {ValueType::Logic, width, false, LogicDomain::FourState, std::move(shape)};
}

ValueId input(Graph& graph, std::string_view name, int32_t width = 1) {
    const auto id = graph.createValue(graph.internSymbol(name), logic(width));
    graph.bindInputPort(name, id);
    return id;
}

OperationId op(Graph& graph, OperationKind kind, std::string_view name,
               std::initializer_list<ValueId> args = {}, std::initializer_list<ValueId> results = {}) {
    const auto id = graph.createOperation(kind, graph.internSymbol(name));
    for (const auto value : args) graph.addOperand(id, value);
    for (const auto value : results) graph.addResult(id, value);
    return id;
}

ValueId constant(Graph& graph, std::string_view name, int32_t width, std::string literal) {
    const auto value = graph.createTemporaryValue(logic(width));
    graph.setAttr(op(graph, grh::op::constant, name, {}, {value}), "constValue", std::move(literal));
    return value;
}

void state(Graph& graph, std::string_view name, const LogicalType& type, std::string initial, bool latch = false) {
    const auto id = op(graph, latch ? grh::op::latch : grh::op::registerDecl, name);
    grh::setStateLogicalType(graph, id, type);
    grh::setStateInitSpec(graph, id, {{grh::InitKind::Constant, std::move(initial)}});
}

ValueId read(Graph& graph, std::string_view name, const LogicalType& type,
             bool latch = false, std::initializer_list<ValueId> indices = {}) {
    const auto result = graph.createTemporaryValue(type);
    const auto kind = latch ? grh::op::latchReadPort : indices.size() ? grh::op::registerReadArrayPort : grh::op::registerReadPort;
    const auto reader = op(graph, kind, std::string(name) + "_read", indices, {result});
    graph.setAttr(reader, latch ? "latchSymbol" : "regSymbol", std::string(name));
    return result;
}

OperationId write(Graph& graph, std::string_view name, std::string_view target, int64_t priority,
                  std::initializer_list<ValueId> args, OperationKind kind = grh::op::registerWritePort,
                  std::vector<std::string> edges = {"posedge"}) {
    const auto writer = op(graph, kind, name, args);
    const bool latch = kind == grh::op::latchWritePort;
    graph.setAttr(writer, latch ? "latchSymbol" : "regSymbol", std::string(target));
    graph.setAttr(writer, "writerOrder", priority);
    if (!latch) graph.setAttr(writer, "eventEdge", std::move(edges));
    return writer;
}

void simplifyGraph(Graph& graph) {
    simplify::importGraph(graph, 1);
    simplify::normalizeGraph(graph, 1);
    simplify::eliminateDeadCode(graph, 1);
    const auto diagnostics = simplify::verifyGraph(graph, 1);
    require(diagnostics.empty(), diagnostics.empty() ? "" : diagnostics.front());
}

void finish(Graph& graph, staged::Schedule& schedule) {
    staged::orderGraph(graph, schedule, 1);
    staged::buildBoundaries(graph, schedule, 1);
    const auto diagnostics = staged::verifySchedule(graph, schedule, 1);
    require(diagnostics.empty(), diagnostics.empty() ? "" : diagnostics.front());
}

staged::Schedule partitionGraph(Graph& graph, std::size_t capacity = staged::defaultCapacity,
                          staged::PartitionMode mode = staged::PartitionMode::Legacy,
                          staged::PartitionImprovement* improvement = nullptr,
                          double duplicateEpsilon = staged::defaultDuplicateEpsilon,
                          std::ostream* duplicateDecisions = nullptr,
                          std::function<void(staged::Schedule&)> adjustPartition = {},
                          std::size_t duplicateWakeCost = staged::defaultWakeCost) {
    staged::Schedule schedule;
    schedule.capacity = capacity;
    schedule.partitionMode = mode;
    schedule.cones = staged::classifyCones(graph, 1);
    staged::coarsenGraph(graph, schedule, 1);
    staged::partitionGraph(graph, schedule, 1);
    if (adjustPartition)
        adjustPartition(schedule);
    staged::duplicateGraph(graph, schedule,
                           {.epsilon = duplicateEpsilon, .maxMembers = capacity,
                            .wakeCost = duplicateWakeCost}, 1, duplicateDecisions);
    finish(graph, schedule);
    const auto stats = mode == staged::PartitionMode::Semantic
        ? staged::PartitionImprovement{} : staged::optimizeOrderedGraph(graph, schedule, 4);
    if (improvement) *improvement = stats;
    const auto diagnostics = staged::verifySchedule(graph, schedule, 4);
    require(diagnostics.empty(), diagnostics.empty() ? "" : diagnostics.front());
    return schedule;
}

std::vector<std::string> probes(const Graph& graph);
Observation compare(Oracle& reference, ScheduleInterpreter& candidate, const Inputs& inputs, std::string context);

struct DuplicateFixtureOperations {
    OperationId producer;
    OperationId firstConsumer;
    OperationId secondConsumer;
};

DuplicateFixtureOperations makeDuplicateFixture(Design& design, Graph& graph, bool fillSecondConsumer)
{
    design.markAsTop("top");
    const auto clk = input(graph, "clk");
    const auto enable = input(graph, "enable");
    const auto sharedInput = input(graph, "shared_input");
    const auto producerRight = input(graph, "producer_right");
    const auto secondExtra = input(graph, "second_extra");
    state(graph, "first_state", logic(), "1'b0");
    state(graph, "second_state", logic(), "1'b0");

    const auto producer = op(graph, grh::op::bitXor, "shared_producer", {sharedInput, producerRight},
                             {graph.createTemporaryValue(logic())});
    const auto produced = graph.opResults(producer).front();
    const auto first = graph.createTemporaryValue(logic());
    const auto firstConsumer = op(graph, grh::op::mux, "first_consumer",
                                  {sharedInput, produced, producerRight}, {first});
    const auto second = graph.createTemporaryValue(logic());
    const auto secondConsumer = op(graph, grh::op::bitXor, "second_consumer",
                                   {produced, secondExtra}, {second});
    auto secondData = second;
    if (fillSecondConsumer) {
        secondData = graph.createTemporaryValue(logic());
        op(graph, grh::op::bitNot, "second_consumer_tail", {second}, {secondData});
    }
    write(graph, "first_write", "first_state", 0, {enable, first, clk});
    write(graph, "second_write", "second_state", 0, {enable, secondData, clk});
    simplifyGraph(graph);
    return {producer, firstConsumer, secondConsumer};
}

void makeDuplicatePartition(Graph& graph, staged::Schedule& schedule, bool capacityLimited)
{
    const auto producer = graph.findOperation("shared_producer");
    const auto first = graph.findOperation("first_consumer");
    const auto second = graph.findOperation("second_consumer");
    const auto firstWriter = graph.findOperation("first_write");
    const auto secondWriter = graph.findOperation("second_write");
    const auto tail = capacityLimited ? graph.findOperation("second_consumer_tail") : OperationId{};
    schedule.nodes.clear();
    schedule.nodes.push_back({staged::NodeKind::Combinational, {}, {producer}});
    schedule.nodes.push_back({staged::NodeKind::Write, staged::eventGate(graph, firstWriter), {first, firstWriter}});
    if (capacityLimited)
        schedule.nodes.push_back({staged::NodeKind::Write, staged::eventGate(graph, secondWriter), {second, tail, secondWriter}});
    else
        schedule.nodes.push_back({staged::NodeKind::Write, staged::eventGate(graph, secondWriter), {second, secondWriter}});

    const std::unordered_set<OperationId, OperationIdHash> assigned{producer, first, second, tail, firstWriter, secondWriter};
    for (const auto operation : schedule.units) {
        if (assigned.contains(operation))
            continue;
        const auto kind = graph.opKind(operation);
        if (staged::isWrite(kind))
            schedule.nodes.push_back({staged::NodeKind::Write, staged::eventGate(graph, operation), {operation}});
        else if (staged::isCall(kind))
            schedule.nodes.push_back({staged::NodeKind::Call, staged::eventGate(graph, operation), {operation}});
        else
            schedule.nodes.push_back({staged::NodeKind::Combinational, {}, {operation}});
    }
}

void testPartitionDuplicateConsumers()
{
    Design referenceDesign;
    auto& referenceGraph = referenceDesign.createGraph("top");
    makeDuplicateFixture(referenceDesign, referenceGraph, false);
    auto candidateDesign = referenceDesign.clone();
    auto& candidateGraph = *candidateDesign.findGraph("top");
    std::ostringstream decisions;
    const auto schedule = partitionGraph(candidateGraph, 4, staged::PartitionMode::Legacy, nullptr, 1.0, &decisions,
        [&](staged::Schedule& partition) { makeDuplicatePartition(candidateGraph, partition, false); });
    const auto duplicateStats = schedule.duplicateMetrics ?
        " before_nodes=" + std::to_string(schedule.duplicateMetrics->before.nodes) +
        " before_edges=" + std::to_string(schedule.duplicateMetrics->before.edges) +
        " published=" + std::to_string(schedule.duplicateMetrics->before.publishedValues) +
        " absorbed=" + std::to_string(schedule.duplicateMetrics->absorbedConsumers) +
        " removed=" + std::to_string(schedule.duplicateMetrics->removedNodes) : " no metrics";
    std::string duplicateDetail;
    for (const auto& copy : schedule.copies)
        duplicateDetail += " copy=" + candidateGraph.operationDisplayName(copy.original) + "->" +
                           candidateGraph.operationDisplayName(copy.copy);
    for (staged::NodeId node = 0; node < schedule.nodes.size(); ++node) {
        duplicateDetail += " node" + std::to_string(node) + "=";
        for (const auto member : schedule.nodes[node].members)
            duplicateDetail += candidateGraph.operationDisplayName(member) + "/";
    }
    require(schedule.duplicateMetrics && schedule.duplicateMetrics->removedNodes == 1 &&
            schedule.duplicateMetrics->absorbedConsumers == 2 && !schedule.copies.empty(),
            "shared producer was not removed after both consumers absorbed it:" + duplicateStats +
            " copies=" + std::to_string(schedule.copies.size()) + duplicateDetail + " decisions=" + decisions.str());
    const auto log = decisions.str();
    std::istringstream rows(log);
    std::string line;
    std::getline(rows, line);
    require(line == "producer_members,removed,destination_members,new_wake_sources,copied_members",
            "duplicate decision log header is missing");
    std::size_t includedWake = 0;
    std::size_t additionalWake = 0;
    unsigned destinations = 0;
    while (std::getline(rows, line)) {
        std::istringstream fields(line);
        std::string producerMembers, removed, destinationMembers, wakes, copiedMembers;
        std::getline(fields, producerMembers, ',');
        std::getline(fields, removed, ',');
        std::getline(fields, destinationMembers, ',');
        std::getline(fields, wakes, ',');
        std::getline(fields, copiedMembers, ',');
        const auto value = static_cast<std::size_t>(std::stoull(wakes));
        includedWake += value == 0;
        additionalWake += value > 0;
        ++destinations;
    }
    require(destinations == 2 && includedWake == 1 && additionalWake == 1,
            "duplicate fixture must cover included and additional wake-source estimates");

    Oracle oracle(referenceGraph, probes(referenceGraph), nullptr, true, &referenceDesign);
    ScheduleInterpreter interpreter(candidateDesign, candidateGraph, schedule, probes(candidateGraph));
    for (uint64_t index = 0; index < 24; ++index)
        compare(oracle, interpreter,
                {{"clk", index % 2}, {"enable", (index / 3) % 2},
                 {"shared_input", (index / 5) % 2},
                 {"producer_right", (index / 7) % 2},
                 {"second_extra", (index / 11) % 2}},
                "fully absorbed duplicate eval " + std::to_string(index));
}

void testPartitionDuplicateCapacity()
{
    Design referenceDesign;
    auto& referenceGraph = referenceDesign.createGraph("top");
    const auto operations = makeDuplicateFixture(referenceDesign, referenceGraph, true);
    auto candidateDesign = referenceDesign.clone();
    auto& candidateGraph = *candidateDesign.findGraph("top");
    std::ostringstream decisions;
    const auto schedule = partitionGraph(candidateGraph, 3, staged::PartitionMode::Legacy, nullptr, 1.0, &decisions,
        [&](staged::Schedule& partition) { makeDuplicatePartition(candidateGraph, partition, true); });
    const auto capacityStats = schedule.duplicateMetrics ?
        " nodes=" + std::to_string(schedule.duplicateMetrics->before.nodes) +
        " absorbed=" + std::to_string(schedule.duplicateMetrics->absorbedConsumers) +
        " removed=" + std::to_string(schedule.duplicateMetrics->removedNodes) : " no metrics";
    require(schedule.duplicateMetrics && schedule.duplicateMetrics->removedNodes == 0 &&
            schedule.duplicateMetrics->absorbedConsumers == 1 && schedule.copies.size() == 1,
            "capacity-limited consumer should retain the producer while another absorbs a copy:" +
            capacityStats + " copies=" + std::to_string(schedule.copies.size()) + " decisions=" + decisions.str());
    const auto owner = [&](OperationId operation) {
        for (staged::NodeId node = 0; node < schedule.nodes.size(); ++node)
            if (std::ranges::find(schedule.nodes[node].members, operation) != schedule.nodes[node].members.end())
                return node;
        return staged::noNode;
    };
    const auto producer = candidateGraph.findOperation("shared_producer");
    const auto firstConsumer = candidateGraph.findOperation("first_consumer");
    const auto secondConsumer = candidateGraph.findOperation("second_consumer");
    require(owner(producer) != staged::noNode && owner(producer) != owner(firstConsumer) &&
            owner(producer) != owner(secondConsumer),
            "capacity-limited producer must remain at its original node");
    require(std::ranges::any_of(schedule.copies, [&](const auto& copy) {
        return copy.original == producer &&
               std::ranges::find(candidateGraph.opOperands(firstConsumer),
                                 candidateGraph.opResults(copy.copy).front()) !=
                   candidateGraph.opOperands(firstConsumer).end();
    }), "eligible consumer did not receive the producer copy");

    staged::publishSchedule(candidateGraph, schedule);
    const auto checkpoint = staged::readSchedule(candidateGraph);
    require(checkpoint.duplicateMetrics &&
            checkpoint.duplicateMetrics->before.nodes == schedule.duplicateMetrics->before.nodes &&
            checkpoint.duplicateMetrics->after.edges == schedule.duplicateMetrics->after.edges &&
            checkpoint.duplicateMetrics->addedOperations == schedule.duplicateMetrics->addedOperations,
            "checkpoint lost structural duplication statistics");

    Oracle oracle(referenceGraph, probes(referenceGraph), nullptr, true, &referenceDesign);
    ScheduleInterpreter interpreter(candidateDesign, candidateGraph, schedule, probes(candidateGraph));
    for (uint64_t index = 0; index < 24; ++index)
        compare(oracle, interpreter,
                {{"clk", index % 2}, {"enable", (index / 3) % 2},
                 {"shared_input", (index / 5) % 2},
                 {"producer_right", (index / 7) % 2},
                 {"second_extra", (index / 11) % 2}},
                "capacity-limited duplicate eval " + std::to_string(index));
}

std::vector<std::string> probes(const Graph& graph) {
    std::vector<std::string> names;
    for (const auto id : graph.operations()) {
        if (graph.opKind(id) == grh::op::registerDecl || graph.opKind(id) == grh::op::latch)
            names.emplace_back(graph.getOperation(id).symbolText());
    }
    return names;
}

std::string mismatch(const auto& expected, const auto& actual) {
    for (const auto& [name, value] : expected) {
        const auto found = actual.find(name);
        if (found == actual.end()) return " missing " + name;
        if (found->second != value) return " " + name + " expected " + value + ", got " + found->second;
    }
    return actual.size() != expected.size() ? " extra observation" : "";
}

Observation compare(Oracle& reference, ScheduleInterpreter& candidate, const Inputs& inputs, std::string context) {
    const auto expected = reference.eval(inputs);
    const auto actual = candidate.eval(inputs);
    require(expected.outputs == actual.outputs, context + " outputs" + mismatch(expected.outputs, actual.outputs));
    require(expected.states == actual.states, context + " states" + mismatch(expected.states, actual.states));
    if (expected.effects != actual.effects) {
        std::string detail;
        for (const auto& effect : expected.effects) detail += " expected(" + effect + ")";
        for (const auto& effect : actual.effects) detail += " actual(" + effect + ")";
        throw std::runtime_error(context + " effects" + detail);
    }
    const auto changes = [](auto rounds) {
        rounds.erase(std::unique(rounds.begin(), rounds.end()), rounds.end());
        return rounds;
    };
    require(changes(expected.rounds) == changes(actual.rounds), context + " round-end state changes differ");
    return actual;
}

void addCalls(Graph& graph, ValueId clk, ValueId en, ValueId data, ValueId display) {
    const auto foreign = op(graph, grh::op::dpicImport, "foreign");
    graph.setAttr(foreign, "argsName", std::vector<std::string>{"data"});
    graph.setAttr(foreign, "argsDirection", std::vector<std::string>{"input"});
    graph.setAttr(foreign, "argsWidth", std::vector<int64_t>{8});
    graph.setAttr(foreign, "argsSigned", std::vector<bool>{false});
    graph.setAttr(foreign, "hasReturn", true);
    graph.setAttr(foreign, "returnWidth", int64_t{8});
    const auto plain = op(graph, grh::op::dpicImport, "foreign_void");
    graph.setAttr(plain, "argsName", std::vector<std::string>{"data"});
    graph.setAttr(plain, "argsDirection", std::vector<std::string>{"input"});
    graph.setAttr(plain, "argsWidth", std::vector<int64_t>{8});
    graph.setAttr(plain, "argsSigned", std::vector<bool>{false});
    graph.setAttr(plain, "hasReturn", false);

    const auto event = op(graph, grh::op::systemTask, "event_display", {en, data, clk});
    graph.setAttr(event, "name", std::string("display"));
    graph.setAttr(event, "eventEdge", std::vector<std::string>{"posedge"});
    const auto task = op(graph, grh::op::systemTask, "comb_display", {en, data});
    graph.setAttr(task, "name", std::string("display"));
    const auto strobe = op(graph, grh::op::systemTask, "delayed_display", {en, display, clk});
    graph.setAttr(strobe, "name", std::string("strobe"));
    graph.setAttr(strobe, "eventEdge", std::vector<std::string>{"posedge"});
    const auto result = graph.createTemporaryValue(logic(8));
    const auto dpi = op(graph, grh::op::dpicCall, "event_dpi", {en, data, clk}, {result});
    graph.setAttr(dpi, "targetImportSymbol", std::string("foreign"));
    graph.setAttr(dpi, "eventEdge", std::vector<std::string>{"posedge"});
    graph.bindOutputPort("held", result);
    const auto voidDpi = op(graph, grh::op::dpicCall, "comb_dpi", {en, data});
    graph.setAttr(voidDpi, "targetImportSymbol", std::string("foreign_void"));
}

void testSequential(staged::PartitionMode mode) {
    Design design;
    auto& graph = design.createGraph("top");
    design.markAsTop("top");
    const auto clk = input(graph, "clk");
    const auto otherClk = input(graph, "other_clk");
    const auto reset = input(graph, "reset");
    const auto enable = input(graph, "enable");
    const auto data = input(graph, "data", 8);
    const auto index = input(graph, "index", 2);
    const auto mask = input(graph, "mask", 8);
    const auto one = constant(graph, "true", 1, "1'b1");
    const auto zero = constant(graph, "zero", 8, "8'h00");
    const auto byteOne = constant(graph, "inc", 8, "8'h01");
    const auto maskAll = constant(graph, "full_mask", 8, "8'hff");
    for (const std::string_view name : {"a", "b", "c", "q", "segmented", "interleaved", "reset_q"})
        state(graph, name, logic(8), "8'h00");
    state(graph, "l", logic(8), "8'h00", true);
    state(graph, "mem", logic(16, {2}), "16'h0000");
    const auto a = read(graph, "a", logic(8));
    const auto b = read(graph, "b", logic(8));
    const auto c = read(graph, "c", logic(8));
    const auto q = read(graph, "q", logic(8));
    const auto l = read(graph, "l", logic(8), true);
    const auto selected = read(graph, "mem", logic(8), false, {index});
    const auto nextQ = graph.createTemporaryValue(logic(8));
    op(graph, grh::op::add, "counter_add", {q, byteOne}, {nextQ});
    write(graph, "write_a", "a", 0, {one, data, clk});
    write(graph, "write_b", "b", 0, {one, a, clk});
    write(graph, "write_c", "c", 0, {one, b, clk});
    write(graph, "write_q", "q", 0, {one, nextQ, clk});
    write(graph, "segment_a", "segmented", 0, {one, data, clk});
    write(graph, "segment_aa", "segmented", 1, {enable, byteOne, clk});
    write(graph, "segment_b", "segmented", 2, {one, zero, otherClk});
    write(graph, "interleave_a", "interleaved", 0, {one, data, clk});
    write(graph, "interleave_b", "interleaved", 1, {one, zero, otherClk});
    write(graph, "interleave_aa", "interleaved", 2, {enable, byteOne, clk});
    write(graph, "write_reset", "reset_q", 0, {one, zero, reset});
    write(graph, "write_normal", "reset_q", 1, {one, data, clk});
    write(graph, "write_latch", "l", 0, {enable, data, maskAll}, grh::op::latchWritePort);
    write(graph, "mem_data", "mem", 0, {one, index, data, clk}, grh::op::registerWriteArrayPort);
    write(graph, "mem_overlay", "mem", 1, {one, index, l, mask, otherClk}, grh::op::registerWriteArrayMaskPort);
    graph.bindOutputPort("chain", c);
    graph.bindOutputPort("memory_peek", selected);
    graph.bindOutputPort("latched", l);
    addCalls(graph, clk, enable, data, q);
    simplifyGraph(graph);
    const auto schedule = partitionGraph(graph, 3, mode);
    Oracle oracle(graph, probes(graph), nullptr, true, &design);
    ScheduleInterpreter interpreter(design, graph, schedule, probes(graph));
    std::map<std::string, unsigned> counts;
    std::vector<Inputs> trace{
        {{"clk", 0}, {"other_clk", 0}, {"reset", 1}, {"enable", 1}, {"data", 17}, {"index", 1}, {"mask", 0xf0}},
        {{"reset", 0}}, {{"clk", 1}, {"other_clk", 1}}, {{"clk", 0}, {"other_clk", 0}},
        {{"reset", 1}}, {{"clk", 1}}, {{"clk", 0}, {"reset", 0}}, {{"clk", 1}},
        {{"clk", 0}}, {{"clk", 1}}, {{"clk", 0}, {"enable", 0}}, {{"clk", 1}},
        {{"clk", 0}, {"enable", 1}, {"data", 51}, {"index", 3}}, {{"clk", 1}},
        {{"clk", 0}, {"index", 1}, {"mask", 0}}, {{"other_clk", 1}},
    };
    for (std::size_t index = 0; index < trace.size(); ++index) {
        const auto observation = compare(oracle, interpreter, trace[index], "sequential eval " + std::to_string(index));
        for (const auto& effect : observation.effects) ++counts[effect.substr(0, effect.find(':'))];
        if (index == 2 || index == 4) {
            const auto& resetValue = observation.states.at("reset_q");
            require(slang::SVInt::fromString(resetValue).as<uint64_t>() == (index == 2 ? 17 : 0),
                    "reset writer was not reactivated by the other write node at eval " + std::to_string(index) + ": " + resetValue);
        }
    }
    require(counts == std::map<std::string, unsigned>{{"comb_display", 2}, {"comb_dpi", 2},
               {"delayed_display", 5}, {"event_display", 5}, {"event_dpi", 5}}, "Unexpected call execution counts");
}

void testFourStateLatch() {
    Design design;
    auto& graph = design.createGraph("top");
    design.markAsTop("top");
    const auto clk = input(graph, "clk");
    const auto on = input(graph, "on");
    const auto unknown = constant(graph, "unknown", 1, "1'bx");
    const auto one = constant(graph, "one", 1, "1'b1");
    const auto enable = graph.createTemporaryValue(logic());
    op(graph, grh::op::mux, "enable", {on, one, unknown}, {enable});
    const auto data = constant(graph, "data", 4, "4'b011z");
    const auto mask = constant(graph, "mask", 4, "4'bx01z");
    const auto lowMask = constant(graph, "low_mask", 4, "4'bx011");
    const auto updateLow = input(graph, "update_low");
    const auto selectedMask = graph.createTemporaryValue(logic(4));
    op(graph, grh::op::mux, "select_mask", {updateLow, lowMask, mask}, {selectedMask});

    state(graph, "latch_state", logic(4), "4'b10z0", true);
    state(graph, "sampled_state", logic(4), "4'b0000");
    const auto latch = read(graph, "latch_state", logic(4), true);
    const auto sampled = read(graph, "sampled_state", logic(4));
    write(graph, "latch_write", "latch_state", 0, {enable, data, selectedMask}, grh::op::latchWritePort);
    write(graph, "capture", "sampled_state", 0, {one, latch, clk});
    graph.bindOutputPort("latched", latch);
    graph.bindOutputPort("sampled", sampled);
    const auto initial = constant(graph, "initial", 4, "4'b10z0");
    const auto partial = constant(graph, "partial", 4, "4'b1010");
    const auto complete = constant(graph, "complete", 4, "4'b101z");
    const auto updated = graph.createTemporaryValue(logic(4));
    const auto expected = graph.createTemporaryValue(logic(4));
    op(graph, grh::op::mux, "updated_expected", {updateLow, complete, partial}, {updated});
    op(graph, grh::op::mux, "expected", {on, updated, initial}, {expected});
    const auto latchMatches = graph.createTemporaryValue(logic());
    const auto sampledMatches = graph.createTemporaryValue(logic());
    op(graph, grh::op::caseEq, "check_latch", {latch, expected}, {latchMatches});
    op(graph, grh::op::caseEq, "check_sample", {sampled, expected}, {sampledMatches});
    graph.bindOutputPort("latch_matches", latchMatches);
    graph.bindOutputPort("sampled_matches", sampledMatches);
    simplifyGraph(graph);
    const auto schedule = partitionGraph(graph);
    Oracle oracle(graph, probes(graph), nullptr, true, &design);
    ScheduleInterpreter interpreter(design, graph, schedule, probes(graph));

    const auto check = [&](const Inputs& inputs) {
        const auto observation = compare(oracle, interpreter, inputs, "Four-state latch");
        for (const auto name : {"latch_matches", "sampled_matches"})
            require(slang::SVInt::fromString(observation.outputs.at(name)).as<unsigned>() == 1,
                    std::string(name) + " differs for unknown latch controls or data");
    };
    check({{"clk", 1}, {"on", 0}, {"update_low", 0}});
    compare(oracle, interpreter, {{"clk", 0}}, "Four-state latch falling edge");
    check({{"clk", 1}, {"on", 1}});
    compare(oracle, interpreter, {{"clk", 0}}, "Four-state latch falling edge");
    check({{"clk", 1}, {"update_low", 1}});
}

void testPrivateReads() {
    Design design;
    auto& graph = design.createGraph("top");
    design.markAsTop("top");
    const auto clk = input(graph, "clk");
    const auto en = input(graph, "en");
    state(graph, "a", logic(8), "8'h12");
    state(graph, "b", logic(8), "8'h34");
    const auto a = read(graph, "a", logic(8));
    const auto b = read(graph, "b", logic(8));
    const auto wa = write(graph, "assign_a", "a", 0, {en, b, clk});
    const auto wb = write(graph, "assign_b", "b", 0, {en, a, clk});
    simplifyGraph(graph);
    staged::Schedule schedule;
    schedule.cones = staged::classifyCones(graph, 1);
    staged::coarsenGraph(graph, schedule, 1);
    staged::partitionGraph(graph, schedule, 1);
    for (auto& node : schedule.nodes) {
        std::erase(node.members, graph.valueDef(a));
        std::erase(node.members, graph.valueDef(b));
        if (std::ranges::find(node.members, wa) != node.members.end()) node.members.insert(node.members.begin(), graph.valueDef(b));
        if (std::ranges::find(node.members, wb) != node.members.end()) node.members.insert(node.members.begin(), graph.valueDef(a));
    }
    std::erase_if(schedule.nodes, [](const auto& node) { return node.members.empty(); });
    finish(graph, schedule);
    require(std::ranges::count_if(schedule.states, [](const auto& state) { return !state.nba.empty(); }) == 1,
            "exchange with private state reads did not peel exactly one state");
    Oracle oracle(graph, probes(graph), nullptr, true, &design);
    ScheduleInterpreter interpreter(design, graph, schedule, probes(graph));
    for (uint64_t index = 0; index < 12; ++index)
        compare(oracle, interpreter, {{"clk", index % 2}, {"en", 1}}, "private exchange eval " + std::to_string(index));
}

void testCoalescedPrivateCones() {
    Design design;
    auto& graph = design.createGraph("top");
    design.markAsTop("top");
    const auto clk = input(graph, "clk");
    const auto otherClk = input(graph, "other_clk");
    const auto en = input(graph, "en");
    const auto data = input(graph, "data", 8);
    for (const auto name : {"a", "b", "c"})
        state(graph, name, logic(8), "8'h00");
    const auto a = read(graph, "a", logic(8));
    const auto b = read(graph, "b", logic(8));
    const auto nextA = graph.createTemporaryValue(logic(8));
    const auto nextB = graph.createTemporaryValue(logic(8));
    const auto visible = graph.createTemporaryValue(logic(8));
    const auto add = op(graph, grh::op::add, "next_a", {a, data}, {nextA});
    const auto xorB = op(graph, grh::op::bitXor, "next_b", {b, data}, {nextB});
    const auto invert = op(graph, grh::op::bitNot, "visible", {data}, {visible});
    const auto wa = write(graph, "write_a", "a", 0, {en, nextA, clk});
    const auto wb = write(graph, "write_b", "b", 0, {en, nextB, clk});
    const auto wc = write(graph, "write_c", "c", 0, {en, visible, otherClk});
    graph.bindOutputPort("visible_out", visible);
    simplifyGraph(graph);
    staged::PartitionImprovement stats;
    const auto schedule = partitionGraph(graph, 64, staged::PartitionMode::Legacy, &stats);
    const auto owner = [&](OperationId operation) {
        for (staged::NodeId node = 0; node < schedule.nodes.size(); ++node)
            if (std::ranges::find(schedule.nodes[node].members, operation) != schedule.nodes[node].members.end())
                return node;
        return staged::noNode;
    };
    const auto writeNode = owner(wa);
    require(writeNode != staged::noNode && writeNode == owner(wb),
            "Two independent same-gate writes should coalesce");
    require(owner(add) == writeNode && owner(xorB) == writeNode &&
            owner(graph.valueDef(a)) == writeNode && owner(graph.valueDef(b)) == writeNode,
            "Both private state reads and computations must sink into their writer");
    require(owner(wc) != writeNode && owner(invert) != owner(wc),
            "Different gates and output-visible calculations must stay separate");
    require(stats.privateMembers >= 4 && stats.mergedWrites >= 1 &&
            stats.finalEdges < stats.initialEdges && stats.finalNodes < stats.initialNodes,
            "Private cones and coalescing must lower the partition model in this fixture");
    require(std::ranges::all_of(schedule.states, [](const auto& state) { return state.nba.empty(); }),
            "Coalescing existing ordered nodes must not introduce NBA states");
    Oracle oracle(graph, probes(graph), nullptr, true, &design);
    ScheduleInterpreter interpreter(design, graph, schedule, probes(graph));
    for (uint64_t index = 0; index < 64; ++index) {
        compare(oracle, interpreter,
                {{"clk", index % 2}, {"other_clk", (index / 3) % 2},
                 {"en", (index / 5) % 2}, {"data", index * 7}},
                "coalesced private cones eval " + std::to_string(index));
    }
}

void testPrivateReadBarrier() {
    Design design;
    auto& graph = design.createGraph("top");
    design.markAsTop("top");
    const auto clk = input(graph, "clk");
    const auto otherClk = input(graph, "other_clk");
    const auto en = input(graph, "en");
    const auto data = input(graph, "data", 8);
    state(graph, "a", logic(8), "8'h12");
    state(graph, "b", logic(8), "8'h34");
    const auto a = read(graph, "a", logic(8));
    const auto wa = write(graph, "write_a", "a", 0, {en, data, clk});
    const auto wb = write(graph, "write_b", "b", 0, {en, a, otherClk});
    simplifyGraph(graph);
    staged::Schedule schedule;
    schedule.cones = staged::classifyCones(graph, 1);
    schedule.units = {graph.valueDef(a), wa, wb};
    schedule.nodes = {
        {staged::NodeKind::Combinational, {}, {graph.valueDef(a)}},
        {staged::NodeKind::Write, staged::eventGate(graph, wa), {wa}},
        {staged::NodeKind::Write, staged::eventGate(graph, wb), {wb}}};
    finish(graph, schedule);
    require(schedule.compute == std::vector<staged::NodeId>{0, 1, 2},
            "Read barrier fixture needs writer a before writer b");
    const auto stats = staged::optimizeOrderedGraph(graph, schedule, 4);
    require(stats.privateMembers == 0 && stats.mergedWrites == 0 &&
            schedule.nodes.front().kind == staged::NodeKind::Combinational,
            "A read that must precede an earlier writer cannot sink behind it");
    const auto diagnostics = staged::verifySchedule(graph, schedule, 4);
    require(diagnostics.empty(), diagnostics.empty() ? "" : diagnostics.front());
    Oracle oracle(graph, probes(graph), nullptr, true, &design);
    ScheduleInterpreter interpreter(design, graph, schedule, probes(graph));
    for (uint64_t index = 0; index < 32; ++index) {
        compare(oracle, interpreter,
                {{"clk", index % 2}, {"other_clk", index % 2}, {"en", 1}, {"data", index * 11}},
                "private read barrier eval " + std::to_string(index));
    }
}

void testSemanticPrivateStateReads() {
    for (const auto capacity : {1, 15}) {
        Design design;
        auto& graph = design.createGraph("top");
        design.markAsTop("top");
        const auto clk = input(graph, "clk");
        const auto data = input(graph, "data", 8);
        const auto x = input(graph, "x", 8);
        const auto index = input(graph, "index");
        const auto zeroIndex = constant(graph, "word_zero", 1, "1'b0");
        const auto enable = constant(graph, "enable", 1, "1'b1");
        state(graph, "q", logic(8), "8'h00");
        state(graph, "r", logic(8), "8'h00");
        state(graph, "bank", logic(16, {2}), "16'h0903");

        const auto q = read(graph, "q", logic(8));
        const auto nextR = graph.createTemporaryValue(logic(8));
        const auto combine = op(graph, grh::op::bitXor, "next_r", {q, x}, {nextR});
        const auto selected = read(graph, "bank", logic(8), false, {index});
        const auto inverted = graph.createTemporaryValue(logic(8));
        const auto invert = op(graph, grh::op::bitNot, "invert_word", {selected}, {inverted});
        write(graph, "write_q", "q", 0, {enable, data, clk});
        write(graph, "write_r", "r", 0, {enable, nextR, clk});
        write(graph, "write_zero", "bank", 0, {enable, zeroIndex, data, clk}, grh::op::registerWriteArrayPort);
        graph.bindOutputPort("derived", nextR);
        graph.bindOutputPort("word", inverted);
        simplifyGraph(graph);

        staged::Schedule schedule;
        schedule.partitionMode = staged::PartitionMode::Semantic;
        schedule.capacity = capacity;
        schedule.cones = staged::classifyCones(graph, 1, true);
        staged::coarsenGraph(graph, schedule, 1);
        staged::partitionGraph(graph, schedule, 1);
        finish(graph, schedule);
        const auto semanticOwner = [&](OperationId operation) {
            const auto it = std::ranges::find(schedule.units, operation);
            require(it != schedule.units.end(), "Private state read fixture needs a Compute operation");
            return schedule.semanticOwners.at(it - schedule.units.begin());
        };
        require(semanticOwner(graph.valueDef(q)) == semanticOwner(combine) &&
                semanticOwner(graph.valueDef(selected)) == semanticOwner(invert),
                "Scalar and indexed reads must belong to their private expressions");

        Oracle oracle(graph, probes(graph), nullptr, true, &design);
        ScheduleInterpreter interpreter(design, graph, schedule, probes(graph), true, 256,
                                        ScheduleInterpreter::RepeatPolicy::Publications);
        const auto check = [&](const Inputs& inputs, unsigned captured, unsigned derived, unsigned word) {
            const auto observed = compare(oracle, interpreter, inputs, "semantic private state reads");
            require(slang::SVInt::fromString(observed.states.at("r")).as<unsigned>() == captured &&
                    slang::SVInt::fromString(observed.outputs.at("derived")).as<unsigned>() == derived &&
                    slang::SVInt::fromString(observed.outputs.at("word")).as<unsigned>() == word,
                    "Captured state or live read expression differs after an input or state change");
        };
        check({{"clk", 0}, {"data", 0x10}, {"x", 1}, {"index", 0}}, 0, 1, 0xfc);
        check({{"clk", 1}}, 1, 0x11, 0xef);  // r captured the old q. Both expressions now see the writes.
        check({{"index", 1}}, 1, 0x11, 0xf6);
        check({{"x", 2}}, 1, 0x12, 0xf6);
        check({{"clk", 0}, {"data", 0x22}}, 1, 0x12, 0xf6);
        check({{"clk", 1}}, 0x12, 0x20, 0xf6);  // Word zero changed while word one was selected.
        check({{"index", 0}}, 0x12, 0x20, 0xdd);
    }
}

void testInterleavedWriteCoalescing() {
    Design design;
    auto& graph = design.createGraph("top");
    design.markAsTop("top");
    const auto clk = input(graph, "clk");
    const auto en = input(graph, "en");
    const auto data = input(graph, "data", 8);
    state(graph, "a", logic(8), "8'h12");
    state(graph, "b", logic(8), "8'h34");
    const auto wa = write(graph, "write_a", "a", 0, {en, data, clk});
    const auto visible = graph.createTemporaryValue(logic(8));
    const auto invert = op(graph, grh::op::bitNot, "visible", {data}, {visible});
    graph.bindOutputPort("visible_out", visible);
    const auto wb = write(graph, "write_b", "b", 0, {en, visible, clk});
    simplifyGraph(graph);
    staged::Schedule schedule;
    schedule.cones = staged::classifyCones(graph, 1);
    staged::coarsenGraph(graph, schedule, 1);
    staged::partitionGraph(graph, schedule, 1);
    finish(graph, schedule);
    const auto stats = staged::optimizeOrderedGraph(graph, schedule, 4);
    require(stats.crossedCombinational == 1 && stats.mergedWrites == 1 && stats.finalNodes == 2,
            "An unrelated pure combination between same-gate writes must not prevent coalescing");
    require(schedule.nodes[0].kind == staged::NodeKind::Combinational &&
            schedule.nodes[0].members == std::vector{invert} &&
            schedule.nodes[1].kind == staged::NodeKind::Write &&
            schedule.nodes[1].members == std::vector{wa, wb},
            "Only the two writes may be combined, after their data supplier");
    const auto diagnostics = staged::verifySchedule(graph, schedule, 4);
    require(diagnostics.empty(), diagnostics.empty() ? "" : diagnostics.front());
    Oracle oracle(graph, probes(graph), nullptr, true, &design);
    ScheduleInterpreter interpreter(design, graph, schedule, probes(graph));
    for (uint64_t index = 0; index < 32; ++index) {
        compare(oracle, interpreter,
                {{"clk", index % 2}, {"en", (index / 5) % 2}, {"data", index * 13}},
                "interleaved write coalescing eval " + std::to_string(index));
    }
}

void testHeldNba() {
    Design design;
    auto& graph = design.createGraph("top");
    design.markAsTop("top");
    const auto clk = input(graph, "clk");
    const auto otherClk = input(graph, "other_clk");
    const auto en = input(graph, "en");
    const auto data = input(graph, "data", 8);
    const auto zero = constant(graph, "zero", 8, "8'h00");
    state(graph, "q", logic(8), "8'h00");
    const auto q = read(graph, "q", logic(8));
    addCalls(graph, clk, en, data, q);
    write(graph, "early_write", "q", 0, {en, data, clk});
    write(graph, "second_gate", "q", 1, {en, zero, otherClk});
    const auto held = graph.outputPortValue("held");
    write(graph, "held_write", "q", 2, {en, held, clk});
    simplifyGraph(graph);
    auto candidate = design.clone();
    auto& candidateGraph = *candidate.findGraph("top");
    const auto schedule = partitionGraph(candidateGraph);
    require(schedule.states.size() == 1 && schedule.states.front().nba.size() == 3,
            "interleaved held-result writer was not scheduled in NBA");
    Oracle oracle(graph, probes(graph), nullptr, true, &design);
    ScheduleInterpreter interpreter(candidate, candidateGraph, schedule, probes(candidateGraph));
    const auto trace = std::vector<Inputs>{
        {{"clk", 0}, {"other_clk", 0}, {"en", 1}, {"data", 5}},
        {{"clk", 1}, {"other_clk", 1}}, {{"clk", 0}, {"other_clk", 0}, {"data", 10}},
        {{"other_clk", 1}}, {{"clk", 1}}, {{"clk", 0}, {"other_clk", 0}}, {{"clk", 1}, {"other_clk", 1}},
    };
    for (std::size_t i = 0; i < trace.size(); ++i) {
        const auto obs = compare(oracle, interpreter, trace[i], "held NBA eval " + std::to_string(i));
        if (i == 1 || i == 4 || i == 6)
            require(obs.states.at("q") == obs.outputs.at("held"), "NBA missed the held result published by a call");
    }
}

void testFixedPoint() {
    for (const bool oscillates : {false, true}) {
        Design design;
        auto& graph = design.createGraph("top");
        design.markAsTop("top");
        const auto en = input(graph, "enable");
        const auto out = graph.createValue(graph.internSymbol("result"), logic());
        const auto local = graph.createTemporaryValue(logic());
        graph.bindOutputPort("result", out);
        if (oscillates) op(graph, grh::op::bitNot, "invert", {out}, {out});
        else {
            op(graph, grh::op::bitAnd, "feedback", {en, out}, {local});
            op(graph, grh::op::bitOr, "drive", {en, local}, {out});
        }
        simplifyGraph(graph);
        require(design.graphs().size() == 2, "fixture did not create a fixed-point unit");
        const auto schedule = partitionGraph(graph, 1);
        Oracle oracle(graph, {}, nullptr, true, &design, 8);
        ScheduleInterpreter interpreter(design, graph, schedule, {}, true, 8);
        if (oscillates) {
            for (const auto& eval : {std::function<Observation()>([&] { return oracle.eval({}); }),
                                    std::function<Observation()>([&] { return interpreter.eval({}); })}) {
                bool rejected = false;
                try {
                    eval();
                } catch (const std::runtime_error& error) {
                    rejected = std::string_view(error.what()).find("fixed-point unit did not converge") != std::string_view::npos;
                }
                require(rejected, "oscillatory fixed-point unit must diagnose its iteration limit");
            }
        } else {
            for (const uint64_t enable : {0, 1, 1, 0})
                compare(oracle, interpreter, {{"enable", enable}}, "fixed-point");
        }
    }
}

namespace transform = wolvrix::lib::transform;
namespace fs = std::filesystem;

fs::path eventModelWork;
fs::path eventModelRepository;

void runEventPass(Design& design, SessionStore& session, std::string_view name,
                  std::span<const std::string_view> arguments) {
    std::string error;
    auto pass = transform::makePass(name, arguments, error);
    require(static_cast<bool>(pass), error);
    PassManager manager(PassManagerOptions{.session = &session});
    manager.addPass(std::move(pass));
    PassDiagnostics diagnostics;
    if (manager.run(design, diagnostics).success) return;
    for (const auto& entry : diagnostics.messages())
        error += entry.message + '\n';
    throw std::runtime_error(std::string(name) + ": " + error);
}

void runEventPass(Design& design, SessionStore& session, std::string_view name,
                  std::initializer_list<std::string_view> arguments = {}) {
    runEventPass(design, session, name, std::span(arguments));
}

struct EventModelOptions {
    bool localActivityWord = transform::emit::defaultActivityWordRegisters;
    bool dynamicCounts = false;
    std::optional<bool> segment;
    std::size_t maxFunctionOps = 0;
    std::optional<std::size_t> segmentMaxOps;
    std::string inspectInternals;
    bool observeExecution = true;
};

using PlanInspection = std::function<void(const Graph&, const transform::event_staged::SessionPlan&)>;

void shapeEventModel(Design& design, SessionStore& session, const EventModelOptions& options) {
    const auto wordOption = options.localActivityWord ? "-activity-word-registers=1" : "-activity-word-registers=0";
    const auto countOption = options.dynamicCounts ? "-dynamic-counts=1" : "-dynamic-counts=0";
    runEventPass(design, session, "grhsim-partition-local");
    std::vector<std::string_view> arguments{"-elide-perf-counters=0", wordOption, countOption};
    const auto budget = "-max-function-ops=" + std::to_string(options.maxFunctionOps);
    if (options.maxFunctionOps != 0) arguments.push_back(budget);
    const auto segmentBudget = "-segment-max-ops=" + std::to_string(options.segmentMaxOps.value_or(0));
    if (options.segmentMaxOps) arguments.push_back(segmentBudget);
    if (options.segment)
        arguments.push_back(*options.segment ? "-segment-large-supernodes=1" : "-segment-large-supernodes=0");
    runEventPass(design, session, "grhsim-partition-shape", arguments);
    runEventPass(design, session, "grhsim-partition-verify-plan");
}

void emitEventModel(Design& design, SessionStore& session, const fs::path& directory,
                    const EventModelOptions& options, const PlanInspection& inspect) {
    fs::create_directories(directory);
    const auto wordOption = options.localActivityWord ? "-activity-word-registers=1" : "-activity-word-registers=0";
    const auto countOption = options.dynamicCounts ? "-dynamic-counts=1" : "-dynamic-counts=0";
    shapeEventModel(design, session, options);
    if (inspect) {
        const auto& graph = *design.findGraph("top");
        inspect(graph, requireSessionValue<transform::event_staged::SessionPlan>(
                           &session, transform::event_staged::planSessionKey(graph)));
    }
    runEventPass(design, session, "grhsim-stats", {"-part=emit", "-model-output=" + (directory / "stats.json").string()});
    const auto budget = "-max-function-ops=" + std::to_string(options.maxFunctionOps == 0 ? 4 : options.maxFunctionOps);
    runEventPass(design, session, "grhsim-partition-skeleton",
                 {"-elide-perf-counters=0", budget, wordOption, countOption});
    runEventPass(design, session, "grhsim-emit", {"-output=" + directory.string(), countOption});
}

std::string shellArgument(std::string_view arg) {
    std::string quoted{"'"};
    for (const auto c : arg) {
        if (c == '\'') quoted += "'\\''";
        else quoted += c;
    }
    return quoted + "'";
}

std::string traceText(const fs::path& path) {
    std::ifstream in(path);
    require(static_cast<bool>(in), "Cannot open trace " + path.string());
    std::string line;
    std::string result;
    std::vector<std::string> outputs, states;
    bool dumping = false;
    while (std::getline(in, line)) {
        if (line.starts_with("@output ")) {
            outputs.push_back(std::move(line));
            continue;
        }
        if (line == "@state") {
            std::ranges::sort(outputs);
            for (const auto& output : outputs) result += output + '\n';
            outputs.clear();
            dumping = true;
        } else if (line == "@end") {
            std::ranges::sort(states);
            for (const auto& state : states) result += state + '\n';
            states.clear();
            dumping = false;
        } else if (dumping) {
            const auto first = line.find('=') + 1;
            const auto nonZero = line.find_first_not_of('0', first);
            states.push_back(line.substr(0, first) +
                             (nonZero == std::string::npos ? "0" : line.substr(nonZero)));
            continue;
        }
        result += line + '\n';
    }
    return result;
}

std::string fileBytes(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    require(static_cast<bool>(in), "Cannot open " + path.string());
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

struct EventModelTrace {
    fs::path directory;
    std::ofstream inputs, expected;
    Inputs values;
    std::size_t ticks = 0;

    explicit EventModelTrace(std::string_view name) {
        if (!eventModelWork.empty()) {
            directory = eventModelWork / name;
            fs::create_directories(directory);
            inputs.open(directory / "inputs.txt");
            expected.open(directory / "expected.txt");
            require(inputs.good() && expected.good(), "Could not open event model trace");
        }
    }

    void record(const Graph& graph, const Inputs& step, const Observation& result,
                const std::vector<ScheduleInterpreter::RoundActivity>& rounds, std::string_view extra = {}) {
        if (directory.empty()) return;
        for (const auto& [name, value] : step) values[name] = value;
        inputs << ticks;
        for (const auto& port : graph.inputPorts()) inputs << ' ' << values[std::string(port.name)];
        inputs << '\n';
        expected << "@eval " << ticks++ << '\n'
                 << grhsim_test::effectsText(graph, result.effects, true)
                 << "@eval-counts 1 1 " << (rounds.size() >= 2) << '\n'
                 << "@rounds " << rounds.size() << '\n';
        std::size_t executions = 0;
        for (const auto& round : rounds) executions += round.executions;
        expected << "@compute " << executions << '\n' << extra;
        for (const auto& [name, bits] : result.outputs)
            expected << "@output " << name << '=' << grhsim_test::bitsHex(bits) << '\n';
        expected << "@state\n";
        for (const auto& [name, bits] : result.states)
            expected << name << '=' << grhsim_test::bitsHex(bits) << '\n';
        expected << "@end\n";
    }

    void run(Design& design, const staged::Schedule& schedule, bool disk,
             const EventModelOptions& options = {}, const PlanInspection& inspect = {}) {
        if (directory.empty()) return;
        inputs.close();
        expected.close();
        require(inputs.good() && expected.good(), "Could not write event model trace");
        auto& graph = *design.findGraph("top");
        SessionStore session;
        auto model = directory / "model";
        if (disk) {
            staged::publishSchedule(graph, schedule);
            const auto checkpoint = directory / "partition.json";
            simplify::writeCheckpoint(design, {"top"}, checkpoint);
            auto candidate = LoadJson().loadFile(checkpoint);
            emitEventModel(candidate, session, model, options, inspect);
        } else {
            const auto key = staged::scheduleSessionKey(graph);
            session.emplace(key, std::make_unique<SessionSlotValue<staged::SessionSchedule>>(
                staged::SessionSchedule{design.instanceId(), graph.id(), design.revision(), schedule, true}));
            emitEventModel(design, session, model, options, inspect);
        }
        grhsim_test::writeHarness(graph, directory,
                                 options.observeExecution, options.observeExecution, false, false, false,
                                 options.observeExecution, options.inspectInternals);
        const auto quote = [](const fs::path& path) { return shellArgument(path.string()); };
        const auto flags = " CXX=clang++ CXXFLAGS='-std=c++20 -O0 -Wno-psabi'";
        const auto make = "make --no-print-directory -s -C ";
        const auto log = " >" + quote(directory / "build.log") + " 2>&1";
        require(std::system((make + quote(model) + flags + log).c_str()) == 0,
                "Model build failed: " + directory.string());
        const auto args = " GRHSIM_TEST_MODEL_DIR=" + quote(model) +
                          " GRHSIM_TEST_MODEL_ARCHIVE=" + quote(model / "libgrhsim_top.a") +
                          " GRHSIM_TEST_DRIVER=" + quote(directory / "driver") +
                          " GRHSIM_TEST_CXX=clang++ GRHSIM_TEST_CXXFLAGS='-std=c++20 -O0 -Wno-psabi'";
        const auto driverMake = make + quote(eventModelRepository) + args;
        require(std::system((driverMake + " _grhsim_reference_driver >>" + quote(directory / "build.log") +
                             " 2>&1").c_str()) == 0, "Driver build failed: " + directory.string());
        require(std::system((driverMake + " _grhsim_reference_eval >" + quote(directory / "actual.txt") +
                             " 2>" + quote(directory / "simulate.log")).c_str()) == 0,
                "Model execution failed: " + directory.string());
        if (options.observeExecution) {
            const auto actual = traceText(directory / "actual.txt");
            std::ofstream(directory / "normalized.txt") << actual;
            require(actual == traceText(directory / "expected.txt"), "Model trace mismatch: " + directory.string());
        } else {
            require(fileBytes(directory / "actual.txt") == fileBytes(directory / "expected.txt"),
                    "Model output bytes differ: " + directory.string());
        }
        std::cout << "PASS generated " << directory.filename().string() << " ticks=" << ticks << '\n';
    }
};

struct EventTwoLayerFixture {
    Design design;
    Graph& graph = design.createGraph("top");

    EventTwoLayerFixture() { design.markAsTop("top"); }

    ValueId phaseRead(std::string_view target, std::string_view name, const LogicalType& type) {
        const auto value = graph.createTemporaryValue(type);
        const auto operation = op(graph, grh::op::registerReadPort, name, {}, {value});
        graph.setAttr(operation, "regSymbol", std::string(target));
        // Preserve independent reads through stage-one CSE.
        graph.addDeclaredSymbol(graph.operationSymbol(operation));
        return value;
    }

    staged::Schedule partition(const std::function<void(Graph&)>& afterSimplify = {}) {
        if (!eventModelWork.empty()) {
            SessionStore session;
            runEventPass(design, session, "grhsim-simplify-two-state");
        }
        simplifyGraph(graph);
        if (afterSimplify) afterSimplify(graph);
        return scheduleNormalizedGraph();
    }

    staged::Schedule scheduleNormalizedGraph(bool contract = false, std::ostream* ownership = nullptr,
                                              std::size_t capacity = 1) {
        staged::Schedule schedule;
        schedule.capacity = capacity;
        schedule.partitionMode = staged::PartitionMode::EventTwoLayer;
        schedule.eventContract = contract;
        schedule.cones = staged::classifyCones(graph, 1, false, {}, true);
        staged::coarsenGraph(graph, schedule, 1);
        staged::partitionGraph(graph, schedule, 1, nullptr, {}, ownership);
        const auto verification = staged::verifyScheduleEvents(graph, schedule);
        require(verification.diagnostics.empty(),
                verification.diagnostics.empty() ? "" : verification.diagnostics.front());
        return schedule;
    }
};

struct ExpectedEventRound {
    std::optional<std::size_t> executions;
    bool eventSampled;
    bool hasEvent;
    bool again = false;
    bool needEvent = false;
};

class EventTwoLayerTrace {
public:
    EventTwoLayerTrace(std::string_view name, const EventTwoLayerFixture& fixture, const staged::Schedule& schedule)
        : oracle(fixture.graph, probes(fixture.graph), nullptr, true, &fixture.design),
          interpreter(fixture.design, fixture.graph, schedule, probes(fixture.graph)),
          name_(name), schedule_(schedule), model_(name), graph_(fixture.graph) {}

    void checkModel(EventTwoLayerFixture& fixture, bool disk = false, const EventModelOptions& options = {}) {
        model_.run(fixture.design, schedule_, disk, options);
    }

    Observation check(const Inputs& inputs, std::initializer_list<ExpectedEventRound> expectedRounds) {
        const auto context = name_ + " eval " + std::to_string(step_++);
        const auto expected = oracle.eval(inputs);
        const auto actual = interpreter.eval(inputs);
        const auto& rounds = interpreter.roundActivity();
        std::cout << context << " rounds=" << rounds.size();
        for (const auto& round : rounds) {
            std::cout << " [executed=" << round.executions << " inactive=" << round.skippedInactive
                      << " event-miss=" << round.skippedEvent << " sampled=" << round.eventSampled
                      << " fired=" << round.hasEvent << " again=" << round.again
                      << " need-event=" << round.needEvent << ']';
        }
        std::cout << " effects=" << actual.effects.size() << '\n';
        require(expected.states == actual.states, context + " states" + mismatch(expected.states, actual.states));
        require(expected.outputs == actual.outputs, context + " outputs" + mismatch(expected.outputs, actual.outputs));
        if (expected.effects != actual.effects) {
            std::string detail;
            for (const auto& effect : expected.effects) detail += " expected(" + effect + ")";
            for (const auto& effect : actual.effects) detail += " actual(" + effect + ")";
            throw std::runtime_error(context + " effects" + detail);
        }
        require(rounds.size() == expectedRounds.size(), context + " round count");
        std::size_t index = 0;
        for (const auto& expectedRound : expectedRounds) {
            const auto& round = rounds[index++];
            const auto roundContext = context + " round " + std::to_string(index - 1);
            require(round.executions + round.skippedInactive + round.skippedEvent == schedule_.compute.size(),
                    roundContext + " did not account for every Compute box");
            if (expectedRound.executions)
                require(round.executions == *expectedRound.executions, roundContext + " execution count expected " +
                        std::to_string(*expectedRound.executions) + ", got " + std::to_string(round.executions));
            require(round.eventSampled == expectedRound.eventSampled && round.hasEvent == expectedRound.hasEvent,
                    roundContext + " Event phase");
            require(round.again == expectedRound.again && round.needEvent == expectedRound.needEvent,
                    roundContext + " continuation flags");
        }
        model_.record(graph_, inputs, actual, rounds);
        return actual;
    }

    std::size_t executions(staged::EventKind kind) const {
        std::size_t count = 0;
        for (const auto node : schedule_.compute)
            if (schedule_.nodes.at(node).snEvent->kind == kind) count += interpreter.executions(node);
        return count;
    }

    Oracle oracle;
    ScheduleInterpreter interpreter;

private:
    std::string name_;
    const staged::Schedule& schedule_;
    std::size_t step_ = 0;
    EventModelTrace model_;
    const Graph& graph_;
};

void expectNumber(const std::map<std::string, std::string>& values, const std::string& name, uint64_t expected) {
    const auto& value = values.at(name);
    require(slang::SVInt::fromString(value).as<uint64_t>() == expected,
            name + " expected " + std::to_string(expected) + ", got " + value);
}

const staged::Node& computeNodeFor(const staged::Schedule& schedule, OperationId operation) {
    const auto node = std::ranges::find_if(schedule.nodes, [&](const auto& candidate) {
        return std::ranges::find(candidate.members, operation) != candidate.members.end();
    });
    require(node != schedule.nodes.end(), "Expected a Compute box for the operation");
    return *node;
}

bool publishesToOutput(const staged::Schedule& schedule, ValueId value) {
    const auto boundary = std::ranges::find(schedule.boundaries, value, &staged::Boundary::value);
    return boundary != schedule.boundaries.end() && boundary->output;
}

void testEventTwoLayerCounter(bool sharedOutput) {
    EventTwoLayerFixture fixture;
    auto& graph = fixture.graph;
    const auto clk = input(graph, "clk");
    const auto always = constant(graph, "always_enabled", 1, "1'b1");
    const auto one = constant(graph, "increment", 8, "8'h01");
    state(graph, "count", logic(8), "8'h00");
    const auto count = read(graph, "count", logic(8));
    const auto next = graph.createTemporaryValue(logic(8));
    op(graph, grh::op::add, "increment_count", {count, one}, {next});
    write(graph, "tick", "count", 0, {always, next, clk});

    const auto visibleCount = sharedOutput ? count : fixture.phaseRead("count", "count_output_read", logic(8));
    const auto inverted = graph.createTemporaryValue(logic(8));
    op(graph, grh::op::bitNot, "invert_count", {visibleCount}, {inverted});
    graph.bindOutputPort("out", inverted);
    if (sharedOutput) graph.bindOutputPort("count", count);

    const auto dormant = graph.createValue(graph.internSymbol("dormant_value"), logic());
    const auto dormantOp = op(graph, grh::op::bitNot, "dormant_op", {clk}, {dormant});
    graph.addDeclaredSymbol(graph.operationSymbol(dormantOp));
    const auto schedule = fixture.partition();
    const auto unit = std::ranges::find(schedule.units, dormantOp);
    require(unit != schedule.units.end() && schedule.semanticOwners.at(unit - schedule.units.begin()) ==
            staged::noSemanticOwner, "Counter must retain the dormant operation without a Compute owner");
    require(schedule.compute.size() == 1 && schedule.nodes.front().snEvent->kind == staged::EventKind::Gate,
            "Counter must use one clock-domain Compute box");
    if (sharedOutput) {
        require(computeNodeFor(schedule, graph.valueDef(count)).snEvent->kind == staged::EventKind::Gate,
                "A state read shared with Output must remain in its Compute event domain");
        require(std::ranges::find(schedule.cones.output, graph.valueDef(count)) != schedule.cones.output.end() &&
                !publishesToOutput(schedule, count), "The counter must read its register again in Output");
    }

    EventTwoLayerTrace trace(sharedOutput ? "shared-scalar-read" : "counter", fixture, schedule);
    expectNumber(trace.check({{"clk", 0}}, {{0, true, false}}).outputs, "out", 0xff);
    const auto& initialSample = trace.interpreter.roundActivity().front().eventSampleSources;
    require(initialSample.size() == 1 && initialSample.front().kind == ScheduleInterpreter::TriggerKind::Initial,
            "Counter must sample Event on its first eval with unchanged inputs");
    const auto rise = trace.check({{"clk", 1}}, {{1, true, true}});
    expectNumber(rise.outputs, "out", 0xfe);
    if (sharedOutput) expectNumber(rise.outputs, "count", 1);
    const auto& inputSample = trace.interpreter.roundActivity().front().eventSampleSources;
    require(inputSample.size() == 1 && inputSample.front().kind == ScheduleInterpreter::TriggerKind::Input &&
            inputSample.front().value == clk, "The changed clock input must request Event sampling");
    expectNumber(trace.check({{"clk", 0}}, {{0, true, false}}).outputs, "out", 0xfe);
    require(trace.interpreter.roundActivity().front().skippedEvent == 1,
            "Counter feedback must keep the clock-domain box active across the falling edge");
    expectNumber(trace.check({{"clk", 1}}, {{1, true, true}}).outputs, "out", 0xfd);

    bool rejected = false;
    try {
        ScheduleInterpreter badProbe(fixture.design, graph, schedule, {"dormant_value"});
        badProbe.eval({{"clk", 0}});
    } catch (const std::runtime_error& error) {
        const std::string_view message(error.what());
        rejected = message.find("reads empty-demand operation") != std::string_view::npos &&
                   message.find("dormant_value") != std::string_view::npos &&
                   message.find("dormant_op") != std::string_view::npos;
        if (!rejected) throw;
    }
    require(rejected, "Counter probe must diagnose the dormant value's missing owner");
    trace.checkModel(fixture);
}

void testEventTwoLayerSharedArrayRead() {
    EventTwoLayerFixture fixture;
    auto& graph = fixture.graph;
    const auto clk = input(graph, "clk");
    const auto advance = input(graph, "advance");
    const auto offset = input(graph, "offset");
    const auto enabled = constant(graph, "always_enabled", 1, "1'b1");
    const auto one = constant(graph, "increment", 8, "8'h01");
    state(graph, "cursor", logic(), "1'b0");
    state(graph, "bank", logic(16, {2}), "16'h0903");
    const auto cursor = read(graph, "cursor", logic());
    const auto address = graph.createTemporaryValue(logic());
    op(graph, grh::op::bitXor, "dynamic_address", {cursor, offset}, {address});
    const auto selected = read(graph, "bank", logic(8), false, {address});
    const auto nextElement = graph.createTemporaryValue(logic(8));
    op(graph, grh::op::add, "increment_element", {selected, one}, {nextElement});
    write(graph, "write_element", "bank", 0, {enabled, address, nextElement, clk}, grh::op::registerWriteArrayPort);
    const auto nextCursor = graph.createTemporaryValue(logic());
    op(graph, grh::op::bitXor, "advance_cursor", {cursor, advance}, {nextCursor});
    write(graph, "write_cursor", "cursor", 0, {enabled, nextCursor, clk});
    graph.bindOutputPort("selected", selected);

    const auto schedule = fixture.partition();
    const auto reader = graph.valueDef(selected);
    const auto addressProducer = graph.valueDef(graph.opOperands(reader).front());
    require(graph.opKind(reader) == grh::op::registerReadArrayPort && addressProducer,
            "The shared array fixture must retain an indexed read with a derived address");
    for (const auto operation : {graph.valueDef(cursor), addressProducer, reader}) {
        require(std::ranges::find(schedule.cones.output, operation) != schedule.cones.output.end() &&
                computeNodeFor(schedule, operation).snEvent->kind == staged::EventKind::Gate,
                "Output must recompute the shared array read and its address cone");
    }
    require(!publishesToOutput(schedule, selected) && !publishesToOutput(schedule, address),
            "Output must use its local array read and address values");

    EventTwoLayerTrace trace("shared-array-read", fixture, schedule);
    expectNumber(trace.check({{"clk", 0}}, {{0, true, false}}).outputs, "selected", 3);
    expectNumber(trace.check({{"clk", 1}}, {{4, true, true}}).outputs, "selected", 4);
    expectNumber(trace.check({{"clk", 0}}, {{0, true, false}}).outputs, "selected", 4);
    const auto advanceRise = trace.check({{"clk", 1}, {"advance", 1}}, {{2, true, true}});
    expectNumber(advanceRise.states, "bank", 0x0905);
    expectNumber(advanceRise.states, "cursor", 1);
    expectNumber(advanceRise.outputs, "selected", 9);
    expectNumber(trace.check({{"clk", 0}, {"offset", 1}}, {{0, true, false}}).outputs, "selected", 5);
    expectNumber(trace.check({{"clk", 1}, {"advance", 0}}, {{3, true, true}}).outputs, "selected", 6);
    trace.checkModel(fixture);
}

void testEventTwoLayerOutputSample() {
    EventTwoLayerFixture fixture;
    auto& graph = fixture.graph;
    const auto clk = input(graph, "clk");
    const auto enabled = constant(graph, "always_enabled", 1, "1'b1");
    const auto one = constant(graph, "sample_bias", 64, "64'h01");
    const auto sampled = graph.createTemporaryValue(logic(64));
    const auto sample = op(graph, grh::op::systemFunction, "sample_time", {}, {sampled});
    graph.setAttr(sample, "name", std::string("time"));
    const auto biased = graph.createTemporaryValue(logic(64));
    op(graph, grh::op::add, "bias_sample", {sampled, one}, {biased});
    state(graph, "captured", logic(64), "64'h00");
    write(graph, "capture_sample", "captured", 0, {enabled, biased, clk});
    graph.bindOutputPort("sampled", sampled);
    graph.bindOutputPort("biased", biased);

    const auto schedule = fixture.partition();
    for (const auto value : {sampled, biased}) {
        const auto producer = graph.valueDef(value);
        require(computeNodeFor(schedule, producer).snEvent->kind == staged::EventKind::Top &&
                publishesToOutput(schedule, value), "A sample and its shared derived value must be published");
    }

    EventTwoLayerTrace trace("output-sample", fixture, schedule);
    const auto check = [&](const Inputs& inputs, std::size_t executions, bool edge, uint64_t time, uint64_t captured) {
        const auto observation = trace.check(inputs, {{executions, true, edge}});
        expectNumber(observation.states, "captured", captured);
        expectNumber(observation.outputs, "sampled", time);
        expectNumber(observation.outputs, "biased", time + 1);
        require(observation.effects == std::vector<std::string>{"sample_time:"},
                "An Output publication must reuse the sample taken once in Compute");
    };
    check({{"clk", 0}}, 2, false, 1, 0);
    check({{"clk", 1}}, 3, true, 2, 3);
    check({{"clk", 0}}, 2, false, 3, 3);
    check({{"clk", 1}}, 3, true, 4, 5);
    trace.checkModel(fixture);
}

void testEventTwoLayerOutputCallResult() {
    EventTwoLayerFixture fixture;
    auto& graph = fixture.graph;
    const auto clk = input(graph, "clk");
    const auto enable = input(graph, "enable");
    const auto data = input(graph, "data", 8);
    const auto enabled = constant(graph, "always_enabled", 1, "1'b1");
    const auto foreign = op(graph, grh::op::dpicImport, "foreign");
    graph.setAttr(foreign, "argsName", std::vector<std::string>{"data"});
    graph.setAttr(foreign, "argsDirection", std::vector<std::string>{"input"});
    graph.setAttr(foreign, "argsWidth", std::vector<int64_t>{8});
    graph.setAttr(foreign, "argsSigned", std::vector<bool>{false});
    graph.setAttr(foreign, "hasReturn", true);
    graph.setAttr(foreign, "returnWidth", int64_t{8});
    const auto result = graph.createTemporaryValue(logic(8));
    const auto call = op(graph, grh::op::dpicCall, "event_call", {enable, data, clk}, {result});
    graph.setAttr(call, "targetImportSymbol", std::string("foreign"));
    graph.setAttr(call, "eventEdge", std::vector<std::string>{"posedge"});
    const auto inverted = graph.createTemporaryValue(logic(8));
    op(graph, grh::op::bitNot, "invert_result", {result}, {inverted});
    state(graph, "captured", logic(8), "8'h00");
    write(graph, "capture_result", "captured", 0, {enabled, inverted, clk});
    graph.bindOutputPort("held", result);
    graph.bindOutputPort("inverted", inverted);

    const auto schedule = fixture.partition();
    require(computeNodeFor(schedule, graph.valueDef(result)).snEvent->kind == staged::EventKind::Gate &&
            computeNodeFor(schedule, graph.valueDef(inverted)).snEvent->kind == staged::EventKind::Top,
            "The call keeps its own edge while its pure Output producer inherits all-event demand");
    require(publishesToOutput(schedule, result) && publishesToOutput(schedule, inverted),
            "Output must use the held result and the published value derived from it");

    EventTwoLayerTrace trace("output-call-result", fixture, schedule);
    const auto initial = trace.check({{"clk", 0}, {"enable", 1}, {"data", 11}}, {{1, true, false}});
    expectNumber(initial.outputs, "held", 0);
    expectNumber(initial.outputs, "inverted", 255);
    require(initial.effects.empty(), "The call must wait for its edge");
    const auto firstRise = trace.check({{"clk", 1}}, {{3, true, true}});
    expectNumber(firstRise.outputs, "held", 190);
    expectNumber(firstRise.states, "captured", 65);
    require(firstRise.effects.size() == 1, "The call must execute once on the rising edge");
    const auto fall = trace.check({{"clk", 0}, {"data", 73}}, {{0, true, false}});
    expectNumber(fall.outputs, "held", 190);
    expectNumber(fall.outputs, "inverted", 65);
    require(fall.effects.empty(), "Output demand must not call DPI again between edges");
    const auto secondRise = trace.check({{"clk", 1}}, {{3, true, true}});
    expectNumber(secondRise.outputs, "held", 252);
    expectNumber(secondRise.states, "captured", 3);
    require(secondRise.effects.size() == 1, "The next edge must publish a new held result");
    trace.checkModel(fixture);
}

void testEventTwoLayerSharedDelayedDisplay() {
    EventTwoLayerFixture fixture;
    auto& graph = fixture.graph;
    const auto clk = input(graph, "clk");
    const auto show = input(graph, "show");
    const auto enabled = constant(graph, "always_enabled", 1, "1'b1");
    const auto one = constant(graph, "increment", 8, "8'h01");
    state(graph, "count", logic(8), "8'h00");
    const auto count = read(graph, "count", logic(8));
    const auto next = graph.createTemporaryValue(logic(8));
    op(graph, grh::op::add, "increment_count", {count, one}, {next});
    write(graph, "tick", "count", 0, {enabled, next, clk});
    const auto complemented = graph.createTemporaryValue(logic(8));
    op(graph, grh::op::bitNot, "complement_count", {count}, {complemented});
    const auto strobe = op(graph, grh::op::systemTask, "delayed_display", {show, count, complemented, clk});
    graph.setAttr(strobe, "name", std::string("strobe"));
    graph.setAttr(strobe, "eventEdge", std::vector<std::string>{"posedge"});

    const auto schedule = fixture.partition();
    for (const auto value : {count, complemented}) {
        require(std::ranges::find(schedule.cones.output, graph.valueDef(value)) != schedule.cones.output.end() &&
                !publishesToOutput(schedule, value), "Delayed display arguments must be evaluated in Output");
    }
    require(computeNodeFor(schedule, graph.valueDef(count)).snEvent->kind == staged::EventKind::Gate,
            "The delayed display must leave the shared read in its Compute event domain");

    EventTwoLayerTrace trace("shared-delayed-display", fixture, schedule);
    require(trace.check({{"clk", 0}, {"show", 1}}, {{0, true, false}}).effects.empty(),
            "Initializing Event must not queue the delayed display");
    const auto checkRise = [&](uint64_t countAfterWrite) {
        const auto rise = trace.check({{"clk", 1}}, {{2, true, true}});
        expectNumber(rise.states, "count", countAfterWrite);
        const auto inverted = slang::SVInt(8, 0xff ^ countAfterWrite, false).toString(slang::LiteralBase::Hex, true, 8);
        require(rise.effects == std::vector<std::string>{"delayed_display:" + rise.states.at("count") + "," +
                inverted + ","},
                "Delayed arguments must see the post-write count");
    };
    checkRise(1);
    require(trace.check({{"clk", 0}}, {{0, true, false}}).effects.empty(),
            "A falling edge must not queue the delayed display");
    checkRise(2);
    trace.checkModel(fixture);
}

void testEventTwoLayerInputCapture() {
    EventTwoLayerFixture fixture;
    auto& graph = fixture.graph;
    const auto clk = input(graph, "clk");
    const auto capture = input(graph, "capture");
    const auto data = input(graph, "data", 8);
    const auto one = constant(graph, "latch_enable", 1, "1'b1");
    const auto mask = constant(graph, "latch_mask", 8, "8'hff");
    state(graph, "captured", logic(8), "8'h00");
    state(graph, "transparent", logic(8), "8'h00", true);
    const auto invert = graph.createTemporaryValue(logic(8));
    op(graph, grh::op::bitNot, "invert_data", {data}, {invert});
    write(graph, "capture_write", "captured", 0, {capture, invert, clk});
    write(graph, "transparent_write", "transparent", 0, {one, data, mask}, grh::op::latchWritePort);
    graph.bindOutputPort("out", read(graph, "transparent", logic(8), true));

    const auto schedule = fixture.partition();
    EventTwoLayerTrace trace("input-capture", fixture, schedule);
    trace.check({{"capture", 1}}, {{std::nullopt, true, false}});
    const auto rise = trace.check({{"clk", 1}, {"data", 0x3a}}, {{std::nullopt, true, true}});
    expectNumber(rise.states, "captured", 0xc5);
    expectNumber(rise.outputs, "out", 0x3a);
    const auto gateExecutions = trace.executions(staged::EventKind::Gate);
    const auto topExecutions = trace.executions(staged::EventKind::Top);
    const auto inputOnly = trace.check({{"data", 0x47}}, {{std::nullopt, false, false}});
    require(trace.executions(staged::EventKind::Gate) == gateExecutions &&
            trace.executions(staged::EventKind::Top) > topExecutions &&
            trace.interpreter.roundActivity().front().skippedEvent > 0,
            "Input-only eval must execute the all-event path and leave clock-domain work pending");
    expectNumber(inputOnly.states, "captured", 0xc5);
    expectNumber(inputOnly.outputs, "out", 0x47);
    trace.check({{"clk", 0}}, {{0, true, false}});
    expectNumber(trace.check({{"clk", 1}}, {{1, true, true}}).states, "captured", 0xb8);
    trace.checkModel(fixture);
}

void testEventTwoLayerDerivedClock() {
    EventTwoLayerFixture fixture;
    auto& graph = fixture.graph;
    const auto clk = input(graph, "clk");
    const auto enable = input(graph, "enable");
    state(graph, "divider", logic(), "1'b0");
    state(graph, "secondary", logic(), "1'b0");
    const auto divide = graph.createTemporaryValue(logic());
    op(graph, grh::op::bitNot, "toggle_divider", {read(graph, "divider", logic())}, {divide});
    write(graph, "write_divider", "divider", 0, {enable, divide, clk});
    const auto derived = fixture.phaseRead("divider", "derived_clock_read", logic());
    const auto toggle = graph.createTemporaryValue(logic());
    op(graph, grh::op::bitNot, "toggle_secondary", {read(graph, "secondary", logic())}, {toggle});
    write(graph, "write_secondary", "secondary", 0, {enable, toggle, derived});
    graph.bindOutputPort("out", fixture.phaseRead("secondary", "secondary_output_read", logic()));

    const auto schedule = fixture.partition();
    EventTwoLayerTrace trace("derived-clock", fixture, schedule);
    trace.check({{"enable", 1}}, {{0, true, false}});
    const auto first = trace.check({{"clk", 1}}, {{1, true, true, false, true}, {1, true, true}});
    expectNumber(first.states, "divider", 1);
    expectNumber(first.outputs, "out", 1);
    const auto& reasons = trace.interpreter.roundActivity().front().needEventSources;
    require(reasons.size() == 1 && reasons.front().kind == ScheduleInterpreter::TriggerKind::StateReader &&
            reasons.front().operation == graph.findOperation("divider") && !reasons.front().fromNba,
            "Derived clock must continue because Compute changed the Event phase's divider state");
    trace.check({{"clk", 0}}, {{0, true, false}});
    const auto second = trace.check({{"clk", 1}}, {{1, true, true, false, true}, {0, true, false}});
    expectNumber(second.states, "divider", 0);
    expectNumber(second.outputs, "out", 1);
    trace.check({{"clk", 0}}, {{0, true, false}});
    expectNumber(trace.check({{"clk", 1}}, {{1, true, true, false, true}, {1, true, true}}).outputs, "out", 0);
    // Put the state read and the derived detector in distinct Event scopes.
    trace.checkModel(fixture, false, {.maxFunctionOps = 1});
}

void testEventTwoLayerLatchFeedback() {
    EventTwoLayerFixture fixture;
    auto& graph = fixture.graph;
    const auto clk = input(graph, "clk");
    const auto enable = input(graph, "enable");
    const auto data = input(graph, "data", 8);
    const auto one = constant(graph, "latch_enable", 1, "1'b1");
    const auto mask = constant(graph, "latch_mask", 8, "8'hff");
    state(graph, "q", logic(8), "8'h00");
    state(graph, "latched", logic(8), "8'h00", true);
    write(graph, "write_q", "q", 0, {enable, data, clk});
    const auto q = read(graph, "q", logic(8));
    write(graph, "write_latched", "latched", 0, {one, q, mask}, grh::op::latchWritePort);
    const auto latched = read(graph, "latched", logic(8), true);
    graph.bindOutputPort("out", latched);
    const auto strobe = op(graph, grh::op::systemTask, "latch_strobe", {enable, latched, clk});
    graph.setAttr(strobe, "name", std::string("strobe"));
    graph.setAttr(strobe, "eventEdge", std::vector<std::string>{"posedge"});
    const auto time = graph.createTemporaryValue(logic(64));
    graph.setAttr(op(graph, grh::op::systemFunction, "sample_time", {}, {time}), "name", std::string("time"));
    graph.bindOutputPort("sample", time);

    const auto schedule = fixture.partition();
    EventTwoLayerTrace trace("latch-feedback", fixture, schedule);
    expectNumber(trace.check({{"enable", 1}}, {{std::nullopt, true, false}}).outputs, "sample", 1);
    const auto rise = trace.check({{"clk", 1}, {"data", 42}},
                                  {{std::nullopt, true, true, true}, {std::nullopt, false, false}});
    expectNumber(rise.states, "q", 42);
    expectNumber(rise.outputs, "out", 42);
    expectNumber(rise.outputs, "sample", 2);
    require(rise.effects == std::vector<std::string>{"sample_time:", "latch_strobe:" + rise.outputs.at("out") + ","},
            "A two-round eval must sample time once and report the strobe after convergence");
    const auto& reasons = trace.interpreter.roundActivity().front().againSources;
    require(reasons.size() == 1 && reasons.front().kind == ScheduleInterpreter::TriggerKind::StateReader &&
            reasons.front().operation == graph.findOperation("q") && !reasons.front().fromNba,
            "Latch must continue because Compute changed the register read by an earlier all-event box");
    expectNumber(trace.check({{"clk", 0}}, {{1, true, false}}).outputs, "sample", 3);
    const auto nextRise = trace.check({{"clk", 1}, {"data", 7}},
                                      {{std::nullopt, true, true, true}, {std::nullopt, false, false}});
    expectNumber(nextRise.outputs, "out", 7);
    expectNumber(nextRise.outputs, "sample", 4);
    trace.checkModel(fixture);
}

void testEventTwoLayerCallReactivate() {
    EventTwoLayerFixture fixture;
    auto& graph = fixture.graph;
    const auto clk = input(graph, "clk");
    const auto en = input(graph, "en");
    const auto data = input(graph, "data", 8);
    const auto display = op(graph, grh::op::systemTask, "event_display", {en, data, clk});
    graph.setAttr(display, "name", std::string("display"));
    graph.setAttr(display, "eventEdge", std::vector<std::string>{"posedge"});
    graph.bindOutputPort("out", data);

    const auto schedule = fixture.partition();
    require(schedule.compute.size() == 1, "Call must have its own clock-domain Compute box");
    EventTwoLayerTrace trace("call-reactivate", fixture, schedule);
    trace.check({{"en", 1}, {"data", 42}}, {{0, true, false}});
    for (int tick = 0; tick < 2; ++tick) {
        require(trace.check({{"clk", 1}}, {{1, true, true}}).effects.size() == 1,
                "Enabled call must take effect once per rising edge");
        trace.check({{"clk", 0}}, {{0, true, false}});
    }
    require(trace.check({{"clk", 1}, {"en", 0}}, {{1, true, true}}).effects.empty(),
            "Call must have no effect when its guard first becomes false");
    trace.check({{"clk", 0}}, {{0, true, false}});
    require(trace.check({{"clk", 1}}, {{0, true, true}}).effects.empty() &&
            trace.interpreter.roundActivity().front().skippedInactive == 1,
            "The next rising edge must skip the still-disabled call as inactive");
    trace.check({{"clk", 0}}, {{0, true, false}});
    trace.check({{"en", 1}}, {{0, false, false}});
    require(trace.check({{"clk", 1}}, {{1, true, true}}).effects.size() == 1,
            "Changing the guard must reactivate the call for the next rising edge");
    trace.checkModel(fixture);
}

void testEventTwoLayerAsyncReset() {
    EventTwoLayerFixture fixture;
    auto& graph = fixture.graph;
    const auto clk = input(graph, "clk");
    const auto reset = input(graph, "reset");
    const auto enable = input(graph, "enable");
    const auto data = input(graph, "data", 8);
    const auto zero = constant(graph, "reset_value", 8, "8'h00");
    const auto next = graph.createTemporaryValue(logic(8));
    op(graph, grh::op::mux, "reset_mux", {reset, zero, data}, {next});
    state(graph, "q", logic(8), "8'h00");
    write(graph, "write_q", "q", 0, {enable, next, clk, reset}, grh::op::registerWritePort, {"posedge", "posedge"});
    graph.bindOutputPort("out", read(graph, "q", logic(8)));

    const auto schedule = fixture.partition();
    require(schedule.compute.size() == 1 && schedule.nodes.front().snEvent->detectors.size() == 2,
            "Async-reset box must subscribe to both clock and reset edges");
    EventTwoLayerTrace trace("async-reset", fixture, schedule);
    trace.check({{"enable", 1}, {"data", 33}}, {{0, true, false}});
    expectNumber(trace.check({{"clk", 1}}, {{1, true, true}}).outputs, "out", 33);
    trace.check({{"clk", 0}}, {{0, true, false}});
    expectNumber(trace.check({{"reset", 1}}, {{1, true, true}}).outputs, "out", 0);
    expectNumber(trace.check({{"clk", 1}, {"data", 58}}, {{1, true, true}}).outputs, "out", 0);
    expectNumber(trace.check({{"reset", 0}}, {{0, true, false}}).outputs, "out", 0);
    trace.check({{"clk", 0}}, {{0, true, false}});
    expectNumber(trace.check({{"clk", 1}}, {{1, true, true}}).outputs, "out", 58);
    trace.checkModel(fixture, false, {.maxFunctionOps = 1});
}

void testEventTwoLayerNbaWake() {
    EventTwoLayerFixture fixture;
    auto& graph = fixture.graph;
    const auto clk = input(graph, "clk");
    const auto lateClk = input(graph, "late_clk");
    const auto enable = input(graph, "enable");
    const auto data = input(graph, "data");
    state(graph, "q", logic(), "1'b0");
    state(graph, "latched", logic(), "1'b0", true);
    write(graph, "early_write", "q", 0, {enable, data, clk});
    const auto toggle = graph.createTemporaryValue(logic());
    op(graph, grh::op::bitNot, "toggle_q", {read(graph, "q", logic())}, {toggle});
    const auto lateWrite = write(graph, "late_write", "q", 1, {enable, toggle, lateClk});
    const auto q = fixture.phaseRead("q", "latch_data_read", logic());
    const auto one = constant(graph, "latch_one", 1, "1'b1");
    write(graph, "write_latched", "latched", 0, {one, q, one}, grh::op::latchWritePort);
    const auto out = read(graph, "latched", logic(), true);
    graph.setValueSymbol(out, graph.internSymbol("latched_output_value"));
    graph.bindOutputPort("out", out);

    const auto schedule = fixture.partition();
    const auto qDeclaration = graph.findOperation("q");
    const auto qState = std::ranges::find(schedule.states, qDeclaration, &staged::State::declaration);
    require(qState != schedule.states.end() && qState->nba == std::vector{lateWrite},
            "Writer ordering cycle must peel the late write to NBA");
    EventTwoLayerTrace trace("nba-wake", fixture, schedule);
    trace.check({{"enable", 1}}, {{std::nullopt, true, false}});
    const auto rise = trace.check({{"late_clk", 1}}, {{1, true, true, true}, {std::nullopt, false, false}});
    expectNumber(rise.states, "q", 1);
    expectNumber(rise.outputs, "out", 1);
    const auto& firstRound = trace.interpreter.roundActivity().front();
    const auto& reasons = firstRound.againSources;
    require(firstRound.nbaChanged && reasons.size() == 1 &&
            reasons.front().kind == ScheduleInterpreter::TriggerKind::StateReader &&
            reasons.front().operation == qDeclaration && reasons.front().fromNba,
            "NBA must request a round when the changed register wakes an all-event box");
    trace.check({{"late_clk", 0}}, {{0, true, false}});
    const auto nextRise = trace.check({{"late_clk", 1}}, {{1, true, true, true}, {std::nullopt, false, false}});
    expectNumber(nextRise.outputs, "out", 0);
    trace.checkModel(fixture, true);
}

void testEventTwoLayerObservablePulse() {
    EventTwoLayerFixture fixture;
    auto& graph = fixture.graph;
    const auto clk = input(graph, "clk");
    const auto one = constant(graph, "one", 1, "1'b1");
    state(graph, "q", logic(), "1'b0");
    write(graph, "set_q", "q", 0, {one, one, clk});
    graph.bindOutputPort("q_out", read(graph, "q", logic()));
    const auto schedule = fixture.partition([](Graph& normalized) {
        const auto detector = std::ranges::find_if(normalized.operations(), [&](auto operation) {
            return normalized.opKind(operation) == wolvrix::lib::dialect::grhsim::op::edgeDetect;
        });
        require(detector != normalized.operations().end(), "Missing pulse detector");
        const auto pulse = normalized.opResults(*detector).front();
        normalized.setValueSymbol(pulse, normalized.internSymbol("pulse_data"));
        normalized.bindOutputPort("pulse", pulse);
        const auto output = normalized.outputPorts().front().value;
        normalized.setValueSymbol(output, normalized.internSymbol("state_data"));
    });
    EventTwoLayerTrace trace("observable-pulse", fixture, schedule);
    expectNumber(trace.check({{"clk", 0}}, {{0, true, false}}).outputs, "pulse", 0);
    const auto rise = trace.check({{"clk", 1}},
                                  {{1, true, true, false, true}, {0, true, false}});
    expectNumber(rise.states, "q", 1);
    expectNumber(rise.outputs, "pulse", 0);
    expectNumber(trace.check({{"clk", 1}}, {{0, false, false}}).outputs, "pulse", 0);
    trace.checkModel(fixture, true);
}

using DecodeKeys = std::array<unsigned, staged::minDecodeRows>;
using DecodeLookup = transform::emit::DecodeShape::Lookup;

struct MixedDecoderFixture : EventTwoLayerFixture {
    static constexpr DecodeKeys offset{3, 4, 5, 6, 7, 8, 9, 10};
    // The contraction and packing fixtures have eight-bit inputs. The
    // 16-bit slot-table endpoint 4099 would alias their first key, 3.
    static constexpr DecodeKeys byteTable{3, 4, 6, 7, 9, 10, 11, 13};
    static_assert(std::ranges::all_of(byteTable, [](unsigned key) { return key <= 0xff; }));
    static constexpr DecodeKeys table{3, 4, 6, 7, 9, 10, 11, 4099};
    static constexpr DecodeKeys hashed{3, 4, 23, 31, 47, 80, 128, 4100};
    // 3 and 5171 collide for all eight multipliers at this table size.
    static constexpr DecodeKeys tree{3, 4, 23, 31, 47, 80, 128, 5171};
    staged::NodeId mixed = staged::noNode;
    staged::NodeId backward = staged::noNode;
    staged::NodeId forward = staged::noNode;

    ValueId compute(OperationKind kind, std::string_view name, int32_t width,
                    std::initializer_list<ValueId> operands) {
        const auto result = graph.createTemporaryValue(logic(width));
        op(graph, kind, name, operands, {result});
        return result;
    }

    std::array<ValueId, staged::minDecodeRows> family(std::string_view name, ValueId index,
                                                      const DecodeKeys& keys) {
        std::array<ValueId, staged::minDecodeRows> rows{};
        const auto width = graph.valueLogicalType(index).width;
        for (std::size_t i = 0; i < keys.size(); ++i) {
            const auto symbol = std::string(name) + "_" + std::to_string(i);
            const auto key = constant(graph, symbol + "_key", width,
                                      std::to_string(width) + "'d" + std::to_string(keys[i]));
            rows[i] = compute(grh::op::eq, symbol, 1, {index, key});
        }
        return rows;
    }

    explicit MixedDecoderFixture(const DecodeKeys& second) {
        const auto key = input(graph, "key", 8);
        const auto secondKey = input(graph, "second_key", 16);
        const auto enable = input(graph, "enable");
        const auto show = input(graph, "show");
        const auto mirrorEnable = input(graph, "mirror_enable");
        const auto directEnable = input(graph, "direct_enable");
        const auto fullMask = input(graph, "write_mask", 16);
        const auto one = constant(graph, "one", 1, "1'b1");
        const auto zeros = constant(graph, "zeros", 15, "15'd0");
        state(graph, "seed", logic(8), "8'h01");
        const auto seed = read(graph, "seed", logic(8));
        const auto firstIndex = compute(grh::op::bitXor, "first_index", 8, {key, seed});
        const auto first = family("first", firstIndex, offset);
        const auto adjustment = compute(grh::op::concat, "second_adjustment", 16, {zeros, first[0]});
        const auto secondIndex = compute(grh::op::bitXor, "second_index", 16, {secondKey, adjustment});
        const auto next = family("second", secondIndex, second);
        const auto rowMask = graph.createTemporaryValue(logic(16));
        const auto pack = op(graph, grh::op::concat, "pack_decoder_rows", {}, {rowMask});
        for (const auto& rows : {first, next})
            for (const auto row : rows) graph.addOperand(pack, row);
        const auto selected = compute(grh::op::bitOr, "guard_selection", 1, {first[0], first[1]});
        const auto guard = compute(grh::op::bitAnd, "write_guard", 1, {enable, selected});

        state(graph, "held", logic(16), "16'h0000", true);
        state(graph, "mirrored", logic(16), "16'h0000", true);
        state(graph, "packed", logic(16), "16'h0000", true);
        state(graph, "direct", logic(), "1'b0", true);
        write(graph, "write_held", "held", 0, {guard, rowMask, fullMask}, grh::op::latchWritePort);
        write(graph, "write_mirrored", "mirrored", 0, {mirrorEnable, read(graph, "held", logic(16), true), fullMask},
              grh::op::latchWritePort);
        write(graph, "write_packed", "packed", 0, {one, rowMask, fullMask}, grh::op::latchWritePort);
        write(graph, "write_direct", "direct", 0, {directEnable, first[0], one}, grh::op::latchWritePort);
        const auto bind = [&](std::string_view name, ValueId value) {
            graph.setValueSymbol(value, graph.internSymbol(name));
            graph.bindOutputPort(name, value);
        };
        bind("backward_out", read(graph, "mirrored", logic(16), true));
        bind("packed_out", read(graph, "packed", logic(16), true));
        bind("direct_out", read(graph, "direct", logic(), true));
        const auto call = op(graph, grh::op::systemTask, "display_packed", {show, rowMask});
        graph.setAttr(call, "name", std::string("display"));
    }

    staged::Schedule mixedSchedule() {
        SessionStore session;
        runEventPass(design, session, "grhsim-simplify-two-state");
        // The hand fixture intentionally reads the stored latch state before
        // Compute writes. Import the ports without expanding transparent reads.
        simplify::importGraph(graph, 1);
        require(staged::annotateDecodeFamilies(graph), "Missing stage-one decoder candidates");
        const auto stageOne = simplify::verifyGraph(graph, 1);
        require(stageOne.empty(), stageOne.empty() ? "" : stageOne.front());
        auto schedule = scheduleNormalizedGraph();
        require(schedule.decodeFamilies.size() == 2, "Expected two active decoder families");
        const auto originalNodes = std::move(schedule.nodes);
        const auto originalOrder = std::move(schedule.compute);
        const auto owner = [&](OperationId operation) {
            const auto found = std::ranges::find_if(originalNodes, [&](const auto& node) {
                return std::ranges::find(node.members, operation) != node.members.end();
            });
            require(found != originalNodes.end(), "Fixture member missing from Compute: " +
                    graph.operationDisplayName(operation));
            return static_cast<staged::NodeId>(found - originalNodes.begin());
        };
        std::set<staged::NodeId> merge;
        for (const auto name : {"seed_read", "first_index", "second_adjustment", "second_index",
                                "pack_decoder_rows", "guard_selection", "write_guard", "write_held",
                                "display_packed"})
            merge.insert(owner(graph.findOperation(name)));
        for (const auto& family : schedule.decodeFamilies) {
            merge.insert(owner(family.rows.front().operation));
            for (const auto& row : family.rows)
                for (const auto operand : graph.opOperands(row.operation))
                    if (const auto producer = graph.valueDef(operand))
                        merge.insert(owner(producer));
        }
        for (auto it = merge.begin(); it != merge.end(); ++it) {
            for (const auto operation : originalNodes[*it].members)
                for (const auto operand : graph.opOperands(operation))
                    if (const auto producer = graph.valueDef(operand))
                        merge.insert(owner(producer));
        }

        // Preserve the semantic ownership recorded at K=1. Manually put the
        // selected whole semantic nodes into one box, after the state reader.
        schedule.capacity = merge.size();
        std::vector<staged::NodeId> remap(originalNodes.size(), staged::noNode);
        const auto append = [&](staged::Node node) {
            const auto id = static_cast<staged::NodeId>(schedule.nodes.size());
            schedule.nodes.push_back(std::move(node));
            schedule.compute.push_back(id);
            return id;
        };
        const auto heldReader = owner(graph.findOperation("held_read"));
        const auto mirroredWriter = owner(graph.findOperation("write_mirrored"));
        require(heldReader != mirroredWriter && !merge.contains(heldReader) && !merge.contains(mirroredWriter),
                "The feedback read must run outside the mixed box");
        std::set<staged::NodeId> before{heldReader};
        // Literal producers and the earlier reader chain must retain their
        // original relative order before the manually moved mixed box.
        for (auto id : originalOrder)
            if (std::ranges::all_of(originalNodes[id].members, [&](const auto operation) {
                    return graph.opKind(operation) == grh::op::constant;
                }))
                before.insert(id);
        for (auto id : originalOrder)
            if (before.contains(id) && !merge.contains(id)) remap[id] = append(originalNodes[id]);
        backward = remap[heldReader];

        staged::Node box;
        box.snEvent = staged::Event{staged::EventKind::Top, {}};
        std::unordered_set<OperationId, OperationIdHash> members;
        for (auto id : merge) {
            const auto& node = originalNodes[id];
            members.insert(node.members.begin(), node.members.end());
            box.decodeFamilies.insert(box.decodeFamilies.end(), node.decodeFamilies.begin(), node.decodeFamilies.end());
        }
        std::ranges::sort(box.decodeFamilies);
        for (const auto operation : staged::topologicalOperations(graph))
            if (members.contains(operation)) box.members.push_back(operation);
        require(box.members.size() == members.size(), "Mixed fixture lost a member while ordering");
        // A consumer of the first two rows can be interleaved with the later,
        // independent rows. Code generation still attributes every row.
        const auto guardSelection = graph.findOperation("guard_selection");
        std::erase(box.members, guardSelection);
        const auto secondRow = std::ranges::find(box.members, schedule.decodeFamilies[0].rows[1].operation);
        require(secondRow != box.members.end(), "Missing the second decoder row");
        box.members.insert(secondRow + 1, guardSelection);
        staged::setEventNodeLegacyFields(graph, box);
        mixed = append(std::move(box));
        for (auto id : merge) remap[id] = mixed;
        const auto directWriter = owner(graph.findOperation("write_direct"));
        remap[directWriter] = append(originalNodes[directWriter]);
        forward = remap[directWriter];
        for (auto id : originalOrder)
            if (remap[id] == staged::noNode) remap[id] = append(originalNodes[id]);
        for (auto& state : schedule.states) {
            for (auto* nodes : {&state.readers, &state.writers}) {
                for (auto& node : *nodes) node = remap[node];
                std::ranges::sort(*nodes);
                nodes->erase(std::unique(nodes->begin(), nodes->end()), nodes->end());
            }
        }
        staged::buildBoundaries(graph, schedule, 1);
        require(backward < mixed && mixed < forward && forward < 64,
                "Expected same-word wake targets, got boxes " + std::to_string(backward) + '/' +
                std::to_string(mixed) + '/' + std::to_string(forward));
        const auto verified = staged::verifyScheduleEvents(graph, schedule);
        require(verified.diagnostics.empty(), verified.diagnostics.empty() ? "" : verified.diagnostics.front());
        return schedule;
    }
};

struct EventContractionFixture : EventTwoLayerFixture {
    using Steps = std::vector<Inputs>;

    ValueId compute(OperationKind kind, std::string_view name, int32_t width,
                    std::initializer_list<ValueId> operands) {
        const auto result = graph.createTemporaryValue(logic(width));
        op(graph, kind, name, operands, {result});
        return result;
    }

    void observe(std::string_view name, ValueId value) {
        graph.setValueSymbol(value, graph.internSymbol(name));
        graph.bindOutputPort(name, value);
    }

    ValueId dpi(std::string_view name, ValueId guard, ValueId data, ValueId clk) {
        if (!graph.findOperation("foreign")) {
            const auto imported = op(graph, grh::op::dpicImport, "foreign");
            graph.setAttr(imported, "argsName", std::vector<std::string>{"data"});
            graph.setAttr(imported, "argsDirection", std::vector<std::string>{"input"});
            graph.setAttr(imported, "argsWidth", std::vector<int64_t>{8});
            graph.setAttr(imported, "argsSigned", std::vector<bool>{false});
            graph.setAttr(imported, "hasReturn", true);
            graph.setAttr(imported, "returnWidth", int64_t{8});
        }
        const auto result = graph.createTemporaryValue(logic(8));
        const auto call = op(graph, grh::op::dpicCall, name, {guard, data, clk}, {result});
        graph.setAttr(call, "targetImportSymbol", std::string("foreign"));
        graph.setAttr(call, "eventEdge", std::vector<std::string>{"posedge"});
        return result;
    }

    bool together(const staged::Schedule& schedule, std::string_view first, std::string_view second) const {
        const auto firstOp = graph.findOperation(first);
        const auto secondOp = graph.findOperation(second);
        require(firstOp && secondOp, "Missing contraction fixture member " + std::string(first) +
                                    " or " + std::string(second));
        return &computeNodeFor(schedule, firstOp) == &computeNodeFor(schedule, secondOp);
    }

    void expectCount(const staged::Schedule& schedule, std::string_view reason,
                     std::size_t staged::EventContractionPassMetrics::*counter,
                     bool reverse, bool forward) const {
        require(schedule.partitionMetrics.eventContraction.has_value(), "Expected contraction metrics");
        const auto& metrics = *schedule.partitionMetrics.eventContraction;
        const auto out = metrics.mergeOut1.*counter;
        const auto in = metrics.mergeIn1.*counter;
        std::cout << reason << " mergeOut1=" << out << " mergeIn1=" << in << '\n';
        require((!reverse || out != 0) && (!forward || in != 0),
                "Missing contraction count for " + std::string(reason));
    }

    void normalizeGraph() {
        SessionStore session;
        runEventPass(design, session, "grhsim-simplify-two-state");
        // Keep separate state reads and preserve the hand-built dependency graph.
        simplify::importGraph(graph, 1);
        staged::annotateDecodeFamilies(graph);
        const auto stageOne = simplify::verifyGraph(graph, 1);
        require(stageOne.empty(), stageOne.empty() ? "" : stageOne.front());
    }

    std::pair<staged::Schedule, staged::Schedule> partitionBoth(std::string_view name) {
        normalizeGraph();
        std::ostringstream beforeOwnership;
        std::ostringstream afterOwnership;
        auto before = scheduleNormalizedGraph(false, &beforeOwnership);
        auto after = scheduleNormalizedGraph(true, &afterOwnership);
        require(beforeOwnership.str() == afterOwnership.str(),
                std::string(name) + " changed first-layer semantic ownership");
        const auto directory = eventModelWork / name;
        fs::create_directories(directory / "off");
        fs::create_directories(directory / "on");
        std::ofstream(directory / "off" / "semantic-ownership.tsv") << beforeOwnership.str();
        std::ofstream(directory / "on" / "semantic-ownership.tsv") << afterOwnership.str();
        std::cout << name << " boxes=" << before.nodes.size() << "->" << after.nodes.size()
                  << " ownership-differences=0\n";
        return {std::move(before), std::move(after)};
    }

    void checkModel(std::string_view name, const staged::Schedule& schedule, const Steps& steps,
                    bool disk = true) {
        Oracle oracle(graph, probes(graph), nullptr, true, &design);
        ScheduleInterpreter interpreter(design, graph, schedule, probes(graph));
        EventModelTrace trace(name);
        for (std::size_t tick = 0; tick < steps.size(); ++tick) {
            const auto expected = oracle.eval(steps[tick]);
            const auto actual = interpreter.eval(steps[tick]);
            require(expected.outputs == actual.outputs && expected.states == actual.states &&
                    expected.effects == actual.effects,
                    std::string(name) + " differs from graph oracle at tick " + std::to_string(tick) +
                        mismatch(expected.outputs, actual.outputs) + mismatch(expected.states, actual.states));
            trace.record(graph, steps[tick], expected, interpreter.roundActivity());
        }
        trace.run(design, schedule, disk);
    }

    void checkModels(std::string_view name, const staged::Schedule& before,
                     const staged::Schedule& after, const Steps& steps) {
        checkModel(std::string(name) + "/off", before, steps);
        checkModel(std::string(name) + "/on", after, steps);
    }
};

void testEventContractionFeedback() {
    EventContractionFixture fixture;
    auto& graph = fixture.graph;
    const auto clk = input(graph, "clk");
    const auto ena = input(graph, "ena");
    const auto enb = input(graph, "enb");
    const auto data = input(graph, "data", 8);
    state(graph, "a", logic(8), "8'h01");
    state(graph, "b", logic(8), "8'h09");
    const auto a = fixture.phaseRead("a", "read_a_compute", logic(8));
    const auto b = fixture.phaseRead("b", "read_b_compute", logic(8));
    const auto nextA = fixture.compute(grh::op::bitXor, "next_a", 8, {b, data});
    const auto nextB = fixture.compute(grh::op::add, "next_b", 8, {a, data});
    write(graph, "write_a", "a", 0, {ena, nextA, clk});
    write(graph, "write_b", "b", 0, {enb, nextB, clk});
    fixture.observe("out_a", read(graph, "a", logic(8)));
    fixture.observe("out_b", read(graph, "b", logic(8)));

    const auto [before, after] = fixture.partitionBoth("feedback");
    require(!fixture.together(before, "next_a", "write_a") &&
            !fixture.together(before, "next_b", "write_b"),
            "Feedback fixture needs two cross-node register data values");
    const auto aLocal = fixture.together(after, "next_a", "write_a");
    const auto bLocal = fixture.together(after, "next_b", "write_b");
    require(aLocal != bLocal, "Only one feedback expression can contract without a cycle");
    fixture.expectCount(after, "feedback absorption", &staged::EventContractionPassMetrics::accepted, true, false);
    fixture.expectCount(after, "feedback cycle", &staged::EventContractionPassMetrics::cycles, true, false);
    fixture.checkModels("feedback", before, after, {
        {{"clk", 0}, {"ena", 1}, {"enb", 1}, {"data", 17}}, {{"clk", 1}},
        {{"clk", 0}, {"data", 7}}, {{"clk", 1}}, {{"clk", 0}, {"ena", 0}},
        {{"clk", 1}}, {{"clk", 0}, {"ena", 1}, {"enb", 0}}, {{"clk", 1}},
    });
}

void testEventContractionEffects() {
    EventContractionFixture fixture;
    auto& graph = fixture.graph;
    const auto clk = input(graph, "clk");
    const auto otherClk = input(graph, "other_clk");
    const auto enable = input(graph, "enable");
    const auto data = input(graph, "data", 8);
    const auto call = fixture.dpi("call", enable, data, clk);
    state(graph, "a", logic(8), "8'h00");
    state(graph, "b", logic(8), "8'h00");
    write(graph, "write_a", "a", 0, {enable, call, clk});
    write(graph, "write_b", "b", 0, {enable, call, otherClk});
    fixture.observe("out_a", read(graph, "a", logic(8)));
    fixture.observe("out_b", read(graph, "b", logic(8)));

    const auto [before, after] = fixture.partitionBoth("effects");
    require(!fixture.together(before, "call", "write_a") &&
            fixture.together(after, "call", "write_a") &&
            !fixture.together(after, "call", "write_b"),
            "Unique input should allow the same-event write and reject the other event");
    fixture.expectCount(after, "unique input", &staged::EventContractionPassMetrics::accepted, false, true);
    fixture.expectCount(after, "incompatible fixed events", &staged::EventContractionPassMetrics::rule1, false, true);
    fixture.checkModels("effects", before, after, {
        {{"clk", 0}, {"other_clk", 0}, {"enable", 1}, {"data", 3}}, {{"clk", 1}},
        {{"clk", 0}, {"other_clk", 1}}, {{"other_clk", 0}, {"data", 27}},
        {{"clk", 1}, {"other_clk", 1}},
    });
}

void testEventContractionOutsideReader() {
    EventContractionFixture fixture;
    auto& graph = fixture.graph;
    const auto clk = input(graph, "clk");
    const auto enable = input(graph, "enable");
    const auto data = input(graph, "data", 8);
    const auto call = fixture.dpi("call", enable, data, clk);
    const auto inverted = fixture.compute(grh::op::bitNot, "inverted", 8, {call});
    state(graph, "a", logic(8), "8'h00");
    write(graph, "write_a", "a", 0, {enable, inverted, clk});
    fixture.observe("published", inverted);
    fixture.observe("out_a", read(graph, "a", logic(8)));

    const auto [before, after] = fixture.partitionBoth("outside-reader");
    require(publishesToOutput(after, inverted) &&
            !fixture.together(after, "inverted", "write_a") &&
            !fixture.together(after, "call", "inverted"),
            "An Output publication must keep its all-event producer outside the gated effects");
    fixture.expectCount(after, "external Output reader", &staged::EventContractionPassMetrics::rule2Readers, true, false);
    fixture.checkModels("outside-reader", before, after, {
        {{"clk", 0}, {"enable", 1}, {"data", 17}}, {{"clk", 1}},
        {{"clk", 0}, {"data", 44}}, {{"clk", 1}}, {{"clk", 0}},
    });
}

void testEventContractionWidening() {
    for (const bool fixed : {false, true}) {
        EventContractionFixture fixture;
        auto& graph = fixture.graph;
        const auto clk = input(graph, "clk");
        const auto otherClk = input(graph, "other_clk");
        const auto enable = input(graph, "enable");
        const auto secondEnable = input(graph, "second_enable");
        const auto data = input(graph, "data", 8);
        state(graph, "seed", logic(8), "8'h81");
        const auto seed = fixture.phaseRead("seed", "seed_compute", logic(8));
        const auto p = fixture.compute(grh::op::bitXor, "producer", 8, {seed, data});

        auto f = data;
        if (fixed) {
            // The input expression puts the call after producer in D1.
            // In the reverse scan the call first joins its sole reader,
            // giving that reader's pure publication a fixed event.
            const auto arg = fixture.compute(grh::op::bitNot, "call_arg", 8, {data});
            const auto held = fixture.dpi("fixed_call", enable, arg, clk);
            f = fixture.compute(grh::op::bitNot, "fixed_value", 8, {held});
            state(graph, "support", logic(8), "8'h00");
            write(graph, "write_support", "support", 0, {enable, f, clk});
            fixture.observe("out_support", read(graph, "support", logic(8)));
        }
        const auto q = fixture.compute(grh::op::add, "consumer", 8, {p, f});
        state(graph, "a", logic(8), "8'h00");
        state(graph, "b", logic(8), "8'h00");
        state(graph, "peeled", logic(8), "8'h00");
        // The two readers keep 'consumer' available for mergeOut1 with
        // 'producer'. The late writer's private feedback guard forces NBA
        // and gives 'producer' an additional finite event without a DAG edge.
        write(graph, "write_a", "a", 0, {enable, q, clk});
        write(graph, "write_b", "b", 0, {secondEnable, q, clk});
        write(graph, "early_write", "peeled", 0, {secondEnable, data, clk});
        const auto old = fixture.phaseRead("peeled", "peeled_compute", logic(8));
        const auto guard = fixture.compute(grh::op::eq, "late_guard", 1, {old, data});
        const auto lateWrite = write(graph, "late_write", "peeled", 1, {guard, p, otherClk});
        fixture.observe("out_a", read(graph, "a", logic(8)));
        fixture.observe("out_b", read(graph, "b", logic(8)));
        fixture.observe("out_peeled", read(graph, "peeled", logic(8)));

        const std::string_view name = fixed ? "upstream-fixed" : "finite-widening";
        const auto [before, after] = fixture.partitionBoth(name);
        const auto peeled = std::ranges::find(after.states, graph.findOperation("peeled"), &staged::State::declaration);
        require(peeled != after.states.end() && peeled->nba == std::vector{lateWrite},
                "The second event should arrive through an NBA reader");
        require(!fixture.together(before, "producer", "consumer") &&
                fixture.together(after, "producer", "consumer") == !fixed,
                "Only a pure upstream cone may widen to include the NBA reader's event");
        if (fixed) {
            require(fixture.together(after, "fixed_call", "fixed_value"),
                    "The upstream fixed cluster must export a pure publication");
            fixture.expectCount(after, name, &staged::EventContractionPassMetrics::rule2Upstream, true, false);
        } else {
            fixture.expectCount(after, name, &staged::EventContractionPassMetrics::finiteWidening, true, false);
        }
        fixture.checkModels(name, before, after, {
            {{"clk", 0}, {"other_clk", 0}, {"enable", 1}, {"second_enable", 1}, {"data", 11}},
            {{"clk", 1}}, {{"clk", 0}, {"other_clk", 1}}, {{"other_clk", 0}},
            {{"clk", 1}, {"other_clk", 1}, {"data", 90}},
        });
    }
}

void testEventContractionDecoders() {
    EventContractionFixture fixture;
    auto& graph = fixture.graph;
    const auto clk = input(graph, "clk");
    const auto enable = input(graph, "enable");
    const auto key = input(graph, "key", 8);
    const auto secondKey = input(graph, "second_key", 8);
    const auto zero = constant(graph, "zero", 7, "7'd0");
    std::vector<ValueId> rows;
    const auto decoder = [&](std::string_view prefix, ValueId index, const DecodeKeys& keys) {
        for (std::size_t i = 0; i < keys.size(); ++i) {
            const auto name = std::string(prefix) + std::to_string(i);
            const auto literal = constant(graph, name + "_key", 8, "8'd" + std::to_string(keys[i]));
            rows.push_back(fixture.compute(grh::op::eq, name, 1, {index, literal}));
        }
    };
    decoder("first_", key, MixedDecoderFixture::offset);
    const auto adjustment = fixture.compute(grh::op::concat, "adjustment", 8, {zero, rows.front()});
    const auto index = fixture.compute(grh::op::bitXor, "second_index", 8, {secondKey, adjustment});
    decoder("second_", index, MixedDecoderFixture::byteTable);
    const auto packed = graph.createTemporaryValue(logic(16));
    const auto pack = op(graph, grh::op::concat, "pack", {}, {packed});
    for (const auto row : rows)
        graph.addOperand(pack, row);
    state(graph, "held", logic(16), "16'h0000");
    write(graph, "write_held", "held", 0, {enable, packed, clk});
    fixture.observe("out_held", read(graph, "held", logic(16)));

    const auto [before, after] = fixture.partitionBoth("decode-families");
    const auto& box = computeNodeFor(after, pack);
    require(after.decodeFamilies.size() == 2 && box.decodeFamilies == std::vector<std::size_t>{0, 1} &&
            !fixture.together(before, "first_0", "pack") &&
            fixture.together(after, "pack", "write_held") &&
            fixture.together(after, "second_index", "write_held"),
            "Both indivisible decoder families and ordinary members must contract into the write box");
    fixture.checkModels("decode-families", before, after, {
        {{"clk", 0}, {"enable", 1}, {"key", 3}, {"second_key", 2}}, {{"clk", 1}},
        {{"clk", 0}, {"key", 4}, {"second_key", 4}}, {{"clk", 1}},
        {{"clk", 0}, {"key", 0}, {"second_key", 0}}, {{"clk", 1}},
    });
}

void testEventContraction() {
    testEventContractionFeedback();
    testEventContractionEffects();
    testEventContractionOutsideReader();
    testEventContractionWidening();
    testEventContractionDecoders();
}

struct EventPackingFixture : EventContractionFixture {
    std::string ownership;

    staged::Schedule pack(std::string_view name, std::size_t capacity, bool contract = false) {
        std::ostringstream owners;
        auto schedule = scheduleNormalizedGraph(contract, &owners, capacity);
        if (ownership.empty()) ownership = owners.str();
        require(ownership == owners.str(), "Packing changed first-layer semantic ownership");
        const auto directory = eventModelWork / name;
        fs::create_directories(directory);
        std::ofstream(directory / "semantic-ownership.tsv") << owners.str();
        const auto count = crossValues(schedule);
        std::cout << name << " K=" << capacity << " B1=" << contract << " SN=" << schedule.nodes.size()
                  << " XV=" << count << " ownership-differences=0\n";
        return schedule;
    }

    static std::size_t crossValues(const staged::Schedule& schedule) {
        return std::ranges::count_if(schedule.boundaries, [](const auto& boundary) {
            return boundary.producer != staged::noNode && !boundary.consumers.empty();
        });
    }

    staged::NodeId box(const staged::Schedule& schedule, std::string_view operation) const {
        const auto id = graph.findOperation(operation);
        require(bool(id), "Missing packing fixture operation " + std::string(operation));
        return static_cast<staged::NodeId>(&computeNodeFor(schedule, id) - schedule.nodes.data());
    }

    std::size_t roots(const staged::Schedule& schedule, staged::NodeId node) const {
        std::unordered_set<OperationId, OperationIdHash> members(schedule.nodes[node].members.begin(),
                                                                  schedule.nodes[node].members.end());
        std::size_t count = 0;
        for (std::size_t i = 0; i < schedule.units.size(); ++i)
            count += schedule.semanticOwners[i] == i && members.contains(schedule.units[i]);
        return count;
    }

    void reject(const staged::Schedule& invalid, std::string_view reason) const {
        const auto checked = staged::verifyScheduleEvents(graph, invalid);
        require(checked.reasons.contains({staged::EventCheck::TwoLayer, std::string(reason)}),
                "Expected two-layer verification reason " + std::string(reason));
        std::cout << "Rejected " << reason << '\n';
    }
};

void testEventPackingOrder() {
    EventPackingFixture fixture;
    auto& graph = fixture.graph;
    const auto clk = input(graph, "clk");
    const auto otherClk = input(graph, "other_clk");
    const auto aEn = input(graph, "a_en");
    const auto bEn = input(graph, "b_en");
    const auto cEn = input(graph, "c_en");
    const auto dEn = input(graph, "d_en");
    const auto data = input(graph, "data", 8);
    state(graph, "source", logic(8), "8'h21");
    state(graph, "hazard", logic(8), "8'h12");
    state(graph, "a", logic(8), "8'h00");
    state(graph, "b", logic(8), "8'h00");
    state(graph, "c", logic(8), "8'h00");
    state(graph, "latched", logic(8), "8'h00", true);
    const auto source = fixture.phaseRead("source", "source_read", logic(8));
    const auto shared = fixture.compute(grh::op::bitXor, "shared", 8, {source, data});
    const auto hazard = fixture.phaseRead("hazard", "hazard_compute", logic(8));
    const auto next = fixture.compute(grh::op::add, "next", 8, {shared, hazard});
    // Same-domain independent writers precede the data successors in unit order.
    write(graph, "write_b", "b", 0, {bEn, data, clk});
    write(graph, "write_a", "a", 0, {aEn, shared, clk});
    write(graph, "write_c", "c", 0, {cEn, next, clk});
    write(graph, "write_hazard", "hazard", 0, {aEn, data, otherClk});
    // This clock-domain read-before-write edge also has an all-event reader.
    const auto oldHazard = fixture.phaseRead("hazard", "old_hazard", logic(8));
    const auto mask = constant(graph, "mask", 8, "8'hff");
    write(graph, "write_latched", "latched", 0, {dEn, oldHazard, mask}, grh::op::latchWritePort);
    for (const auto name : {"a", "b", "c", "hazard"})
        fixture.observe(std::string("out_") + name, read(graph, name, logic(8)));
    fixture.observe("out_latched", read(graph, "latched", logic(8), true));
    fixture.normalizeGraph();
    const auto base = fixture.pack("order/k1", 1);
    const auto small = fixture.pack("order/k4", 4);
    const auto large = fixture.pack("order/k15", 15);
    const auto sharedBox = fixture.box(base, "shared");
    require(sharedBox + 1 == fixture.box(base, "write_a") || sharedBox + 1 == fixture.box(base, "next"),
            "B2 must prioritize a ready data successor over independent units in the same event domain");
    require(fixture.box(base, "hazard_compute") < fixture.box(base, "write_hazard") &&
            fixture.box(base, "old_hazard") < fixture.box(base, "write_hazard"),
            "B2 must keep cross-domain state reads before the write");
    require(large.nodes.size() < base.nodes.size() && small.nodes.size() < base.nodes.size() &&
            EventPackingFixture::crossValues(large) < EventPackingFixture::crossValues(base) &&
            EventPackingFixture::crossValues(small) < EventPackingFixture::crossValues(base),
            "B3 must internalize cross-node values at both capacities");
    require(!fixture.together(large, "write_a", "write_hazard") &&
            !fixture.together(large, "write_hazard", "write_latched") &&
            !fixture.together(large, "write_a", "write_latched"),
            "Boxes must preserve different finite events and Top");
    auto invalid = large;
    invalid.capacity = 1;
    fixture.reject(invalid, "box_capacity");
    const auto busyBox = fixture.box(large, "shared");
    invalid.nodes[busyBox].oversizedSemanticRoots = fixture.roots(large, busyBox);
    fixture.reject(invalid, "box_capacity");
    invalid = large;
    invalid.capacity = 0;
    fixture.reject(invalid, "box_capacity");
    // Move an operation while leaving its first-layer semantic owner in place.
    invalid = base;
    require(fixture.together(base, "source_read", "shared"), "Fixture needs a multi-operation semantic node");
    const auto readOp = graph.findOperation("source_read");
    std::erase(invalid.nodes[sharedBox].members, readOp);
    invalid.nodes[fixture.box(base, "write_a")].members.insert(
        invalid.nodes[fixture.box(base, "write_a")].members.begin(), readOp);
    fixture.reject(invalid, "split_semantic_node");
    const EventContractionFixture::Steps steps{
        {{"clk", 0}, {"other_clk", 0}, {"a_en", 1}, {"b_en", 1}, {"c_en", 1}, {"d_en", 1}, {"data", 7}},
        {{"clk", 1}}, {{"clk", 0}, {"other_clk", 1}, {"data", 10}}, {{"other_clk", 0}},
        {{"clk", 1}, {"other_clk", 1}}, {{"clk", 0}, {"other_clk", 0}}, {{"clk", 1}, {"c_en", 0}},
    };
    fixture.checkModel("order/k1", base, steps);
    fixture.checkModel("order/k4", small, steps);
    fixture.checkModel("order/k15", large, steps, false);
}

void testEventPackingOversized() {
    EventPackingFixture fixture;
    auto& graph = fixture.graph;
    const auto clk = input(graph, "clk");
    const auto enable = input(graph, "enable");
    const auto data = input(graph, "data", 8);
    auto result = data;
    for (unsigned i = 0; i < 5; ++i)
        result = fixture.dpi("stage_" + std::to_string(i), enable, result, clk);
    state(graph, "held", logic(8), "8'h00");
    write(graph, "write_held", "held", 0, {enable, result, clk});
    fixture.observe("out_held", read(graph, "held", logic(8)));
    for (unsigned i = 0; i < 3; ++i) {
        const auto name = "other_" + std::to_string(i);
        const auto guard = input(graph, name + "_en");
        state(graph, name, logic(8), "8'h00");
        write(graph, "write_" + name, name, 0, {guard, data, clk});
        fixture.observe("out_" + name, read(graph, name, logic(8)));
    }
    fixture.normalizeGraph();
    const auto base = fixture.pack("oversized/b1", 1, true);
    const auto packed = fixture.pack("oversized/k4", 4, true);
    const auto large = fixture.pack("oversized/k15", 15, true);
    const auto cluster = fixture.box(packed, "stage_0");
    const auto& big = packed.nodes[cluster];
    const auto weight = fixture.roots(packed, cluster);
    require(weight > 4 && big.oversizedSemanticRoots == weight &&
            big.members == packed.nodes[fixture.box(packed, "write_held")].members &&
            big.members == base.nodes[fixture.box(base, "stage_0")].members,
            "B1 oversized cluster must remain intact and occupy its own box");
    require(!fixture.together(packed, "stage_0", "write_other_0") &&
            fixture.together(packed, "write_other_0", "write_other_1") &&
            fixture.together(packed, "write_other_1", "write_other_2") &&
            large.nodes.size() < packed.nodes.size(),
            "The ordinary neighbors must still pack within capacity");
    auto invalid = packed;
    invalid.nodes[cluster].oversizedSemanticRoots = 0;
    fixture.reject(invalid, "box_capacity");
    invalid = packed;
    const auto ordinary = fixture.box(packed, "write_other_0");
    auto& combined = invalid.nodes[cluster].members;
    combined.insert(combined.end(), invalid.nodes[ordinary].members.begin(), invalid.nodes[ordinary].members.end());
    invalid.nodes[ordinary].members.clear();
    fixture.reject(invalid, "box_capacity");
    const EventContractionFixture::Steps steps{
        {{"clk", 0}, {"enable", 1}, {"data", 11}, {"other_0_en", 1}, {"other_1_en", 1}, {"other_2_en", 1}},
        {{"clk", 1}}, {{"clk", 0}, {"data", 98}}, {{"clk", 1}}, {{"clk", 0}, {"enable", 0}}, {{"clk", 1}},
    };
    fixture.checkModel("oversized/k4", packed, steps);
    fixture.checkModel("oversized/k15", large, steps);
}

void testEventPackingDecoders() {
    EventPackingFixture fixture;
    auto& graph = fixture.graph;
    const auto clk = input(graph, "clk");
    const auto enable = input(graph, "enable");
    const auto key = input(graph, "key", 8);
    const auto secondKey = input(graph, "second_key", 8);
    const auto zero = constant(graph, "zero", 7, "7'd0");
    std::vector<ValueId> rows;
    const auto decoder = [&](std::string_view prefix, ValueId index, const DecodeKeys& keys) {
        for (std::size_t i = 0; i < keys.size(); ++i) {
            const auto name = std::string(prefix) + std::to_string(i);
            const auto literal = constant(graph, name + "_key", 8, "8'd" + std::to_string(keys[i]));
            rows.push_back(fixture.compute(grh::op::eq, name, 1, {index, literal}));
        }
    };
    decoder("first_", key, MixedDecoderFixture::offset);
    const auto adjustment = fixture.compute(grh::op::concat, "adjustment", 8, {zero, rows.front()});
    const auto index = fixture.compute(grh::op::bitXor, "second_index", 8, {secondKey, adjustment});
    decoder("second_", index, MixedDecoderFixture::byteTable);
    // Eight candidates establish each family, while three demanded rows per
    // family keep its constants and the remaining semantic nodes within K=15.
    const auto packed = graph.createTemporaryValue(logic(6));
    const auto pack = op(graph, grh::op::concat, "pack", {}, {packed});
    for (const auto offset : {std::size_t{0}, staged::minDecodeRows})
        for (std::size_t i = 0; i < 3; ++i)
            graph.addOperand(pack, rows[offset + i]);
    const auto arg = fixture.compute(grh::op::bitXor, "call_arg", 8, {index, key});
    const auto returned = fixture.dpi("call", enable, arg, clk);
    state(graph, "held", logic(6), "6'h00");
    state(graph, "returned", logic(8), "8'h00");
    write(graph, "write_held", "held", 0, {enable, packed, clk});
    write(graph, "write_returned", "returned", 0, {enable, returned, clk});
    fixture.observe("out_held", read(graph, "held", logic(6)));
    fixture.observe("out_returned", read(graph, "returned", logic(8)));
    fixture.normalizeGraph();
    const auto base = fixture.pack("mixed/k1", 1);
    const auto packedSchedule = fixture.pack("mixed/k15", 15);
    require(packedSchedule.decodeFamilies.size() == 2 && packedSchedule.nodes.size() < base.nodes.size(),
            "Packing must reduce the two-family graph");
    const auto& mixed = packedSchedule.nodes[fixture.box(packedSchedule, "write_held")];
    require(mixed.decodeFamilies == std::vector<std::size_t>{0, 1} &&
            fixture.together(packedSchedule, "first_0", "second_0") &&
            fixture.together(packedSchedule, "second_index", "write_held") &&
            fixture.together(packedSchedule, "call", "write_held"),
            "B3 must automatically pack both decoder families, pure operations, calls and writes together");
    const EventContractionFixture::Steps steps{
        {{"clk", 0}, {"enable", 1}, {"key", 3}, {"second_key", 2}}, {{"clk", 1}},
        {{"clk", 0}, {"key", 4}, {"second_key", 4}}, {{"clk", 1}},
        {{"clk", 0}, {"key", 0}, {"second_key", 0}}, {{"clk", 1}},
    };
    fixture.checkModel("mixed/k15-disk", packedSchedule, steps);
    fixture.checkModel("mixed/k15-memory", packedSchedule, steps, false);
    const auto diskTrace = traceText(eventModelWork / "mixed/k15-disk/normalized.txt");
    const auto memoryTrace = traceText(eventModelWork / "mixed/k15-memory/normalized.txt");
    require(diskTrace == memoryTrace, "The reloaded schedule and session schedule produced different traces");
    std::cout << "PASS mixed decoder memory/disk equivalence\n";
}

void testEventPacking() {
    testEventPackingOrder();
    testEventPackingOversized();
    testEventPackingDecoders();
}

void expectDecodeRejection(std::string_view diagnostic, const std::function<void()>& run) {
    try {
        run();
    } catch (const std::invalid_argument& error) {
        require(std::string_view(error.what()).find(diagnostic) != std::string_view::npos,
                "Expected decoder diagnostic '" + std::string(diagnostic) + "', got " + error.what());
        std::cout << error.what() << '\n';
        return;
    }
    throw std::runtime_error("Expected decoder diagnostic '" + std::string(diagnostic) + "'");
}

void checkMixedDecoderRejections(const MixedDecoderFixture& fixture, const staged::Schedule& schedule) {
    const auto rejectsEventSchedule = [&](const staged::Schedule& invalid, std::string_view reason) {
        const auto result = staged::verifyScheduleEvents(fixture.graph, invalid);
        require(result.reasons.contains({staged::EventCheck::TwoLayer, std::string(reason)}),
                "Expected decoder verification reason " + std::string(reason));
        std::cout << reason << '\n';
    };
    auto split = schedule;
    const auto row = split.decodeFamilies[0].rows.back().operation;
    std::erase(split.nodes[fixture.mixed].members, row);
    split.nodes[fixture.forward].members.insert(split.nodes[fixture.forward].members.begin(), row);
    rejectsEventSchedule(split, "split_decode_family");
    auto overlap = schedule;
    overlap.decodeFamilies[1].rows[0] = overlap.decodeFamilies[0].rows[0];
    rejectsEventSchedule(overlap, "overlapping_decode_families");
    auto ownerless = schedule;
    ownerless.nodes[fixture.mixed].decodeFamilies.erase(ownerless.nodes[fixture.mixed].decodeFamilies.begin());
    rejectsEventSchedule(ownerless, "invalid_decode_owner_box");

    // The v2 decoder section uses one ownerBox/input/count header per family.
    // Mutate the encoded owner after publication to exercise the reader itself.
    constexpr std::string_view decodeMetadata = "grhsim.partition.decode-families";
    auto packed = fixture.design.clone();
    auto& packedGraph = *packed.findGraph("top");
    const auto original = staged::readSchedule(fixture.graph);
    const auto existing = packedGraph.metadata(decodeMetadata);
    require(existing.has_value(), "Missing v2 decoder metadata");
    const auto originalRows = std::get<std::vector<int64_t>>(*existing);
    auto rows = originalRows;
    rows[1] = static_cast<int64_t>(schedule.nodes.size());
    packedGraph.setMetadata(decodeMetadata, rows);
    expectDecodeRejection("ownerBox", [&] { staged::readSchedule(packedGraph); });
    rows = originalRows;
    rows[1] = static_cast<int64_t>(fixture.forward);
    packedGraph.setMetadata(decodeMetadata, rows);
    expectDecodeRejection("split_decode_family", [&] { staged::readSchedule(packedGraph); });
    rows = originalRows;
    const auto secondFamily = 4 + 3 * staged::minDecodeRows;
    std::copy_n(rows.begin() + 4, 3, rows.begin() + secondFamily + 3);
    packedGraph.setMetadata(decodeMetadata, rows);
    expectDecodeRejection("overlapping_decode_families", [&] { staged::readSchedule(packedGraph); });
    rows = originalRows;
    --rows[4];
    packedGraph.setMetadata(decodeMetadata, rows);
    expectDecodeRejection("invalid_decode_rows", [&] { staged::readSchedule(packedGraph); });

    auto legacy = original;
    legacy.partitionMode = staged::PartitionMode::Legacy;
    legacy.decodeFamilies.resize(1);
    auto& box = legacy.nodes[fixture.mixed];
    box.decodeFamilies.clear();
    box.decodeFamily = 0;
    box.kind = staged::NodeKind::Combinational;
    box.gate.clear();
    const auto rejected = staged::verifySchedule(fixture.graph, legacy, 1);
    const auto legacyIssue = std::ranges::find_if(rejected, [](const auto& diagnostic) {
        return diagnostic.find("decoder") != std::string::npos &&
            (diagnostic.find("exclusive owner box") != std::string::npos ||
             diagnostic.find("lost family members") != std::string::npos);
    });
    require(legacyIssue != rejected.end(), "Legacy verification accepted a decoder shared with ordinary members");
    std::cout << *legacyIssue << '\n';
}

std::string observeDecoderModel(const transform::emit::Shape& shape, staged::NodeId mixed) {
    std::ostringstream code;
    code << "        const auto& impl = *sim.impl_;\n"
         << "        std::printf(\"@activity active=%llu need-event=%d\\n\",\n"
         << "                    static_cast<unsigned long long>(impl.active_[0] & "
         << ((1ULL << shape.activity.slots.size()) - 1) << "ULL), impl.need_event_);\n";
    if (shape.activity.dynamicCounts) {
        code << "        std::printf(\"@counts\");\n"
             << "        for (const auto n : impl.grh_count_exec_)\n"
             << "            std::printf(\" %llu\", static_cast<unsigned long long>(n));\n"
             << "        std::printf(\" changed=%llu\\n\",\n"
             << "                    static_cast<unsigned long long>(impl.grh_count_changed_[" << mixed << "]));\n";
    }
    for (std::size_t family = 0; family < shape.decodeFamilies.size(); ++family) {
        const auto& bank = shape.decodeFamilies[family];
        code << "        static_assert(std::is_same_v<std::remove_cvref_t<decltype(impl." << bank.resultPool
             << "[0])>, std::uint8_t>);\n"
             << "        std::printf(\"@decode " << family << " %zu \", impl.grh_decode_selected_[" << family << "]);\n"
             << "        for (std::size_t i = 0; i < " << bank.rows.size() << "; ++i)\n"
             << "            std::printf(\"%u\", static_cast<unsigned>(impl." << bank.resultPool
             << "[" << bank.resultBase << " + i]));\n"
             << "        std::puts(\"\");\n";
    }
    return code.str();
}

void checkMixedDecoderRun(MixedDecoderFixture& fixture, const staged::Schedule& schedule,
                          DecodeLookup secondLookup, bool localWord, bool disk, std::string_view name,
                          std::size_t maxOps, std::optional<bool> segment,
                          std::optional<std::size_t> segmentMaxOps, const PlanInspection& inspect = {}) {
    const auto& graph = fixture.graph;
    const auto local = staged::buildLocalPlan(graph, schedule, {}, 1);
    // Dynamic counting selects LegacySwitch, so enable it in that variant.
    const auto shape = staged::planShape(fixture.design, graph, schedule, 1, maxOps, !localWord, &local,
                                         false, localWord, false, segment.value_or(true), false, segmentMaxOps);
    const auto problems = staged::verifyShape(graph, schedule, shape, 1, &local);
    require(problems.empty(), problems.empty() ? "" : problems.front());
    require(shape.decodeFamilies.size() == 2 && shape.activity.slots.size() < 64,
            "Both decode families and their readers must fit one activity word");
    require(shape.activity.activityWordRegisters == localWord, "Wrong activity-word dispatch variant");
    for (std::size_t id = 0; id < shape.decodeFamilies.size(); ++id) {
        const auto& bank = shape.decodeFamilies[id];
        const auto source = graph.valueDef(schedule.decodeFamilies[id].input);
        const auto& members = schedule.nodes[fixture.mixed].members;
        require(bank.node == fixture.mixed && bank.rows.size() == staged::minDecodeRows &&
                std::ranges::find(members, source) != members.end() &&
                (bank.input.starts_with("grh_l_") || bank.input.starts_with("frame.")),
                "A mixed decoder must read a locally produced index and hold all rows");
        const auto statement = std::ranges::find(shape.nodes[fixture.mixed],
            schedule.decodeFamilies[id].rows.front().operation,
            &transform::emit::Statement::operation);
        require(statement != shape.nodes[fixture.mixed].end() &&
                statement->additionalOperations.size() + 1 == bank.rows.size(),
                "A decoder statement must cover every row operation");
        if (bank.lookup == DecodeLookup::SlotTable) {
            require(bank.span == 4096 && bank.slots.size() == 4097 && bank.slots[2] == 0 &&
                    bank.slots.back() == bank.rows.size() &&
                    statement->code.find("std::uint8_t slots[]") != std::string::npos,
                    "Expected a compact slot table including both endpoints and holes");
            auto broken = shape;
            broken.decodeFamilies[id].slots[2] = 1;
            require(!staged::verifyShape(graph, schedule, broken, 1, &local).empty(),
                    "A decoder hole cannot select a row");
        } else if (bank.lookup == DecodeLookup::HashedSlots) {
            require(bank.span == 4097 && bank.slots.size() == 64 && bank.multiplier &&
                    statement->code.find("constants[candidate] == input") != std::string::npos,
                    "Sparse slots require a full key comparison");
            auto broken = shape;
            broken.decodeFamilies[id].multiplier ^= 2;
            require(!staged::verifyShape(graph, schedule, broken, 1, &local).empty(),
                    "A stale decoder hash passed verification");
            broken = shape;
            broken.decodeFamilies[id].slots.front() ^= 1;
            require(!staged::verifyShape(graph, schedule, broken, 1, &local).empty(),
                    "A stale hashed slot passed verification");
        }
    }
    require(shape.decodeFamilies[0].lookup == DecodeLookup::Offset &&
            shape.decodeFamilies[1].lookup == secondLookup, "Fixture did not exercise the requested lookup forms");
    if (segment.value_or(true) && segmentMaxOps)
        require(!shape.nodeSegments[fixture.mixed].fields.empty(), "Expected frame-backed segmented decoder inputs");

    Oracle oracle(graph, probes(graph), nullptr, true, &fixture.design);
    ScheduleInterpreter interpreter(fixture.design, graph, schedule, probes(graph));
    EventModelTrace trace(name);
    constexpr std::array selected{0u, 1u, 1u, 2u, 0u};
    constexpr std::array encodedRows{0u, 0x8080u, 0x8080u, 0x4040u, 0u};
    constexpr std::array heldRows{0u, 0x8080u, 0x8080u, 0x4040u, 0x4040u};
    std::size_t changes = 0;
    for (std::size_t step = 0; step < selected.size(); ++step) {
        const auto selection = selected[step];
        const auto index = selection ? MixedDecoderFixture::offset[selection - 1] : 0;
        // Probe both an empty slot and an unknown key aliasing the first row.
        const auto miss = step == 0 && secondLookup == DecodeLookup::HashedSlots ? 5171u : 5u;
        const auto second = selection == 1 ? 2u : selection == 2 ? 4u : miss;
        const Inputs inputs{{"key", index ^ 1u}, {"second_key", second},
                            {"enable", step != 2}, {"show", step == 2}, {"mirror_enable", 1},
                            {"direct_enable", 1}, {"write_mask", 0xffff}};
        const auto forwardBefore = interpreter.executions(fixture.forward);
        const auto backwardBefore = interpreter.executions(fixture.backward);
        const auto mixedBefore = interpreter.executions(fixture.mixed);
        const auto expected = oracle.eval(inputs);
        const auto observed = interpreter.eval(inputs);
        const auto& rounds = interpreter.roundActivity();
        const bool wake = step == 1 || step == 3;
        const auto label = std::string(name) + " step " + std::to_string(step);
        require(expected.outputs == observed.outputs && expected.states == observed.states &&
                expected.effects == observed.effects, label + " differs from graph oracle");
        expectNumber(expected.outputs, "packed_out", encodedRows[step]);
        expectNumber(expected.outputs, "backward_out", heldRows[step]);
        expectNumber(expected.outputs, "direct_out", selection == 1);
        require(expected.effects.size() == static_cast<std::size_t>(step == 2), label + " mixed call effect");
        require(rounds.size() == 1u + wake && rounds.front().again == wake &&
                !rounds.back().again && !rounds.back().needEvent,
                label + " continuation must come from the backward state wake");
        require(interpreter.executions(fixture.mixed) == mixedBefore + 1 &&
                interpreter.executions(fixture.forward) == forwardBefore + (wake || step == 0) &&
                interpreter.executions(fixture.backward) == backwardBefore + (wake || step == 0),
                label + " unexpected same-word forward/backward wake");
        changes += step != 0 && selection != selected[step - 1];
        std::ostringstream extra;
        extra << "@activity active=0 need-event=0\n";
        if (shape.activity.dynamicCounts) {
            extra << "@counts";
            for (staged::NodeId box = 0; box < schedule.nodes.size(); ++box)
                extra << ' ' << interpreter.executions(box);
            extra << " changed=" << changes << '\n';
        }
        for (std::size_t family = 0; family < schedule.decodeFamilies.size(); ++family) {
            extra << "@decode " << family << ' ' << selection << ' ';
            for (std::size_t slot = 1; slot <= schedule.decodeFamilies[family].rows.size(); ++slot)
                extra << (slot == selection);
            extra << '\n';
        }
        trace.record(graph, inputs, expected, rounds, extra.str());
    }
    trace.run(fixture.design, schedule, disk,
              {.localActivityWord = localWord, .dynamicCounts = !localWord,
               .segment = segment, .maxFunctionOps = maxOps, .segmentMaxOps = segmentMaxOps,
               .inspectInternals = observeDecoderModel(shape, fixture.mixed)},
              inspect);
}

void testMixedDecoders() {
    for (const auto lookup : {DecodeLookup::SlotTable, DecodeLookup::HashedSlots, DecodeLookup::SparseTree}) {
        const bool table = lookup == DecodeLookup::SlotTable;
        const bool hashed = lookup == DecodeLookup::HashedSlots;
        MixedDecoderFixture fixture(table ? MixedDecoderFixture::table :
                                    hashed ? MixedDecoderFixture::hashed : MixedDecoderFixture::tree);
        const auto schedule = fixture.mixedSchedule();
        for (const bool local : {true, false}) {
            auto name = std::string(table ? "offset-slot-table" : hashed ? "offset-hashed-slots" : "offset-sparse-tree") +
                        (local ? "-local-switch" : "-legacy-switch");
            const auto maxOps = local ? 4u : 64u;
            const auto segmentMaxOps = local ? std::optional<std::size_t>(4) : std::nullopt;
            checkMixedDecoderRun(fixture, schedule, lookup, local, false, name + "-memory", maxOps,
                                 local, segmentMaxOps);
            checkMixedDecoderRun(fixture, schedule, lookup, local, true, name + "-disk", maxOps,
                                 local, segmentMaxOps);
            require(traceText(eventModelWork / (name + "-memory") / "actual.txt") ==
                    traceText(eventModelWork / (name + "-disk") / "actual.txt"),
                    name + " memory and disk observations differ");
        }
        if (table) checkMixedDecoderRejections(fixture, schedule);
    }
}

void checkSegmentationSchedule(const staged::Schedule& frozen, const staged::Schedule& actual) {
    require(actual.partitionMode == frozen.partitionMode && actual.compute == frozen.compute &&
            actual.semanticOwners == frozen.semanticOwners && actual.nodes.size() == frozen.nodes.size() &&
            actual.boundaries.size() == frozen.boundaries.size(), "Segmentation changed SN, XV or Compute order");
    for (std::size_t i = 0; i < frozen.nodes.size(); ++i) {
        const auto& a = actual.nodes[i];
        const auto& b = frozen.nodes[i];
        require(a.members == b.members && a.snEvent == b.snEvent && a.gate == b.gate &&
                a.decodeFamilies == b.decodeFamilies, "Segmentation changed members or event qualification");
    }
    for (std::size_t i = 0; i < frozen.boundaries.size(); ++i) {
        const auto& a = actual.boundaries[i];
        const auto& b = frozen.boundaries[i];
        require(a.value == b.value && a.producer == b.producer && a.consumers == b.consumers &&
                a.event == b.event && a.output == b.output && a.nba == b.nba,
                "Segmentation changed a partition boundary");
    }
}

void checkSegmentationShape(const transform::emit::Shape& off, const transform::emit::Shape& on) {
    require(off.nodeGates == on.nodeGates && off.activity.slots == on.activity.slots &&
            off.activity.topWordMask == on.activity.topWordMask && off.boundaryValues == on.boundaryValues &&
            off.boundarySlots == on.boundarySlots && off.members == on.members,
            "Segmentation changed the activity layout or persistent storage");
    for (std::size_t i = 0; i < off.activity.values.size(); ++i) {
        const auto& a = off.activity.values[i];
        const auto& b = on.activity.values[i];
        require(a.words == b.words && a.fallback == b.fallback && a.eventResample == b.eventResample,
                "Segmentation changed a cross-box value wake");
    }
    for (std::size_t i = 0; i < off.activity.nodePublications.size(); ++i) {
        const auto& a = off.activity.nodePublications[i];
        const auto& b = on.activity.nodePublications[i];
        require(a.words == b.words && a.valueRows == b.valueRows && a.stateRows == b.stateRows &&
                a.reactivateSites == b.reactivateSites, "Segmentation changed the box-level publications");
    }
}

void checkSegmentRejection(const Graph& graph, const transform::event_staged::SessionPlan& plan,
                           staged::NodeId node) {
    auto broken = *plan.shape;
    broken.nodeSegments[node].ends.front() = 0;
    const auto check = [&](std::string_view expected) {
        const auto problems = staged::verifyShape(graph, plan.schedule, broken, 1, &*plan.local);
        require(std::ranges::any_of(problems, [expected](const auto& problem) {
            return problem.find(expected) != std::string::npos;
        }), "verifyShape accepted invalid " + std::string(expected));
    };
    check("segment boundaries");
    broken = *plan.shape;
    auto& fields = broken.nodeSegments[node].fields;
    const auto guard = std::ranges::find_if(fields, [](const auto& field) {
        return field.find("grh_write_enabled_") != std::string::npos;
    });
    require(guard != fields.end(), "Missing frame-backed guard fixture field");
    fields.erase(guard);
    check("frame");
    broken = *plan.shape;
    auto& callGuards = broken.nodeSegments[node].callGuards;
    const auto sampled = std::ranges::find_if(callGuards, [](const auto& value) { return !value.empty(); });
    require(sampled != callGuards.end() && callGuards.front().empty(), "Missing a guard sampled in a later segment");
    callGuards.front() = *sampled;
    check("frame");
    std::cout << "PASS verifyShape rejected invalid segment boundary, missing frame field and unsampled guard\n";
}

using SegmentInspection = std::function<void(const Graph&, const transform::event_staged::SessionPlan&,
                                             staged::NodeId)>;

void checkCompiledSegmentation(EventTwoLayerFixture& fixture, const staged::Schedule& schedule, staged::NodeId node,
                               std::string_view name, const std::vector<Inputs>& steps, bool splitByDefault,
                               const SegmentInspection& inspect,
                               std::optional<std::size_t> segmentMaxOps = std::nullopt) {
    std::optional<transform::emit::Shape> unsplit;
    std::string reference;
    for (const auto option : {std::optional<bool>(false), std::optional<bool>(true), std::optional<bool>()}) {
        const bool split = option.value_or(splitByDefault);
        const auto label = std::string(name) + (option ? (*option ? "-on" : "-off") : "-default");
        Oracle oracle(fixture.graph, probes(fixture.graph), nullptr, true, &fixture.design);
        ScheduleInterpreter interpreter(fixture.design, fixture.graph, schedule, probes(fixture.graph));
        EventModelTrace trace(label);
        for (const auto& inputs : steps) {
            const auto expected = oracle.eval(inputs);
            const auto observed = interpreter.eval(inputs);
            require(expected.outputs == observed.outputs && expected.states == observed.states &&
                    expected.effects == observed.effects, label + " differs from graph oracle");
            trace.record(fixture.graph, inputs, expected, interpreter.roundActivity());
        }
        trace.run(fixture.design, schedule, false,
                  {.localActivityWord = true, .segment = option, .maxFunctionOps = 64,
                   .segmentMaxOps = option == true ? segmentMaxOps : std::nullopt},
                  [&](const auto& graph, const auto& plan) {
            checkSegmentationSchedule(schedule, plan.schedule);
            const auto& shape = *plan.shape;
            const auto& segments = shape.nodeSegments.at(node);
            require(split ? segments.ends.size() > 1 : segments.ends.empty(), label + " selected wrong threshold");
            if (option == false) unsplit = shape;
            checkSegmentationShape(*unsplit, shape);
            if (split && inspect) inspect(graph, plan, node);
            std::cout << label << " members=" << plan.schedule.nodes[node].members.size()
                      << " segments=" << segments.ends.size() << " frame=" << segments.fields.size()
                      << " SN=" << plan.schedule.nodes.size() << " XV=" << plan.schedule.boundaries.size() << '\n';
        });
        const auto actual = traceText(eventModelWork / label / "actual.txt");
        if (option == false) reference = actual;
        require(actual == reference, label + " differs from the unsegmented compiled trace");
    }
}

ValueId segmentationValue(Graph& graph, OperationKind kind, std::string_view name,
                          std::initializer_list<ValueId> args) {
    const auto value = graph.createTemporaryValue(logic(16));
    op(graph, kind, name, args, {value});
    return value;
}

void testGuardSegmentation() {
    EventTwoLayerFixture fixture;
    auto& graph = fixture.graph;
    const auto clk = input(graph, "clk");
    const auto enable = input(graph, "enable");
    const auto data = input(graph, "data", 16);
    state(graph, "selected", logic(16), "16'h0000");
    const auto prior = read(graph, "selected", logic(16));
    std::vector<ValueId> values;
    for (std::size_t i = 0; i < 25; ++i) {
        const auto suffix = std::to_string(i);
        const auto key = constant(graph, "key_" + suffix, 16, "16'd" + suffix);
        values.push_back(segmentationValue(graph, grh::op::add, "next_" + suffix, {data, key}));
        if (i != 0 && i + 1 != 25) state(graph, "side_" + suffix, logic(16), "16'h0000");
    }
    std::vector<OperationId> writers;
    for (std::size_t i = 0; i < values.size(); ++i) {
        const auto suffix = std::to_string(i);
        const auto target = i == 0 || i + 1 == values.size() ? "selected" : "side_" + suffix;
        writers.push_back(write(graph, "store_" + suffix, target, i, {enable, values[i], clk}));
    }
    graph.bindOutputPort("selected_out", prior);
    const auto schedule = fixture.partition([&](Graph& normalized) {
        for (const auto writer : writers) normalized.setAttr(writer, simplify::writeGroupAttr, int64_t{0});
    });
    const auto& box = computeNodeFor(schedule, writers.front());
    const auto node = static_cast<staged::NodeId>(&box - schedule.nodes.data());
    std::vector<OperationId> scheduled;
    for (const auto member : box.members)
        if (std::ranges::find(writers, member) != writers.end()) scheduled.push_back(member);
    require(scheduled.size() == writers.size() && scheduled.front() == writers.front() && scheduled.back() == writers.back(),
            "Guard fixture must put both ordered writes and all other writers in one box");
    const std::vector<Inputs> steps{{{"clk", 0}, {"enable", 1}, {"data", 55}}, {{"clk", 1}},
                                    {{"clk", 0}, {"data", 143}}, {{"clk", 1}, {"enable", 0}},
                                    {{"clk", 0}, {"data", 211}}, {{"clk", 1}},
                                    {{"clk", 0}, {"enable", 1}, {"data", 99}}, {{"clk", 1}}};
    std::vector<std::string> guardedCalls;
    checkCompiledSegmentation(fixture, schedule, node, "long-guard", steps, false,
        [&](const auto& shapedGraph, const auto& plan, auto owner) {
            const auto& shape = *plan.shape;
            const auto& local = plan.local->nodes[owner];
            require(local.guards && std::ranges::any_of(local.guards->runs, [&](const auto& run) {
                return run.end - run.begin == writers.size() && !run.producers.empty();
            }), "Guard fixture needs one long sampled enable with private producers");
            const auto& statements = shape.nodes[owner];
            const auto& segments = shape.nodeSegments[owner];
            const auto& fields = segments.fields;
            const auto guard = std::ranges::find_if(fields, [](const auto& field) {
                return field.find("grh_write_enabled_") != std::string::npos;
            });
            require(guard != fields.end(), "Shared enable must cross segment boundaries");
            const auto name = guard->substr(guard->find("grh_write_enabled_"));
            const auto end = name.find_first_not_of("abcdefghijklmnopqrstuvwxyz_0123456789");
            const auto field = "frame." + name.substr(0, end);
            require(std::ranges::count_if(statements, [&](const auto& s) {
                return s.code.find(field + " = ") != std::string::npos;
            }) == 1,
                    "The enable must be sampled once");
            require(segments.callGuards.size() == segments.ends.size(),
                    "The long shared enable must reach the segment callers");
            const auto condition = "if (" + field + ")";
            bool guardedPreparation = false;
            bool guardedWriter = false;
            std::vector<OperationId> emitted;
            std::size_t begin = 0;
            for (std::size_t segment = 0; segment < segments.ends.size(); ++segment) {
                const auto& callGuard = segments.callGuards[segment];
                bool containsWriter = false;
                for (; begin < segments.ends[segment]; ++begin) {
                    const auto& statement = statements[begin];
                    if (!callGuard.empty()) {
                        require(callGuard == field && statement.code.find(field) == std::string::npos,
                                "A guarded callee must neither sample nor retest its caller's enable");
                    }
                    if (std::ranges::find(scheduled, statement.operation) != scheduled.end()) {
                        require(!callGuard.empty() || statement.code.find(condition) != std::string::npos,
                                "Write escaped the sampled guard");
                        containsWriter = true;
                        emitted.push_back(statement.operation);
                    }
                }
                if (callGuard.empty()) continue;
                guardedPreparation |= !containsWriter;
                guardedWriter |= containsWriter;
                guardedCalls.push_back(condition + " compute_node_" + std::to_string(owner) +
                                       "_segment_" + std::to_string(segment) + "(");
            }
            require(guardedPreparation && guardedWriter,
                    "The caller must guard both private data preparation and subsequent writes");
            require(emitted == scheduled, "Segmented writes differ from the writer schedule");
            checkSegmentRejection(shapedGraph, plan, owner);
        }, 8);
    std::string generated;
    for (const auto& entry : fs::directory_iterator(eventModelWork / "long-guard-on/model"))
        if (entry.path().extension() == ".cpp") generated += fileBytes(entry.path());
    for (const auto& call : guardedCalls)
        require(generated.find(call) != std::string::npos, "Missing guarded call in emitted model: " + call);
}

void testExpressionSegmentation(std::size_t members) {
    EventTwoLayerFixture fixture;
    auto& graph = fixture.graph;
    const auto data = input(graph, "data", 16);
    const auto salt = input(graph, "salt", 16);
    const auto enable = input(graph, "enable");
    const auto mask = constant(graph, "write_mask", 16, "16'hffff");
    auto chain = data;
    for (std::size_t i = 0; i < members; ++i) {
        const auto name = "chain_" + std::to_string(i);
        const auto kind = i % 2 == 0 ? grh::op::add : grh::op::bitXor;
        chain = segmentationValue(graph, kind, name, {chain, salt});
    }
    state(graph, "captured", logic(16), "16'h0000", true);
    const auto writer = write(graph, "capture", "captured", 0, {enable, chain, mask}, grh::op::latchWritePort);
    const auto show = input(graph, "show");
    const auto display = op(graph, grh::op::systemTask, "display_chain", {show, chain});
    graph.setAttr(display, "name", std::string("display"));
    graph.bindOutputPort("captured_out", read(graph, "captured", logic(16), true));
    const auto schedule = fixture.partition();
    const auto& box = computeNodeFor(schedule, graph.valueDef(chain));
    const auto node = static_cast<staged::NodeId>(&box - schedule.nodes.data());
    require(box.members.size() == members, "Expression fixture must keep the full chain in one box");
    const auto& reader = computeNodeFor(schedule, writer);
    const auto readerId = static_cast<staged::NodeId>(&reader - schedule.nodes.data());
    const auto boundary = std::ranges::find(schedule.boundaries, chain, &staged::Boundary::value);
    require(node != readerId && boundary != schedule.boundaries.end() && boundary->producer == node &&
            std::ranges::find(boundary->consumers, readerId) != boundary->consumers.end(),
            "Expression chain needs a cross-box Compute publication");
    if (members > 1024) {
        const auto local = staged::buildLocalPlan(graph, schedule, {}, 1);
        const auto unsplit = staged::planShape(fixture.design, graph, schedule, 1, 64, false, &local);
        auto bytes = unsplit.nodePrologues[node].size() + unsplit.nodeEpilogues[node].size();
        for (const auto& statement : unsplit.nodes[node]) bytes += statement.code.size();
        require(bytes <= 224 * 1024, "Member budget fixture also exceeds the source budget");

        SessionStore session;
        session.emplace(staged::scheduleSessionKey(graph), std::make_unique<SessionSlotValue<staged::SessionSchedule>>(
            staged::SessionSchedule{fixture.design.instanceId(), graph.id(), fixture.design.revision(), schedule, true}));
        shapeEventModel(fixture.design, session, {.localActivityWord = true, .maxFunctionOps = 64});
        const auto& plan = requireSessionValue<transform::event_staged::SessionPlan>(
            &session, transform::event_staged::planSessionKey(graph));
        checkSegmentationSchedule(schedule, plan.schedule);
        require(plan.shape->segmentMaxOps == 4096 && plan.shape->nodeSegments.at(node).ends.empty(),
                "A 1,025-operation box below the source budget must fit the default segment");
        const auto limited = staged::planShape(fixture.design, graph, schedule, 1, 64, false, &local,
                                               false, true, false, true, false, 1024);
        const auto& segments = limited.nodeSegments.at(node);
        require(segments.ends.size() == 2, "An explicit 1,024-operation budget must split a 1,025-operation box");
        std::cout << "PASS member budget members=" << members << " source_bytes=" << bytes
                  << " segments=" << segments.ends.size() << '\n';
        return;
    }
    const std::vector<Inputs> steps{{{"data", 1}, {"salt", 301}, {"enable", 1}, {"show", 1}},
                                    {{"data", 74}, {"salt", 23}}, {{"show", 0}, {"enable", 0}},
                                    {{"data", 23}}, {{"enable", 1}}, {{"salt", 9}, {"show", 1}}};
    checkCompiledSegmentation(fixture, schedule, node, "long-expression", steps, false,
        [&](const auto&, const auto& plan, auto owner) {
            const auto& shape = *plan.shape;
            const auto& segments = shape.nodeSegments[owner];
            require(!segments.fields.empty() && segments.fields.size() < box.members.size(),
                    "Expression chain needs both frame-backed and segment-local values");
            const auto pool = std::ranges::find_if(segments.fields, [](const auto& declaration) {
                return declaration.find(" grh_locals_") != std::string::npos;
            });
            require(pool != segments.fields.end(), "Expression chain needs a reusable frame pool");
            const auto beginName = pool->find(" grh_locals_") + 1;
            const auto firstCell = "frame." + pool->substr(beginName, pool->find('[', beginName) - beginName) + "[0]";
            const auto statements = std::span(shape.nodes[owner]);
            std::size_t begin = 0;
            std::size_t referencingSegments = 0;
            for (const auto end : segments.ends) {
                referencingSegments += std::ranges::any_of(statements.subspan(begin, end - begin), [&](const auto& s) {
                    return s.code.find(firstCell) != std::string::npos;
                });
                begin = end;
            }
            require(referencingSegments > 2, "Expression chain must reuse a frame cell across disjoint live intervals");
            const auto boundaryId = static_cast<std::size_t>(boundary - schedule.boundaries.begin());
            const auto from = shape.activity.slots[owner];
            const auto to = shape.activity.slots[readerId];
            require(shape.activity.activityWordRegisters && from / 64 == to / 64 &&
                    std::ranges::any_of(shape.activity.valueMasks(boundaryId), [&](const auto& word) {
                        return word.word == to / 64 && (word.mask & (std::uint64_t{1} << (to % 64))) != 0;
                    }), "Expression output must notify the same activity word in LocalSwitch");
        }, 64);
}

void testLegacySegmentationDefault() {
    EventTwoLayerFixture fixture;
    auto& graph = fixture.graph;
    const auto clk = input(graph, "clk");
    const auto enable = input(graph, "enable");
    const auto data = input(graph, "data", 16);
    const auto salt = input(graph, "salt", 16);
    auto chain = data;
    for (std::size_t i = 0; i < 25; ++i) {
        const auto kind = i % 2 == 0 ? grh::op::add : grh::op::bitXor;
        chain = segmentationValue(graph, kind, "legacy_chain_" + std::to_string(i), {chain, salt});
    }
    state(graph, "held", logic(16), "16'h0");
    write(graph, "hold", "held", 0, {enable, chain, clk});
    graph.bindOutputPort("held_out", read(graph, "held", logic(16)));
    SessionStore firstStage;
    runEventPass(fixture.design, firstStage, "grhsim-simplify-two-state");
    simplifyGraph(graph);
    const auto schedule = partitionGraph(graph, 256);
    const auto& box = computeNodeFor(schedule, graph.valueDef(chain));
    const auto node = static_cast<staged::NodeId>(&box - schedule.nodes.data());
    for (const auto option : {std::optional<bool>(false), std::optional<bool>(true), std::optional<bool>()}) {
        SessionStore session;
        session.emplace(staged::scheduleSessionKey(graph), std::make_unique<SessionSlotValue<staged::SessionSchedule>>(
            staged::SessionSchedule{fixture.design.instanceId(), graph.id(), fixture.design.revision(), schedule, true}));
        shapeEventModel(fixture.design, session, {.localActivityWord = true, .segment = option, .maxFunctionOps = 8});
        const auto& plan = requireSessionValue<transform::event_staged::SessionPlan>(
            &session, transform::event_staged::planSessionKey(graph));
        checkSegmentationSchedule(schedule, plan.schedule);
        const auto& segments = plan.shape->nodeSegments.at(node);
        require(option.value_or(false) ? segments.ends.size() > 1 : segments.ends.empty(),
                "Legacy segmentation default or explicit override is incorrect");
    }
    std::cout << "PASS legacy segmentation selection (omitted, explicit 0 and explicit 1)\n";
}

void testInvalidSegmentBudgets() {
    for (const std::string_view value : {"-segment-max-ops=0", "-segment-max-ops=-1", "-segment-max-ops=abc"}) {
        const std::string_view arguments[]{value};
        std::string error;
        require(!transform::makePass("grhsim-partition-shape", arguments, error) &&
                error.find(value) != std::string::npos, "Accepted an invalid segment member budget");
    }
    std::cout << "PASS shape rejected zero, negative and nonnumeric segment member budgets\n";
}

void testDecodeSegmentation() {
    {
        // Each family has several row operations but lowers to one lookup.
        MixedDecoderFixture single(MixedDecoderFixture::table);
        SessionStore session;
        runEventPass(single.design, session, "grhsim-simplify-two-state");
        simplify::importGraph(single.graph, 1);
        require(staged::annotateDecodeFamilies(single.graph), "Missing decoder rows");
        const auto schedule = single.scheduleNormalizedGraph();
        const auto local = staged::buildLocalPlan(single.graph, schedule, {}, 1);
        const auto shape = staged::planShape(single.design, single.graph, schedule, 1, 64, false, &local,
                                             false, true, false, true, false, 1);
        bool exercised = false;
        for (const auto& family : schedule.decodeFamilies) {
            const auto& box = computeNodeFor(schedule, family.rows.front().operation);
            if (box.members.size() != family.rows.size()) continue;
            const auto id = static_cast<std::size_t>(&box - schedule.nodes.data());
            const auto& segments = shape.nodeSegments[id];
            require(box.members.size() > 1 && segments.ends.empty() && segments.fields.empty() &&
                    segments.callGuards.empty() && shape.nodes[id].size() == 1 &&
                    shape.nodes[id].front().code.find("frame.") == std::string::npos,
                    "A single decoder lookup retained a segment frame");
            exercised = true;
        }
        require(exercised, "Expected a standalone decoder family above the member budget");
    }
    MixedDecoderFixture fixture(MixedDecoderFixture::table);
    const auto schedule = fixture.mixedSchedule();
    std::optional<transform::emit::Shape> unsplit;
    std::string reference;
    for (const auto option : {std::optional<bool>(false), std::optional<bool>(true), std::optional<bool>()}) {
        const auto name = std::string("mixed-decode") + (option ? (*option ? "-on" : "-off") : "-default");
        checkMixedDecoderRun(fixture, schedule, DecodeLookup::SlotTable, true, false, name, 8, option,
            option == true ? std::optional<std::size_t>(8) : std::nullopt,
            [&](const auto&, const auto& plan) {
                checkSegmentationSchedule(schedule, plan.schedule);
                const auto& shape = *plan.shape;
                const auto& segments = shape.nodeSegments.at(fixture.mixed);
                require(option == true ? segments.ends.size() > 1 : segments.ends.empty(),
                        name + " selected wrong threshold");
                if (option == false) unsplit = shape;
                checkSegmentationShape(*unsplit, shape);
                for (std::size_t family = 0; family < shape.decodeFamilies.size(); ++family) {
                    const auto& actual = shape.decodeFamilies[family];
                    const auto& baseline = unsplit->decodeFamilies[family];
                    require(actual.resultBase == baseline.resultBase && actual.resultPool == baseline.resultPool,
                            "Segmentation changed persistent decoder result storage");
                }
                std::cout << name << " members=" << plan.schedule.nodes[fixture.mixed].members.size()
                          << " segments=" << segments.ends.size() << " frame=" << segments.fields.size()
                          << " SN=" << plan.schedule.nodes.size() << " XV=" << plan.schedule.boundaries.size() << '\n';
            });
        const auto actual = traceText(eventModelWork / name / "actual.txt");
        if (option == false) reference = actual;
        require(actual == reference, name + " differs from the unsegmented compiled trace");
    }
}

void testSourceBudgetSegmentation() {
    EventTwoLayerFixture fixture;
    auto& graph = fixture.graph;
    const auto clk = input(graph, "clk");
    const auto enable = input(graph, "enable");
    const auto first = input(graph, "first", 64);
    const auto second = input(graph, "second", 64);
    std::vector<OperationId> calls;
    for (std::size_t i = 0; i < 16; ++i) {
        const auto call = op(graph, grh::op::systemTask, "wide_display_" + std::to_string(i), {enable});
        for (std::size_t j = 0; j < 900; ++j)
            graph.addOperand(call, (i + j) % 2 == 0 ? first : second);
        graph.addOperand(call, clk);
        graph.setAttr(call, "name", std::string("display"));
        graph.setAttr(call, "eventEdge", std::vector<std::string>{"posedge"});
        calls.push_back(call);
    }
    const auto schedule = fixture.partition();
    const auto& box = computeNodeFor(schedule, calls.front());
    const auto node = static_cast<staged::NodeId>(&box - schedule.nodes.data());
    constexpr std::size_t budget = 1024;
    require(box.members == calls && box.members.size() < budget,
            "Source budget case must group all ordered calls below the operation budget");
    const std::vector<Inputs> steps{{{"clk", 0}, {"enable", 1}, {"first", 3}, {"second", 19}}, {{"clk", 1}},
                                    {{"clk", 0}, {"enable", 0}}, {{"clk", 1}}};
    checkCompiledSegmentation(fixture, schedule, node, "source-budget", steps, true,
        [&](const auto&, const auto& plan, auto owner) {
            const auto& shape = *plan.shape;
            const auto& statements = shape.nodes[owner];
            require(statements.size() == calls.size() &&
                    std::ranges::equal(statements, calls, {}, &transform::emit::Statement::operation),
                    "Source budget cuts must retain each call and its order");
        });
}

void testArrayUpdateSegmentation() {
    EventTwoLayerFixture fixture;
    auto& graph = fixture.graph;
    const auto first = input(graph, "first", 16);
    const auto second = input(graph, "second", 16);
    const auto firstEnable = input(graph, "first_enable");
    const auto secondEnable = input(graph, "second_enable");
    const auto firstIndex = input(graph, "first_index", 2);
    const auto secondIndex = input(graph, "second_index", 2);
    const auto selected = input(graph, "selected");
    const auto base = graph.createTemporaryValue(logic(32, {2}));
    const auto result = graph.createTemporaryValue(logic(32, {2}));
    op(graph, grh::op::arrayCreate, "base", {first, second}, {base});
    const auto update = op(graph, grh::op::combArrayUpdate, "update", {base}, {result});
    // Keep the expanded update above the 512 KiB source budget.
    constexpr std::size_t updates = 8200;
    for (std::size_t i = 0; i < updates; ++i) {
        const bool odd = i % 2 != 0;
        graph.addOperand(update, odd ? secondEnable : firstEnable);
        graph.addOperand(update, odd ? secondIndex : firstIndex);
        graph.addOperand(update, odd ? first : second);
    }
    graph.setAttr(update, "indexCounts", std::vector<int64_t>(updates, 1));
    const auto value = segmentationValue(graph, grh::op::sliceArray, "read_update", {result, selected});
    state(graph, "captured", logic(16), "16'h0000", true);
    const auto enable = constant(graph, "always_enable", 1, "1'b1");
    const auto mask = constant(graph, "write_mask", 16, "16'hffff");
    write(graph, "capture", "captured", 0, {enable, value, mask}, grh::op::latchWritePort);
    graph.bindOutputPort("captured_out", read(graph, "captured", logic(16), true));
    const auto schedule = fixture.partition();
    const auto& box = computeNodeFor(schedule, update);
    const auto node = static_cast<staged::NodeId>(&box - schedule.nodes.data());
    const std::vector<Inputs> steps{
        {{"first", 0x12}, {"second", 0x43}, {"first_enable", 1}, {"second_enable", 1}},
        {{"second_enable", 0}}, {{"second_enable", 1}, {"second_index", 2}},
        {{"second_index", 1}, {"selected", 1}}, {{"first_enable", 0}, {"second_enable", 0}}
    };
    checkCompiledSegmentation(fixture, schedule, node, "array-update", steps, true,
        [&](const auto&, const auto& plan, auto owner) {
            const auto& shape = *plan.shape;
            const auto& statements = shape.nodes[owner];
            const auto& segments = shape.nodeSegments[owner];
            require(std::ranges::count(statements, update, &transform::emit::Statement::operation) == updates + 2,
                    "An oversized array update needs one statement per step between its initialization and publication");
            require(std::ranges::any_of(segments.fields, [](const auto& field) {
                return field.find("grh_c_assembly_") != std::string::npos;
            }), "The partial array must live in the caller-local frame across segments");
        });
}

void testSegmentation() {
    testGuardSegmentation();
    testExpressionSegmentation(200);
    testExpressionSegmentation(1025);
    testDecodeSegmentation();
    testLegacySegmentationDefault();
    testInvalidSegmentBudgets();
    testSourceBudgetSegmentation();
    testArrayUpdateSegmentation();
}

ValueId stringConstant(Graph& graph, std::string_view name, std::string text) {
    const auto value = graph.createTemporaryValue(LogicalType{.kind = ValueType::String});
    graph.setAttr(op(graph, grh::op::constant, name, {}, {value}), "constValue", std::move(text));
    return value;
}

OperationId edgeTask(Graph& graph, std::string_view label, std::string name,
                     std::span<const ValueId> arguments, ValueId clk) {
    const auto call = op(graph, grh::op::systemTask, label);
    for (const auto argument : arguments) graph.addOperand(call, argument);
    graph.addOperand(call, clk);
    graph.setAttr(call, "name", std::move(name));
    graph.setAttr(call, "eventEdge", std::vector<std::string>{"posedge"});
    return call;
}

void recordStringStep(EventModelTrace& trace, std::span<const unsigned> inputs, std::string_view output) {
    trace.inputs << trace.ticks;
    for (const auto value : inputs) trace.inputs << ' ' << value;
    trace.inputs << '\n';
    trace.expected << "@eval " << trace.ticks++ << '\n' << output << "@state\n@end\n";
}

void testConstantStringTasks(bool split) {
    EventTwoLayerFixture fixture;
    auto& graph = fixture.graph;
    const auto clk = input(graph, "clk");
    const auto enable = input(graph, "enable");
    const auto data = input(graph, "data", 8);
    const auto descriptor = constant(graph, "stdout_descriptor", 32, "32'd1");
    auto text = std::string(1536, 'x') + "\nquote=\" backslash=\\ tab=\t nul=";
    text.push_back('\0');
    text += "tail percent=";
    const auto directFormat = stringConstant(graph, "direct_format", "direct " + text + "%% value=%d\n");
    auto tablePattern = "table " + text + "%% values=";
    constexpr std::size_t tableArguments = 128;
    for (std::size_t i = 0; i < tableArguments; ++i) tablePattern += "[%d]";
    const auto tableFormat = stringConstant(graph, "table_format", std::move(tablePattern));
    const auto direct = edgeTask(graph, "direct_task", "fwrite",
                                 std::array{enable, descriptor, directFormat, data}, clk);
    std::vector<ValueId> arguments{enable, tableFormat};
    arguments.insert(arguments.end(), tableArguments, data);
    const auto table = edgeTask(graph, "table_task", "display", arguments, clk);
    const auto schedule = fixture.partition([&](Graph& normalized) {
        // Keep the alias chain at the Shape input even if a simplify pass forwards copies.
        for (const auto& [task, index, name] : {std::tuple{direct, 3u, "direct_alias"},
                                               std::tuple{table, 2u, "table_alias"}}) {
            const auto source = normalized.opOperands(task)[index];
            const auto type = normalized.valueLogicalType(source);
            const auto first = normalized.createTemporaryValue(type);
            const auto second = normalized.createTemporaryValue(type);
            op(normalized, grh::op::assign, name, {source}, {first});
            op(normalized, grh::op::assign, std::string(name) + "_copy", {first}, {second});
            normalized.replaceOperand(task, index, second);
        }
    });
    const auto& box = computeNodeFor(schedule, direct);
    const auto node = static_cast<staged::NodeId>(&box - schedule.nodes.data());
    require(std::ranges::find(box.members, table) != box.members.end(),
            "Constant string tasks must exercise both call forms in the same box");

    EventModelTrace trace(split ? "constant-strings-split" : "constant-strings-unsplit");
    const auto expected = [&](unsigned value) {
        const auto number = std::to_string(value);
        auto output = "direct " + text + "% value=" + number + "\ntable " + text + "% values=";
        for (std::size_t i = 0; i < tableArguments; ++i) output += "[" + number + "]";
        return output + '\n';
    };
    recordStringStep(trace, std::array{0u, 1u, 7u}, "");
    recordStringStep(trace, std::array{1u, 1u, 7u}, expected(7));
    recordStringStep(trace, std::array{1u, 1u, 19u}, "");
    recordStringStep(trace, std::array{0u, 0u, 19u}, "");
    recordStringStep(trace, std::array{1u, 0u, 19u}, "");
    recordStringStep(trace, std::array{0u, 1u, 19u}, "");
    recordStringStep(trace, std::array{1u, 1u, 19u}, expected(19));
    trace.run(fixture.design, schedule, false,
              {.segment = split, .maxFunctionOps = 64,
               .segmentMaxOps = split ? std::optional<std::size_t>(1) : std::nullopt, .observeExecution = false},
              [&](const auto&, const auto& plan) {
        const auto& segments = plan.shape->nodeSegments;
        require(split ? segments[node].ends.size() > 1 : segments[node].ends.empty(),
                "Constant string task box did not use the requested segmentation");
        for (const auto& layout : segments) {
            require(std::ranges::none_of(layout.fields, [](const auto& field) {
                return field.find("std::string") != std::string::npos;
            }), "Immutable strings must have no frame slots");
        }
    });

    bool usesDirectView = false;
    bool usesStaticTableView = false;
    for (const auto& entry : fs::directory_iterator(trace.directory / "model")) {
        if (entry.path().extension() != ".cpp") continue;
        const auto code = fileBytes(entry.path());
        require(code.find("std::string{std::string_view{") == std::string::npos,
                "Generated code constructs an owning string from an immutable literal");
        usesDirectView |= code.find("grh_runtime::arg(std::string_view{\"direct ") != std::string::npos;
        usesStaticTableView |= code.find("static constexpr auto str_const_") != std::string::npos &&
                               code.find("grh_runtime::loadStringArgument<std::string_view>") != std::string::npos;
    }
    require(usesDirectView && usesStaticTableView, "Generated calls must consume literal string views directly");
}

void testDynamicStringMux() {
    EventTwoLayerFixture fixture;
    auto& graph = fixture.graph;
    const auto clk = input(graph, "clk");
    const auto enable = input(graph, "enable");
    const auto choice = input(graph, "choice");
    const auto left = stringConstant(graph, "left_text", "left");
    const auto right = stringConstant(graph, "right_text", "right");
    const auto selected = graph.createTemporaryValue(graph.valueLogicalType(left));
    op(graph, grh::op::mux, "select_string", {choice, left, right}, {selected});
    edgeTask(graph, "display_selection", "display", std::array{enable, selected}, clk);
    const auto schedule = fixture.partition();
    EventModelTrace trace("dynamic-string-mux");
    recordStringStep(trace, std::array{0u, 1u, 0u}, "");
    recordStringStep(trace, std::array{1u, 1u, 0u}, "right\n");
    recordStringStep(trace, std::array{0u, 1u, 1u}, "");
    recordStringStep(trace, std::array{1u, 1u, 1u}, "left\n");
    recordStringStep(trace, std::array{0u, 1u, 0u}, "");
    recordStringStep(trace, std::array{1u, 1u, 0u}, "right\n");
    trace.run(fixture.design, schedule, false, {.observeExecution = false});
}

void testStringConstants() {
    testConstantStringTasks(false);
    testConstantStringTasks(true);
    testDynamicStringMux();
}

void testEventComputeWordRuns() {
    EventTwoLayerFixture fixture;
    auto& graph = fixture.graph;
    const auto clk = input(graph, "clk");
    const auto data = input(graph, "data");
    constexpr auto slots = 2 * transform::emit::activityWordBits + 1;
    for (std::size_t i = 0; i < slots; ++i) {
        const auto name = "q" + std::to_string(i);
        const auto enable = input(graph, "enable_" + name);
        state(graph, name, logic(), "1'b0");
        write(graph, "write_" + name, name, 0, {enable, data, clk});
        graph.bindOutputPort("out_" + name, read(graph, name, logic()));
    }
    SessionStore session;
    runEventPass(fixture.design, session, "grhsim-simplify-two-state");
    simplifyGraph(graph);
    const auto schedule = fixture.scheduleNormalizedGraph();
    require(schedule.compute.size() == slots, "Expected two full Compute words and a one-bit tail");

    staged::SkeletonOptions options;
    options.activityWordRegisters = true;
    options.maxFunctionOps = 2;
    auto shape = staged::planShape(fixture.design, graph, schedule, 1, options.maxFunctionOps,
                                   false, nullptr, false, options.activityWordRegisters);
    const auto skeleton = staged::planSkeleton(graph, schedule, std::move(shape), options, 1);
    std::size_t guards = 0;
    for (const auto& function : skeleton.functions) {
        if (function.name.starts_with("p_compute_batch_")) {
            for (const auto& statement : function.statements)
                guards += statement.code.starts_with("if (has_event && ");
        }
        if (function.name.starts_with("compute_word_"))
            require((function.parameters.find("eligible") != std::string::npos) == (function.name == "compute_word_2"),
                    "Only the final partial word should require an eligibility mask");
    }
    require(guards == 2, "Consecutive clock-domain words must share one guard per Compute batch");
}

void testEventTwoLayerTiming() {
    struct DirectedCase {
        std::string_view name;
        void (*run)();
    };
    const DirectedCase cases[] {
        {"compute-word-runs", testEventComputeWordRuns},
        {"counter", [] { testEventTwoLayerCounter(false); }},
        {"input-capture", testEventTwoLayerInputCapture},
        {"derived-clock", testEventTwoLayerDerivedClock},
        {"latch-feedback", testEventTwoLayerLatchFeedback},
        {"call-reactivate", testEventTwoLayerCallReactivate},
        {"async-reset", testEventTwoLayerAsyncReset},
        {"nba-wake", testEventTwoLayerNbaWake},
        {"shared-scalar-read", [] { testEventTwoLayerCounter(true); }},
        {"shared-array-read", testEventTwoLayerSharedArrayRead},
        {"output-sample", testEventTwoLayerOutputSample},
        {"output-call-result", testEventTwoLayerOutputCallResult},
        {"shared-delayed-display", testEventTwoLayerSharedDelayedDisplay},
        {"observable-pulse", testEventTwoLayerObservablePulse},
    };
    bool passed = true;
    for (const auto& test : cases) {
        try {
            test.run();
        } catch (const std::exception& error) {
            std::cerr << test.name << " failed: " << error.what() << '\n';
            passed = false;
        }
    }
    require(passed, "Event-two-layer timing tests failed");
}

struct Unsupported : std::runtime_error {
    using std::runtime_error::runtime_error;
};

void checkSupported(const Graph& graph) {
    for (const auto value : graph.values())
        if (graph.valueType(value) != ValueType::Logic) {
            const auto producer = graph.valueDef(value);
            const auto users = graph.valueUsers(value);
            const bool displayLiteral = graph.valueType(value) == ValueType::String && producer &&
                graph.opKind(producer) == grh::op::constant && !graph.valueIsOutput(value) && !graph.valueIsInout(value) &&
                std::ranges::all_of(users, [&](const auto& use) {
                    const auto op = use.operation;
                    return graph.opKind(op) == wolvrix::lib::dialect::grhsim::op::systemTask &&
                        graph.opOperands(op)[0] != value && graph.opOperands(op)[1] != value;
                });
            if (!displayLiteral) throw Unsupported("oracle requires Logic or static display text (" + graph.valueDisplayName(value) + ")");
        }
    if (graph.metadata("firrtl.externalInstanceOutputPorts"))
        throw Unsupported("external instance outputs require a stimulus harness");
    for (const auto id : graph.operations()) {
        if (graph.opKind(id) != grh::op::registerDecl && graph.opKind(id) != grh::op::latch) continue;
        if (grh::stateLogicalType(graph, id).kind != ValueType::Logic)
            throw Unsupported("oracle requires Logic state (" + graph.operationDisplayName(id) + ")");
        for (const auto& step : grh::stateInitSpec(graph, id))
            if (step.kind == grh::InitKind::Readmem || step.kind == grh::InitKind::Random)
                throw Unsupported("oracle requires constant/fill initialization (" + graph.operationDisplayName(id) + ")");
    }
}

void testCheckpoint(const std::filesystem::path& path, const std::filesystem::path& original) {
    auto design = LoadJson().loadFile(path);
    auto reference = original.empty() ? design.clone() : LoadJson().loadFile(original);
    for (const auto& top : design.topGraphs()) {
        const auto& graph = *design.findGraph(top);
        const auto& unpartitioned = *reference.findGraph(top);
        checkSupported(unpartitioned);
        const auto schedule = staged::readSchedule(graph);
        Oracle oracle(unpartitioned, probes(unpartitioned), nullptr, true, &reference);
        ScheduleInterpreter interpreter(design, graph, schedule, probes(graph));
        uint64_t random = 417;
        const auto next = [&] { random ^= random << 13; random ^= random >> 7; random ^= random << 17; return random; };
        for (uint64_t step = 0; step < 32; ++step) {
            const auto sample = [&](ValueId value) {
                if (graph.valueWidth(value) == 1) return static_cast<uint64_t>((next() >> (step % 63)) & 1u);
                if (step % 8 == 0) return uint64_t{0};
                if (step % 8 == 1) return ~uint64_t{0};
                return next();
            };
            Inputs inputs;
            for (const auto& port : graph.inputPorts()) inputs.emplace(port.name, sample(port.value));
            for (const auto& port : graph.inoutPorts()) inputs.emplace(port.name, sample(port.in));
            compare(oracle, interpreter, inputs, top + " eval " + std::to_string(step));
        }
    }
    std::cout << "32 evaluations per top graph matched\n";
}

} // namespace

int main(int argc, char** argv) {
    try {
        if (const auto* work = std::getenv("WOLVRIX_GRHSIM_EVENT_MODEL_WORK")) {
            const auto* repository = std::getenv("WOLVRIX_GRHSIM_EVENT_MODEL_REPOSITORY");
            if (!repository) throw std::invalid_argument("Missing event model repository path");
            eventModelWork = work;
            eventModelRepository = repository;
        }
        if (argc == 1 && std::getenv("WOLVRIX_GRHSIM_EVENT_PACKING_TEST")) {
            require(!eventModelWork.empty(), "Missing event packing work directory");
            testEventPacking();
        } else if (argc == 1 && std::getenv("WOLVRIX_GRHSIM_EVENT_CONTRACT_TEST")) {
            require(!eventModelWork.empty(), "Missing event contraction work directory");
            testEventContraction();
        } else if (argc == 1 && std::getenv("WOLVRIX_GRHSIM_SEGMENTATION_TEST")) {
            require(!eventModelWork.empty(), "Missing segmentation work directory");
            testSegmentation();
        } else if (argc == 1 && std::getenv("WOLVRIX_GRHSIM_STRING_CONSTANTS_TEST")) {
            require(!eventModelWork.empty(), "Missing string constants work directory");
            testStringConstants();
        } else if (argc == 1 && std::getenv("WOLVRIX_GRHSIM_MIXED_DECODER_TEST")) {
            require(!eventModelWork.empty(), "Missing mixed decoder work directory");
            testMixedDecoders();
        } else if (argc == 1 && !eventModelWork.empty()) {
            testEventTwoLayerTiming();
        } else if (argc == 1) {
            testPartitionDuplicateConsumers();
            testPartitionDuplicateCapacity();
            testSequential(staged::PartitionMode::Legacy);
            testSequential(staged::PartitionMode::Semantic);
            testFourStateLatch();
            testPrivateReads();
            testCoalescedPrivateCones();
            testPrivateReadBarrier();
            testSemanticPrivateStateReads();
            testInterleavedWriteCoalescing();
            testHeldNba();
            testFixedPoint();
            testEventTwoLayerTiming();
        } else if (argc >= 3 && std::string_view(argv[1]) == "--checkpoint") {
            if (argc == 3) testCheckpoint(argv[2], {});
            else if (argc == 4) testCheckpoint(argv[2], argv[3]);
            else if (argc == 5 && std::string_view(argv[3]) == "--simplify-checkpoint") testCheckpoint(argv[2], argv[4]);
            else throw std::invalid_argument("invalid --checkpoint arguments");
        } else {
            throw std::invalid_argument(
                "usage: grhsim-partition-interpreter-test [--checkpoint partition.json "
                "[simplify.json | --simplify-checkpoint simplify.json]]");
        }
    } catch (const Unsupported& error) {
        std::cout << error.what() << '\n';
        return 77;
    } catch (const std::exception& error) {
        const std::string_view message(error.what());
        if (argc > 1 && (message.starts_with("Unsupported oracle op: ") || message.starts_with("Unsupported oracle system function: "))) {
            std::cout << message << '\n';
            return 77;
        }
        std::cerr << error.what() << '\n';
        return 1;
    }
}
