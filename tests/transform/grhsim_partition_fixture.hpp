#ifndef WOLVRIX_TEST_GRHSIM_PARTITION_FIXTURE_HPP
#define WOLVRIX_TEST_GRHSIM_PARTITION_FIXTURE_HPP

#include "core/store.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "transform/pass_factory.hpp"
#include "transform/grhsim/grh-to-grhsim.hpp"
#include "transform/grhsim/partition-nonsink.hpp"
#include "transform/grhsim/partition-sink.hpp"
#include "transform/grhsim/split-event-and-output.hpp"
#include "transform/grhsim/split-nonsink-and-sink.hpp"
#include "transform/verify.hpp"
#include "grhsim_oracle.hpp"

#include <array>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <set>

namespace partition_test {
namespace tx = wolvrix::lib::transform;
namespace sim = tx::grhsim;
using ::wolvrix::lib::core::OperationKind;
using Owner = std::vector<std::string>;

inline void require(bool condition, std::string_view message) {
    if (!condition) throw std::runtime_error(std::string(message));
}
inline void rejects(const std::function<void()>& action, std::string_view message) {
    bool rejected = false;
    try { action(); } catch (const std::exception&) { rejected = true; }
    require(rejected, message);
}
inline std::string json(const ::wolvrix::lib::core::Design& design) {
    wolvrix::lib::core::StoreJson store;
    const auto result = store.storeToString(design);
    require(result.has_value(), "Could not store checkpoint"); return *result;
}
inline std::filesystem::path artifact(std::string_view name) {
    const std::filesystem::path root(WOLVRIX_GRHSIM_PARTITION_ARTIFACT_DIR);
    std::filesystem::create_directories(root);
    return root / name;
}
inline void checkpoint(const ::wolvrix::lib::core::Design& design, std::string_view name) {
    std::ofstream output(artifact(std::string(name) + ".json"));
    output.exceptions(std::ios::badbit | std::ios::failbit);
    output << json(design);
}
inline Owner owner(const ::wolvrix::lib::core::Graph& graph, ::wolvrix::lib::core::OperationId op) {
    return ::wolvrix::lib::core::readAttribute<Owner>(graph, op, sim::kPartition).value_or(Owner{});
}
inline bool run(::wolvrix::lib::core::Design& design, std::string_view name, ::wolvrix::lib::core::SessionStore& session,
                 std::initializer_list<std::string_view> args = {}, bool expected = true) {
    ::wolvrix::lib::core::PassManagerOptions options; options.session = &session;
    ::wolvrix::lib::core::PassManager manager(options); std::string error;
    auto pass = tx::makePass(name, std::span(args.begin(), args.size()), error);
    require(bool(pass), "Factory rejected " + std::string(name) + ": " + error);
    manager.addPass(std::move(pass)); manager.addPass(std::make_unique<tx::GrhVerifyPass>());
    ::wolvrix::lib::core::PassDiagnostics diagnostics;
    const auto status = manager.run(design, diagnostics);
    if (expected && !status.success) {
        std::string text;
        for (const auto& entry : diagnostics.messages()) text += entry.message + "\n";
        throw std::runtime_error(std::string(name) + ": " + text);
    }
    return status.success;
}

struct Fixture {
    ::wolvrix::lib::core::Design design;
    ::wolvrix::lib::core::Graph& graph;
    ::wolvrix::lib::dialect::grh::WriterOrder writerOrder;
    ::wolvrix::lib::core::SessionStore session;
    Fixture() : graph(design.createGraph("top")) { design.markAsTop("top"); }
    static ::wolvrix::lib::core::LogicalType type(int32_t width, std::vector<int64_t> shape = {}) {
        return {::wolvrix::lib::core::ValueType::Logic, width, false, ::wolvrix::lib::core::LogicDomain::TwoState, std::move(shape)};
    }
    ::wolvrix::lib::core::ValueId input(std::string_view name, int32_t width = 1) {
        const auto value = graph.createValue(graph.internSymbol(name), type(width)); graph.bindInputPort(name, value); return value;
    }
    ::wolvrix::lib::core::ValueId constant(int32_t width, std::string text, std::vector<int64_t> shape = {}) {
        const auto value = compute(::wolvrix::lib::dialect::grh::op::constant, type(width, std::move(shape)), {});
        graph.setAttr(graph.valueDef(value), "constValue", std::move(text)); return value;
    }
    ::wolvrix::lib::core::ValueId compute(OperationKind kind, const ::wolvrix::lib::core::LogicalType& type, std::initializer_list<::wolvrix::lib::core::ValueId> args) {
        const auto op = graph.createOperation(kind);
        const auto value = graph.createValue(type);
        for (const auto input : args) graph.addOperand(op, input);
        graph.addResult(op, value); return value;
    }
    ::wolvrix::lib::core::OperationId state(std::string_view name, int32_t width, std::vector<int64_t> shape = {}) {
        const auto op = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl, graph.internSymbol(name));
        ::wolvrix::lib::dialect::grh::setStateLogicalType(graph, op, type(width, std::move(shape)));
        ::wolvrix::lib::dialect::grh::setStateInitSpec(graph, op, {{::wolvrix::lib::dialect::grh::InitKind::Constant, "0"}});
        graph.addDeclaredSymbol(graph.operationSymbol(op));
        graph.setAttr(op, "originModules", std::vector<std::string>{"top$state"}); return op;
    }
    ::wolvrix::lib::core::ValueId read(::wolvrix::lib::core::OperationId state, std::initializer_list<::wolvrix::lib::core::ValueId> indices = {}) {
        auto logical = ::wolvrix::lib::dialect::grh::stateLogicalType(graph, state);
        const bool latch = graph.opKind(state) == ::wolvrix::lib::dialect::grh::op::latch;
        const auto op = graph.createOperation(latch ? ::wolvrix::lib::dialect::grh::op::latchReadPort :
            indices.size() ? ::wolvrix::lib::dialect::grh::op::registerReadArrayPort : ::wolvrix::lib::dialect::grh::op::registerReadPort);
        for (const auto value : indices) graph.addOperand(op, value);
        for (std::size_t i = 0; i < indices.size(); ++i) logical.width /= logical.shape[i];
        logical.shape.erase(logical.shape.begin(), logical.shape.begin() + indices.size());
        const auto value = graph.createValue(logical); graph.addResult(op, value);
        graph.setAttr(op, latch ? "latchSymbol" : "regSymbol", std::string(graph.symbolText(graph.operationSymbol(state))));
        graph.setAttr(op, "originModules", std::vector<std::string>{"top$read"}); return value;
    }
    ::wolvrix::lib::core::OperationId write(OperationKind kind, ::wolvrix::lib::core::OperationId state, std::initializer_list<::wolvrix::lib::core::ValueId> args,
                            std::vector<std::string> edges = {"posedge"}) {
        const auto op = graph.createOperation(kind);
        for (const auto value : args) graph.addOperand(op, value);
        const bool latch = kind == ::wolvrix::lib::dialect::grh::op::latchWritePort;
        const std::string symbol(graph.symbolText(graph.operationSymbol(state)));
        graph.setAttr(op, latch ? "latchSymbol" : "regSymbol", symbol);
        writerOrder.assign(graph, op, symbol);
        if (!latch) graph.setAttr(op, "eventEdge", std::move(edges));
        return op;
    }
    ::wolvrix::lib::core::OperationId task(std::string name, std::initializer_list<::wolvrix::lib::core::ValueId> args,
                           std::vector<std::string> edges = {}) {
        const auto op = graph.createOperation(::wolvrix::lib::dialect::grh::op::systemTask);
        for (const auto value : args) graph.addOperand(op, value);
        graph.setAttr(op, "name", std::move(name)); graph.setAttr(op, "eventEdge", std::move(edges)); return op;
    }
    void convert() {
        run(design, "common-expr", session);
        run(design, "grhsim-dialect-translate", session);
    }
    void split() { run(design, "split-event-and-output", session); run(design, "split-nonsink-and-sink", session); }
    void partition() { run(design, "partition-nonsink", session); run(design, "partition-sink", session); }
};

inline void compare(const ::wolvrix::lib::core::Design& reference, const ::wolvrix::lib::core::Design& candidate,
                    const std::vector<std::string>& probes, const std::vector<std::map<std::string, uint64_t>>& inputs,
                    std::string_view label, const sim::SinkSchedule* schedule = nullptr) {
    grhsim_test::Oracle before(*reference.findGraph("top"), probes);
    grhsim_test::Oracle after(*candidate.findGraph("top"), probes, schedule);
    checkpoint(reference, std::string(label) + "-reference");
    checkpoint(candidate, std::string(label) + "-candidate");
    std::ofstream observations(artifact(std::string(label) + ".log"));
    observations.exceptions(std::ios::badbit | std::ios::failbit);
    for (unsigned epoch = 0; epoch < 3; ++epoch) {
        before.init(); after.init();
        for (std::size_t step = 0; step < inputs.size(); ++step) {
            const auto expected = before.eval(inputs[step]), actual = after.eval(inputs[step]);
            observations << "epoch=" << epoch << " step=" << step;
            for (const auto& [name, value] : inputs[step]) observations << " input/" << name << '=' << value;
            observations << '\n';
            const auto record = [&](std::string_view side, const auto& observation) {
                for (const auto& [name, value] : observation.outputs) observations << side << " output/" << name << '=' << value << '\n';
                for (const auto& [name, value] : observation.states) observations << side << " state/" << name << '=' << value << '\n';
                for (const auto& round : observation.rounds) {
                    observations << side << " round";
                    for (const auto& [name, value] : round) observations << ' ' << name << '=' << value;
                    observations << '\n';
                }
                for (const auto& effect : observation.effects) observations << side << " effect " << effect << '\n';
            };
            record("reference", expected); record("candidate", actual);
            if (!(expected == actual)) {
                std::string detail = std::string(label) + " epoch=" + std::to_string(epoch) + " step=" + std::to_string(step);
                for (const auto& [name, value] : expected.outputs) detail += "\noutput " + name + " expected=" + value + " actual=" + actual.outputs.at(name);
                for (const auto& [name, value] : expected.states) detail += "\nstate " + name + " expected=" + value + " actual=" + actual.states.at(name);
                detail += "\neffects expected=";
                for (const auto& effect : expected.effects) detail += effect + ";";
                detail += " actual=";
                for (const auto& effect : actual.effects) detail += effect + ";";
                throw std::runtime_error(detail);
            }
        }
    }
}

inline std::size_t count(const ::wolvrix::lib::core::Graph& graph, OperationKind kind, const Owner& path = {}) {
    std::size_t count = 0;
    for (const auto op : graph.operations()) if (graph.opKind(op) == kind && (path.empty() || owner(graph, op) == path)) ++count;
    return count;
}
}
#endif
