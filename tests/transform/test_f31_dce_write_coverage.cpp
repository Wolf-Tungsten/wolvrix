#include "core/state.hpp"
#include "core/transform.hpp"
#include "transform/dead_code_elim.hpp"
#include "transform/verify.hpp"
#include "slang/numeric/SVInt.h"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {
using namespace wolvrix::lib::grh;
using namespace wolvrix::lib::transform;
const char *activeCase = "initialization";

void require(bool condition, const char *message) {
    if (!condition) throw std::runtime_error(message);
}
bool alive(const Graph &graph, OperationId operation) {
    const auto operations = graph.operations();
    return std::find(operations.begin(), operations.end(), operation) != operations.end();
}

struct Fixture {
    Design design;
    Graph &graph;
    LogicalType type;
    ValueId clock, q, no, yes;
    std::vector<ValueId> controls;
    std::map<uint32_t, std::vector<int64_t>> controlSamples;
    std::vector<std::pair<ValueId, std::string>> events;
    bool nodes;

    Fixture(const char *name, bool annotations, int32_t width = 8, std::vector<int64_t> shape = {})
        : graph(design.createGraph(name)), type{ValueType::Logic, width, false,
                                              LogicDomain::FourState, std::move(shape)},
          nodes(annotations) {
        activeCase = name;
        design.markAsTop(name);
        const auto declaration = graph.createOperation(OperationKind::kRegister, graph.internSymbol("q"));
        setStateLogicalType(graph, declaration, type);
        own("state", declaration);
        q = graph.createValue(graph.internSymbol("qold"), type);
        const auto read = graph.createOperation(OperationKind::kRegisterReadPort, graph.internSymbol("read"));
        graph.addResult(read, q);
        graph.setAttr(read, "regSymbol", std::string("q"));
        graph.bindOutputPort("out", q);
        own("read", read, q);
        clock = input("clock", LogicDomain::FourState, false);
        no = constant("no", "1'b0", 1);
        yes = constant("yes", "1'b1", 1);
    }
    void own(const std::string &name, OperationId operation, ValueId value = ValueId::invalid()) {
        if (!nodes) return;
        auto &tree = graph.getOrCreateSemanticTree("test", "test", graph.symbol());
        graph.addSemanticNode({0, tree.root(), name, {operation},
                               value.valid() ? std::vector<ValueId>{value} : std::vector<ValueId>{}});
    }
    ValueId input(const char *name, LogicDomain domain = LogicDomain::FourState, bool control = true,
                  int32_t width = 1) {
        const auto value = graph.createValue(graph.internSymbol(name),
            {ValueType::Logic, width, false, domain, {}});
        graph.bindInputPort(name, value);
        if (control) controls.push_back(value);
        return value;
    }
    ValueId constant(const char *name, const char *literal, int32_t width = 8) {
        const auto value = graph.createValue(graph.internSymbol(name),
            {ValueType::Logic, width, false, LogicDomain::FourState, {}});
        const auto op = graph.createOperation(OperationKind::kConstant,
            graph.internSymbol(std::string(name) + "_op"));
        graph.setAttr(op, "constValue", std::string(literal));
        graph.addResult(op, value);
        own(name, op, value);
        return value;
    }
    ValueId bit(const char *name, OperationKind kind, std::vector<ValueId> args,
                LogicDomain domain = LogicDomain::FourState) {
        const auto value = graph.createValue(graph.internSymbol(name),
            {ValueType::Logic, 1, false, domain, {}});
        const auto op = graph.createOperation(kind, graph.internSymbol(std::string(name) + "_op"));
        for (const auto arg : args) graph.addOperand(op, arg);
        graph.addResult(op, value);
        own(name, op, value);
        return value;
    }
    ValueId guard(const char *name, ValueId condition, bool positive = true) {
        return bit(name, OperationKind::kMux, {condition, positive ? yes : no, positive ? no : yes});
    }
    OperationId rawWrite(const char *name, int64_t order, OperationKind kind,
                         std::vector<ValueId> args,
                         std::vector<std::string> edges = {"posedge"}) {
        const auto op = graph.createOperation(kind, graph.internSymbol(name));
        for (const auto arg : args) graph.addOperand(op, arg);
        graph.setAttr(op, "regSymbol", std::string("q"));
        graph.setAttr(op, "writerOrder", order);
        graph.setAttr(op, "eventEdge", edges);
        for (std::size_t i = 0; i < edges.size(); ++i) {
            const auto event = std::pair{args[args.size() - edges.size() + i], edges[i]};
            if (std::find(events.begin(), events.end(), event) == events.end()) events.push_back(event);
        }
        own(name, op);
        return op;
    }
    OperationId write(const char *name, int64_t order, ValueId enable, ValueId data,
                      ValueId event = ValueId::invalid(), const char *edge = "posedge") {
        return rawWrite(name, order, OperationKind::kRegisterWritePort,
                        {enable, data, event.valid() ? event : clock}, {edge});
    }

    // Independent scalar ordered-write interpreter. Unknown enables do not
    // fire, and X mux selectors merge equal branch bits, as specified by GRH.
    std::vector<uint64_t> observations() const {
        std::vector<OperationId> writers;
        for (const auto op : graph.operations()) {
            const auto kind = graph.opKind(op);
            if (kind == OperationKind::kRegisterWritePort || kind == OperationKind::kRegisterWriteMaskPort ||
                kind == OperationKind::kRegisterWriteArrayPort) writers.push_back(op);
        }
        const auto order = [&](OperationId op) {
            return *graph.opAttrRange(op).find("writerOrder")->value().get<int64_t>();
        };
        std::sort(writers.begin(), writers.end(), [&](auto a, auto b) { return order(a) < order(b); });
        std::vector<uint64_t> result;
        std::map<uint32_t, int64_t> inputs;
        const auto mask = (uint64_t{1} << type.width) - 1;
        std::function<void(std::size_t)> sample = [&](std::size_t at) {
            if (at < controls.size()) {
                const auto control = controls[at];
                if (const auto samples = controlSamples.find(control.index); samples != controlSamples.end()) {
                    for (const auto state : samples->second) {
                        inputs[control.index] = state;
                        sample(at + 1);
                    }
                    return;
                }
                const int count = graph.valueDomain(control) == LogicDomain::TwoState ? 2 : 3;
                for (int state = 0; state < count; ++state) {
                    inputs[control.index] = state == 2 ? -1 : state;
                    sample(at + 1);
                }
                return;
            }
            for (const uint64_t initial : {uint64_t{0x35a6} & mask, uint64_t{0xac53} & mask}) {
                std::function<int64_t(ValueId)> eval = [&](ValueId value) -> int64_t {
                    if (const auto it = inputs.find(value.index); it != inputs.end()) return it->second;
                    const auto op = graph.valueDef(value);
                    require(op.valid(), "interpreter saw undefined input");
                    const auto args = graph.opOperands(op);
                    switch (graph.opKind(op)) {
                    case OperationKind::kConstant: {
                        const auto text = *graph.opAttrRange(op).find("constValue")->value().get<std::string>();
                        const auto bits = slang::SVInt::fromString(text);
                        return bits.hasUnknown() ? -1 : static_cast<int64_t>(*bits.as<uint64_t>());
                    }
                    case OperationKind::kRegisterReadPort: return static_cast<int64_t>(initial);
                    case OperationKind::kAssign: return eval(args[0]);
                    case OperationKind::kSliceStatic: {
                        const auto a = eval(args[0]);
                        const auto shift = *graph.opAttrRange(op).find("sliceStart")->value().get<int64_t>();
                        return a < 0 ? -1 : (a >> shift) & 1;
                    }
                    case OperationKind::kNot: { const auto a = eval(args[0]); return a < 0 ? -1 : !a; }
                    case OperationKind::kAnd: {
                        const auto a = eval(args[0]), b = eval(args[1]);
                        return a == 0 || b == 0 ? 0 : a == 1 && b == 1 ? 1 : -1;
                    }
                    case OperationKind::kOr: {
                        const auto a = eval(args[0]), b = eval(args[1]);
                        return a == 1 || b == 1 ? 1 : a == 0 && b == 0 ? 0 : -1;
                    }
                    case OperationKind::kMux: {
                        const auto c = eval(args[0]), a = eval(args[1]), b = eval(args[2]);
                        return c == 1 ? a : c == 0 ? b : a == b ? a : -1;
                    }
                    default: throw std::runtime_error("unsupported test interpreter operation");
                    }
                };
                for (uint64_t triggered = 0; triggered < (uint64_t{1} << events.size()); ++triggered) {
                    uint64_t next = initial;
                    for (const auto writer : writers) {
                        const auto args = graph.opOperands(writer);
                        const auto edges = *graph.opAttrRange(writer).find("eventEdge")->value().get<std::vector<std::string>>();
                        bool active = false;
                        for (std::size_t i = 0; i < edges.size(); ++i) {
                            const auto event = std::pair{args[args.size() - edges.size() + i], std::string(edges[i])};
                            const auto found = std::find(events.begin(), events.end(), event);
                            active |= (triggered & (uint64_t{1} << std::distance(events.begin(), found))) != 0;
                        }
                        if (!active || eval(args[0]) != 1) continue;
                        switch (graph.opKind(writer)) {
                        case OperationKind::kRegisterWritePort: next = eval(args[1]); break;
                        case OperationKind::kRegisterWriteMaskPort: {
                            const auto bits = static_cast<uint64_t>(eval(args[2]));
                            next = (next & ~bits) | (static_cast<uint64_t>(eval(args[1])) & bits);
                            break;
                        }
                        case OperationKind::kRegisterWriteArrayPort: {
                            const auto index = eval(args[1]);
                            if (index >= 0 && index < 2) {
                                const auto shift = static_cast<unsigned>(index) * 8;
                                next = (next & ~(uint64_t{255} << shift)) |
                                       (static_cast<uint64_t>(eval(args[2])) << shift);
                            }
                            break;
                        }
                        default: break;
                        }
                    }
                    result.push_back(next & mask);
                }
            }
        };
        sample(0);
        return result;
    }
    void optimize() {
        const auto before = observations();
        PassManager manager;
        manager.options().keepDeclaredSymbols = false;
        manager.addPass(std::make_unique<DeadCodeElimPass>());
        manager.addPass(std::make_unique<GrhVerifyPass>());
        PassDiagnostics diagnostics;
        const auto result = manager.run(design, diagnostics);
        require(result.success && !diagnostics.hasError(), "DCE or verify failed");
        require(graph.validateUseLists().empty(), "DCE corrupted use lists");
        require(graph.validateSemanticTree().empty(), "DCE corrupted semantic ownership");
        require(observations() == before, "DCE changed exhaustive ordered-write observations");
    }
};

void completeTwoState(bool nodes) {
    Fixture f("CompleteTwoState", nodes);
    const auto oldData = f.constant("old_data", "8'h11");
    const auto old = f.write("old", 0, f.input("old_enable"), oldData);
    const auto p = f.input("p", LogicDomain::TwoState);
    const auto a = f.write("then", 1, f.guard("then_enable", p), f.constant("a", "8'h22"));
    const auto b = f.write("else", 2, f.guard("else_enable", p, false), f.constant("b", "8'h33"));
    const auto oldDef = f.graph.valueDef(oldData);
    f.optimize();
    require(!alive(f.graph, old) && !alive(f.graph, oldDef), "complete pair retained shadowed writer/data");
    require(alive(f.graph, a) && alive(f.graph, b), "complete pair lost a deciding arm");
}

void actualCsrWithReset(bool nodes) {
    Fixture f("ActualCsrWithReset", nodes);
    const auto p = f.input("p"), extra = f.input("extra"), reset = f.input("reset");
    const auto notReset = f.bit("not_reset", OperationKind::kNot, {reset});
    const auto enabled = [&](const char *name, ValueId condition, bool polarity) {
        return f.bit(name, OperationKind::kAnd,
                     {f.guard((std::string(name) + "_guard").c_str(), condition, polarity), notReset});
    };
    const auto write = [&](const char *name, int64_t order, ValueId enable, ValueId data) {
        return f.rawWrite(name, order, OperationKind::kRegisterWritePort,
                          {enable, data, f.clock, reset}, {"posedge", "posedge"});
    };
    const auto firstGuard = enabled("first_enable", p, true);
    const auto oldThen = write("old_then", 0, firstGuard, f.constant("old_data", "8'h11"));
    const auto oldElse = write("old_else", 1, enabled("first_else", p, false), f.q);
    const auto alias = f.bit("p_alias", OperationKind::kAssign, {p});
    const auto expanded = f.bit("expanded", OperationKind::kOr, {alias, extra});
    const auto laterThen = write("later_then", 2, enabled("later_enable", expanded, true), f.constant("new_data", "8'h22"));
    const auto laterElse = write("later_else", 3, enabled("later_else_enable", expanded, false), f.q);
    const auto resetWrite = write("reset_write", 4, reset, f.constant("reset_data", "8'h00"));
    const auto oldGuard = f.graph.valueDef(firstGuard);
    f.optimize();
    require(!alive(f.graph, oldThen) && !alive(f.graph, oldElse) && !alive(f.graph, oldGuard),
            "CSR predicate implication did not remove first complete group");
    require(alive(f.graph, laterThen) && alive(f.graph, laterElse) && alive(f.graph, resetWrite),
            "CSR pruning lost later else-Qold or reset");
}

void orderAndDisabled(bool nodes) {
    Fixture f("OrderAndDisabled", nodes);
    const auto last = f.write("created_first", 20, f.yes, f.constant("last_data", "8'h33"));
    const auto old = f.write("created_second", 10, f.input("p"), f.constant("old_data", "8'h11"));
    const auto falseEnable = f.bit("recursive_false", OperationKind::kAnd,
                                 {f.input("a"), f.bit("not_true", OperationKind::kNot, {f.yes})});
    const auto disabled = f.write("disabled", 30, falseEnable, f.constant("disabled_data", "8'h44"));
    f.optimize();
    require(!alive(f.graph, old) && !alive(f.graph, disabled) && alive(f.graph, last),
            "coverage ignored writerOrder or recursively false enables");
}

void missingElse(bool nodes) {
    Fixture f("MissingElse", nodes);
    const auto old = f.write("old", 0, f.yes, f.constant("old_data", "8'h11"));
    f.write("later", 1, f.guard("guard", f.input("p")), f.constant("new_data", "8'h22"));
    f.optimize();
    require(alive(f.graph, old), "missing else incorrectly covered old writer");
}

void fourStateHole(bool nodes) {
    Fixture f("FourStateHole", nodes);
    const auto old = f.write("old", 0, f.yes, f.constant("old_data", "8'h11"));
    const auto p = f.input("p");
    f.write("then", 1, f.guard("then_enable", p), f.constant("a", "8'h22"));
    f.write("else", 2, f.guard("else_enable", p, false), f.constant("b", "8'h33"));
    f.optimize();
    require(alive(f.graph, old), "four-state X hole was treated as a tautology");
}

void eventCounterexamples(bool nodes, bool oppositeEdge) {
    Fixture f(oppositeEdge ? "DifferentEdge" : "DifferentClock", nodes);
    const auto old = f.write("old", 0, f.yes, f.constant("old_data", "8'h11"));
    const auto otherClock = oppositeEdge ? f.clock : f.input("clock2", LogicDomain::FourState, false);
    f.write("later", 1, f.yes, f.constant("new_data", "8'h22"), otherClock,
            oppositeEdge ? "negedge" : "posedge");
    f.optimize();
    require(alive(f.graph, old), "different event domain covered old writer");
}

void partialMask(bool nodes) {
    Fixture f("PartialMask", nodes);
    const auto old = f.write("old", 0, f.yes, f.constant("old_data", "8'h11"));
    f.rawWrite("masked", 1, OperationKind::kRegisterWriteMaskPort,
               {f.yes, f.constant("new_data", "8'h22"), f.constant("mask", "8'h0f"), f.clock});
    f.optimize();
    require(alive(f.graph, old), "partial mask covered whole old writer");
}

void dynamicIndex(bool nodes) {
    Fixture f("DynamicIndex", nodes, 16, {2});
    const auto old = f.write("old", 0, f.yes, f.constant("old_data", "16'h1234", 16));
    f.rawWrite("indexed", 1, OperationKind::kRegisterWriteArrayPort,
               {f.yes, f.input("index"), f.constant("new_data", "8'h22"), f.clock});
    f.optimize();
    require(alive(f.graph, old), "dynamic indexed write covered whole old writer");
}

void preserveSuppressingReadback(bool nodes) {
    Fixture f("SuppressingReadback", nodes);
    const auto first = f.write("first", 0, f.yes, f.constant("first_data", "8'h11"));
    const auto p = f.input("p");
    f.write("then", 1, f.guard("then_enable", p), f.constant("new_data", "8'h22"));
    const auto readback = f.write("else", 2, f.guard("else_enable", p, false), f.q);
    f.optimize();
    require(alive(f.graph, first) && alive(f.graph, readback), "else-Qold exposed an earlier write");
}

ValueId expensiveGuard(Fixture &f) {
    const auto bits = f.input("guard_bits", LogicDomain::FourState, true, 14);
    // Seven independent OR clauses have 128 definite-one DNF terms. Sample
    // both satisfying choices in every clause, a false clause, all zero/one,
    // and X without enumerating every fourteen-bit input combination.
    f.controlSamples[bits.index] = {0, 0x3fff, 0x1555, 0x2aaa, 0x1554, -1};
    auto guard = f.yes;
    for (int64_t clause = 0; clause < 7; ++clause) {
        std::vector<ValueId> selected;
        for (int64_t side = 0; side < 2; ++side) {
            const auto name = "guard_bit_" + std::to_string(2 * clause + side);
            const auto value = f.bit(name.c_str(), OperationKind::kSliceStatic, {bits});
            const auto operation = f.graph.valueDef(value);
            f.graph.setAttr(operation, "sliceStart", 2 * clause + side);
            f.graph.setAttr(operation, "sliceEnd", 2 * clause + side);
            selected.push_back(value);
        }
        const auto clauseName = "guard_clause_" + std::to_string(clause);
        const auto term = f.bit(clauseName.c_str(), OperationKind::kOr, selected);
        const auto andName = "guard_and_" + std::to_string(clause);
        guard = f.bit(andName.c_str(), OperationKind::kAnd, {guard, term});
    }
    return guard;
}

void preserveEarlyProofOnBudgetFailure(bool nodes) {
    Fixture f("EarlyProofBeforeBudgetFailure", nodes);
    const auto p = f.input("p");
    const auto oldData = f.constant("old_data", "8'h11");
    const auto oldThen = f.write("old_then", 0, f.guard("old_then_enable", p), oldData);
    const auto oldElse = f.write("old_else", 1, f.guard("old_else_enable", p, false), f.q);
    const auto laterThen = f.write("later_then", 2, f.guard("later_then_enable", p), f.constant("new_data", "8'h22"));
    const auto laterElse = f.write("later_else", 3, f.guard("later_else_enable", p, false), f.q);
    const auto expensive = f.write("expensive", 4, expensiveGuard(f), f.constant("expensive_data", "8'h99"));
    const auto oldDef = f.graph.valueDef(oldData);
    f.optimize();
    require(!alive(f.graph, oldThen) && !alive(f.graph, oldElse) && !alive(f.graph, oldDef),
            "later proof budget failure discarded completed early coverage");
    require(alive(f.graph, laterThen) && alive(f.graph, laterElse) && alive(f.graph, expensive),
            "budget failure removed an unknown writer or suppressing else-Qold");
}

void budgetUnknownIsNotFalse(bool nodes, bool first) {
    Fixture f(first ? "BudgetUnknownFirst" : "FourStateHoleBeforeBudget", nodes);
    OperationId unknown = OperationId::invalid(), old = OperationId::invalid();
    if (first)
        unknown = f.write("expensive", 0, expensiveGuard(f), f.constant("expensive_data", "8'h99"));
    else
        old = f.write("old", 0, f.yes, f.constant("old_data", "8'h11"));
    const auto p = f.input("p");
    f.write("then", 1, f.guard("then_enable", p), f.constant("then_data", "8'h22"));
    f.write("else", 2, f.guard("else_enable", p, false), f.constant("else_data", "8'h33"));
    if (!first)
        unknown = f.write("expensive", 3, expensiveGuard(f), f.constant("expensive_data", "8'h99"));
    f.optimize();
    require(alive(f.graph, unknown), "failed enable proof was treated as a false enable");
    if (!first) require(alive(f.graph, old), "budget fallback closed a four-state X coverage hole");
}
} // namespace

int main() {
    try {
        for (const bool nodes : {false, true}) {
            completeTwoState(nodes);
            actualCsrWithReset(nodes);
            orderAndDisabled(nodes);
            missingElse(nodes);
            fourStateHole(nodes);
            eventCounterexamples(nodes, false);
            eventCounterexamples(nodes, true);
            partialMask(nodes);
            dynamicIndex(nodes);
            preserveSuppressingReadback(nodes);
            preserveEarlyProofOnBudgetFailure(nodes);
            budgetUnknownIsNotFalse(nodes, true);
            budgetUnknownIsNotFalse(nodes, false);
        }
    } catch (const std::exception &error) {
        std::cerr << activeCase << ": " << error.what() << '\n';
        return 1;
    }
    return 0;
}
