#include "demand.hpp"

#include "../grhsim-simplify/local-rules.hpp"
#include "core/attributes.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"

#include <algorithm>
#include <cstdlib>
#include <map>
#include <ranges>
#include <tuple>
#include <unordered_set>

namespace wolvrix::lib::transform::partition {
namespace {
using namespace core;
namespace op = dialect::grh::op;
namespace simop = dialect::grhsim::op;
using OpSet = std::unordered_set<OperationId, OperationIdHash>;
using VSet = std::unordered_set<ValueId, ValueIdHash>;
struct Candidate {
    std::vector<OperationId> reads, writes;
    ValueId step;
    std::optional<uint64_t> resetValue;
    OpSet cone;
};

bool taskData(const Graph& graph, OperationId task, size_t slot) {
    if (slot < 2 || graph.opKind(task) != simop::systemTask || isDelayedDisplay(graph, task) ||
        !graph.opResults(task).empty() || !isEdgeDrivenCall(graph, task))
        return false;
    const auto proc = readAttribute<std::string>(graph, task, "procKind");
    return proc != "initial" && proc != "final" && !simplify::logicConstant(graph, graph.opOperands(task)[1]) &&
           eventGate(graph, task).size() == 1;
}

bool canDefer(const Graph& g, OperationId id) {
    auto k = g.opKind(id);
    if (k != op::add && k != op::mux && k != op::div && k != op::reduceOr && k != op::assign && k != op::bitAnd &&
        k != op::bitOr)
        return false;
    auto scalar = [&](ValueId v) { return simplify::nativeScalar(g, v) && !g.valueSigned(v); };
    return g.opResults(id).size() == 1 && scalar(g.opResults(id)[0]) && std::ranges::all_of(g.opOperands(id), scalar);
}

bool counter(const Graph& g, Candidate& c) {
    if (c.writes.empty() || c.reads.empty()) return false;
    auto& writes = c.writes;
    std::ranges::sort(writes, {}, [&](auto w) { return readAttribute<int64_t>(g, w, "writerOrder").value(); });
    if (std::ranges::adjacent_find(
            writes, {}, [&](auto w) { return readAttribute<int64_t>(g, w, "writerOrder").value(); }) != writes.end())
        return false;
    const auto fire = g.opOperands(writes.front())[0];
    if (!g.valueDef(fire) || g.opKind(g.valueDef(fire)) != simop::edgeDetect) return false;
    VSet reads;
    for (auto r : c.reads) {
        if (g.opKind(r) != op::registerReadPort) return false;
        const auto v = g.opResults(r)[0];
        if (g.valueWidth(v) != 64 || g.valueSigned(v) || !simplify::nativeScalar(g, v)) return false;
        reads.insert(v);
        c.cone.insert(r);
    }
    VSet seen = reads;
    std::vector<ValueId> pending(reads.begin(), reads.end());
    bool print = false;
    while (!pending.empty()) {
        const auto v = pending.back();
        pending.pop_back();
        if (g.valueIsOutput(v) || g.valueIsInout(v)) return false;
        for (auto use : g.valueUsers(v)) {
            const auto u = use.operation;
            if (taskData(g, u, use.operandIndex)) {
                print = true;
                continue;
            }
            if (use.operandIndex == 2 && std::ranges::find(writes, u) != writes.end()) continue;
            if (!canDefer(g, u)) return false;
            if (c.cone.insert(u).second) {
                auto out = g.opResults(u)[0];
                pending.push_back(out);
                seen.insert(out);
            }
        }
    }
    if (!print) return false;
    for (auto w : writes) {
        const auto a = g.opOperands(w);
        if (g.opKind(w) != simop::registerWritePort || a[0] != fire || !simplify::nativeScalar(g, a[1])) return false;
        auto leaf = [&](auto&& self, ValueId v, unsigned depth) -> bool {
            if (!depth || g.valueWidth(v) != 64 || !simplify::nativeScalar(g, v)) return false;
            if (reads.contains(v)) return true;
            if (auto bits = simplify::logicConstant(g, v)) {
                if (bits->hasUnknown()) return false;
                auto constant = bits->getRawPtr()[0];
                if (c.resetValue && *c.resetValue != constant) return false;
                c.resetValue = constant;
                return true;
            }
            auto d = g.valueDef(v);
            if (!d) return false;
            const auto b = g.opOperands(d);
            if (g.opKind(d) == op::mux && !seen.contains(b[0]) && g.valueWidth(b[0]) == 1)
                return self(self, b[1], depth - 1) && self(self, b[2], depth - 1);
            if (g.opKind(d) != op::add || c.step || (!reads.contains(b[0]) && !reads.contains(b[1]))) return false;
            c.step = b[reads.contains(b[0]) ? 1 : 0];
            return !seen.contains(c.step) && g.valueWidth(c.step) == 64;
        };
        if (!leaf(leaf, a[2], 12)) return false;
    }
    return bool(c.step);
}
} // namespace

bool demandEnabled() {
    const auto* enabled = std::getenv("WOLVRIX_GRHSIM_ACCUMULATE_BANK");
    if (!enabled || std::string_view(enabled) != "1") return false;
    if (std::getenv("WOLVRIX_GRHSIM_BINDINGS") || std::getenv("WOLVRIX_GRHSIM_NETS") ||
        std::getenv("WOLVRIX_GRHSIM_HISTORY") || std::getenv("WOLVRIX_GRHSIM_COVERAGE"))
        return false;
    return true;
}

std::shared_ptr<DemandPlan> planDemand(Graph& g) {
    if (!demandEnabled()) return {};
    std::unordered_map<OperationId, Candidate, OperationIdHash> rows;
    auto plan = std::make_shared<DemandPlan>();
    auto ops = g.operations();
    std::vector<OperationId> states, tasks;
    for (auto o : ops) {
        auto k = g.opKind(o);
        if (k == op::registerDecl) states.push_back(o);
        if (k == simop::systemTask && g.opOperands(o).size() > 2 && taskData(g, o, 2)) tasks.push_back(o);
        if (isRead(k)) rows[stateDeclaration(g, o)].reads.push_back(o);
        if (isWrite(k)) rows[stateDeclaration(g, o)].writes.push_back(o);
    }
    OpSet cold;
    std::vector<OperationId> bank;
    for (auto s : states) {
        auto& row = rows[s];
        const auto type = dialect::grh::stateLogicalType(g, s);
        if (type.kind != ValueType::Logic || type.domain != LogicDomain::TwoState || type.isSigned ||
            type.width != 64 || !type.shape.empty())
            continue;
        if (!counter(g, row)) continue;
        bank.push_back(s);
        cold.insert(row.cone.begin(), row.cone.end());
    }
    if (tasks.empty()) return {};
    auto order = topologicalOperations(g);
    std::erase_if(order, [&](auto o) { return isWrite(g.opKind(o)); });
    auto make = [&](OperationKind kind, int width, std::initializer_list<ValueId> args) {
        auto d = g.createTemporaryOperation(kind);
        auto v = g.createTemporaryValue(width, false, ValueType::Logic, {}, LogicDomain::TwoState);
        for (auto a : args)
            g.addOperand(d, a);
        g.addResult(d, v);
        return v;
    };
    auto zero = [&](int width) {
        auto v = make(op::constant, width, {});
        g.setAttr(g.valueDef(v), "constValue", std::to_string(width) + "'b0");
        return v;
    };
    auto z64 = zero(64), z1 = zero(1);
    std::map<std::pair<uint32_t, uint32_t>, ValueId> unions;
    auto exclusive = [&](ValueId first, ValueId second) {
        VSet yes, no;
        auto add = [&](auto&& self, ValueId v, bool truth, unsigned depth) -> bool {
            if ((truth ? no : yes).contains(v)) return true;
            if (!(truth ? yes : no).insert(v).second || !depth) return false;
            auto d = g.valueDef(v);
            if (g.valueWidth(v) != 1) return false;
            if (!d) return false;
            auto a = g.opOperands(d);
            if (g.opKind(d) == op::bitNot) return self(self, a[0], !truth, depth - 1);
            if (truth && g.opKind(d) == op::bitAnd)
                return self(self, a[0], true, depth - 1) || self(self, a[1], true, depth - 1);
            if (truth && g.opKind(d) == op::mux && simplify::constantZero(g, a[1]))
                return self(self, a[0], false, depth - 1) || self(self, a[2], true, depth - 1);
            return false;
        };
        return add(add, first, true, 8) || add(add, second, true, 8);
    };
    auto either = [&](ValueId a, ValueId b) {
        if (a == z1 || a == b) return b;
        if (b == z1) return a;
        auto& result = unions[std::minmax(a.index, b.index)];
        if (!result) result = make(op::bitOr, 1, {a, b});
        return result;
    };
    for (auto s : bank) {
        auto& row = rows.at(s);
        ValueId clear = z1;
        auto gate = [&](ValueId x, ValueId y) {
            if (x == z1 || y == z1) return z1;
            if (simplify::constantEnable(g, x)) return y;
            if (simplify::constantEnable(g, y)) return x;
            return make(op::bitAnd, 1, {x, y});
        };
        auto cancel = [&](ValueId x, ValueId condition) {
            if (x == z1 || exclusive(x, condition)) return x;
            if (simplify::constantEnable(g, condition)) return z1;
            return gate(x, make(op::bitNot, 1, {condition}));
        };
        ValueId enabled = z1;
        // Later enabled ports replace earlier choices, including an explicit
        // write of the old state. Addition is a don't-care under a final clear.
        for (auto w : row.writes) {
            const auto args = g.opOperands(w);
            const auto active = args[1], root = args[2];
            if (simplify::logicConstant(g, root)) {
                clear = either(clear, active);
                continue;
            }
            clear = cancel(clear, active);
            enabled = cancel(enabled, active);
            auto paths = [&](auto&& self, ValueId v, ValueId condition) -> void {
                auto d = g.valueDef(v);
                if (g.opKind(d) == op::registerReadPort) return;
                if (simplify::logicConstant(g, v)) {
                    clear = either(clear, condition);
                    return;
                }
                if (g.opKind(d) == op::add) {
                    enabled = either(enabled, condition);
                    return;
                }
                const auto b = g.opOperands(d);
                const auto select = b[0], yes = b[1], no = b[2];
                if (simplify::logicConstant(g, yes)) {
                    clear = either(clear, gate(condition, select));
                    self(self, no, condition);
                } else if (simplify::logicConstant(g, no)) {
                    clear = either(clear, cancel(condition, select));
                    self(self, yes, condition);
                } else {
                    self(self, yes, gate(condition, select));
                    self(self, no, cancel(condition, select));
                }
            };
            paths(paths, root, active);
        }
        auto delta = simplify::constantEnable(g, enabled) ? make(op::assign, 64, {row.step})
                                                          : make(op::mux, 64, {enabled, row.step, z64});
        auto first = row.writes.front();
        const ValueId a[]{g.opOperands(first)[0], clear, delta};
        g.replaceOperands(first, a);
        for (auto w : row.writes)
            if (w != first && !g.eraseOp(w)) throw std::logic_error("Cannot consume bank writer");
        plan->writers.push_back(first);
        plan->resetValues.emplace(first, row.resetValue.value_or(0));
    }
    std::ranges::stable_sort(plan->writers, {}, [&](OperationId w) {
        auto a = g.opOperands(w);
        return std::tuple(a[0].index, a[1].index, plan->resetValues.at(w));
    });
    // Add independent argument expressions only after installing the live
    // delta and clear consumers. A read of any other state stays in Compute.
    for (auto id : std::views::reverse(order)) {
        if (cold.contains(id) || !canDefer(g, id)) continue;
        const auto v = g.opResults(id)[0];
        if (g.valueIsOutput(v) || g.valueIsInout(v) || g.valueUsers(v).empty()) continue;
        if (std::ranges::all_of(g.valueUsers(v), [&](auto use) {
                return cold.contains(use.operation) || taskData(g, use.operation, use.operandIndex);
            }))
            cold.insert(id);
    }
    for (auto task : tasks) {
        auto args = g.opOperands(task);
        if (std::ranges::none_of(args.subspan(2), [&](ValueId v) { return cold.contains(g.valueDef(v)); })) continue;
        auto& program = plan->tasks[task];
        std::vector<ValueId> data{args[0], args[1]};
        std::unordered_map<ValueId, size_t, ValueIdHash> memo;
        auto term = [&](auto&& self, ValueId v) -> size_t {
            if (auto it = memo.find(v); it != memo.end()) return it->second;
            const auto d = g.valueDef(v);
            DemandProgram::Term t{{}, {}, g.valueLogicalType(v), {}};
            if (!cold.contains(d)) {
                t.inputs.push_back(data.size());
                data.push_back(v);
            } else {
                t.kind = g.opKind(d);
                if (t.kind == op::registerReadPort)
                    t.state = stateDeclaration(g, d);
                else
                    for (auto a : g.opOperands(d))
                        t.inputs.push_back(self(self, a));
            }
            auto index = program.terms.size();
            program.terms.push_back(std::move(t));
            memo.emplace(v, index);
            return index;
        };
        for (auto v : args.subspan(2))
            program.arguments.push_back(term(term, v));
        g.replaceOperands(task, data);
    }
    for (auto o : std::views::reverse(order))
        if (cold.contains(o)) {
            auto result = g.opResults(o)[0];
            if (!g.valueUsers(result).empty() || !g.eraseOpUnchecked(o) || !g.eraseValue(result))
                throw std::logic_error("Unresolved demand use");
        }
    return plan;
}
} // namespace wolvrix::lib::transform::partition
