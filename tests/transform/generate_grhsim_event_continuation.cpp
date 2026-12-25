#include "../../lib/emit/grhsim-emit/runtime_text.hpp"
#include "../../lib/transform/grhsim-partition/skeleton-decisions.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "grhsim_event_continuation_cases.hpp"
#include "transform/grhsim-partition/shape.hpp"
#include "transform/grhsim-simplify/simplify.hpp"

#include <algorithm>
#include <bit>
#include <cstdlib>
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

    Fixture()
    {
        design.markAsTop("top");
        schedule.partitionMode = partition::PartitionMode::EventTwoLayer;
    }

    explicit Fixture(bool observesPulse) : Fixture()
    {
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

enum class Extra { None, DirtyCones, WriteRuns };

void generate(std::ostream& out, bool local, bool observable, std::string_view name, Extra extra = Extra::None)
{
    Fixture fixture(observable);
    const bool dirty = extra == Extra::DirtyCones;
    const bool writeRuns = extra == Extra::WriteRuns;
    if (dirty) fixture.addDirtyCones();
    constexpr auto guarded = slot(publisherWord, 24);
    constexpr auto published = slot(publisherWord, 25);
    if (writeRuns) {
        Words targets{};
        targets.back() = 32;
        fixture.addPublication({"prefix", published, targets, false});
        for (const auto publisher : {guarded, published}) {
            for (int i = 0; i < 5; ++i) {
                targets.back() = 1ULL << i;
                const auto port = (publisher == guarded ? "private_" : "public_") + std::to_string(i);
                fixture.addPublication({port, publisher, targets, true});
            }
        }
    }
    partition::SkeletonOptions options;
    options.activityWordRegisters = local;
    options.elidePerfCounters = true;
    options.maxFunctionOps = 2;
    auto shape = partition::planShape(fixture.design, fixture.graph, fixture.schedule, 1, options.maxFunctionOps,
                                     false, nullptr, false, local, true, !writeRuns, false, 2);
    require(shape.activity.observableEventPulses == observable, "Incorrect pulse observation plan");
    require(!shape.activity.nodePublications[publications[2].publisher].words.empty(),
            "The fixture failed to coalesce inline value and state notifications");
    if (writeRuns) {
        // An unconditional OR of zero leaves the activity bits unchanged.
        // Count the actual flush even when its mask is empty.
        shape.members.push_back("unsigned flushes{};");
        for (const auto publisher : {guarded, published}) {
            auto& code = shape.nodeEpilogues.at(publisher);
            require(code.find("activateWord(") != code.npos, "Expected an accumulated activity word");
            code.insert(0, "++flushes;\n");
        }
    } else {
        require(!shape.nodeSegments[publications[2].publisher].fields.empty(),
                "The coalesced notifications must survive split helpers");
    }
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
        require(compute.find("Sync::orFlag(need_output_, (change_mask != 0));") != compute.npos &&
                compute.find("Sync::orDirty(event_dirty_[0], (change_mask & ") != compute.npos &&
                compute.find("Sync::orDirty(output_dirty_[0], (change_mask & ") != compute.npos, "Missing Compute dirty masks");
        require(compute.find("Sync::orFlag(need_event_, (change_mask != 0));") != compute.npos &&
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

void emitByteFixture(std::ostream& out, Fixture& f, emit::Shape& shape,
                     const partition::SkeletonOptions& options, const std::string& name,
                     const std::string& extra, bool compareState = false)
{
    emit::Skeleton skeleton;
    skeleton.className = name;
    render::addActivity(skeleton, shape.activity, options, 65536);
    render::addInput(skeleton, shape, options.maxFunctionOps);
    render::addEvent(skeleton, shape, options.maxFunctionOps);
    render::addCompute(skeleton, f.graph, f.schedule, shape, options, 1);
    render::addNba(skeleton, shape, options, 1);
    render::addOutput(skeleton, shape, options.maxFunctionOps);
    emit::Skeleton api;
    api.fileStem = "grhsim_" + name;
    render::addPublicApi(api, shape, options);
    for (const auto& member : api.privateMembers)
        if (member.starts_with("bool deferred_negedge_")) skeleton.privateMembers.push_back(member);
    for (auto& fn : api.functions)
        if (fn.name == "init" || fn.name == "eval" || fn.name == "eval_step" ||
            fn.name == "flush_negedge" || fn.name.starts_with("initialize_storage") ||
            (compareState && fn.name == "dumpState"))
            skeleton.functions.push_back(std::move(fn));
    if (compareState) {
        require(hasFunction(skeleton, "dumpState"), "Missing state dump");
    } else if (name == "StickyEntries") {
        require(hasFunction(skeleton, "compute_shared_mask_0"), "Sinks lost shared mask dispatch");
        require(hasFunction(skeleton, "compute_shared_sparse_0"), "Sticky sinks lost sparse dispatch");
    } else if (name != "DemandChain") {
        require(hasFunction(skeleton, "compute_shared_mask_0"), "Sinks lost shared mask dispatch");
        std::string code;
        for (const auto& fn : skeleton.functions)
            for (const auto& statement : fn.statements) code += statement.code;
        require(code.find("grh_run(0U, 1U, 0U, 0U)") != code.npos &&
                code.find("else grh_run(grh_storage_") != code.npos, "Missing checked mask specialization");
        for (const auto& fn : skeleton.functions) {
            if (fn.name.starts_with("compute_shared_mask_")) continue;
            for (const auto& statement : fn.statements)
                require(statement.code.find("grh_ctrl_") == std::string::npos &&
                        statement.code.find("grh_run(") == std::string::npos &&
                        statement.code.find("grh_live & (") == std::string::npos,
                        "A control check escaped the mask loop");
        }
    }
    out << "struct " << name << " {\n    struct Ports {\n";
    for (const auto& member : shape.publicMembers) out << member << '\n';
    out << "} model_;\nTaskRecorder runtime_;\n" << extra;
    if (shape.activity.perfCounters) {
        for (const auto& member : api.publicMembers)
            if (member.starts_with("struct PerfCounters")) out << member << '\n';
        out << "PerfCounters perf_{};\n";
    }
    for (const auto& declaration : skeleton.declarations) out << declaration << '\n';
    for (const auto& member : shape.members) out << member << '\n';
    for (const auto& member : skeleton.privateMembers) out << member << '\n';
    for (const auto& fn : skeleton.functions) {
        out << fn.result << ' ' << fn.name << '(' << fn.parameters << ") {\n";
        for (const auto& statement : fn.statements) out << statement.code << '\n';
        out << "}\n";
    }
    out << "};\n";
    for (const auto& fn : skeleton.functions) {
        auto table = fn.tableDefinition;
        for (auto pos = table.find("::Impl::"); pos != table.npos; pos = table.find("::Impl::"))
            table.erase(pos, 6);
        out << table;
    }
}

enum class WordShift { None, Left, Right };

// Compute the same register from the scalar and packed graphs. Keep the
// enable and both data hops in earlier slots with nonmonotone node IDs.
void generateWordModel(std::ostream& out, bool packed, int width, WordShift direction, const char* name)
{
    Fixture f;
    auto& g = f.graph;
    auto& schedule = f.schedule;
    schedule.capacity = 16;
    schedule.nodes.resize(5);
    schedule.compute = {3, 1, 4, 0, 2};
    for (auto& node : schedule.nodes)
        node.snEvent = partition::Event{partition::EventKind::Gate, {f.clockEdge}};
    const bool shift = direction != WordShift::None;
    const bool left = direction == WordShift::Left;
    const bool wide = width > 64;
    const auto type = [](int w) { return LogicalType{ValueType::Logic, w, false, LogicDomain::TwoState, {}}; };
    const auto word = type(width);
    const auto make = [&](OperationKind kind, std::initializer_list<ValueId> args, const LogicalType& type) {
        const auto op = g.createTemporaryOperation(kind);
        g.replaceOperands(op, {args.begin(), args.size()});
        const auto value = g.createTemporaryValue(type);
        g.addResult(op, value);
        return value;
    };
    const auto x = f.input("x"), y = f.input("y"), z = f.input("z");
    for (auto v : {x, y, z}) g.setValueLogicalType(v, word);
    const auto enable = make(grh::op::bitAnd, {f.enable, f.plain}, f.bit);
    const auto first = make(grh::op::bitXor, {x, y}, word);
    const auto data = make(grh::op::bitNot, {first}, word);
    f.addMember(3, g.valueDef(enable));
    f.addMember(1, g.valueDef(first));
    f.addMember(4, g.valueDef(data));
    const auto slice = [&](ValueId v, int64_t index) {
        const auto bit = make(grh::op::sliceStatic, {v}, f.bit);
        g.setAttr(g.valueDef(bit), "sliceStart", index);
        g.setAttr(g.valueDef(bit), "sliceEnd", index);
        return bit;
    };
    ValueId joined;
    if (wide) {
        joined = make(grh::op::mux, {enable, data, z}, word);
    } else {
        const auto other = f.input("other");
        std::vector<ValueId> lanes;
        for (int i = width - 1; i >= 0; --i) {
            const auto a = make(grh::op::bitAnd, {enable, slice(data, i)}, f.bit);
            const auto b = make(grh::op::bitAnd, {slice(z, i), other}, f.bit);
            lanes.push_back(make(grh::op::bitOr, {a, b}, f.bit));
        }
        joined = make(grh::op::concat, {}, word);
        g.replaceOperands(g.valueDef(joined), lanes);
    }
    auto next = joined;
    if (shift) {
        const int stages = std::bit_width(static_cast<unsigned>(width - 1));
        const auto distance = f.input("distance");
        g.setValueLogicalType(distance, type(stages));
        const auto literal = [&](int w, std::string bits) {
            const auto v = make(grh::op::constant, {}, type(w));
            g.setAttr(g.valueDef(v), "constValue", std::to_string(w) + "'" + bits);
            return v;
        };
        std::vector<ValueId> rows;
        for (int i = 0; i < width; ++i) rows.push_back(slice(joined, i));
        const auto fill = left ? literal(1, "b0") : f.input("fill");
        for (int stage = 1; stage <= stages; ++stage) {
            const int i = stage % stages;
            const int count = 1 << i;
            const auto control = slice(distance, i);
            const auto start = rows.size() - width;
            ValueId pad;
            if (wide && !left && count > 1)
                pad = make(grh::op::mux, {fill, literal(count, "b" + std::string(count, '1')),
                                          literal(count, "b0")}, type(count));
            for (int j = 0; j < width; ++j) {
                const int source = left ? j - count : j + count;
                const auto high = source >= 0 && source < width ? rows[start + source] :
                                  pad ? slice(pad, source - width) : fill;
                rows.push_back(make(grh::op::mux, {control, high, rows[start + j]}, f.bit));
            }
        }
        std::ranges::reverse(rows);
        auto arrayType = type(width * (stages + 1));
        arrayType.shape = {stages + 1};
        const auto array = make(grh::op::concat, {}, arrayType);
        g.replaceOperands(g.valueDef(array), rows);
        const auto last = literal(std::bit_width(static_cast<unsigned>(stages)), "d" + std::to_string(stages));
        next = make(grh::op::sliceArray, {array, last}, word);
    }
    const auto reg = f.operation(grh::op::registerDecl, "held", {}, false);
    grh::setStateLogicalType(g, reg, word);
    schedule.cones.operations.emplace(reg, partition::Cone::Declaration);
    const auto write = f.operation(sim::op::registerWritePort, "store", {f.value(f.clockEdge), f.input("we"), next}, false);
    g.setAttr(write, "regSymbol", std::string("held"));
    g.setAttr(write, "writerOrder", int64_t{0});
    f.addMember(2, write);
    schedule.states.push_back({reg, {}, {2}, {}});
    const auto read = f.operation(grh::op::registerReadPort, "out", {});
    g.setValueLogicalType(f.value(read), word);
    g.setAttr(read, "regSymbol", std::string("held"));
    g.bindOutputPort("observed", f.value(read));
    schedule.cones.operations.emplace(read, partition::Cone::Output);
    schedule.cones.output.push_back(read);
    if (packed) {
        require(wolvrix::lib::transform::simplify::cheapenGraph(g, 1), "Expected a word rewrite");
        if (!wide)
            require(g.opKind(g.valueDef(joined)) == grh::op::bitOr, "Missing packed masked word");
        if (shift)
            require(g.opKind(g.valueDef(next)) == (left ? grh::op::shl : grh::op::bitXor), "Missing word shift");
    }
    const auto visit = [&](auto&& self, ValueId value) -> void {
        const auto op = g.valueDef(value);
        if (!op || schedule.cones.operations.contains(op)) return;
        for (auto arg : g.opOperands(op)) self(self, arg);
        f.addMember(0, op);
    };
    visit(visit, next);
    if (!shift && !wide)
        require(schedule.nodes[0].members.size() == (packed ? 4 : 176), "Unexpected number of word operations");
    partition::buildBoundaries(g, schedule, 1);
    partition::SkeletonOptions options;
    options.dispatch = emit::ComputeDispatch::GsimByte;
    options.elidePerfCounters = packed && !wide;
    const auto local = partition::buildLocalPlan(g, schedule, {}, 1);
    auto shape = partition::planShape(f.design, g, schedule, 1, 256, false, &local, true, false,
                                      options.elidePerfCounters, true, false, wide ? 3840 : 256, true);
    const auto issues = partition::verifyShape(g, schedule, shape, 1, &local);
    if (!issues.empty()) throw std::runtime_error(issues.front());
    const auto& slots = shape.activity.slots;
    require(slots[3] < slots[1] && slots[1] < slots[4] && slots[4] < slots[0] && slots[0] < slots[2],
            "Publication order changed");
    emitByteFixture(out, f, shape, options, name, "", true);
}

void generateDemandChain(std::ostream& out)
{
    Fixture f;
    auto& g = f.graph;
    auto& schedule = f.schedule;
    schedule.capacity = 16;
    schedule.nodes.resize(4);
    schedule.compute = {2, 0, 3, 1};
    for (auto& node : schedule.nodes)
        node.snEvent = partition::Event{partition::EventKind::Gate, {f.clockEdge}};
    const auto gate = f.operation(grh::op::bitAnd, "gate", {f.enable, f.plain});
    const auto first = f.operation(grh::op::bitNot, "first", {f.input("data")});
    const auto second = f.operation(grh::op::bitNot, "second", {f.value(first)});
    const auto state = f.operation(grh::op::registerDecl, "held", {}, false);
    grh::setStateLogicalType(g, state, f.bit);
    schedule.cones.operations.emplace(state, partition::Cone::Declaration);
    const auto x = f.operation(grh::op::bitXor, "x", {f.value(second), f.input("bias")});
    const auto y = f.operation(grh::op::bitXor, "y", {f.input("left"), f.input("right")});
    const auto data = f.operation(grh::op::bitXor, "combined", {f.value(x), f.value(y)});
    const auto write = f.operation(sim::op::registerWritePort, "write",
                                   {f.value(f.clockEdge), f.value(gate), f.value(data)}, false);
    g.setAttr(write, "regSymbol", std::string("held"));
    g.setAttr(write, "writerOrder", std::int64_t{0});
    f.addMember(2, gate);
    f.addMember(0, first);
    f.addMember(3, second);
    for (auto op : {x, y, data}) f.addMember(1, op);
    f.addMember(1, write);
    schedule.nodes[1].kind = partition::NodeKind::Write;
    schedule.states.push_back({state, {}, {1}, {}});
    partition::buildBoundaries(g, schedule, 1);
    partition::SkeletonOptions options;
    options.dispatch = emit::ComputeDispatch::GsimByte;
    const auto local = partition::buildLocalPlan(g, schedule, {}, 1);
    auto shape = partition::planShape(f.design, g, schedule, 1, 64, false, &local,
                                      true, false, true, true, false, 64, true);
    const auto issues = partition::verifyShape(g, schedule, shape, 1, &local);
    if (!issues.empty()) throw std::runtime_error(issues.front());
    const auto& guards = shape.activity.stickyEnable;
    require(guards.contains(1) && guards.at(1).size() == 1 &&
            schedule.boundaries.at(guards.at(1).front()).value == f.value(gate), "Missing guarded write");
    auto bad = shape;
    bad.activity.stickyEnable[0] = {static_cast<std::size_t>(
        std::ranges::find(shape.boundaryValues, f.value(second)) - shape.boundaryValues.begin())};
    require(!partition::verifyShape(g, schedule, bad, 1, &local).empty(), "Accepted a backward demand guard");
    shape.nodePrologues[1] += "++visits;\n";
    emitByteFixture(out, f, shape, options, "DemandChain",
                    "unsigned visits{}; bool held() const { return grh_state_0[0]; }\n");
}

// Two complete, aligned bytes of identical sinks followed by a factored
// enable, primary and derived clocks, a merged tail and two sparse rows.
void generateStickyEntries(std::ostream& out)
{
    Fixture f;
    auto& g = f.graph;
    auto& schedule = f.schedule;
    schedule.capacity = 16;
    schedule.nodes.resize(23);
    for (std::size_t i = 0; i < schedule.nodes.size(); ++i) {
        schedule.nodes[i].snEvent = partition::Event{partition::EventKind::Gate, {f.clockEdge}};
        schedule.compute.push_back(i);
    }
    const auto write = [&](std::size_t node, const std::string& name, ValueId enable, ValueId data) {
        const auto reg = f.operation(grh::op::registerDecl, name, {}, false);
        grh::setStateLogicalType(g, reg, f.bit);
        schedule.cones.operations.emplace(reg, partition::Cone::Declaration);
        const auto fire = schedule.nodes[node].snEvent->detectors.front();
        const auto op = f.operation(sim::op::registerWritePort, name + "_write", {f.value(fire), enable, data}, false);
        g.setAttr(op, "regSymbol", name);
        g.setAttr(op, "writerOrder", std::int64_t{0});
        f.addMember(node, op);
        schedule.states.push_back({reg, {}, {node}, {}});
    };
    std::vector<ValueId> data;
    for (unsigned i = 0; i < 5; ++i) data.push_back(f.input("d" + std::to_string(i)));
    const auto entry = [&](unsigned i) {
        const auto enable = i ? f.input("en" + std::to_string(i)) : f.enable;
        for (unsigned j = 0; j < data.size(); ++j)
            write(i, "entry_" + std::to_string(i) + "_" + std::to_string(j), enable, data[j]);
    };
    for (unsigned i = 0; i < 16; ++i) entry(i);
    const auto both = f.operation(grh::op::bitAnd, "both", {data.back(), f.plain});
    f.addMember(16, both);
    for (unsigned j = 0; j < 4; ++j)
        write(16, "selected_" + std::to_string(j), f.value(both), data[j]);

    const auto count = f.input("count");
    const auto counter = [&](std::size_t node, const std::string& name) {
        const auto old = f.operation(grh::op::registerReadPort, name + "_old", {});
        g.setAttr(old, "regSymbol", name);
        f.addMember(node, old);
        const auto next = f.operation(grh::op::bitNot, name + "_next", {f.value(old)});
        f.addMember(node, next);
        write(node, name, count, f.value(next));
        schedule.states.back().readers.push_back(node);
        const auto read = f.operation(grh::op::registerReadPort, name + "_output", {});
        g.setAttr(read, "regSymbol", name);
        g.bindOutputPort(name + "_out", f.value(read));
        schedule.cones.operations.emplace(read, partition::Cone::Output);
        schedule.cones.output.push_back(read);
    };
    counter(17, "primary");
    for (unsigned i = 0; i < 4; ++i) write(17, "side_" + std::to_string(i), count, data[i]);
    // Separate dirty blocks. Only the pulse revisit clears the first detector.
    const auto pad = f.operation(grh::op::assign, "pad", {f.clock});
    const auto source = f.operation(grh::op::registerReadPort, "derived_clk", {});
    g.setAttr(source, "regSymbol", std::string("primary"));
    for (auto op : {pad, source}) {
        schedule.cones.event.push_back(op);
        schedule.cones.operations.emplace(op, partition::Cone::Event);
    }
    schedule.nodes[18].snEvent->detectors = {f.detector("derived", f.value(source))};
    counter(18, "secondary");

    // Reverse input order to check the private guard's first-write order.
    const auto high = f.input("high_priority");
    const auto low = f.input("low_priority");
    for (unsigned j = 0; j < 4; ++j) {
        const auto name = "merged_" + std::to_string(j);
        write(19, name, low, data[j]);
        const auto later = f.operation(sim::op::registerWritePort, name + "_later",
                                       {f.value(f.clockEdge), high, data[(j + 1) % 4]}, false);
        g.setAttr(later, "regSymbol", name);
        g.setAttr(later, "writerOrder", std::int64_t{1});
        f.addMember(19, later);
    }
    const auto mergedRead = f.operation(grh::op::registerReadPort, "merged_read", {});
    g.setAttr(mergedRead, "regSymbol", std::string("merged_0"));
    g.bindOutputPort("merged_out", f.value(mergedRead));
    schedule.cones.operations.emplace(mergedRead, partition::Cone::Output);
    schedule.cones.output.push_back(mergedRead);
    entry(20);
    write(21, "unrelated", f.input("gap_en"), f.input("gap_data"));
    entry(22);
    partition::buildBoundaries(g, schedule, 1);
    partition::SkeletonOptions options;
    options.dispatch = emit::ComputeDispatch::GsimByte;
    options.maxFunctionOps = 2;
    const auto local = partition::buildLocalPlan(g, schedule, {}, 1);
    auto shape = partition::planShape(f.design, g, schedule, 1, options.maxFunctionOps, false, &local,
                                      true, false, true, true, false, 64, true, true);
    const auto issues = partition::verifyShape(g, schedule, shape, 1, &local);
    if (!issues.empty()) throw std::runtime_error(issues.front());
    require(shape.activity.stickyEnable.size() == 21 && shape.activity.eventBlockCount == 2 &&
            shape.privateWrites.contains(0) && !shape.privateWrites.contains(16) &&
            shape.privateWrites.contains(19) && shape.activity.stickyEnable.at(19).size() == 2 &&
            shape.nodeEpilogues[19].ends_with("Sync::orByte(active_[2], 8U);\n") &&
            schedule.boundaries[shape.activity.stickyEnable.at(16).front()].value == f.plain,
            "Incorrect private, factored or derived-clock sticky fixture");
    const auto& initial = shape.boundarySlots.at(shape.activity.stickyEnable.at(0).front());
    std::string slots;
    for (const auto& state : schedule.states) {
        const auto& cells = shape.backdoor->states;
        const auto cell = std::ranges::find(cells, state.declaration, &emit::BackdoorPlan::State::declaration);
        require(cell != cells.end() && !cell->pool, "Missing sticky state binding");
        slots += std::to_string(cell->slot) + ",";
    }
    shape.nodePrologues[17].insert(0, "++primaryVisits;\n");
    shape.nodePrologues[18].insert(0, "++secondaryVisits;\n");
    emitByteFixture(out, f, shape, options, "StickyEntries",
        "unsigned primaryVisits{}, secondaryVisits{};\n"
        "void prime() { model_.enable = " + initial + " = 1; }\n"
        "bool cell(unsigned row, unsigned column = 0) const {\n"
        "    constexpr unsigned slots[] = {" + slots + "};\n"
        "    return grh_state_0[slots[5 * row + column]];\n}\n");
}

// A full word of three-bucket rows, followed by a word of edge pairs
// whose union has a hole and no finite upper bound.
void generateWriteRanges(std::ostream& out)
{
    Fixture f;
    auto& g = f.graph;
    auto& schedule = f.schedule;
    const auto index = f.input("index");
    const LogicalType byte{ValueType::Logic, 8, false, LogicDomain::TwoState, {}};
    g.setValueLogicalType(index, byte);
    const auto clean = f.input("clean"), reset = f.input("reset"), data = f.input("data");
    const auto hold = f.input("hold");
    schedule.capacity = 16;
    schedule.nodes.resize(128);
    for (unsigned i = 0; i < schedule.nodes.size(); ++i) {
        schedule.compute.push_back(i);
        schedule.nodes[i].snEvent = partition::Event{partition::EventKind::Gate, {f.clockEdge}};
        const auto name = "bucket_" + std::to_string(i);
        const auto reg = f.operation(grh::op::registerDecl, name, {}, false);
        grh::setStateLogicalType(g, reg, f.bit);
        schedule.cones.operations.emplace(reg, partition::Cone::Declaration);
        schedule.states.push_back({reg, {}, {i}, {}});
        const auto add = [&](OperationKind kind, std::initializer_list<ValueId> args) {
            const auto op = f.operation(kind, "term_" + std::to_string(f.ordinal++), args);
            f.addMember(i, op);
            return f.value(op);
        };
        const auto zero = add(grh::op::constant, {});
        g.setAttr(g.valueDef(zero), "constValue", std::string("1'b0"));
        std::vector<ValueId> enables;
        const auto first = i < 64 ? 2 + 3 * i : i;
        for (unsigned j = 0; j < (i < 64 ? 3U : 2U); ++j) {
            const auto bound = add(grh::op::constant, {});
            g.setValueLogicalType(bound, byte);
            g.setAttr(g.valueDef(bound), "constValue", "8'd" + std::to_string(first + j));
            const auto op = i < 64 ? grh::op::eq : j ? grh::op::ge : grh::op::lt;
            const auto match = add(op, {index, bound});
            const auto selected = add(grh::op::bitAnd, {match, add(grh::op::bitNot, {hold})});
            enables.push_back(add(grh::op::bitAnd, {selected, f.enable}));
        }
        int order = 0;
        const auto write = [&](ValueId enable, ValueId value) {
            const auto op = f.operation(sim::op::registerWritePort, name + "_" + std::to_string(order),
                                        {f.value(f.clockEdge), enable, value}, false);
            g.setAttr(op, "regSymbol", name);
            g.setAttr(op, "writerOrder", std::int64_t{order++});
            f.addMember(i, op);
        };
        write(clean, zero);
        for (unsigned j = 0; j < enables.size(); ++j) write(enables[j], j == 1 ? f.plain : data);
        write(reset, zero);
    }
    partition::buildBoundaries(g, schedule, 1);
    partition::SkeletonOptions options;
    options.dispatch = emit::ComputeDispatch::GsimByte;
    options.maxFunctionOps = 64;
    const auto local = partition::buildLocalPlan(g, schedule, {}, 1);
    auto shape = partition::planShape(f.design, g, schedule, 1, options.maxFunctionOps, false, &local,
                                      true, false, true, true, false, 64, true);
    const auto issues = partition::verifyShape(g, schedule, shape, 1, &local);
    if (!issues.empty()) throw std::runtime_error(issues.front());
    require(shape.privateWrites.size() == 128 && shape.privateWrites.at(0).controls.size() == 4 &&
            shape.privateWrites.at(64).index.empty() && shape.privateWrites.at(64).controls.size() == 4,
            "Wrong edge control selection");
    const auto reject = [&](auto mutate) {
        auto bad = shape;
        mutate(bad.privateWrites.at(64));
        require(!partition::verifyShape(g, schedule, bad, 1, &local).empty(),
                "Invalid control proof passed verification");
    };
    reject([](auto& guard) { guard.controls.front().high = true; });
    reject([](auto& guard) { guard.controls.back().cell = guard.controls.front().cell; });
    reject([](auto& guard) { guard.flushBeforeClose = 0; });
    emitByteFixture(out, f, shape, options, "WriteRanges", "");
}
} // namespace

int main(int argc, char** argv)
{
    try {
        require(argc == 2, "Expected a path for the generated continuation fixture");
        // The generated code exercises optimizations disabled in provenance mode.
        unsetenv("GRHSIM_TRACK_PROVENANCE");
        std::ofstream out(argv[1]);
        out.exceptions(std::ios::failbit | std::ios::badbit);
        // This single-TU fixture bypasses the model writer and has no cluster-specific section.
        out << "#define GRHSIM_LAMBDA_TEXT\n#define GRHSIM_LAMBDA_FRONT\n";
        out << emit::runtimeHeader << emit::runtimeSource;
        generate(out, false, false, "MemberWordContinuation");
        generate(out, true, false, "LocalWordContinuation");
        generate(out, true, true, "ObservablePulseContinuation");
        generate(out, true, false, "DirtyCones", Extra::DirtyCones);
        generate(out, false, false, "WriteRunContinuation", Extra::WriteRuns);
        generateStickyEntries(out);
        generateDemandChain(out);
        const auto pair = [&](int width, WordShift direction, const char* reference, const char* packed) {
            generateWordModel(out, false, width, direction, reference);
            generateWordModel(out, true, width, direction, packed);
        };
        pair(35, WordShift::None, "ScalarWord", "MaskedWord");
        pair(5, WordShift::Right, "ScalarShift", "PackedShift");
        out << "#if defined(__BITINT_MAXWIDTH__) && __BITINT_MAXWIDTH__ >= 2048\n";
        pair(164, WordShift::Left, "ScalarWideLeft", "PackedWideLeft");
        pair(110, WordShift::Right, "ScalarWideRight", "PackedWideRight");
        out << "#endif\n";
        generateWriteRanges(out);
        out.close();
    } catch (const std::exception& error) {
        std::cerr << "GRHSIM event continuation fixture: " << error.what() << '\n';
        return 1;
    }
}
