#include "core/generation_options.hpp"
#include "core/store.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "../../lib/transform/grhsim-emit/reconstruct.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>

namespace {
using namespace wolvrix::lib::core;
namespace grh = wolvrix::lib::dialect::grh;
namespace sim = wolvrix::lib::dialect::grhsim;
namespace emit = wolvrix::lib::transform::emit;

void require(bool ok, std::string_view what) {
    if (!ok) throw std::runtime_error(std::string(what));
}

std::string read(const std::filesystem::path& path) {
    std::ifstream stream(path);
    require(bool(stream), "missing reconstruction artifact");
    return {std::istreambuf_iterator<char>(stream), {}};
}

void check() {
    const std::filesystem::path dir = WOLVRIX_RECONSTRUCTION_ARTIFACT_DIR;
    std::filesystem::create_directories(dir);
    Design design;
    auto& graph = design.createGraph("Top");
    design.markAsTop("Top");
    const LogicalType bit{ValueType::Logic, 1, false, LogicDomain::TwoState, {}};
    const auto clk = graph.createValue(graph.internSymbol("clock"), bit);
    graph.bindInputPort("clock", clk);
    const auto edge = graph.createTemporaryOperation(sim::op::edgeDetect);
    const auto fire = graph.createTemporaryValue(bit);
    graph.addOperand(edge, clk);
    graph.addResult(edge, fire);
    graph.setAttr(edge, "edge", std::string("posedge"));
    for (const auto* name : {"alias", "frozen", "discarded", "wrongWidth"}) {
        const auto state = graph.createOperation(grh::op::registerDecl, graph.internSymbol(name));
        grh::setStateLogicalType(graph, state, bit);
        const auto op = graph.createTemporaryOperation(grh::op::registerReadPort);
        graph.setAttr(op, "regSymbol", std::string(name));
        const auto pred = graph.createTemporaryValue(bit);
        graph.addResult(op, pred);
        const auto site = graph.createTemporaryOperation(sim::op::systemTask);
        graph.setAttr(site, "name", std::string("__grh_cov_branch\tinput.sv:5:2\t") + name);
        graph.setAttr(site, "eventDriven", true);
        for (auto arg : {fire, clk, pred}) graph.addOperand(site, arg);
    }
    const auto before = StoreJson().storeToString(design);
    require(before.has_value(), "missing graph snapshot");
    std::ofstream(dir / "bindings")
        << "alias alias cellA \"\"\n"
        << "cell cellA grh_state_0[7] std::uint8_t:1\n"
        << "constant frozen 1'b1 \"\"\n"
        << "cell wrongWidth grh_state_0[8] std::uint8_t:2\n";
    std::ofstream(dir / "grhsim_Top.hpp") << "// public API\n";
    GenerationOptions generation;
    std::string error;
    require(generation.parse("-gen-coverage=branch", error), error);
    const GenerationScope scope(&generation);
    emit::writeReconstruction(graph, dir / "bindings", dir);
    require(StoreJson().storeToString(design) == before, "reconstruction changed the input graph");
    const auto cpp = read(dir / "grhsim_Top_debug.cpp");
    require(cpp.find("live.grh_state_0[7]") != std::string::npos, "failed to follow storage alias");
    require(cpp.find("live.grh_state_0[8]") == std::string::npos, "silently accepted a different logic width");
    require(cpp.find("counts.count(1,") != std::string::npos && cpp.find("counts.count(2,") == std::string::npos, "incorrect coverage domain");
    const auto gaps = read(dir / "debug-unavailable.tsv");
    require(gaps.find("no retained state discarded") != std::string::npos, "missing discarded state diagnostic");
    require(gaps.find("storage shape changed for wrongWidth") != std::string::npos, "missing layout diagnostic");
    require(gaps.find("frozen") == std::string::npos, "lost known constant");
}
} // namespace

int main() try {
    check();
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
