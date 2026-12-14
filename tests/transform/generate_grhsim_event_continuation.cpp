#include "../../lib/transform/grhsim-partition/skeleton-decisions.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "grhsim_event_continuation_cases.hpp"
#include "transform/grhsim-partition/shape.hpp"

#include <algorithm>
#include <bit>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <stdexcept>
#include <vector>

namespace {
using namespace wolvrix::lib::core;
using namespace grhsim_continuation_test;
namespace grh = wolvrix::lib::dialect::grh;
namespace sim = wolvrix::lib::dialect::grhsim;
namespace partition = wolvrix::lib::transform::partition;
namespace emit = wolvrix::lib::transform::emit;
namespace render = emit::skeleton_detail;

void require(bool condition, std::string_view message)
{
    if (!condition)
        throw std::runtime_error(std::string(message));
}

struct Fixture {
    Design design;
    Graph& graph = design.createGraph("top");
    partition::Schedule schedule;
    const LogicalType bit{ValueType::Logic, 1, false, LogicDomain::TwoState, {}};
    const ValueId clock = input("clock");
    const ValueId plain = input("plain");
    const ValueId enable = input("enable");
    const OperationId clockEdge = detector("edge", clock);
    std::size_t ordinal = 0;

    explicit Fixture(bool observesPulse)
    {
        design.markAsTop("top");
        schedule.partitionMode = partition::PartitionMode::EventTwoLayer;
        schedule.nodes.resize(slotCount);
        for (std::size_t i = 0; i < slotCount; ++i) {
            const auto mask = 1ULL << (i % wordBits);
            auto& node = schedule.nodes[i];
            node.snEvent = (mask & (gateBack | gateForward)) || i == callSlot
                ? partition::Event{partition::EventKind::Gate, {clockEdge}}
                : partition::Event{partition::EventKind::Top, {}};
            schedule.compute.push_back(i);
        }

        addBoundary(plain, partition::noNode, {slot(0, 4)}, false);
        for (const auto& publication : publications) addPublication(publication);
        for (const auto& publication : nbaPublications) addPublication(publication);
        // Split the coalesced publisher across segment helpers.
        const auto separated = operation(grh::op::assign, "extra_local", {enable});
        addMember(publications[2].publisher, separated);

        const auto call = operation(sim::op::systemTask, "edge_call", {value(clockEdge), enable}, false);
        graph.setAttr(call, "name", std::string("$display"));
        graph.setAttr(call, "procKind", std::string("always"));
        graph.setAttr(call, "eventDriven", true);
        graph.setAttr(call, "hasTiming", true);
        addMember(callSlot, call);

        // A dead synthetic fire expression must not force another Event pass.
        operation(grh::op::bitOr, "dead_pulse_or", {value(clockEdge), plain});
        if (observesPulse) {
            constexpr auto reader = slot(0, 8);
            addBoundary(value(clockEdge), partition::noNode, {reader}, false);
            const auto sampledPulse = value(schedule.nodes[reader].members.back());
            graph.bindOutputPort("pulse_out", sampledPulse);
            schedule.boundaries.push_back({sampledPulse, reader, {}, false, true});
        }
    }

    ValueId input(std::string_view name)
    {
        const auto value = graph.createValue(graph.internSymbol(name), bit);
        graph.bindInputPort(name, value);
        return value;
    }

    OperationId operation(OperationKind kind, std::string_view name,
                          std::initializer_list<ValueId> operands, bool result = true)
    {
        const auto op = graph.createOperation(kind, graph.internSymbol(name));
        for (auto operand : operands) graph.addOperand(op, operand);
        if (result) graph.addResult(op, graph.createTemporaryValue(bit));
        return op;
    }

    ValueId value(OperationId operation) const
    {
        return graph.opResults(operation).front();
    }

    OperationId detector(std::string_view name, ValueId inputValue)
    {
        const auto op = operation(sim::op::edgeDetect, name, {inputValue});
        graph.setAttr(op, "edge", std::string("posedge"));
        graph.setAttr(op, "prevInit", std::string("1'h0"));
        graph.setAttr(op, "sampleScope", std::string("event-round"));
        graph.setAttr(op, "historyUpdate", std::string("unconditional"));
        schedule.cones.event.push_back(op);
        schedule.cones.operations.emplace(op, partition::Cone::Event);
        return op;
    }

    void addMember(std::size_t node, OperationId member)
    {
        schedule.nodes[node].members.push_back(member);
        schedule.cones.operations.emplace(member, partition::Cone::Compute);
    }

    void addDirtyCones()
    {
        const auto append = [&](partition::Cone cone, OperationId op) {
            (cone == partition::Cone::Event ? schedule.cones.event : schedule.cones.output).push_back(op);
            schedule.cones.operations.emplace(op, cone);
            return value(op);
        };
        const auto event = partition::Cone::Event;
        const auto output = partition::Cone::Output;
        const auto constant = [&](std::string_view name, bool bitValue) {
            const auto op = operation(grh::op::constant, name, {});
            graph.setAttr(op, "constValue", std::string(bitValue ? "1'h1" : "1'h0"));
            return op;
        };
        const auto one = append(event, constant("event_one", true));
        const auto off = append(event, constant("event_zero", false));
        // Two independent sources share block 61. Only the first feeds block 62
        // and the detector in the partial second word. Block 63 reads its sibling.
        const auto pad = [&](std::size_t block) {
            while (schedule.cones.event.size() < block * 2)
                append(event, operation(grh::op::assign, "pad_" + std::to_string(ordinal++), {one}));
        };
        pad(61);
        const auto a = append(event, operation(grh::op::assign, "copy_a", {input("a")}));
        const auto b = append(event, operation(grh::op::assign, "copy_b", {input("b")}));
        const auto live = append(event, operation(grh::op::mux, "live", {a, one, off}));
        pad(63);
        append(event, operation(grh::op::bitAnd, "sibling", {b, one}));
        pad(64);
        detector("live_edge", live);

        const auto fixed = append(output, constant("output_one", true));
        const auto copy = append(output, operation(grh::op::assign, "copy_plain", {plain}));
        graph.bindOutputPort("fixed", fixed);
        graph.bindOutputPort("raw", plain);
        graph.bindOutputPort("chain", append(output, operation(grh::op::bitAnd, "chain_op", {copy, fixed})));
        graph.bindOutputPort("via_event", append(output, operation(grh::op::assign, "event_data", {live})));
        for (const auto* name : {"inline_state", "nba_gate"}) {
            const auto read = operation(grh::op::registerReadPort, std::string(name) + "_read", {});
            graph.setAttr(read, "regSymbol", std::string(name) + "_storage");
            graph.bindOutputPort(std::string(name) + "_out", append(output, read));
        }
        const auto source = value(graph.findOperation("inline_value_publication"));
        graph.bindOutputPort("via_compute", append(output, operation(grh::op::assign, "compute_data", {source})));

        // Adjacent decoder rows feed distinct Output scopes and port batches.
        const auto select = input("select_row");
        constexpr auto decoder = slot(publisherWord, 23);
        schedule.boundaries.push_back({select, partition::noNode, {decoder}, false});
        schedule.nodes[decoder].decodeFamily = 0;
        auto& family = schedule.decodeFamilies.emplace_back(partition::DecodeFamily{select, {}});
        for (std::size_t i = 0; i < 2; ++i) {
            const auto key = value(constant("key_" + std::to_string(i), i != 0));
            const auto row = operation(grh::op::eq, "row_" + std::to_string(i), {select, key});
            addMember(decoder, row);
            family.rows.push_back({i, row, value(row)});
            graph.bindOutputPort("d" + std::to_string(i), append(output,
                operation(grh::op::assign, "decode_" + std::to_string(i), {value(row)})));
        }

        const auto selector = input("mux_select");
        const auto zero = append(output, constant("mux_zero", false));
        graph.bindOutputPort("mux_bit", append(output, operation(grh::op::mux, "invert", {selector, zero, fixed})));
        for (const auto width : {32, 33, 64}) {
            const auto size = std::to_string(width);
            const LogicalType type{ValueType::Logic, width, false, LogicDomain::TwoState, {}};
            const auto literal = [&](std::string bits) {
                const auto op = graph.createTemporaryOperation(grh::op::constant);
                graph.addResult(op, graph.createTemporaryValue(type));
                graph.setAttr(op, "constValue", size + "'h" + bits);
                return append(output, op);
            };
            const auto t = width == 64 ? literal("8000000000000003") : graph.createTemporaryValue(type);
            if (width != 64) graph.bindInputPort("data" + size, t);
            const auto f = literal(width == 32 ? "0" : width == 33 ? "1ffffffff" : "5");
            const auto mux = graph.createTemporaryOperation(grh::op::mux);
            for (auto arg : {selector, t, f}) graph.addOperand(mux, arg);
            graph.addResult(mux, graph.createTemporaryValue(type));
            graph.bindOutputPort("mux" + size, append(output, mux));
        }
        const auto state = operation(grh::op::registerReadPort, "event_state_output", {});
        graph.setAttr(state, "regSymbol", std::string("event_state_storage"));
        graph.bindOutputPort("state_out", append(output, state));
    }

    void addBoundary(ValueId source, std::size_t producer, const std::vector<partition::NodeId>& consumers, bool event)
    {
        schedule.boundaries.push_back({source, producer, consumers, event});
        for (const auto consumer : consumers)
            addMember(consumer, operation(grh::op::assign, "consumer_" + std::to_string(ordinal++), {source}));
    }

    void addPublication(const Publication& publication)
    {
        const std::string name(publication.name);
        const auto source = input(name);
        const auto publisher = publication.publisher;
        std::vector<partition::NodeId> targets;
        for (std::size_t word = 0; word < wordCount; ++word) {
            for (auto remaining = publication.targets[word]; remaining; remaining &= remaining - 1)
                targets.push_back(slot(word, std::countr_zero(remaining)));
        }
        if (!publication.state) {
            const auto op = operation(grh::op::assign, name + "_publication", {source});
            addMember(publisher, op);
            if (publication.resample)
                detector(name + "_event", value(op));
            // Synthetic backward data edges exercise the general publication lowering.
            addBoundary(value(op), publisher, targets, publication.resample);
            return;
        }

        const auto stateName = name + "_storage";
        const auto stateAttr = publication.latch ? "latchSymbol" : "regSymbol";
        const auto declaration = operation(publication.latch ? grh::op::latch : grh::op::registerDecl,
                                           stateName, {}, false);
        grh::setStateLogicalType(graph, declaration, bit);
        schedule.cones.operations.emplace(declaration, partition::Cone::Declaration);
        const auto read = [&] {
            const auto kind = publication.latch ? grh::op::latchReadPort : grh::op::registerReadPort;
            const auto op = operation(kind, "state_read_" + std::to_string(ordinal++), {});
            graph.setAttr(op, stateAttr, stateName);
            return op;
        };
        for (const auto consumer : targets) addMember(consumer, read());
        if (publication.resample) {
            const auto op = read();
            schedule.cones.event.push_back(op);
            schedule.cones.operations.emplace(op, partition::Cone::Event);
            detector(name + "_event", value(op));
        }
        // The latch enable doubles as its one-bit write mask.
        const auto write = publication.latch
            ? operation(sim::op::latchWritePort, name + "_write", {enable, source, enable}, false)
            : operation(sim::op::registerWritePort, name + "_write", {value(clockEdge), enable, source}, false);
        graph.setAttr(write, stateAttr, stateName);
        graph.setAttr(write, "writerOrder", std::int64_t{0});
        auto& state = schedule.states.emplace_back(partition::State{declaration, std::move(targets), {}, {}});
        if (publisher == slotCount) {
            state.nba.push_back(write);
            schedule.cones.operations.emplace(write, partition::Cone::Compute);
        } else {
            state.writers.push_back(publisher);
            addMember(publisher, write);
        }
    }
};

bool hasFunction(const emit::Skeleton& skeleton, std::string_view name)
{
    return std::ranges::find(skeleton.functions, name, &emit::ModelFunction::name) != skeleton.functions.end();
}

void generate(std::ostream& out, bool local, bool observable, std::string_view name, bool dirty = false)
{
    Fixture fixture(observable);
    if (dirty) fixture.addDirtyCones();
    partition::SkeletonOptions options;
    options.activityWordRegisters = local;
    options.elidePerfCounters = true;
    options.maxFunctionOps = 2;
    auto shape = partition::planShape(fixture.design, fixture.graph, fixture.schedule, 1, options.maxFunctionOps,
                                     false, nullptr, false, local, true, true, false, 2);
    require(shape.activity.observableEventPulses == observable, "Incorrect pulse observation plan");
    require(!shape.activity.nodePublications[publications[2].publisher].words.empty(),
            "The fixture failed to coalesce inline value and state notifications");
    require(!shape.nodeSegments[publications[2].publisher].fields.empty(),
            "The coalesced notifications must survive split helpers");
    require(shape.activity.valueFallbacks.size() == 2, "Shared value row was not interned");
    require(shape.activity.stateTableEntries != 0, "Missing shared state table");

    emit::Skeleton skeleton;
    skeleton.fileStem = "continuation";
    render::addActivity(skeleton, shape.activity, options, 65536);
    render::addInput(skeleton, shape, options.maxFunctionOps);
    if (dirty) {
        const auto one = fixture.value(fixture.graph.findOperation("event_one"));
        const auto fixed = fixture.value(fixture.graph.findOperation("output_one"));
        require(!shape.activity.eventValueBlocks.contains(one) && !shape.activity.hasOutputDirty(fixed),
                "Constants must not wake other scopes");
        // Count Event visits independently of the Compute dispatch configuration.
        shape.activity.dynamicCounts = true;
        skeleton.privateMembers.push_back("std::uint64_t grh_count_event_blocks_{}, grh_count_event_total_{};");
    }
    render::addEvent(skeleton, shape, options.maxFunctionOps);
    shape.activity.dynamicCounts = false;
    render::addCompute(skeleton, fixture.graph, fixture.schedule, shape, options, 1);
    render::addNba(skeleton, shape, options, 1);
    if (dirty) {
        render::addOutput(skeleton, shape, options.maxFunctionOps);
        std::string event, live, output, compute;
        for (const auto& function : skeleton.functions) {
            if (function.name.starts_with("p_event_scope_"))
                require(function.parameters.ends_with("bool& __restrict__ has_event"), "Aliased event flag");
            for (const auto& statement : function.statements) {
                if (function.name == "p_event_scope_61") event += statement.code;
                if (function.name == "p_event_scope_62") live += statement.code;
                if (function.name.starts_with("p_output_scope_")) output += statement.code;
                if (function.name.starts_with("compute_")) compute += statement.code;
            }
        }
        const auto flush = "event_dirty_[0] |= grh_local_event_dirty_0;";
        require(event.find("grh_local_event_dirty_0 |= (change_mask & ") != event.npos &&
                event.find(flush) != event.npos && event.find(flush) == event.rfind(flush) &&
                event.find("if (next !=") == event.npos, "Event mask did not flush exactly once");
        require(live.find("grh_local_need_output |= (change_mask != 0)") != live.npos &&
                live.find("need_output_ |= grh_local_need_output;") != live.npos &&
                live.find("__builtin_unpredictable") == live.npos, "Event mux or Output request was branched");
        require(output.find("grh_local_output_port_dirty_0 |= (change_mask & ") != output.npos &&
                output.find("if (next !=") == output.npos && output.find("__builtin_unpredictable") == output.npos,
                "Branched Output publication or constant select");
        require(compute.find("need_output_ |= (change_mask != 0);") != compute.npos &&
                compute.find("event_dirty_[0] |= (change_mask & ") != compute.npos &&
                compute.find("output_dirty_[0] |= (change_mask & ") != compute.npos, "Missing Compute dirty masks");
        require(compute.find("need_event_ |= (change_mask != 0);") != compute.npos &&
                compute.find("const auto change_mask = -static_cast<std::uint64_t>(next != grh_state_") != compute.npos,
                "Missing masked state resample");
        emit::Skeleton api;
        api.fileStem = "grhsim_continuation";
        render::addPublicApi(api, shape, options);
        for (auto& function : api.functions)
            if (function.name == "init" || function.name == "eval" || function.name.starts_with("initialize_storage"))
                skeleton.functions.push_back(std::move(function));
    }
    require(hasFunction(skeleton, "activateBackwardValue"), "Missing backward value table helper");
    require(hasFunction(skeleton, "activateBackwardState"), "Missing backward state table helper");
    const auto compute = std::ranges::find(skeleton.functions, "p_compute", &emit::ModelFunction::name);
    const auto nba = std::ranges::find(skeleton.functions, "p_nba", &emit::ModelFunction::name);
    require(compute != skeleton.functions.end() && compute->result == "bool" &&
            compute->parameters == "bool has_event" && nba != skeleton.functions.end() &&
            nba->result == "bool" && nba->parameters == "bool has_event", "Unexpected event phase ABI");

    out << "struct " << name << " {\n";
    out << "    struct Ports {\n";
    for (const auto& member : shape.publicMembers) out << member << '\n';
    out << "    } model_;\n";
    out << "    TaskRecorder runtime_;\n";
    for (const auto& table : skeleton.tables) {
        out << "    static constexpr std::size_t " << table.name << "[] = {";
        for (const auto value : table.entries) out << value << "ULL, ";
        out << "};\n";
    }
    for (const auto& declaration : skeleton.declarations) out << declaration << '\n';
    for (const auto& member : shape.members) out << member << '\n';
    for (const auto& member : skeleton.privateMembers) out << member << '\n';
    const auto edge = std::ranges::find(shape.eventDetectorSlots, fixture.clockEdge,
        &std::pair<OperationId, std::string>::first);
    require(edge != shape.eventDetectorSlots.end(), "Missing clock pulse member");
    out << "    bool pulse() const { return " << edge->second << " != 0; }\n";
    out << "    void fire() { " << edge->second << " = 1; }\n";
    out << "    void setSource(std::size_t index, bool changed, bool nba) {\n"
        << "        switch (nba ? index + " << publications.size() << " : index) {\n";
    for (std::size_t i = 0; i < publications.size(); ++i)
        out << "        case " << i << ": model_." << publications[i].name << " = changed; break;\n";
    for (std::size_t i = 0; i < nbaPublications.size(); ++i)
        out << "        case " << i + publications.size() << ": model_." << nbaPublications[i].name
            << " = changed; break;\n";
    out << "        default: throw std::runtime_error(\"bad publication index\");\n"
        << "        }\n"
        << "    }\n";
    out << "    bool runPublisher(std::size_t slot) {\n"
        << "        const auto mask = std::uint64_t{1} << (slot % 64);\n"
        << "        active_[" << publisherWord << "] |= mask;\n";
    // Restrict eligibility to one publisher so pending target bits remain
    // observable, including transitions in words the production scan has passed.
    const auto word = "compute_word_" + std::to_string(publisherWord);
    if (local)
        out << "        return " << word << "(mask, mask);\n";
    else
        out << "        bool again = false;\n"
            << "        " << word << "(mask, again);\n"
            << "        return again;\n";
    out << "    }\n";
    for (const auto& function : skeleton.functions) {
        out << function.result << ' ' << function.name << '(' << function.parameters << ") {\n";
        if (function.name == "p_output" || function.name == "p_output_effects")
            out << "++runtime_.outputCalls;\n";
        for (const auto& statement : function.statements) out << statement.code << '\n';
        out << "}\n";
    }
    out << "};\n";
}
} // namespace

int main(int argc, char** argv)
{
    try {
        require(argc == 2, "Expected a path for the generated continuation fixture");
        std::ofstream out(argv[1]);
        out.exceptions(std::ios::failbit | std::ios::badbit);
        generate(out, false, false, "MemberWordContinuation");
        generate(out, true, false, "LocalWordContinuation");
        generate(out, true, true, "ObservablePulseContinuation");
        generate(out, true, false, "DirtyCones", true);
        out.close();
    } catch (const std::exception& error) {
        std::cerr << "GRHSIM event continuation fixture: " << error.what() << '\n';
        return 1;
    }
}
