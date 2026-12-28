#include "../../lib/emit/grhsim-emit/runtime_text.hpp"
#include "../../lib/transform/grhsim-emit/shape-internal.hpp"
#include "../../lib/transform/grhsim-emit/shared-rows.hpp"
#include "../../lib/transform/grhsim-partition/skeleton-decisions.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim-partition/shape.hpp"

#include <algorithm>
#include <array>
#include <fstream>
#include <iostream>
#include <stdexcept>

namespace {
using namespace wolvrix::lib::core;
namespace grh = wolvrix::lib::dialect::grh;
namespace sim = wolvrix::lib::dialect::grhsim;
namespace partition = wolvrix::lib::transform::partition;
namespace emit = wolvrix::lib::transform::emit;
namespace plan = partition::skeleton_detail;
using Scan = plan::ComputeWord::Scan;
using partition::EventKind;

constexpr std::size_t wordBits = emit::activityWordBits;
constexpr std::size_t slotCount = 3 * wordBits + 3;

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
    std::array<OperationId, 2> detectors;

    Fixture()
    {
        design.markAsTop("top");
        detectors = {addDetector("clk_a", "rise_a"), addDetector("clk_b", "rise_b")};
        const auto data = input("data");
        const partition::Event top{EventKind::Top, {}};
        const partition::Event gateA{EventKind::Gate, {detectors[0]}};
        const partition::Event gateB{EventKind::Gate, {detectors[1]}};
        const partition::Event gateBoth{EventKind::Gate, {detectors[0], detectors[1]}};
        const std::array mixed{top, gateA, gateB, gateBoth};
        schedule.partitionMode = partition::PartitionMode::EventTwoLayer;
        schedule.nodes.resize(slotCount);
        for (std::size_t slot = 0; slot < slotCount; ++slot) {
            const auto nodeId = slotCount - 1 - slot;
            const auto op = unary(grh::op::bitNot, "inv_" + std::to_string(slot), data);
            schedule.cones.operations.emplace(op, partition::Cone::Compute);
            auto& node = schedule.nodes[nodeId];
            node.members = {op};
            const auto word = slot / wordBits;
            node.snEvent = word == 2 ? mixed[slot % mixed.size()] : word == 1 ? gateA : top;
            // Make the old gate disagree with sn_event in both directions.
            if (node.snEvent->kind == EventKind::Top)
                node.gate = {detectors[1]};
            schedule.compute.push_back(nodeId);
        }
    }

    ValueId input(std::string_view name)
    {
        const auto value = graph.createValue(graph.internSymbol(name), bit);
        graph.bindInputPort(name, value);
        return value;
    }

    OperationId unary(OperationKind kind, std::string_view name, ValueId operand)
    {
        const auto op = graph.createOperation(kind, graph.internSymbol(name));
        graph.addOperand(op, operand);
        graph.addResult(op, graph.createTemporaryValue(bit));
        return op;
    }

    OperationId addDetector(std::string_view clock, std::string_view name)
    {
        const auto op = unary(sim::op::edgeDetect, name, input(clock));
        graph.setAttr(op, "edge", std::string("posedge"));
        graph.setAttr(op, "prevInit", std::string("1'h0"));
        graph.setAttr(op, "sampleScope", std::string("event-round"));
        graph.setAttr(op, "historyUpdate", std::string("unconditional"));
        schedule.cones.event.push_back(op);
        schedule.cones.operations.emplace(op, partition::Cone::Event);
        return op;
    }
};

void checkPlan(const Fixture& fixture, const emit::Shape& shape, const partition::SkeletonOptions& options,
               Scan scan, const std::array<std::string, 2>& pulses)
{
    const auto predicate = [](const std::string& pulse) { return "(" + pulse + " != 0)"; };
    const auto gateA = predicate(pulses[0]);
    const auto gateB = predicate(pulses[1]);
    const auto either = gateA + " || " + gateB;
    using Masks = decltype(plan::ComputeWord::masks);
    const std::array expected{
        Masks{{"true", UINT64_MAX}},
        Masks{{gateA, UINT64_MAX}},
        Masks{{"true", 0x1111111111111111ULL}, {gateA, 0x2222222222222222ULL},
              {gateB, 0x4444444444444444ULL}, {either, 0x8888888888888888ULL}},
        Masks{{"true", 0x7ULL}},
    };
    const std::span slots(fixture.schedule.compute);
    for (std::size_t word = 0; word < expected.size(); ++word) {
        const auto begin = word * wordBits;
        const auto count = std::min(wordBits, slots.size() - begin);
        const auto nodes = slots.subspan(begin, count);
        const auto layout = plan::planComputeWord(shape, nodes, options);
        require(layout.scan == scan && layout.masks == expected[word], "Unexpected event Compute word layout");
        require(layout.gated == (word != 0 || scan != Scan::LocalSwitch),
                "LocalSwitch may bypass masking only for the full Top word");
        const std::array<std::string_view, 4> mixed{"true", gateA, gateB, either};
        for (std::size_t bit = 0; bit < nodes.size(); ++bit) {
            const auto node = nodes[bit];
            const std::string_view gate = word == 2 ? mixed[bit % mixed.size()] :
                word == 1 ? std::string_view(gateA) : "true";
            require(shape.activity.slots.at(node) == begin + bit && shape.nodeGates.at(node) == gate,
                    "Compute slot order or resolved sn_event predicate changed");
        }
        if (scan != Scan::Straight)
            continue;
        for (std::size_t first = 0; first < nodes.size();) {
            const auto end = plan::straightGroupEnd(first, nodes.size());
            plan::StraightGroup group;
            std::uint64_t expectedMask = 0;
            for (std::size_t bit = first; bit < end; ++bit) {
                expectedMask |= std::uint64_t{1} << bit;
                const bool gated = word == 1 || (word == 2 && bit % mixed.size() != 0);
                require(plan::planStraightBit(group, shape, nodes[bit], bit) == gated,
                        "Unexpected Straight bit guard");
            }
            require(group.mask == expectedMask && group.gated == (word == 1 || word == 2),
                    "Unexpected Straight group guard");
            first = end;
        }
    }
}

void generate(std::ostream& out, const Fixture& fixture, Scan scan, std::string_view name,
              bool gsimByteDispatch = false, bool allGated = false, bool grouped = false)
{
    partition::SkeletonOptions options;
    options.dispatch = gsimByteDispatch ? emit::ComputeDispatch::GsimByte :
        scan == Scan::Straight ? emit::ComputeDispatch::Straight : emit::ComputeDispatch::Switch;
    options.activityWordRegisters = scan == Scan::LocalSwitch;
    options.elidePerfCounters = true;
    // Exercise p_compute's batch-helper ABI while rendering multiple words.
    options.maxFunctionOps = gsimByteDispatch ? 16 : 2;
    if (allGated) options.gsimByteBatchBudget = 1 << 20;
    if (grouped) options.maxFunctionOps = 8;
    auto shape = partition::planShape(fixture.design, fixture.graph, fixture.schedule, 1, options.maxFunctionOps,
                                     false, nullptr, false, options.activityWordRegisters, true,
                                     false, false, std::nullopt, gsimByteDispatch);
    require(shape.eventDetectorSlots.size() == fixture.detectors.size(), "Missing event pulse slots");
    std::array<std::string, 2> pulses;
    for (std::size_t i = 0; i < pulses.size(); ++i) {
        require(shape.eventDetectorSlots[i].first == fixture.detectors[i], "Unexpected event pulse order");
        pulses[i] = shape.eventDetectorSlots[i].second;
    }
    if (!allGated) checkPlan(fixture, shape, options, scan, pulses);

    // Substitute observable test callbacks for the node payloads. The predicates,
    // slot map, dispatcher, active-bit clearing and forward scan are production code.
    if (gsimByteDispatch) {
        // A table row can wake a local successor, a prior Top and a later word.
        shape.activity.valueFallbacks.push_back({{{0, 0x20001, 1}, {2, 1, 0}}, true});
        shape.activity.states.push_back({0, 2, 0});
        shape.activity.stateWords = {{0, 0x2000001, 0x1000000}, {2, 1, 0}};
        shape.activity.stateTableEntries = 4;
        for (unsigned row = 0; row < 2; ++row) {
            shape.activity.valueFallbacks.push_back({{{2, 4U << row, 0}}, false});
            shape.activity.states.push_back({2U + row, 1, 4U + 2U * row});
            shape.activity.stateWords.push_back({3, 1U << row, 0});
            shape.activity.stateTableEntries += 2;
        }
        for (unsigned row = 0; row < 2; ++row) {
            const auto bit = 1U << (12 + row);
            shape.activity.valueFallbacks.push_back({{{0, bit, bit}}, true});
            shape.activity.states.push_back({4U + row, 1, 8U + 2U * row});
            shape.activity.stateWords.push_back({0, bit << 2, 0});
            shape.activity.stateTableEntries += 2;
        }
    }
    for (const auto node : fixture.schedule.compute) {
        const auto slot = shape.activity.slots[node];
        if (gsimByteDispatch) {
            const auto& activity = shape.activity;
            // Leave two callbacks independent of the snapshot to check the
            // bool-only and void helper signatures.
            auto code = slot == 7 || slot == 32 ? "executed_.push_back(" + std::to_string(slot) + ");\n" :
                "executeByte(" + std::to_string(slot) + ", pendingByte);\n";
            if (slot == 0)
                code += "if (wakeTail_) {\n" + activity.markComputeActive({0, 0x102}, "0x102ULL", slot) + "\n}";
            if (slot == 7) {
                const std::array rows{emit::ActivityPlan::WordMask{0, 0x101, 1}};
                code += "const struct { std::size_t index; std::uint64_t mask; } word{0, 0x101};\n" +
                    activity.markDecoderActive(rows, slot);
            }
            if (slot == 8)
                code += "if (wakeHead_) {\n" + activity.markComputeActive({0, 1, 1}, "1ULL", slot) + "\n}";
            if (slot == 16) code += activity.valueTableChanged(0, slot);
            if (slot == 24) code += activity.stateChanged(0, slot);
            if (slot == 128)
                code += "if (wakeGate_) {\n" + activity.markComputeActive({2, 2}, "2ULL", slot) + "\n}";
            // Force each return convention through a separate parent function.
            if (slot == 7 || (slot <= 32 && slot % 8 == 0)) code.append(options.gsimByteNodeBudget + 1, ' ');
            if (!allGated && (slot == 34 || slot == 35)) {
                const auto enabled = "grh_write_enabled_" + std::to_string(slot);
                code = "const bool " + enabled + " = wakeGate_;\nexecuteByte(" + std::to_string(slot) +
                    "U, pendingByte);\nif (" + enabled + ") pendingByte |= eligibleByte & " +
                    std::to_string(slot == 34 ? 8 : 0) + "U;\n";
                code.append(options.gsimByteNodeBudget + 1, ' ');
            }
            if (!allGated && slot >= 40 && slot <= 50 && slot % 8 < 3) {
                // Emit the same notifications once outlined and once inline.
                const std::array<std::string, 3> bits{"change_bit", "static_cast<std::uint8_t>(change_bit << 3)",
                                                      "static_cast<std::uint8_t>(-change_bit) & 5U"};
                code = "executeByte(" + std::to_string(slot) + "U, pendingByte);\n"
                       "const std::uint8_t change_bit = wakeGate_;\nactive_[1] |= " + bits[slot % 8] + ";\n";
                if (slot < 48) code.append(options.gsimByteNodeBudget + 1, ' ');
            }
            if (!allGated && (slot == 52 || slot == 53 || (slot >= 56 && slot <= 58))) {
                const auto index = std::to_string(slot);
                const auto row = 1 + slot % 2;
                const auto condition = "grh_condition_" + index;
                const auto write = "grh_write_" + index;
                const auto value = "grh_value_changed_" + index;
                const auto state = "grh_state_changed_" + index;
                code = "executeByte(" + index + "U, pendingByte);\n"
                       "static constexpr unsigned slots[] = {0, 1};\n"
                       "auto& previous = grh_decode_selected_[" + std::to_string(row) + "];\n"
                       "previous = slots[wakeGate_];\n"
                       "wakes_[" + std::to_string(12 + 2 * row) + "] = " + index + "U;\n"
                       "bool " + write + " = previous;\nbool " + condition + "{};\n" +
                    condition + " = " + write + ";\n";
                const auto publish = "bool " + value + " = " + condition + ";\nbool " + state + " = !" +
                    condition + ";\nif (" + value + ") {\n" + activity.valueTableChanged(row, slot) +
                    "}\nif (" + state + ") {\n" + activity.stateChanged(row, slot) + "}\n";
                if (slot >= 56) {
                    auto& layout = shape.nodeSegments[node];
                    layout.ends = {1, 2};
                    layout.fields = {"bool " + condition + "{};"};
                    if (slot == 58) layout.fields.push_back("unsigned extra{};");
                    code = "executeByte(" + index + "U, pendingByte);\nframe." + condition + " = wakeGate_;";
                    shape.nodes[node] = {{{}, code}, {{}, "const bool " + condition + " = frame." +
                                                           condition + ";\n" + publish}};
                    shape.nodeDispatchStatements[node] = 2;
                    continue;
                }
                code += publish;
                code.append(options.gsimByteNodeBudget + 1, ' ');
            }
            if (!allGated && (slot == 72 || slot == 73)) {
                const auto row = 3 + slot % 2;
                code = "executeByte(" + std::to_string(slot) + "U, pendingByte);\nif (wakeGate_) {\n" +
                    activity.valueTableChanged(row, slot) + "} else {\n" + activity.stateChanged(row, slot) + "}\n";
                code.append(options.gsimByteNodeBudget + 1, ' ');
            }
            shape.nodes[node] = {{{}, std::move(code)}};
            shape.nodeDispatchStatements[node] = 1;
            continue;
        }
        const auto word = options.activityWordRegisters ? "activeWord" : "active_[" + std::to_string(slot / wordBits) + "]";
        shape.nodes[node] = {{{}, "execute(" + std::to_string(slot) + ", " + word + ", again);"}};
        if (slot == 0 || slot == 2 * wordBits)
            shape.nodes[node].front().code += "\nif (wakeTail_) activateWord(3, 1);";
        if (slot == 3 * wordBits)
            shape.nodes[node].front().code += "\nif (wakeHead_) activateWord(0, 1);";
        shape.nodeDispatchStatements[node] = 1;
    }
    emit::Skeleton skeleton;
    skeleton.className = name;
    emit::skeleton_detail::addActivity(skeleton, shape.activity, options, 65536);
    emit::skeleton_detail::addCompute(skeleton, fixture.graph, fixture.schedule, shape, options, 1);
    if (gsimByteDispatch) {
        std::size_t shared = 0, segments = 0, privateSegments = 0;
        for (const auto& function : skeleton.functions) {
            if (function.name.find("_seg_") != std::string::npos) {
                require(function.name == "compute_shared_3_seg_" + std::to_string(segments++) &&
                        function.parameters.find("GRHSharedFrame_3&") != std::string::npos,
                        "Segment must use its cohort's caller-owned frame");
            } else if (function.name.find("_segment_") != std::string::npos) {
                const auto id = std::to_string(fixture.schedule.compute[58]);
                require(function.name == "compute_node_" + id + "_segment_" + std::to_string(privateSegments++) &&
                        function.parameters.find("GRHFrame_" + id + "&") != std::string::npos,
                        "Different frame layout must keep both private segments");
            } else if (function.name.starts_with("compute_shared_")) {
                ++shared;
                require(function.name == "compute_shared_mask_" + std::to_string(shared - 1) &&
                        function.parameters.find("std::uint8_t& pendingByte") != std::string::npos,
                        "Each outlined group needs just one pending-mask helper");
                if (shared == 3)
                    require(std::ranges::any_of(function.statements, [](const auto& statement) {
                        return statement.code.find(") * 2U + 14U]") != std::string::npos;
                    }), "Stride-two output must reuse the selector index");
            } else {
                require(function.parameters.find('&') == std::string::npos, "Escaping byte dispatch state");
            }
        }
        require(shared == (allGated ? 0 : 5) && segments == (allGated ? 0 : 2) &&
                privateSegments == segments && skeleton.declarations.size() == (allGated ? 0 : 2),
                "Unexpected number of shared helpers or frames");
        const auto checkReturn = [&](std::size_t slot, std::string type, bool pending) {
            const auto helper = "compute_node_" + std::to_string(fixture.schedule.compute[slot]);
            const auto function = std::ranges::find(skeleton.functions, helper, &emit::ModelFunction::name);
            require(function != skeleton.functions.end() && function->result == "[[gnu::noinline]] " + type &&
                    function->parameters.empty() == !pending, "Unexpected byte node return convention");
        };
        checkReturn(0, "std::uint8_t", true);
        checkReturn(7, "bool", false);
        checkReturn(16, "std::uint16_t", true);
        checkReturn(32, "void", false);
    }
    const auto compute = std::ranges::find(skeleton.functions, "p_compute", &emit::ModelFunction::name);
    require(compute != skeleton.functions.end() && compute->parameters == "bool has_event", "Unexpected Compute ABI");
    const auto contains = [](const auto& function, std::string_view text) {
        return std::ranges::any_of(function.statements, [&](const auto& statement) {
            return statement.code.find(text) != std::string::npos;
        });
    };
    bool innerEvent = false;
    for (const auto& function : skeleton.functions) {
        if (!function.name.starts_with("p_compute_batch_")) continue;
        innerEvent |= contains(function, "has_event");
        if (allGated) require(function.parameters.empty(), "Gated batch retained its event parameter");
        if (allGated && !grouped && function.name == "p_compute_batch_0_0")
            require(contains(function, "hasActivity(0)") && contains(function, "hasActivity(1)") &&
                    !contains(function, pulses[0]), "Uniform batch lost a live word check or repeated its gate");
    }
    require(innerEvent != allGated, "Unexpected Compute batch event guard");
    if (gsimByteDispatch) {
        const auto top = std::ranges::find(skeleton.functions, "p_compute_top", &emit::ModelFunction::name);
        const auto event = std::ranges::find(skeleton.functions, "p_compute_event", &emit::ModelFunction::name);
        require(top != skeleton.functions.end() && event != skeleton.functions.end() &&
                contains(*compute, "has_event ? p_compute_event() : p_compute_top()") &&
                !contains(*event, "has_event") && !contains(*top, "has_event"),
                "Byte dispatch must specialize both paths");
        if (allGated)
            require(contains(*top, "return false;") && !contains(*top, "hasActivity"),
                    "Empty Top path must not scan activity");
        if (grouped)
            require(contains(*event, "hasActivity<4>(0)") && contains(*event, "hasActivity(0)") &&
                    contains(*event, "hasActivity(2)") && contains(*event, "hasActivity<1>(3)"),
                    "The coarse activity guard must retain live batch checks and the partial tail");
        else if (allGated)
            require(contains(*event, "const bool grh_p0 = (" + pulses[0] + " != 0);") &&
                    contains(*event, "const bool grh_p1 = (" + pulses[1] + " != 0);") &&
                    contains(*event, "if (grh_p0 || grh_p1)") &&
                    contains(*event, "hasActivity<2>(0)") && !contains(*event, "hasActivity<4>("),
                    "Missing multiword or mixed gate at call site");
        else
            require(contains(*top, "(false);") && contains(*event, "(true);"),
                    "Mixed batches must receive constant event flags");
    }
    if (scan == Scan::Straight) {
        for (const auto& function : skeleton.functions) {
            for (const auto& statement : function.statements) {
                require(statement.code.find("switch (") == std::string::npos &&
                        statement.code.find("__builtin_ctzll") == std::string::npos,
                        "Straight Compute must test both word and slot bits in order");
            }
        }
    }

    out << "struct " << name << " : ComputeFixture {\n";
    for (const auto& declaration : skeleton.declarations) out << declaration << '\n';
    for (const auto& table : skeleton.tables) {
        out << "    static constexpr std::size_t " << table.name << "[] = {";
        for (const auto value : table.entries) out << value << "ULL, ";
        out << "};\n";
    }
    for (const auto& member : skeleton.privateMembers)
        out << "    " << member << '\n';
    for (const auto& member : shape.members)
        out << "    " << member << '\n';
    out << "    void setFired(bool a, bool b) { " << pulses[0] << " = a; " << pulses[1] << " = b; }\n";
    for (const auto& function : skeleton.functions) {
        out << "    " << function.result << ' ' << function.name << '(' << function.parameters << ") {\n";
        for (const auto& statement : function.statements)
            out << "        " << statement.code << '\n';
        out << "    }\n";
    }
    out << "};\n";
    for (const auto& function : skeleton.functions) {
        // The fixture has no nested Impl.
        auto table = function.tableDefinition;
        for (auto pos = table.find("::Impl::"); pos != table.npos; pos = table.find("::Impl::"))
            table.erase(pos, 6);
        out << table;
    }
}

void generateReductions(std::ostream& out)
{
    namespace shape = emit::shape_detail;
    Fixture fixture;
    out << "void checkReductions() {\n";
    for (const int width : {1, 2, 5, 9, 17, 31, 32, 64, 65, 127, 128, 193, 256, 257}) {
        const auto name = std::to_string(width);
        const LogicalType type{ValueType::Logic, width, false, LogicDomain::TwoState, {}};
        const auto input = fixture.graph.createTemporaryValue(type);
        const auto lower = [&](OperationKind kind, std::string dst) {
            const auto op = fixture.unary(kind, dst + name, input);
            const auto result = fixture.graph.opResults(op).front();
            const shape::ValueNames slots{{input, "source"}, {result, dst}};
            const auto code = shape::Lowering(fixture.graph, shape::Phase::Compute,
                                              slots, {}, {}, {}, {}).make(op).code;
            require((code.find("__builtin_popcountg") != code.npos) == (width > 1 && width <= 256),
                    "Unexpected reduction lowering for width " + name);
            return code;
        };
        out << "{\nusing T = " << shape::privateType(type) << ";\n"
            << "for (unsigned i = 0; i < " << width << "; ++i) {\n"
               "const T bit = static_cast<T>(T{1} << i);\n"
               "const T pair = static_cast<T>(bit | (bit >> 1));\n"
               "for (const T source : {T{}, bit, pair, static_cast<T>(~bit), static_cast<T>(~pair)}) {\n"
               "auto ref = source;\n"
               "for (unsigned shift = 1; shift < " << width << "; shift *= 2) ref ^= ref >> shift;\n"
               "std::uint8_t parity{}, inverse{};\n"
            << lower(grh::op::reduceXor, "parity") << lower(grh::op::reduceXnor, "inverse")
            << "if (parity != (ref & 1u) || inverse != (parity ^ 1u))\n"
               "    throw std::runtime_error(\"Reduction differs from shift tree\");\n}\n}\n}\n";
    }
    out << "}\n";
}

void generateDecoderRows(std::ostream& out)
{
    Fixture fixture;
    const LogicalType indexType{ValueType::Logic, 2, false, LogicDomain::TwoState, {}};
    const auto index = fixture.graph.createTemporaryValue(indexType);
    partition::DecodeFamily family{index, {}};
    std::array<OperationId, 3> members;
    for (std::size_t i = 0; i < members.size(); ++i) {
        const auto name = std::to_string(i);
        const auto literal = fixture.graph.createOperation(grh::op::constant, fixture.graph.internSymbol("key" + name));
        const auto value = fixture.graph.createTemporaryValue(indexType);
        fixture.graph.addResult(literal, value);
        fixture.graph.setAttr(literal, "constValue", "2'd" + name);
        const auto eq = fixture.graph.createOperation(grh::op::eq, fixture.graph.internSymbol("eq" + name));
        fixture.graph.addOperand(eq, index);
        fixture.graph.addOperand(eq, value);
        const auto result = fixture.graph.createTemporaryValue(fixture.bit);
        fixture.graph.addResult(eq, result);
        members[i] = eq;
        family.rows.push_back({i, eq, result});
    }
    emit::DecodeShape layout;
    layout.input = "address";
    layout.resultPool = "values";
    layout.span = 2;
    layout.rows = {{0, 2}, {1, 4}, {2, 6}};
    layout.words = {{0, 0x41}, {1, 8}, {0, 0x41}, {1, 8}, {0, 0x41}, {1, 8}};
    emit::ActivityPlan activity;
    activity.eventTwoLayer = activity.gsimByteDispatch = true;
    emit::shape_detail::OutputPublications outputs;
    const auto render = [&] {
        return emit::shape_detail::lowerDecoder(family, 0, members, layout,
                                                activity, 2, fixture.graph, outputs).code;
    };
    const auto common = render();
    const auto after = common.find("for (const auto& word : readers)");
    require(after != common.npos && after > common.find("publish(selected - 1, 1)") &&
            common.find("wordOffsets") == common.npos, "Forward decoder rows should share a notification");
    activity.dynamicCounts = true;
    require(render().find("for (const auto& word : readers)") == common.npos,
            "Counted notifications must preserve both publications");
    activity.dynamicCounts = false;
    outputs[family.rows.front().result].dirty = 1;
    const auto observed = render();
    require(observed.find("grh_output_dirty_") != observed.npos &&
            observed.find("for (const auto& word : readers)") == observed.npos,
            "Decoder outputs require ordered publication");
    outputs.clear();
    layout.words[1].backward = layout.words[3].backward = layout.words[5].backward = 8;
    require(render().find("for (const auto& word : readers)") == common.npos,
            "Backward decoder notifications must stay inside each publication");
    layout.words[1].backward = layout.words[3].backward = layout.words[5].backward = 0;
    layout.rows[2].eventResample = true;
    require(render().find("for (const auto& word : readers)") == common.npos,
            "A resampling decoder must retain per-row notifications");
    layout.rows[2].eventResample = false;
    layout.words[3].mask = 16;
    const auto fixed = render();
    require(fixed.find("row * 2U") != fixed.npos && fixed.find("wordOffsets") == fixed.npos,
            "Different fixed-length rows must retain their masks");
    layout.rows = {{0, 0}, {1, 1}, {2, 3}};
    layout.words = {{1, 16}, {0, 0x41}, {1, 32}};
    const auto irregular = render();
    require(irregular.find("wordOffsets") != common.npos, "Unequal row lengths need offsets");
    layout.rows = {{0, 1}, {1, 2}, {2, 3}};
    layout.words = {{1, 8}, {1, 16}, {1, 32}};
    const auto single = render();
    require(single.find("readers[row]") != single.npos, "Single-reader rows need no loop");
    layout.rows = {{0, 0}, {1, 0}, {2, 0}};
    layout.words.clear();
    const auto empty = render();
    require(empty.find("readers") == empty.npos, "No notifications expected without readers");
    out << R"(struct DecoderRows {
    using Sync = grh_runtime::Sync<false>;
    std::size_t grh_decode_selected_[1]{};
    std::uint8_t values[3]{}, active_[8]{}, pendingByte{}, eligibleByte{};
    unsigned calls{};
    std::uint64_t external{};
    void activateWord(std::size_t index, std::uint64_t mask) {
        if (index != 1) throw std::runtime_error("unexpected decoder destination");
        ++calls;
        external |= mask;
    }
)"
        << "void common(unsigned address) {\n" << common << "}\n"
        << "void fixed(unsigned address) {\n" << fixed << "}\n"
        << "void single(unsigned address) {\n" << single << "}\n"
        << "void irregular(unsigned address) {\n" << irregular << "}\n"
        << "void empty(unsigned address) {\n" << empty << "}\n};\n";
}

void generateSharedRows(std::ostream& out)
{
    namespace rows = emit::skeleton_detail;
    emit::Skeleton model;
    model.privateMembers = {"std::array<std::uint8_t, 1600> grh_storage_12{};",
                            "std::array<std::uint16_t, 2> grh_storage_13{};",
                            "std::array<std::uint8_t, 2> active_{};",
                            "std::array<std::array<std::uint8_t, 17>, 2> grh_state_3{};"};
    std::string body = "std::uint8_t grh_v0 = 0;\nstd::uint8_t grh_v1{};\n";
    for (unsigned i = 0; i < 643; ++i) {
        body += "grh_v1 = static_cast<std::uint8_t>((static_cast<std::uint32_t>(grh_v1) ^ "
                "static_cast<std::uint32_t>(grh_storage_12[static_cast<std::size_t>(p.f0) + " +
                std::to_string(i) + "U])));\n";
    }
    body += "grh_v1 = grh_v1 ^ grh_storage_12[static_cast<std::size_t>(p.f2)];\n";
    const std::string dest = "grh_storage_12[static_cast<std::size_t>(p.f1)]";
    const auto publish = "{\nauto next = static_cast<std::uint8_t>(grh_v1);\n"
                         "grh_v0 |= static_cast<std::uint8_t>(next != " + dest + ");\n" +
                         dest + " = next;\n}\n"
                         "{\nauto next = static_cast<std::uint16_t>((grh_v1 | 0x100ULL));\n"
                         "const std::uint8_t change_bit = static_cast<std::uint8_t>(next != grh_storage_13[1]);\n"
                         "grh_storage_13[1] = next;\n"
                         "Sync::orByte(active_[1], static_cast<std::uint8_t>(change_bit << 4));\n}\n"
                         "pendingByte |= static_cast<std::uint8_t>(grh_v0 << 3);\n";
    const std::array fields{rows::RowField{0, 0, 700}, rows::RowField{1, 1500, 1501},
                            rows::RowField{2, 657, 1357}};
    auto budget = std::size_t{1} << 20;
    const auto reject = [&](std::string text, auto columns, std::size_t limit) {
        const auto original = text;
        const auto members = model.privateMembers.size();
        const auto available = limit;
        require(!rows::cacheByteRow(model, text, columns, 1, limit) && limit == available &&
                model.privateMembers.size() == members && original == text,
                "Unproven cache input must leave the row unchanged");
    };
    reject(body + publish, fields, 0);
    reject(body + publish, fields, 4096);
    auto promoted = publish;
    promoted.insert(promoted.find(';'), " | static_cast<std::uint32_t>(0x100ULL)");
    reject(body + promoted, fields, budget);
    reject(body + "grh_v1 = (grh_v1);\n" + publish + "pendingByte |= grh_v0);\n", fields, budget);
    auto overlap = fields;
    overlap[1].minimum = 1342;
    reject(body + publish, overlap, budget);
    auto outside = fields;
    outside[0].maximum = 1600;
    reject(body + publish, outside, budget);
    reject(body + publish, std::span(fields).subspan(1), budget);
    reject(body + publish + "Sync::orByte(active_[7], external());\n", fields, budget);
    reject(body + publish + "pendingByte |= grh_v1;\n", fields, budget);
    reject(body + publish + "Sync::orByte(active_[7], (grh_storage_12[1] = 0));\n", fields, budget);
    for (auto invalid : {"p.f2", "grh_state_3[0][0]", "grh_storage_12[p.f2]", "grh_storage_12[0]++",
                         "grh_storage_12[012]", "grh_storage_12[18446744073709551616]",
                         "grh_storage_12[static_cast<std::size_t>(p.f02)]", "grh_v01",
                         "&grh_storage_12[0] != 0", "grh_storage_12[0]--", "grh_storage_12[0] = 2",
                         "pendingByte", "grh_v0", "grh_task_1()", "external()"})
        reject(body + "grh_v1 = " + invalid + ";\n" + publish, fields, budget);

    // Vary pool, bank, parameter and local numbers independently of the
    // candidate group. Neither the decision nor the emitted operations change.
    const auto renumber = [](std::string text) {
        const auto replace = [&](std::string_view from, std::string_view to) {
            for (auto pos = text.find(from); pos != text.npos; pos = text.find(from, pos + to.size()))
                text.replace(pos, from.size(), to);
        };
        replace("grh_storage_12", "grh_storage_621");
        replace("grh_storage_13", "grh_storage_4");
        replace("grh_state_3", "grh_state_223");
        replace("grh_v0", "grh_v315");
        replace("grh_v1", "grh_v43");
        replace("p.f0", "p.f70");
        replace("p.f1", "p.f373");
        replace("p.f2", "p.f12");
        replace("grh_memo_1[", "grh_memo_95[");
        return text;
    };
    emit::Skeleton other;
    for (const auto& member : model.privateMembers) other.privateMembers.push_back(renumber(member));
    const std::array otherFields{rows::RowField{373, 1500, 1501}, rows::RowField{12, 657, 1357},
                                 rows::RowField{70, 0, 700}};
    auto otherRow = renumber(body + publish);
    auto otherBudget = budget;
    auto row = body + publish;
    require(rows::cacheByteRow(model, row, fields, 1, budget) && budget < (std::size_t{1} << 20),
            "Expected a bounded cache for the pure byte row");
    require(rows::cacheByteRow(other, otherRow, otherFields, 95, otherBudget) &&
            otherRow == renumber(row) && budget == otherBudget, "Cache depends on internal numbering");

    std::string compact = "std::uint8_t grh_v0 = 0;\nstd::uint8_t grh_v1{};\n";
    for (unsigned i = 0; i < 511; ++i)
        compact += "grh_v1 = grh_v1 ^ grh_storage_12[" + std::to_string(i) + "];\n";
    reject(compact + "grh_v1 = grh_v1 ^ grh_storage_12[510];\n" + publish, fields, budget);
    compact += "grh_v1 = grh_v1 ^ grh_storage_12[520];\n" + publish;
    auto shortModel = model;
    auto shortBudget = budget;
    require(rows::cacheByteRow(shortModel, compact, fields, 2, shortBudget),
            "Cache eligibility must depend on distinct reads, not source length");
    const auto stores = [](bool gap, bool separate) {
        std::string code;
        for (unsigned i = 0; i < 17; ++i) {
            code += "{\nconst bool grh_en = static_cast<bool>((grh_storage_12[" +
                    std::to_string(20 + i + (gap && i >= 8)) + "] != 0));\n"
                    "auto& cell = grh_state_3[static_cast<std::size_t>(p.f1)][" + std::to_string(i) + "];\n"
                    "const auto grh_val = static_cast<std::uint8_t>(static_cast<std::uint8_t>(((grh_storage_12["
                    "static_cast<std::size_t>(p.f0 + " + std::to_string(i + 40) +
                    "ULL)]) & static_cast<std::uint64_t>(p.f2))));\n"
                    "const auto next = static_cast<std::uint8_t>(__builtin_unpredictable(grh_en) ? grh_val : cell);\n"
                    "grh_v" + std::to_string(separate && i == 8 ? 1 : 0) +
                    " |= static_cast<std::uint8_t>(next != cell);\ncell = next;\n}\n\n";
        }
        return code;
    };
    const std::array storeFields{rows::RowField{0, 0, 60}, rows::RowField{1, 0, 1}};
    for (const auto& original : {stores(true, false), stores(false, true)}) {
        auto code = original;
        rows::packByteStores(model, code, storeFields);
        require(code == original, "A gap or a different publisher must stop the packed write");
    }
    for (const auto* wrong : {"std::array<std::array<std::uint16_t, 17>, 2> grh_state_3{};",
                              "std::array<std::array<std::uint8_t, 15>, 2> grh_state_3{};"}) {
        emit::Skeleton invalid;
        invalid.privateMembers = {model.privateMembers.front(), wrong};
        const auto original = stores(false, false);
        auto code = original;
        rows::packByteStores(invalid, code, storeFields);
        require(code == original, "Only contiguous bytes inside one state bank may be packed");
    }
    const auto rejectStore = [&](std::span<const rows::RowField> columns) {
        const auto original = stores(false, false);
        auto code = original;
        rows::packByteStores(model, code, columns);
        require(code == original, "Every source byte and destination bank must be in range");
    };
    rejectStore(std::span(storeFields).first(1));
    rejectStore(std::span(storeFields).last(1));
    auto badStore = storeFields;
    badStore[1].maximum = 2;
    rejectStore(badStore);
    badStore = storeFields;
    badStore[0].maximum = 1545;
    rejectStore(badStore);
    auto packed = stores(false, false);
    rows::packByteStores(model, packed, storeFields);
    require(packed.find("vector_size(16)") != packed.npos && packed.find("][16];") != packed.npos,
            "Expected one vector update and the original scalar tail");
    auto otherPacked = renumber(stores(false, false));
    const std::array otherStoreFields{rows::RowField{373, 0, 1}, rows::RowField{70, 0, 60}};
    rows::packByteStores(other, otherPacked, otherStoreFields);
    require(otherPacked == renumber(packed), "Packed stores depend on internal numbering");
    for (const auto* pattern : {"p.f2", "p.f0", "grh_state_3[", "grh_storage_12["}) {
        auto changed = stores(false, false);
        const auto middle = changed.find(pattern, changed.size() / 2);
        require(middle != changed.npos, "Expected a mask, input or destination in the middle of the run");
        changed[middle + std::string_view(pattern).find_last_of("0123456789")] = '7';
        auto code = changed;
        rows::packByteStores(model, code, storeFields);
        require(code == changed, "Packing must stop at a different mask, source or state");
    }
    out << "struct SharedRows {\nusing Sync = grh_runtime::Sync<false>;\nstruct Params { std::size_t f0, f1, f2; };\n";
    for (const auto& member : model.privateMembers) out << member << '\n';
    out << "void evaluate(Params p, std::uint8_t& pendingByte) {\n" << row << "}\n"
        << "bool write(Params p) {\nstd::uint8_t grh_v0 = 0;\n" << packed << "return grh_v0;\n}\n};\n";
}

} // namespace

int main(int argc, char** argv)
{
    try {
        require(argc == 2, "Expected an output path for generated event Compute fixtures");
        Fixture fixture;
        std::ofstream out(argv[1]);
        out.exceptions(std::ios::failbit | std::ios::badbit);
        // This single-TU fixture bypasses the model writer and has no cluster-specific section.
        out << "#define GRHSIM_LAMBDA_TEXT\n#define GRHSIM_LAMBDA_FRONT\n";
        out << emit::runtimeOptions << emit::runtimeHeader;
        generateReductions(out);
        generateDecoderRows(out);
        generateSharedRows(out);
        generate(out, fixture, Scan::LegacySwitch, "LegacySwitch");
        generate(out, fixture, Scan::LocalSwitch, "LocalSwitch");
        generate(out, fixture, Scan::Straight, "Straight");
        generate(out, fixture, Scan::Straight, "GsimByte", true);
        for (std::size_t slot = 0; slot < slotCount; ++slot) {
            const auto detector = fixture.detectors[slot < 2 * wordBits ? 0 : slot % 2];
            fixture.schedule.nodes[fixture.schedule.compute[slot]].snEvent =
                partition::Event{EventKind::Gate, {detector}};
        }
        generate(out, fixture, Scan::Straight, "GatedByte", true, true);
        for (auto& node : fixture.schedule.nodes)
            node.snEvent = partition::Event{EventKind::Gate, {fixture.detectors[0], fixture.detectors[1]}};
        generate(out, fixture, Scan::Straight, "GroupedByte", true, true, true);
        out.close();
    } catch (const std::exception& error) {
        std::cerr << "GRHSIM event Compute fixture: " << error.what() << '\n';
        return 1;
    }
}
