#include "core/attributes.hpp"
#include "core/load.hpp"
#include "core/store.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/pass_factory.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>

using namespace wolvrix::lib;
using namespace core;
namespace op = dialect::grh::op;
namespace sim = dialect::grhsim;

int main() try {
    Design design;
    auto& graph = design.createGraph("top");
    design.markAsTop("top");
    SessionStore session;
    auto run = [&](std::string_view name, std::initializer_list<std::string_view> args = {}) {
        std::string message;
        auto pass = transform::makePass(name, {args.begin(), args.size()}, message);
        if (!pass) throw std::runtime_error(message);
        PassManager manager(PassManagerOptions{.session = &session});
        manager.addPass(std::move(pass));
        PassDiagnostics diagnostics;
        const auto status = manager.run(design, diagnostics);
        for (const auto& entry : diagnostics.messages()) message += entry.message + "\n";
        if (!status.success) throw std::runtime_error(std::string(name) + " " + message);
    };
    auto input = [&](std::string_view name, int width) {
        const auto v = graph.createValue(graph.internSymbol(name),
            {ValueType::Logic, width, false, LogicDomain::TwoState, {}});
        graph.bindInputPort(name, v);
        return v;
    };
    auto make = [&](OperationKind kind, int width, std::initializer_list<ValueId> args) {
        const auto d = graph.createTemporaryOperation(kind);
        for (auto v : args) graph.addOperand(d, v);
        const auto v = graph.createValue(graph.internSymbol("v" + std::to_string(d.index)),
            {ValueType::Logic, width, false, LogicDomain::TwoState, {}});
        graph.addResult(d, v);
        return v;
    };
    auto number = [&](int width, int n) {
        auto v = make(op::constant, width, {});
        graph.setAttr(graph.valueDef(v), "constValue", std::to_string(width) + "'d" + std::to_string(n));
        return v;
    };
    auto x = input("x", 4), y = input("y", 2);
    ValueId bit[4], eq[4], row[4];
    for (int i = 0; i < 4; ++i) {
        bit[i] = make(op::sliceStatic, 1, {x});
        graph.setAttr(graph.valueDef(bit[i]), "sliceStart", int64_t(i));
        graph.setAttr(graph.valueDef(bit[i]), "sliceEnd", int64_t(i));
        eq[i] = make(op::eq, 1, {y, number(2, i)});
        row[i] = make(op::mux, 4, {eq[i], number(4, i + 5), number(4, 0)});
    }
    auto low = number(3, 7), high = low, mask = number(4, 0);
    for (int i = 3; i >= 0; --i) {
        low = make(op::mux, 3, {bit[i], number(3, i), low});
        high = make(op::mux, 3, {bit[3 - i], number(3, i), high});
        mask = make(op::mux, 4, {bit[i], number(4, 1 << i), mask});
    }
    const auto decoded = make(op::concat, 4, {eq[3], eq[2], eq[1], eq[0]});
    const auto fill = make(op::concat, 6, {y, y, y});
    const auto a = make(op::add, 2, {bit[0], bit[2]});
    const auto b = make(op::add, 2, {bit[1], bit[3]});
    const auto pop = make(op::add, 3, {a, b});
    const auto partial = make(op::add, 2, {a, b});
    const auto discrete = make(op::add, 3, {a, make(op::add, 2, {eq[0], bit[0]})});
    const auto three = make(op::add, 2, {a, bit[1]});
    auto sum = [&](int count, bool shared) {
        auto value = bit[0];
        for (int i = 1; i < count; ++i) {
            value = make(op::add, 4, {value, i % 2 ? eq[i % 4] : bit[i % 4]});
            if (i == 3 && shared)
                graph.bindOutputPort("part", make(op::assign, 4, {value}));
        }
        return value;
    };
    const auto seven = sum(7, false), eight = sum(8, false), shared = sum(8, true);
    auto prefix = number(2, 3);
    for (int i = 2; i >= 0; --i) prefix = make(op::mux, 2, {bit[2-i], number(2, i), prefix});
    const auto masked = [&](ValueId gate, ValueId word) {
        auto mask = make(op::replicate, 4, {gate});
        graph.setAttr(graph.valueDef(mask), "rep", int64_t{4});
        return make(op::bitAnd, 4, {mask, word});
    };
    const auto sparse = make(op::bitOr, 4, {masked(eq[1], x), masked(eq[3], mask)});
    const auto pick = make(op::bitOr, 4, {make(op::bitOr, 4, {row[0], row[1]}),
                                          make(op::bitOr, 4, {row[2], row[3]})});
    const auto overlap = make(op::bitOr, 4, {row[0], row[0]});
    graph.bindOutputPort("lo", low);
    graph.bindOutputPort("hi", high);
    graph.bindOutputPort("lsb", mask);
    graph.bindOutputPort("decode", decoded);
    graph.bindOutputPort("fill", fill);
    graph.bindOutputPort("pop", pop);
    graph.bindOutputPort("partial", partial);
    graph.bindOutputPort("discrete", discrete);
    graph.bindOutputPort("three", three);
    graph.bindOutputPort("seven", seven);
    graph.bindOutputPort("eight", eight);
    graph.bindOutputPort("shared", shared);
    graph.bindOutputPort("prefix", prefix);
    graph.bindOutputPort("sparse", sparse);
    graph.bindOutputPort("pick", pick);
    graph.bindOutputPort("overlap", overlap);
    std::string error;
    const std::string_view conflicting[] = {"-all-graphs", "-top=top"};
    if (transform::makePass("grhsim-simplify-two-state", conflicting, error) || error.empty())
        throw std::runtime_error("Conflicting graph selections accepted");
    run("grhsim-simplify-two-state", {"-all-graphs"});
    run("grhsim-reconstruct-idioms");
    run("grhsim-reconstruct-verify");
    auto check = [&](ValueId v, OperationKind expected) {
        if (graph.opKind(graph.valueDef(v)) != expected) throw std::runtime_error(std::string(toString(expected)));
    };
    check(low, sim::op::ctz);
    check(high, sim::op::clz);
    check(mask, op::bitAnd);
    check(decoded, op::shl);
    check(fill, op::mul);
    check(pop, sim::op::popcount);
    check(partial, op::add);
    check(discrete, op::add);
    check(three, sim::op::popcount);
    check(graph.opOperands(graph.valueDef(three))[0], op::sliceStatic);
    check(seven, op::add);
    check(eight, sim::op::popcount);
    check(graph.opOperands(graph.valueDef(eight))[0], sim::op::bitpack);
    check(shared, op::add);
    check(prefix, sim::op::clz);
    check(sparse, sim::op::oneHotMux);
    check(pick, sim::op::oneHotMux);
    check(overlap, op::bitOr);
    const auto saved = StoreJson().storeToString(design);
    if (!saved) throw std::runtime_error("Cannot store reconstructed graph");
    const auto restored = LoadJson().load(*saved);
    const auto& copy = *restored.findGraph("top");
    for (const auto id : copy.operations())
        if (sim::isWordOperation(copy.opKind(id)) && !verifyOpDefinition(copy, id).empty())
            throw std::runtime_error("Invalid word operation after JSON round trip");
    graph.setAttr(graph.valueDef(sparse), "atMostOneHot", false);
    if (verifyOpDefinition(graph, graph.valueDef(sparse)).empty())
        throw std::runtime_error("Accepted an unproven selector");
    graph.setAttr(graph.valueDef(sparse), "atMostOneHot", true);
    run("hier-flatten", {"-sym-protect=stateful"});
    run("grhsim-simplify-two-state");
    run("grhsim-simplify-import");
    run("grhsim-simplify-normalize");
    run("grhsim-simplify-fold");
    run("grhsim-partition-decode");
    run("grhsim-simplify-verify");
    run("grhsim-partition-cones", {"-partition-mode=event-two-layer"});
    for (auto step : {"coarsen", "merge", "verify-events", "local"})
        run(std::string("grhsim-partition-") + step);
    run("grhsim-partition-shape", {"-dispatch=gsim-byte"});
    run("grhsim-partition-verify-plan");
    run("grhsim-partition-skeleton", {"-dispatch=gsim-byte", "-max-tu-bytes=4096"});
    const auto dir = std::filesystem::path(RECONSTRUCT_DIR);
    std::filesystem::create_directories(dir);
    run("grhsim-emit", {"-output=" + dir.string()});
    std::ofstream(dir / "check.cpp") << R"CPP(
#include "grhsim_top.hpp"
#include <bit>
int main() {
    GrhSIM_top model;
    model.init();
    for (unsigned x = 0; x < 16; ++x) for (unsigned y = 0; y < 4; ++y) {
        model.x = x;
        model.y = y;
        model.eval();
        const auto part = (x & 1) + ((x >> 2) & 1) + (y & 1);
        if (model.lo != (x ? std::countr_zero(x) : 7) || model.hi != (x ? std::countl_zero(x) - 28 : 7) ||
            model.lsb != (x & -x) || model.decode != (1u << y) || model.fill != 21 * y ||
            model.pop != std::popcount(x) || model.partial != (std::popcount(x) & 3) ||
            model.prefix != std::countl_zero(x & 7u) - 29 ||
            model.discrete != 2 * (x & 1) + ((x >> 2) & 1) + (y == 0) ||
            model.three != std::popcount(x & 7u) || model.seven != 2 * part - (y == 3) ||
            model.eight != 2 * part || model.shared != 2 * part || model.part != part ||
            model.sparse != (y == 1 ? x : y == 3 ? x & -x : 0) ||
            model.pick != y + 5 || model.overlap != (y ? 0 : 5)) return 1;
    }
}
)CPP";
    std::ofstream(dir / "check.mk") << "include Makefile\ncheck: $(ARCHIVE)\n"
        "\t$(CXX) $(CXXFLAGS) check.cpp $(ARCHIVE) -o runner\n\t./runner\n";
    const auto command = "make -C \"" + dir.string() + "\" -f check.mk check CXX=clang++ "
                         "CPPFLAGS='-DWOLVRIX_GRHSIM_WAVEFORM=0 -DWOLVRIX_GRHSIM_SNAPSHOT=0'";
    return std::system(command.c_str()) == 0 ? 0 : 1;
} catch (const std::exception& ex) {
    std::cerr << ex.what() << '\n';
    return 1;
}
