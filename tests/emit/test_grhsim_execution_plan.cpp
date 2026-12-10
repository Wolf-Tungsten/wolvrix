#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "emit/grhsim_activity_model.hpp"
#include "emit/grhsim_cpp.hpp"
#include "transform/activity_schedule.hpp"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <numeric>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace wolvrix::lib::core;
using namespace wolvrix::lib::emit;
using namespace wolvrix::lib::transform;
namespace grh = wolvrix::lib::dialect::grh;
namespace ops = grh::op;

namespace
{
    void check(bool ok, const char *text)
    {
        if (!ok) {
            throw std::runtime_error(text);
        }
    }

    template <typename Action>
    void rejects(Action action)
    {
        try {
            action();
        } catch (const std::invalid_argument &) {
            return;
        }
        throw std::runtime_error("invalid activity input accepted");
    }

    template <typename T>
    void put(SessionStore &session, const std::string &key, T data)
    {
        session.emplace("top.activity_schedule." + key,
            std::make_unique<SessionSlotValue<T>>(std::move(data), "execution-plan-test"));
    }
    [[maybe_unused]] std::map<std::string, std::string> files(const EmitResult &result)
    {
        std::map<std::string, std::string> out;
        for (const auto &path : result.artifacts)
        {
            std::ifstream input(path, std::ios::binary);
            check(input.is_open(), "emitter listed an artifact that could not be read");
            out.emplace(std::filesystem::path(path).filename(),
                        std::string(std::istreambuf_iterator<char>(input), {}));
        }
        return out;
    }

#ifndef WOLVRIX_EXECUTION_PLAN_EMIT_ONLY
    void testSameReaderScalarWrites(bool sparseCommitDemand)
    {
        Design design;
        auto &graph = design.createGraph("top");
        design.markAsTop("top");
        constexpr uint32_t dataGroup = 0;
        constexpr uint32_t readerGroup = 1;
        constexpr uint32_t writerGroup = 2;
        ActivityScheduleSupernodeToOps nodes(3);
        const auto input = [&](const char *name, int32_t width) {
            const auto id = graph.createValue(width, false, ValueType::Logic);
            graph.bindInputPort(name, id);
            return id;
        };
        const auto op = [&](uint32_t group, OperationKind kind, std::initializer_list<ValueId> operands,
                            int32_t width) {
            const auto id = graph.createOperation(kind);
            for (const auto value : operands) graph.addOperand(id, value);
            const auto result = graph.createValue(width, false, ValueType::Logic);
            graph.addResult(id, result);
            nodes[group].push_back(id);
            return result;
        };
        const auto clock = input("clock", 1);
        const auto enable = sparseCommitDemand ? op(dataGroup, ops::constant, {}, 1) : input("enable", 1);
        if (sparseCommitDemand) graph.setAttr(graph.valueDef(enable), "constValue", std::string("1'b1"));
        const auto a = input("a", 8);
        const auto b = input("b", 8);
        const auto sum = op(dataGroup, ops::add, {a, b}, 8);
        ValueId nextB;
        if (sparseCommitDemand)
        {
            const auto c = input("c", 8);
            const auto first = input("first", 1);
            const auto second = input("second", 1);
            const auto fallback = op(dataGroup, ops::mux, {second, b, c}, 8);
            nextB = op(dataGroup, ops::mux, {first, a, fallback}, 8);
        }
        else
        {
            nextB = op(dataGroup, ops::sub, {a, b}, 8);
        }
        const auto bits = op(dataGroup, ops::bitXor, {a, b}, 8);
        const auto full = op(dataGroup, ops::constant, {}, 8);
        const auto partial = op(dataGroup, ops::constant, {}, 8);
        graph.setAttr(graph.valueDef(full), "constValue", std::string("8'hff"));
        graph.setAttr(graph.valueDef(partial), "constValue", std::string("8'h0f"));

        ActivityScheduleStateReadSupernodes readers;
        const auto reg = [&](const std::string &name, ValueId data, ValueId mask = ValueId{}) {
            const auto decl = graph.createOperation(ops::registerDecl, graph.internSymbol(name));
            grh::setStateLogicalType(graph, decl, graph.valueLogicalType(data));
            const auto read = op(readerGroup, ops::registerReadPort, {}, 8);
            graph.setAttr(graph.valueDef(read), "regSymbol", name);
            readers[name] = {readerGroup};
            const auto write = graph.createOperation(mask.valid() ? ops::registerWriteMaskPort : ops::registerWritePort);
            graph.addOperand(write, enable);
            graph.addOperand(write, data);
            if (mask.valid()) graph.addOperand(write, mask);
            graph.addOperand(write, clock);
            graph.setAttr(write, "regSymbol", name);
            graph.setAttr(write, "eventEdge", std::vector<std::string>{"posedge"});
            graph.setAttr(write, "writerOrder", int64_t{0});
            nodes[writerGroup].push_back(write);
            return read;
        };
        const auto qa = reg("qa", sum);
        const auto qb = reg("qb", nextB, full);
        const auto qc = reg("qc", bits, partial);
        if (sparseCommitDemand) graph.bindOutputPort("tracked", reg("qd", bits, full));
        graph.bindOutputPort("out", op(readerGroup, ops::concat, {qa, qb, qc}, 24));
        const auto &writers = nodes[writerGroup];
        ActivityScheduleValueFanout fanout(graph.values().size());
        for (const auto &port : graph.inputPorts()) fanout[port.value.index - 1] = {dataGroup};
        for (const auto value : {clock, enable, sum, nextB, bits, full, partial})
            fanout[value.index - 1] = {writerGroup};

        SessionStore session;
        put(session, "supernode_to_ops", nodes);
        put(session, "topo_order", ActivityScheduleTopoOrder{dataGroup, readerGroup, writerGroup});
        put(session, "value_fanout", std::move(fanout));
        put(session, "state_read_supernodes", std::move(readers));
        EmitDiagnostics diagnostics;
        EmitGrhSimCpp emitter(&diagnostics);
        EmitOptions options;
        options.session = &session;
        options.attributes = {{"perf", "off"}, {"waveform", "off"}, {"direct_single_writer_state_reads", "false"},
                              {"commit_scalar_same_reader_groups", "false"}};
        using Body = GrhSimExecutionPlan::CommitWriteBody;
        const auto checkBodies = [&](bool grouped) {
            GrhSimExecutionPlan plan;
            check(emitter.analyzeExecutionPlan(design, options, plan).success, "scalar commit planning failed");
            check(plan.commitWriteRuns.size() == 1, "expected a single scalar commit run");
            const auto &bodies = plan.commitWriteRuns.front().bodies;
            if (grouped)
            {
                check(bodies.size() == 2 && bodies[0].kind == Body::Kind::SameReader &&
                      bodies[0].operations == std::vector{writers[0], writers[1]} &&
                      bodies[1].kind == Body::Kind::Single && bodies[1].operations == std::vector{writers[2]},
                      "expected the two full-mask writes to group and the partial write to stay separate");
            }
            else
            {
                check(bodies.size() == 3 && std::ranges::all_of(bodies, [](const auto &body) {
                    return body.kind == Body::Kind::Single;
                }), "disabled same-reader grouping changed the scalar commit run");
            }
        };
        if (!sparseCommitDemand) checkBodies(false);
        options.attributes["commit_scalar_same_reader_groups"] = "true";
        if (sparseCommitDemand)
        {
            options.attributes["sparse_commit_dirty"] = "true";
            options.attributes["priority_mux_chains"] = "true";
            options.attributes["priority_mux_commit_demand"] = "true";
            options.attributes["priority_mux_min_chain_length"] = "2";
        }
        else
        {
            checkBodies(true);
        }
        options.outputDir = (std::filesystem::path(WOLF_SV_EMIT_ARTIFACT_DIR) /
                             (sparseCommitDemand ? "grhsim_sparse_same_reader_commit" : "grhsim_same_reader_commit")).string();
        const auto emitted = emitter.emit(design, options);
        check(emitted.success && !diagnostics.hasError(), "grouped scalar model emission failed");
        check(std::ranges::any_of(files(emitted), [&](const auto &file) {
            if (!file.first.ends_with(".cpp")) return false;
            const auto group = file.second.find("Same-reader scalar commit group: 2 writes.");
            if (group == std::string::npos) return false;
            if (!sparseCommitDemand) return true;
            const auto demand = file.second.find("Demand-evaluate terminal priority mux under its commit guard.");
            const auto tracked = file.second.find("if (std::uint64_t grhsim_always_dirty", group);
            return demand < group && tracked != std::string::npos;
        }), "expected a same-reader group with demand evaluated before its sparse subset stores");
    }

    void testColdScalarWriteGuards()
    {
        Design design;
        auto &graph = design.createGraph("top");
        design.markAsTop("top");
        ActivityScheduleSupernodeToOps nodes(2);
        ActivityScheduleStateReadSupernodes readers;
        const auto input = [&](const std::string &name) {
            const auto value = graph.createValue(1, false, ValueType::Logic);
            graph.bindInputPort(name, value);
            return value;
        };
        const auto clock = input("clock");
        const auto data = input("data");
        const auto one = graph.createValue(1, false, ValueType::Logic);
        const auto constant = graph.createOperation(ops::constant);
        graph.addResult(constant, one);
        graph.setAttr(constant, "constValue", std::string("1'b1"));
        nodes[0].push_back(constant);

        const auto addWrite = [&](const std::string &name, ValueId enable, bool masked) {
            const auto decl = graph.createOperation(ops::registerDecl, graph.internSymbol(name));
            grh::setStateLogicalType(graph, decl, graph.valueLogicalType(data));
            const auto kind = masked ? ops::registerWriteMaskPort : ops::registerWritePort;
            const auto write = graph.createOperation(kind, graph.internSymbol(name + "_write"));
            graph.addOperand(write, enable);
            graph.addOperand(write, data);
            if (masked) graph.addOperand(write, one);
            graph.addOperand(write, clock);
            graph.setAttr(write, "regSymbol", name);
            graph.setAttr(write, "eventEdge", std::vector<std::string>{"posedge"});
            graph.setAttr(write, "writerOrder", int64_t{0});
            nodes[1].push_back(write);
        };
        // Each dynamic enable is independent. Include one masked write so the
        // same fixture exercises both forms at the 256-guard policy threshold.
        constexpr std::size_t guardCount = 256;
        for (std::size_t i = 0; i < guardCount; ++i)
        {
            const std::string index = std::to_string(i);
            addWrite("state_" + index, input("enable_" + index), i + 1 == guardCount);
        }
        addWrite("always", one, false);
        const auto read = graph.createOperation(ops::registerReadPort);
        const auto readValue = graph.createValue(1, false, ValueType::Logic);
        graph.setAttr(read, "regSymbol", std::string("state_0"));
        graph.addResult(read, readValue);
        graph.bindOutputPort("out", readValue);
        nodes[0].push_back(read);
        readers["state_0"] = {0};

        SessionStore session;
        put(session, "supernode_to_ops", std::move(nodes));
        put(session, "topo_order", ActivityScheduleTopoOrder{0, 1});
        put(session, "dag", ActivityScheduleDag(2));
        put(session, "value_fanout", ActivityScheduleValueFanout(graph.values().size()));
        put(session, "state_read_supernodes", std::move(readers));
        EmitDiagnostics diagnostics;
        EmitGrhSimCpp emitter(&diagnostics);
        EmitOptions options;
        options.session = &session;
        options.attributes = {{"perf", "off"}, {"waveform", "off"}, {"sparse_commit_dirty", "false"}};
        for (const bool coldLayout : {false, true})
        {
            options.attributes["commit_exact_event_policy"] = coldLayout ? "targeted-cold-layout" : "off";
            options.outputDir = (std::filesystem::path(WOLF_SV_EMIT_ARTIFACT_DIR) /
                                 (coldLayout ? "grhsim_cold_scalar_guards" : "grhsim_plain_scalar_guards")).string();
            const auto emitted = emitter.emit(design, options);
            check(emitted.success && !diagnostics.hasError(), "cold scalar model emission failed");
            const auto sources = files(emitted);
            for (std::size_t i = 0; i < guardCount; ++i)
            {
                const std::string guard = "(enable_" + std::to_string(i) + ") != 0";
                const std::string expected = coldLayout ? "if (unlikely(" + guard + "))" : "if (" + guard + ")";
                check(std::ranges::any_of(sources, [&](const auto &file) {
                    return file.first.ends_with(".cpp") && file.second.find(expected) != std::string::npos;
                }), "scalar commit enable did not follow the cold layout policy");
            }
            check(std::ranges::any_of(sources, [](const auto &file) {
                if (!file.first.ends_with(".cpp")) return false;
                const auto write = file.second.find("// op always_write [");
                if (write == std::string::npos) return false;
                const auto guard = file.second.rfind("if (", write);
                return guard != std::string::npos &&
                       !std::string_view(file.second).substr(guard).starts_with("if (unlikely(");
            }), "known-true enable was marked cold");
        }
    }
#endif

    void run(const std::string &emitOnly = {})
    {
        Design design;
        auto &graph = design.createGraph("top");
        design.markAsTop("top");
        ActivityScheduleSupernodeToOps nodes(11);
        auto value = [&](const std::string &name, int32_t width) {
            return graph.createValue(graph.internSymbol(name), width, false, ValueType::Logic);
        };
        auto input = [&](const std::string &name, int32_t width) {
            const auto id = value(name, width);
            graph.bindInputPort(name, id);
            return id;
        };
        auto op = [&](uint32_t group, OperationKind kind, const std::string &name,
                      std::initializer_list<ValueId> inputs, int32_t width) {
            const auto id = graph.createOperation(kind, graph.internSymbol(name + "_op"));
            for (const auto operand : inputs) {
                graph.addOperand(id, operand);
            }
            const auto out = value(name, width);
            graph.addResult(id, out);
            nodes[group].push_back(id);
            return out;
        };
        auto slice = [&](uint32_t group, const std::string &name, ValueId src, int64_t start, int32_t width) {
            const auto out = op(group, ops::sliceStatic, name, {src}, width);
            graph.setAttr(graph.valueDef(out), "sliceStart", start);
            graph.setAttr(graph.valueDef(out), "sliceEnd", start + width - 1);
            graph.bindOutputPort(name, out);
            return out;
        };
        const auto a = input("clock_a", 1), b = input("clock_b", 1), x = input("x", 1);
        const auto bus = input("bus", 130);
        const auto one = op(0, ops::constant, "one", {}, 1);
        graph.setAttr(graph.valueDef(one), "constValue", std::string("1'b1"));
        const auto inv = op(1, ops::bitNot, "inv", {a}, 1);
        const auto gated = op(1, ops::bitAnd, "gated", {a, x}, 1);
        const auto low = slice(2, "low", bus, 0, 1);
        const auto high = slice(3, "high", bus, 128, 1);
        const auto crossing = slice(10, "crossing", bus, 63, 3);
        ActivityScheduleStateReadSupernodes readers;
        const auto reg = [&](const std::string &name, ValueId clock, const std::string &edge,
                             uint32_t readGroup, uint32_t writeGroup) {
            const auto id = graph.createOperation(ops::registerDecl, graph.internSymbol(name));
            grh::setStateLogicalType(graph, id, graph.valueLogicalType(one));
            grh::setStateInitSpec(graph, id, {{grh::InitKind::Constant, "1'b0"}});
            const auto read = op(readGroup, ops::registerReadPort, name + "_read", {}, 1);
            graph.setAttr(graph.valueDef(read), "regSymbol", name);
            const auto out = op(readGroup, ops::bitNot, name + "_out", {read}, 1);
            graph.bindOutputPort(name + "_out", out);
            const auto write = graph.createOperation(ops::registerWriteMaskPort, graph.internSymbol(name + "_write"));
            for (const auto operand : {one, x, one, clock}) {
                graph.addOperand(write, operand);
            }
            graph.setAttr(write, "regSymbol", name);
            graph.setAttr(write, "eventEdge", std::vector<std::string>{edge});
            graph.setAttr(write, "writerOrder", int64_t{0});
            nodes[writeGroup].push_back(write);
            readers[name] = {readGroup};
            return out;
        };
        const auto qa = reg("qa", a, "posedge", 4, 7);
        const auto qb = reg("qb", b, "negedge", 4, 7);
        const auto qi = reg("qi", inv, "posedge", 5, 8);
        const auto qu = reg("qu", gated, "posedge", 5, 8);
        const auto packed = op(6, ops::concat, "packed", {qa, qb, qi, qu}, 4);
        graph.bindOutputPort("packed", packed);
        const auto unpacked = slice(9, "unpacked", packed, 3, 1);
        ActivityScheduleValueFanout fanout(graph.values().size());
        std::map<uint32_t, uint32_t> opGroups;
        for (uint32_t group = 0; group < nodes.size(); ++group) {
            for (const auto id : nodes[group]) {
                opGroups.emplace(id.index, group);
            }
        }
        for (uint32_t group = 0; group < nodes.size(); ++group) {
            for (const auto id : nodes[group]) {
                for (const auto operand : graph.opOperands(id)) {
                    const auto producerGroup = opGroups.find(graph.valueDef(operand).index);
                    if (producerGroup == opGroups.end() || producerGroup->second != group) {
                        fanout[operand.index - 1].push_back(group);
                    }
                }
            }
        }
        for (auto &targets : fanout)
        {
            std::sort(targets.begin(), targets.end());
            targets.erase(std::unique(targets.begin(), targets.end()), targets.end());
        }
        ActivityScheduleTopoOrder order(nodes.size());
        std::iota(order.begin(), order.end(), 0);
        SessionStore session;
        put(session, "supernode_to_ops", nodes);
        put(session, "topo_order", std::move(order));
        put(session, "value_fanout", std::move(fanout));
        put(session, "state_read_supernodes", std::move(readers));
        EmitDiagnostics diagnostics;
        EmitGrhSimCpp emitter(&diagnostics);
        EmitOptions options;
        options.session = &session;
        options.attributes = {{"input_bit_activation", "true"}, {"perf", "off"}, {"waveform", "off"},
                              {"sched_batch_max_ops", "2"}};
        if (!emitOnly.empty())
        {
            options.outputDir = emitOnly;
            check(emitter.emit(design, options).success, "standalone fixture emit failed");
            return;
        }
#ifndef WOLVRIX_EXECUTION_PLAN_EMIT_ONLY
        GrhSimExecutionPlan plan;
        const auto result = emitter.analyzeExecutionPlan(design, options, plan);
        check(result.success && result.artifacts.empty() && !diagnostics.hasError(), "read-only planner failed");
        check(plan.groups.size() == nodes.size() && plan.activeFlagBits == 8 && plan.writes.size() == 4,
              "planner dropped groups/writes");
        check(plan.events.size() == 4 && plan.batches.size() >= 2, "event/batch plan missing");
        std::vector<unsigned> membership(nodes.size());
        for (const auto &batch : plan.batches) {
            for (const auto &word : batch.words) {
                for (const auto group : word.groups) {
                    ++membership.at(group);
                    check(plan.groups[group].activeId / 8 == word.activeWord, "active-word map disagrees");
                    check(plan.groups[group].phase == batch.phase, "mixed compute/commit batch");
                }
            }
        }
        check(std::all_of(membership.begin(), membership.end(), [](auto n) { return n == 1; }), "batch membership is not exact");
        const auto busPlan = std::find_if(plan.inputs.begin(), plan.inputs.end(), [&](const auto &p) { return p.value == bus; });
        check(busPlan != plan.inputs.end() && busPlan->bitMasks.size() == 4, "actual bit-activation masks not exported");
        GrhSimActivitySeeds seeds;
        seeds.inputs[a] = {{0, 1, 3}};
        seeds.inputs[b] = {{0, 1, 12}};
        seeds.inputs[bus] = {{0, 64, 1}, {64, 128, 8}, {128, 130, kGrhSimUnknownActivity}};
        seeds.events[a] = {1, 2, 3};
        seeds.events[b] = {4, 8, 12};
        const auto activity = analyzeGrhSimActivity(graph, plan, seeds);
        const auto mask = [&](ValueId v) { return grhsimActivityInRange(activity.values[v.index], 0, graph.valueWidth(v)); };
        check(mask(low) == 1 && mask(high) == kGrhSimUnknownActivity, "boundary bit provenance collapsed");
        check(activity.values[crossing.index] == GrhSimActivityRanges({{0, 1, 1}, {1, 3, 8}}),
              "cross-word slice lost disjoint ranges");
        check(mask(qa) == 1 && mask(qb) == 8 && mask(qi) == 2 && mask(qu) == kGrhSimUnknownActivity,
              "independent clocks/inverted clock/unresolved gate attribution incorrect");
        check(activity.unresolvedEvents == 1 && mask(unpacked) == 1, "concat/slice or unresolved accounting incorrect");
        check(activity.computeGroupMasks[2] == 1 && activity.computeGroupMasks[3] == kGrhSimUnknownActivity,
              "input bit activation did not narrow group seeds");
        check(activity.computeGroupMasks[4] == 9 && activity.operationMasks[graph.valueDef(qa).index] == 1,
              "group execution must differ from per-value change");
        check(activity.computeGroupMasks[9] == (1 | 8 | 2 | kGrhSimUnknownActivity),
              "internal boundary activation must retain the actual whole-value frontier");
        check(activity.computeGroupMasks[7] == 0, "commit dispatch mistaken for change-driven compute");
        const auto coarse = analyzeGrhSimActivity(graph, plan, seeds, false);
        check(coarse.computeGroupMasks[2] == (1 | 8 | kGrhSimUnknownActivity), "whole-value control did not collapse bundle");
        seeds.inputs[bus][0].mask = 2; // Caller models a remote publication arriving next step.
        check(analyzeGrhSimActivity(graph, plan, seeds).computeGroupMasks[2] == 2, "explicit arrival scenario ignored");
        seeds.inputs[bus].push_back({1, 2, 1});
        rejects([&] { analyzeGrhSimActivity(graph, plan, seeds); });
        seeds.inputs[bus].pop_back();
        const auto work = summarizeGrhSimWork(plan, activity);
        check(work.staticFeatures.at("dispatch.compute_batches") +
                  work.staticFeatures.at("dispatch.commit_batches") == plan.batches.size(),
              "work report did not account for both dispatch phases");

        auto unsupported = plan;
        unsupported.inputFullpass = true;
        rejects([&] { analyzeGrhSimActivity(graph, unsupported, seeds); });
        rejects([&] { summarizeGrhSimWork(unsupported, activity); });

        options.outputDir = (std::filesystem::path(WOLF_SV_EMIT_ARTIFACT_DIR) / "grhsim_execution_plan").string();
        const auto emitted = emitter.emit(design, options);
        check(emitted.success && !diagnostics.hasError(), "normal emit failed");
        const auto before = files(emitted);
        check(std::ranges::any_of(before, [](const auto &file) {
            return file.first.ends_with(".cpp") && !file.second.empty();
        }), "normal emit produced no C++ source to compare");
        check(emitter.analyzeExecutionPlan(design, options, plan).success && files(emitted) == before,
              "analysis touched emitted artifacts");
        const auto repeated = emitter.emit(design, options);
        check(repeated.success && files(repeated) == before, "analysis changed later generated C++");
        auto bad = options;
        bad.session = nullptr;
        check(!emitter.analyzeExecutionPlan(design, bad, plan).success && plan.groups.empty(), "failed analysis leaves stale plan");
#endif
    }
}

int main(int argc, char **argv)
{
    try {
        if (argc == 1) {
            run();
#ifndef WOLVRIX_EXECUTION_PLAN_EMIT_ONLY
            testSameReaderScalarWrites(false);
            testSameReaderScalarWrites(true);
            testColdScalarWriteGuards();
#endif
        } else if (argc == 3 && std::string_view(argv[1]) == "--emit-only") {
            run(argv[2]);
        } else {
            throw std::invalid_argument("usage: emit-grhsim-execution-plan [--emit-only DIR]");
        }
        std::cout << "GRHSIM EXECUTION PLAN PASS\n";
        return 0;
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
