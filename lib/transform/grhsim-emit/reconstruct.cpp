#include "core/generation_options.hpp"
#include "reconstruct.hpp"
#include "shape-internal.hpp"
#include "../constant_index.hpp"
#include "../grhsim-simplify/local-rules.hpp"
#include "../trace_names.hpp"
#include "../../emit/grhsim-emit/coverage_runtime_text.hpp"
#include "../../emit/grhsim-emit/trace_runtime_text.hpp"

#include "core/attributes.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim-simplify/simplify.hpp"

#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <map>
#include <sstream>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

namespace wolvrix::lib::transform::emit {
namespace {
using namespace core;
using namespace shape_detail;
namespace grh = dialect::grh;
namespace sim = dialect::grhsim;

using Code = std::vector<std::string>;

void appendIndex(std::string& data, std::size_t value) {
    while (value >= 128) {
        data += static_cast<char>((value & 127) | 128);
        value >>= 7;
    }
    data += static_cast<char>(value);
}

std::string dotted(std::string name) {
    std::ranges::replace(name, '$', '.');
    return name;
}

struct Binding {
    std::string kind, value, type;
};

struct Cone {
    ValueSet done;
    std::unordered_map<OperationId, std::vector<bool>, OperationIdHash> arrays;
    Code code;
};

// This graph belongs to a second frontend session. Its IDs and temporary names
// are never used to index the live model. Bind only by stable RTL names and type.
class Reconstruction {
    const Graph& graph;
    std::unordered_map<std::string, Binding> bindings;
    std::unordered_map<std::string, Code> split;
    ValueNames inputs, names;
    States states;
    Boundaries boundaries;
    ActivityPlan activity;
    ValueSet pending, stateDependent;
    std::unordered_map<ValueId, std::string, ValueIdHash> failed;
    std::map<std::string, std::string> machines;
    Code fields, initialize, hits, samples, connect, unavailable;
    Cone before, after, trace;
    static constexpr std::size_t chunk = 256;
    enum class Visit : unsigned char { Unseen, Pending, Done };
    std::vector<Visit> traceVisits;
    std::vector<ValueId> traceOrder;
    std::unordered_map<ValueId, std::size_t, ValueIdHash> traceInputs;
    std::vector<std::size_t> traceSlots;
    std::size_t traceBytes = 0;
    Code schedule;
    struct TracePool {
        std::string name;
        std::size_t index = 0;
        std::size_t count = 0;
    };
    std::map<std::string, TracePool> pools;
    std::size_t slots = 0;
    std::size_t toggles = 0;
    bool coverage = core::generationOption("coverage");
    bool nets = core::generationOption("nets");

    struct Missing : std::runtime_error { using std::runtime_error::runtime_error; };

    std::string resolve(std::string key, const LogicalType& type) {
        for (std::size_t depth = 0; depth <= bindings.size(); ++depth) {
            const auto it = bindings.find(key);
            if (it == bindings.end()) throw Missing("no retained state " + key);
            const auto& binding = it->second;
            if (binding.kind == "alias") {
                key = binding.value;
                continue;
            }
            if (binding.kind == "cell" && debugStorageType(type) != binding.type)
                throw Missing("storage shape changed for " + key);
            auto member = binding.kind == "constant" ? literal(binding.value, type) :
                          "live." + binding.value;
            return member;
        }
        throw std::logic_error("Cyclic state aliases");
    }

    using Operations = std::vector<OperationId>;
    std::unordered_map<OperationId, Operations, OperationIdHash> writers;
    Operations replay;
    Cone history;
    Code update, historyMembers, fillHistory;
    bool keepHistory = core::generationFlag("history");

    // History is opt-in. Require a closed set of deterministic registers with
    // input-derived clocks. Read all operands before committing any updates.
    void planHistory(OperationId root) {
        const auto key = graph.operationDisplayName(root);
        std::unordered_set<OperationId, OperationIdHash> planned;
        Operations order;
        ValueSet seen, clocks;
        auto visit = [&](auto&& self, ValueId value, bool clock) -> void {
            if (inputs.contains(value) || !(clock ? clocks : seen).insert(value).second) return;
            const auto op = graph.valueDef(value);
            if (!op) throw Missing("unbound operand in history for " + key);
            const auto kind = graph.opKind(op);
            if (kind == sim::op::dpicCall || kind == sim::op::systemFunction ||
                partition::isWrite(kind) || graph.opResults(op).size() != 1)
                throw Missing("cannot replay " + std::string(toString(kind)) + " in history for " + key);
            if (grh::isRegisterReadPortKind(kind) || kind == grh::op::latchReadPort) {
                if (clock) throw Missing("state-dependent clock in history for " + key);
                const auto state = partition::stateDeclaration(graph, op);
                const auto name = graph.operationDisplayName(state);
                if (const auto found = split.find(name); found != split.end()) {
                    const auto type = grh::stateLogicalType(graph, state);
                    const LogicalType scalar{ValueType::Logic, type.leafWidth(), type.isSigned, type.domain, {}};
                    for (const auto& lane : found->second) resolve(lane, scalar);
                } else if (bindings.contains(name)) {
                    resolve(name, grh::stateLogicalType(graph, state));
                } else if (!states.contains(state) && planned.insert(state).second) {
                    order.push_back(state);
                }
            }
            for (auto arg : graph.opOperands(op)) self(self, arg, clock);
        };
        order.push_back(root);
        planned.insert(root);
        for (std::size_t n = 0; n < order.size(); ++n) {
            const auto state = order[n];
            const auto type = grh::stateLogicalType(graph, state);
            const auto init = grh::stateInitSpec(graph, state);
            if (graph.opKind(state) != grh::op::registerDecl || type.kind != ValueType::Logic ||
                type.domain != LogicDomain::TwoState || init.size() != 1 ||
                init.front().random || init.front().seed || init.front().start.value_or(0) != 0 ||
                (init.front().kind != grh::InitKind::Constant &&
                 (init.front().kind != grh::InitKind::Fill || type.shape.empty() ||
                  init.front().count.value_or(type.width / type.leafWidth()) != type.width / type.leafWidth())))
                throw Missing("no deterministic initial value for history of " + graph.operationDisplayName(state));
            for (const auto writer : writers[state]) {
                const auto args = graph.opOperands(writer);
                for (std::size_t i = 0; i < args.size(); ++i) visit(visit, args[i], i == 0);
            }
        }
        for (const auto state : order) {
            const auto type = grh::stateLogicalType(graph, state);
            const auto init = grh::stateInitSpec(graph, state);
            const auto member = "history_" + number(state.index);
            if (init.front().kind == grh::InitKind::Fill) {
                const LogicalType leaf{ValueType::Logic, type.leafWidth(), type.isSigned, type.domain, {}};
                fields.push_back(privateType(type) + " " + member + "{};");
                fillHistory.push_back(member + ".fill(" + literal(init.front().value, leaf) + ");");
            } else {
                fields.push_back(privateType(type) + " " + member + " = " + literal(init.front().value, type) + ";");
            }
            states.emplace(state, StateShape{type, member, 0});
            replay.push_back(state);
            historyMembers.push_back(member);
        }
    }

    void historyUpdates() {
        for (const auto state : replay) {
            auto& ports = writers[state];
            std::ranges::stable_sort(ports, {}, [&](OperationId op) {
                return readAttribute<int64_t>(graph, op, "writerOrder").value_or(0);
            });
            for (const auto op : ports) {
                for (auto arg : graph.opOperands(op)) require(history, arg);
                const Lowering lower(graph, Phase::Output, names, names, states, boundaries, activity);
                update.push_back(lower.write(op, true, {}, {}, false, false, states.at(state).member));
            }
        }
    }

    std::string stateCell(OperationId op, Cone& cone, OperationId read = {}) {
        const auto type = grh::stateLogicalType(graph, op);
        const auto key = graph.operationDisplayName(op);
        if (const auto it = split.find(key); it != split.end()) {
            const auto& lanes = it->second;
            const auto width = type.leafWidth();
            if (type.shape.empty() || width <= 0 || type.width / width != static_cast<int64_t>(lanes.size()))
                throw Missing("invalid split layout " + key);
            const LogicalType scalar{ValueType::Logic, width, type.isSigned, type.domain, {}};
            const auto member = "array_" + number(op.index);
            // A static projection can survive after other lanes were deleted.
            // Restrict the copy only while every index is provably in bounds.
            std::size_t first = 0, length = lanes.size();
            if (read) {
                const auto indices = graph.opOperands(read);
                for (std::size_t i = 0; i < indices.size() && i < type.shape.size(); ++i) {
                    const auto index = detail::boundedSimulationConstantIndex(graph, indices[i]);
                    const auto extent = static_cast<std::size_t>(type.shape[i]);
                    if (!index || *index >= extent) break;
                    length /= extent;
                    first += length * *index;
                }
            }
            auto& copied = cone.arrays[op];
            if (copied.empty()) copied.resize(lanes.size());
            if (states.emplace(op, StateShape{type, member, 0}).second)
                fields.push_back(privateType(type) + " " + member + "{};");
            for (std::size_t i = first; i < first + length; ++i) {
                if (copied[i]) continue;
                cone.code.push_back(member + "[" + number(i) + "] = " + resolve(lanes[i], scalar) + ";");
                copied[i] = true;
            }
            return member;
        }
        if (auto found = states.find(op); found != states.end()) return found->second.member;
        if (keepHistory && !bindings.contains(key)) {
            planHistory(op);
            return states.at(op).member;
        }
        auto member = resolve(key, type);
        states.emplace(op, StateShape{type, member, 0});
        return member;
    }

    std::string traceCell(ValueId id, const LogicalType& type) {
        auto& pool = pools[privateType(type)];
        if (pool.name.empty()) {
            pool.index = pools.size() - 1;
            pool.name = "net" + number(pool.index + 1);
        }
        if (id.index >= traceSlots.size()) traceSlots.resize(std::size_t(id.index) + 1);
        traceSlots[id.index] = pool.count;
        return pool.name + "[" + number(pool.count++) + "]";
    }

    struct TraceRange {
        std::string_view cell, pool;
        std::size_t slot, bytes, count = 1;
    };

    // Coalesce adjacent elements of the same generated array. Compare in
    // place so the common hit path does not build or copy a temporary key.
    std::string traceGuard(std::vector<TraceRange>& sources) {
        if (sources.empty()) return "if (reuseTrace) break;\n";
        std::ranges::sort(sources, [](const auto& a, const auto& b) {
            if (a.pool != b.pool) return a.pool < b.pool;
            return a.pool.empty() ? a.cell < b.cell : a.slot < b.slot;
        });
        std::string fits, same, save;
        const auto base = traceBytes;
        for (std::size_t i = 0; i < sources.size();) {
            auto& range = sources[i++];
            while (i < sources.size() && !range.pool.empty() && sources[i].pool == range.pool &&
                   sources[i].slot == range.slot + range.count) {
                range.bytes += sources[i++].bytes;
                ++range.count;
            }
            const auto cell = std::string(range.cell);
            const auto bytes = number(range.bytes);
            const auto args = "prior + " + number(traceBytes - base) + ", &" + cell + ", " + bytes;
            if (!fits.empty()) fits += " && ";
            fits += "sizeof(" + cell + ") * " + number(range.count) + " == " + bytes;
            same += " && !std::memcmp(" + args + ")";
            save += "std::memcpy(" + args + ");\n";
            traceBytes += range.bytes;
        }
        // _BitInt storage sizes are ABI dependent. On mismatch, always run.
        return "if constexpr (" + fits + ") {\nauto* prior = traceCache + " + number(base) +
               ";\nif (reuseTrace" + same + ") break;\n" + save + "}\n";
    }

    void scheduleTrace(const std::vector<std::size_t>& defined) {
        struct Edge {
            std::size_t producer, pool, slot, consumer;
            auto operator<=>(const Edge&) const = default;
        };
        std::vector<Edge> edges;
        std::unordered_map<std::string_view, std::size_t> banks;
        const auto count = (trace.code.size() + chunk - 1) / chunk;
        schedule.push_back("plan.reset(" + number(count) + ");");
        for (std::size_t block = 0; block < count; ++block) {
            const auto start = block * chunk;
            const auto end = std::min(start + chunk, trace.code.size());
            const auto initial = edges.size();
            const auto watch = [&](std::size_t producer, std::string_view cell, const LogicalType& type) {
                if (type.kind != ValueType::Logic || type.width <= 0 || type.width > 32768) return false;
                const auto open = cell.find('[');
                if (open == cell.npos || !cell.ends_with(']')) return false;
                const auto name = cell.substr(0, open);
                std::size_t slot = 0;
                const auto last = cell.data() + cell.size() - 1;
                const auto parsed = std::from_chars(cell.data() + open + 1, last, slot);
                if (parsed.ptr != last || parsed.ec != std::errc{}) return false;
                const auto [bank, fresh] = banks.emplace(name, banks.size());
                if (fresh) schedule.push_back("plan.pool(" + std::string(name) + ");");
                edges.push_back({producer, bank->second, slot, block});
                return true;
            };
            bool safe = true;
            for (auto index = start; index < end && safe; ++index) {
                const auto id = index < traceOrder.size() ? traceOrder[index] : ValueId{};
                if (!id) {
                    safe = trace.code[index].empty();
                    continue;
                }
                const auto op = graph.valueDef(id);
                const auto kind = graph.opKind(op);
                if (grh::isRegisterReadPortKind(kind) || kind == grh::op::latchReadPort) {
                    const auto& state = states.at(partition::stateDeclaration(graph, op));
                    safe = state.member.starts_with("live.grh_state_") && watch(0, state.member, state.type);
                }
                for (const auto arg : graph.opOperands(op)) {
                    const auto source = inputs.contains(arg) ? traceInputs.at(arg) : defined[arg.index];
                    if (source < start && !watch(source / chunk + 1, names.at(arg), graph.valueLogicalType(arg))) {
                        safe = false;
                        break;
                    }
                }
            }
            if (!safe) {
                edges.resize(initial);
                schedule.push_back("plan.require(" + number(block) + ");");
            }
        }
        std::ranges::sort(edges);
        edges.erase(std::unique(edges.begin(), edges.end()), edges.end());
        std::vector<bool> sends(count + 1);
        for (std::size_t start = 0; start < edges.size();) {
            std::string row;
            const auto end = std::min(start + 512, edges.size());
            const auto batch = end - start;
            while (start < end) {
                const auto& edge = edges[start++];
                sends[edge.producer] = true;
                appendIndex(row, edge.producer);
                appendIndex(row, edge.pool);
                appendIndex(row, edge.slot);
                appendIndex(row, edge.consumer);
            }
            schedule.push_back("plan.bind<" + number(batch) + ">(" + quoteCpp(row) + ");");
        }
        schedule.push_back("plan.finish(" + number(count) + ");");
        for (std::size_t block = 0; block < count; ++block) {
            const auto start = block * chunk;
            const auto end = std::min(start + chunk, trace.code.size());
            trace.code[start].insert(0, "if (!(plan.active[" + number(block / 8) + "] & " +
                                      number(1u << (block % 8)) + ")) break;\n");
            if (sends[block + 1]) trace.code[end - 1] += "\nplan.publish(" + number(block + 1) + ");";
        }
    }

    // Every net has one definition in postorder. A block can reuse all of its
    // outputs when its incoming values and the live states it reads are equal.
    // Bound both the gather cost and the per-observer working set.
    void cacheTraceBlocks(std::vector<std::size_t>& defined) {
        for (std::size_t i = 0; i < traceOrder.size(); ++i)
            if (traceOrder[i]) defined[traceOrder[i].index] = i;
        if (trace.code.size() >= 16384) {
            scheduleTrace(defined);
            return;
        }
        for (std::size_t start = 0; start < trace.code.size(); start += chunk) {
            const auto end = std::min(start + chunk, trace.code.size());
            std::vector<TraceRange> sources;
            std::size_t bytes = 0, work = 0;
            const auto include = [&](const std::string& name, const LogicalType& type, ValueId net = {}) {
                if (type.kind != ValueType::Logic || type.width <= 0 || type.width > 2048) return false;
                if (std::ranges::find(sources, name, &TraceRange::cell) != sources.end()) return true;
                const auto width = type.leafWidth();
                const auto stride = width <= 8 ? 1 : width <= 16 ? 2 : width <= 32 ? 4 :
                                    8 * ((width + 63) / 64);
                // Include the entire private array, even for dynamic indexing.
                const auto size = std::size_t(type.width / width) * stride;
                TraceRange range{name, {}, 0, size};
                if (net) {
                    range.pool = pools.at(privateType(type)).name;
                    range.slot = traceSlots.at(net.index);
                }
                sources.push_back(range);
                bytes += size;
                return bytes <= 256 && sources.size() <= 32;
            };
            bool safe = true;
            for (auto i = start; i < end && safe; ++i) {
                const auto id = i < traceOrder.size() ? traceOrder[i] : ValueId{};
                if (!id) {
                    // Port refreshes and split-state lane copies must always run.
                    safe = trace.code[i].empty();
                    continue;
                }
                ++work;
                const auto op = graph.valueDef(id);
                const auto kind = graph.opKind(op);
                if (grh::isRegisterReadPortKind(kind) || kind == grh::op::latchReadPort) {
                    const auto& state = states.at(partition::stateDeclaration(graph, op));
                    safe = state.member.starts_with("live.") && include(state.member, state.type);
                }
                for (const auto arg : graph.opOperands(op)) {
                    if (!inputs.contains(arg) && defined[arg.index] >= start) continue;
                    if (!include(names.at(arg), graph.valueLogicalType(arg), arg)) {
                        safe = false;
                        break;
                    }
                }
            }
            if (!safe || work < 32 || sources.size() * 8 > work) continue;
            trace.code[start].insert(0, traceGuard(sources));
        }
    }

    // Postorder is also the sampling order. Only exported values and values
    // crossing a method boundary need persistent storage. In particular, don't
    // publish millions of single-use arithmetic temporaries into Data.
    // A dense array can read tens of thousands of consecutive cells from
    // one trace pool. Keep these copies bounded in the generated function.
    bool copyTraceArray(OperationId op, ValueId id, std::string& code) const {
        if (graph.opKind(op) != grh::op::arrayCreate) return false;
        const auto args = graph.opOperands(op);
        if (args.size() < 1024) return false;
        const auto type = graph.valueLogicalType(id);
        if (type.shape.size() != 1 || type.kind != ValueType::Logic ||
            type.domain != LogicDomain::TwoState) return false;
        const auto& target = names.at(id);
        for (std::size_t i = 0; i < args.size();) {
            const auto& source = names.at(args[i]);
            auto end = i + 1;
            if (source.starts_with("net")) {
                const auto pool = std::string_view(source).substr(0, source.find('['));
                const auto slot = traceSlots.at(args[i].index);
                while (end < args.size()) {
                    const auto& next = names.at(args[end]);
                    if (!next.starts_with(pool) || next[pool.size()] != '[' ||
                        traceSlots.at(args[end].index) != slot + end - i) break;
                    ++end;
                }
            }
            if (end - i > 1)
                code += "std::copy_n(&" + source + ", " + number(end - i) + ", " +
                        target + ".data() + " + number(i) + ");\n";
            else
                code += target + "[" + number(i) + "] = " + source + ";\n";
            i = end;
        }
        return true;
    }

    void lowerTrace(std::size_t threads) {
        if (traceOrder.empty()) return;
        std::vector<std::size_t> lastUse;
        for (const auto id : traceOrder)
            if (id && id.index >= lastUse.size()) lastUse.resize(std::size_t(id.index) + 1);
        for (std::size_t i = traceOrder.size(); i-- > 0;) {
            const auto id = traceOrder[i];
            if (!id) continue; // Already emitted input or split-state copy.
            if (names.at(id).empty() && !lastUse[id.index]) {
                // A later missing operand made this entire branch unavailable.
                traceOrder[i] = {};
                continue;
            }
            for (const auto arg : graph.opOperands(graph.valueDef(id))) {
                if (!inputs.contains(arg) && !lastUse[arg.index]) lastUse[arg.index] = i + 1;
            }
        }
        for (std::size_t i = 0; i < traceOrder.size(); ++i) {
            const auto id = traceOrder[i];
            if (!id) continue;
            auto& var = names.at(id);
            auto& code = trace.code[i];
            if (var.empty()) {
                const auto type = graph.valueLogicalType(id);
                if (type.kind == ValueType::Logic && type.shape.empty() && type.width <= 64 &&
                    (lastUse[id.index] - 1) / chunk == i / chunk) {
                    var = "tmp" + number(i % chunk);
                    code = privateType(type) + " " + var + "{};\n";
                } else {
                    var = traceCell(id, type);
                }
            }
        }
        const Lowering lower(graph, Phase::Output, names, names, states, boundaries, activity);
        simplify::parallelFor(traceOrder.size(), traceOrder.size() >= 16384 ? threads : 1, [&](std::size_t index) {
            const auto id = traceOrder[index];
            if (!id) return;
            auto& code = trace.code[index];
            const auto op = graph.valueDef(id);
            if (copyTraceArray(op, id, code)) return;
            if (auto build = lower.assembly(op, "assembly"))
                code += "{\n" + declareAssembly(*build, "assembly") + lower.publish(id, "assembly") + "}\n";
            else
                code += lower.make(op).code;
        });
        cacheTraceBlocks(lastUse);
    }

    std::string require(Cone& cone, ValueId value) {
        const bool tracing = &cone == &trace;
        if (tracing) {
            if (value.index >= traceVisits.size()) traceVisits.resize(std::size_t(value.index) + 1);
            if (traceVisits[value.index] == Visit::Done) return {};
            if (traceVisits[value.index] == Visit::Pending) throw Missing("combinational loop");
        } else if (cone.done.contains(value)) return names.at(value);
        if (auto it = failed.find(value); it != failed.end()) throw Missing(it->second);
        if (tracing) traceVisits[value.index] = Visit::Pending;
        else if (!pending.insert(value).second) throw Missing("combinational loop");
        try {
            const auto type = graph.valueLogicalType(value);
            std::string var;
            // Keep the shared declaration small even for millions of intermediates.
            if (!tracing) var = names.contains(value) ? names.at(value) : "v" + number(value.index);
            std::string code;
            if (auto input = inputs.find(value); input != inputs.end()) {
                if (tracing) {
                    var = traceCell(value, type);
                    traceInputs.emplace(value, cone.code.size());
                }
                code = inputCode(input->second, var, type, "", nullptr, false);
            } else {
                const auto op = graph.valueDef(value);
                if (!op) throw Missing("unbound " + graph.valueDisplayName(value));
                const auto kind = graph.opKind(op);
                if (kind == sim::op::dpicCall || kind == sim::op::systemFunction ||
                    partition::isWrite(kind) || graph.opResults(op).size() != 1)
                    throw Missing("cannot replay " + std::string(toString(kind)));
                if (grh::isRegisterReadPortKind(kind) || kind == grh::op::latchReadPort) {
                    stateCell(partition::stateDeclaration(graph, op), cone, op);
                    if (!tracing) stateDependent.insert(value);
                }
                for (auto arg : graph.opOperands(op)) {
                    require(cone, arg);
                    if (!tracing && stateDependent.contains(arg)) stateDependent.insert(value);
                }
                if (kind == sim::op::edgeDetect) {
                    if (&cone == &trace) throw Missing("edge event has no stable waveform value");
                    const auto signal = names.at(graph.opOperands(op).front());
                    const auto mode = readAttribute<std::string>(graph, op, "edge").value();
                    const bool replayEdge = &cone == &history;
                    const auto previous = (replayEdge ? "history_prev_" : "prev_") + var;
                    const auto now = condition(signal);
                    if (replayEdge) {
                        fields.push_back("std::uint8_t " + previous + "{};");
                        historyMembers.push_back(previous);
                    } else if (!declared.contains(value)) fields.push_back("bool " + previous + "{};");
                    const auto test = mode == "posedge" ? "!" + previous + " && " + now :
                                      mode == "negedge" ? previous + " && !(" + now + ")" :
                                      previous + " != (" + now + ")";
                    const bool async = readAttribute<bool>(graph, op, "initialAsyncReset").value_or(false);
                    const auto prefix = async ? "(" : replayEdge ? "steps && (" : "seeded && (";
                    code = var + " = " + prefix + test + ");\n" +
                           previous + " = " + now + ";\n";
                } else if (&cone == &trace) {
                    traceOrder.resize(cone.code.size());
                    traceOrder.push_back(value);
                } else {
                    names.emplace(value, var);
                    const Lowering lower(graph, Phase::Output, names, names, states, boundaries, activity);
                    if (auto build = lower.assembly(op, "assembly"))
                        code = "{\n" + declareAssembly(*build, "assembly") + lower.publish(value, "assembly") + "}\n";
                    else
                        code = lower.make(op).code;
                }
            }
            names.emplace(value, var);
            if (&cone != &trace && declared.insert(value).second)
                fields.push_back(privateType(type) + " " + var + "{};");
            cone.code.push_back(std::move(code));
            if (tracing) traceVisits[value.index] = Visit::Done;
            else {
                pending.erase(value);
                cone.done.insert(value);
            }
            return var;
        } catch (const Missing& error) {
            if (tracing) traceVisits[value.index] = Visit::Unseen;
            else pending.erase(value);
            failed.emplace(value, error.what());
            throw;
        }
    }
    ValueSet declared;

    void site(OperationId op, std::string label) {
        const auto args = graph.opOperands(op);
        if (args.size() != 3) throw std::invalid_argument("Malformed coverage site");
        auto path = graph.operationDisplayName(op);
        const auto leaf = path.rfind("$__grh_cov_site_");
        label += "\t" + (leaf == path.npos ? "-" : dotted(path.substr(0, leaf)));
        const auto edge = readAttribute<bool>(graph, op, "eventDriven").value_or(false);
        const auto initial = readAttribute<std::string>(graph, op, "procKind") == "initial";
        try {
            if (label.starts_with("toggle\t")) {
                const auto type = graph.valueLogicalType(args[2]);
                const auto value = require(after, args[2]);
                const auto width = type.leafWidth();
                const auto lanes = type.width / width;
                const auto words = lanes * ((std::size_t(width) + 63) / 64);
                initialize.push_back("counts.defineToggle(" + quoteCpp(label) + ", " +
                                     number(type.width) + ", " + number(words) + ");");
                auto call = "counts.toggle<" + number(width) + ">(" + number(toggles++) + ", " + value;
                if (type.shape.empty()) samples.push_back(call + ");");
                else samples.push_back("for (std::size_t i = 0; i < " + number(lanes) +
                                       "; ++i) " + call + "[i], i);");
                return;
            }
            auto predicate = condition(require(edge || initial ? before : after, args[2]));
            if (edge) predicate = condition(require(before, args[0])) + " && " + predicate;
            if (initial) predicate = "live.runtime_.evaluationCount() == 0 && " + predicate;
            // An internal reset or divided clock can change as the DUT settles.
            // Advance that detector again at the output boundary, so a transition
            // is attributed to the current inputs and never to the next step.
            std::string settled;
            if (edge && stateDependent.contains(args[0])) {
                const auto fire = require(after, args[0]);
                settled = condition(fire) + " && " + condition(require(after, args[2]));
            }
            const auto id = number(slots++);
            initialize.push_back("counts.define(" + id + ", " + quoteCpp(label) + ");");
            (edge || initial ? hits : samples).push_back("counts.count(" + id + ", " + predicate + ");");
            if (!settled.empty()) samples.push_back("counts.count(" + id + ", " + settled + ");");
        } catch (const Missing& error) {
            unavailable.push_back(label + "\t" + error.what());
        }
    }

    void machine(OperationId op, const std::string& path, const std::string& spec) {
        const auto type = grh::stateLogicalType(graph, op);
        if (!type.shape.empty() || type.kind != ValueType::Logic || type.width < 1 || type.width > 64)
            throw std::invalid_argument("FSM register must have 1..64 bits: " + path);
        std::istringstream values(spec);
        std::string codes;
        for (std::string item; std::getline(values, item, ',');) {
            std::uint64_t code = 0;
            const auto [end, error] = std::from_chars(item.data(), item.data() + item.size(), code);
            if (error != std::errc{} || end != item.data() + item.size() || (type.width < 64 && (code >> type.width)))
                throw std::invalid_argument("Invalid FSM state for " + path);
            codes += number(code) + "ULL,";
        }
        const auto cell = stateCell(op, after);
        const auto id = number(slots++);
        initialize.push_back("counts.define(" + id + ", " + quoteCpp("fsm\t-\t-\t" + path) + ", {" + codes + "});");
        samples.push_back("counts.visit(" + id + ", static_cast<std::uint64_t>(" + cell + "));");
    }

    void findSites() {
        if (const auto* specs = core::generationOption("fsms")) {
            std::istringstream list(specs);
            for (std::string spec; std::getline(list, spec);) {
                const auto cut = spec.find('=');
                machines.emplace(spec.substr(0, cut), spec.substr(cut + 1));
            }
        }
        constexpr std::string_view prefix = "__grh_cov_";
        for (const auto op : graph.operations()) {
            const auto kind = graph.opKind(op);
            if (kind == sim::op::systemTask) {
                const auto task = readAttribute<std::string>(graph, op, "name");
                if (task && task->starts_with(prefix)) site(op, task->substr(prefix.size()));
            } else if (kind == grh::op::registerDecl) {
                const auto path = dotted(graph.operationDisplayName(op));
                if (auto spec = machines.find(path); spec != machines.end()) {
                    machine(op, path, spec->second);
                    machines.erase(spec);
                } else if (auto codes = readAttribute<std::string>(graph, op, "grhsimFsmStates")) {
                    try { machine(op, path, *codes); }
                    catch (const Missing& error) { unavailable.push_back("fsm\t-\t-\t" + path + "\t" + error.what()); }
                }
            }
        }
        if (!machines.empty()) throw std::invalid_argument("No FSM register named " + machines.begin()->first);
        if (!slots && !toggles) throw std::invalid_argument("No reconstructible coverage sites. Check module filters or supply --fsm");
        for (const auto& gap : unavailable) {
            const auto id = number(slots++);
            initialize.push_back("counts.define(" + id + ", " + quoteCpp("unavailable-" + gap) + ");");
        }
    }

    void findNets(std::size_t threads) {
        std::istringstream options(core::generationOption("nets"));
        const bool hidePrivate = core::generationFlag("hide-underscore");
        Code patterns;
        for (std::string pattern; std::getline(options, pattern);) patterns.push_back(trace_names::decode(pattern));
        std::vector<bool> matched(patterns.size());
        std::unordered_map<std::string, std::string> instances, modules;
        if (auto metadata = graph.metadata("grhsim.debugInstances")) {
            const auto& rows = std::get<Code>(*metadata);
            for (std::size_t index = 0; index < rows.size(); index += 3) {
                instances.emplace(rows[index], rows.at(index + 1));
                modules.emplace(rows.at(index + 1), rows.at(index + 2));
            }
        }
        auto display = [&](std::string name) {
            for (auto pos = name.rfind('$'); pos != name.npos; pos = pos ? name.rfind('$', pos - 1) : name.npos) {
                const auto found = instances.find(name.substr(0, pos));
                if (found != instances.end()) {
                    name.replace(0, pos, found->second);
                    break;
                }
            }
            return dotted(std::move(name));
        };
        struct Selection {
            ValueId value;
            std::size_t leaf;
            unsigned direction;
        };
        std::map<std::string, Selection> selected;
        auto select = [&](const std::string& encoded, ValueId value, unsigned direction = 0) {
            if (hidePrivate && (encoded.starts_with("_") || encoded.find("._") != std::string::npos)) return;
            const auto type = graph.valueLogicalType(value);
            if (type.kind != ValueType::Logic || type.width <= 0 || !traceVisible(type)) return;
            const auto path = trace_names::decode(encoded);
            const auto leaf = encoded.rfind('.') + 1;
            bool include = false;
            for (std::size_t i = 0; i < patterns.size(); ++i) {
                if (trace_names::matches(patterns[i], path)) matched[i] = include = true;
            }
            if (!include) return;
            const auto [position, fresh] = selected.emplace(path, Selection{value, leaf, direction});
            if (fresh) return;
            const auto& previous = position->second;
            if (previous.direction && !direction && previous.leaf > leaf) return;
            if (previous.value != value) throw std::invalid_argument("Ambiguous trace path " + path);
        };
        if (auto aliases = graph.metadata("grhsim.debugPorts")) {
            const auto& ports = std::get<Code>(*aliases);
            for (std::size_t i = 0; i < ports.size(); i += 2) {
                const auto& binding = ports.at(i + 1);
                const auto direction = binding.starts_with('i') ? 1U : binding.starts_with('o') ? 2U : 0U;
                const auto offset = direction || binding.starts_with('n') ? 1 : 0;
                const ValueId value{static_cast<uint32_t>(std::stoul(binding.substr(offset))), 0, graph.id()};
                select(ports[i], value, direction);
            }
        }
        // Register reads need not carry the source symbol themselves. A whole
        // register read also recovers the original array above split fields.
        for (const auto op : graph.operations()) {
            const auto kind = graph.opKind(op);
            if ((!grh::isRegisterReadPortKind(kind) && kind != grh::op::latchReadPort) ||
                !graph.opOperands(op).empty() || graph.opResults(op).size() != 1) continue;
            const auto state = partition::stateDeclaration(graph, op);
            if (!graph.operationSymbol(state).valid()) continue;
            const auto path = display(graph.operationDisplayName(state));
            if (!selected.contains(trace_names::decode(path))) select(path, graph.opResults(op).front());
        }
        for (const auto value : graph.values()) {
            if (!graph.valueSymbol(value).valid() || graph.valueIsInput(value) ||
                graph.valueIsOutput(value) || graph.valueIsInout(value) || !graph.valueDef(value)) continue;
            if (!graph.isDeclaredSymbol(graph.valueSymbol(value))) continue;
            select(display(graph.valueDisplayName(value)), value);
        }
        for (std::size_t i = 0; i < patterns.size(); ++i)
            if (!matched[i] && patterns[i] != "*") throw std::invalid_argument("No internal net matches " + patterns[i]);
        // Keep trace locals out of coverage and history, which run at other phases.
        ValueNames saved;
        saved.swap(names);
        if (selected.size() >= 16384) {
            for (const auto& [path, signal] : selected) {
                try { require(trace, signal.value); }
                catch (const Missing&) {}
            }
            std::unordered_map<std::string_view, ValueId> reads;
            std::vector<ValueId> aliases;
            for (const auto value : traceOrder) {
                if (!value) continue;
                const auto op = graph.valueDef(value);
                const auto kind = graph.opKind(op);
                if ((!grh::isRegisterReadPortKind(kind) && kind != grh::op::latchReadPort) ||
                    !graph.opOperands(op).empty()) continue;
                const auto& state = states.at(partition::stateDeclaration(graph, op));
                if (!state.member.starts_with("live.") || graph.valueLogicalType(value) != state.type) continue;
                const auto [position, fresh] = reads.emplace(state.member, value);
                if (!fresh && graph.sameValueType(value, position->second)) {
                    if (value.index >= aliases.size()) aliases.resize(std::size_t(value.index) + 1);
                    aliases[value.index] = position->second;
                }
            }
            simplify::canonicalizeTrace(graph, traceOrder, aliases);
            for (auto& entry : selected)
                if (const auto alias = aliases[entry.second.value.index]) entry.second.value = alias;
        }
        std::string records;
        const auto flush = [&] {
            if (records.empty()) return;
            connect.push_back("bindings.bind(" + quoteCpp(records) + ", " + number(records.size()) + ");");
            records.clear();
        };
        std::unordered_map<ValueId, std::size_t, ValueIdHash> declarations;
        Code scopes;
        for (const auto& [path, signal] : selected) {
            try {
                auto value = signal.value;
                require(trace, value);
                const auto type = graph.valueLogicalType(value);
                while (!inputs.contains(value)) {
                    const auto op = graph.valueDef(value);
                    if (!op || graph.opKind(op) != grh::op::assign) break;
                    const auto args = graph.opOperands(op);
                    if (args.size() != 1 || graph.valueLogicalType(args.front()) != type) break;
                    value = args.front();
                }
                auto& cell = names.at(value);
                if (cell.empty()) cell = traceCell(value, type);
                Code next{"nets"};
                const std::string_view leaf = std::string_view(path).substr(signal.leaf);
                for (std::size_t start = 0; start < signal.leaf;) {
                    const auto dot = path.find('.', start);
                    if (dot > start) next.emplace_back(path.substr(start, dot - start));
                    start = dot + 1;
                }
                std::size_t shared = 0;
                while (shared < scopes.size() && shared < next.size() && scopes[shared] == next[shared]) ++shared;
                records.append(scopes.size() - shared, '\0');
                std::size_t length = 0;
                for (std::size_t i = 0; i < next.size(); ++i) {
                    if (i) length += next[i].size() + (i > 1);
                    if (i < shared) continue;
                    appendIndex(records, 1);
                    records.append(next[i]).push_back('\0');
                    if (const auto module = modules.find(path.substr(0, length)); module != modules.end())
                        records.append(module->second);
                    records.push_back('\0');
                }
                scopes = std::move(next);
                const auto [position, fresh] = declarations.try_emplace(value, declarations.size() + 1);
                appendIndex(records, pools.at(privateType(type)).index + 2);
                appendIndex(records, traceSlots.at(value.index));
                appendIndex(records, type.leafWidth());
                appendIndex(records, 4 * (fresh ? 0 : position->second) + signal.direction);
                records.append(leaf).push_back('\0');
                if (records.size() >= 8192) flush();
            } catch (const Missing& error) {
                unavailable.push_back("net\t-\t-\t" + path + "\t" + error.what());
            }
        }
        records.append(scopes.size(), '\0');
        flush();
        lowerTrace(threads);
        names.swap(saved);
    }

    // Keep the observer's scratch space and all work outside the model's Impl.
    std::filesystem::path parts;
    std::string dataType;
    std::size_t part = 0;

    void method(std::ostream& out, std::string name, const Code& code, bool wave = false) {
        const std::string arg = wave ? "grh_runtime::Waveform& wave" : "";
        const auto partArgs = wave ? "grh_runtime::TraceBindings& bindings" : "";
        const std::size_t perFile = wave || &code == &schedule ? chunk : 16384;
        // Amortize dispatch while keeping each trace block independently
        // skippable and its temporary names local to that block.
        constexpr std::size_t traceBatch = 8 * chunk;
        static_assert(16384 % traceBatch == 0);
        const bool tracing = &code == &trace.code;
        const auto step = tracing ? traceBatch : chunk;
        std::ofstream file;
        file.exceptions(std::ios::failbit | std::ios::badbit);
        for (std::size_t i = 0; i < code.size(); i += step) {
            if (!parts.empty() && (code.size() >= perFile || &code == &schedule)) {
                if (i % perFile == 0) {
                    if (file.is_open()) file.close();
                    file.open(parts.string() + number(part++) + ".cpp");
                    file << "#include \"" << parts.filename().string() << ".hpp\"\n";
                }
                out << "    void " << name << i << "(" << partArgs << ");\n";
                file << "void " << dataType << "::" << name << i << "(" << partArgs << ") {\n";
            } else {
                out << "    void " << name << i << "(" << partArgs << ") {\n";
            }
            std::ostream& body = file.is_open() ? file : out;
            for (auto start = i; start < std::min(i + step, code.size()); start += chunk) {
                if (tracing) body << "        do {\n";
                for (auto j = start; j < std::min(start + chunk, code.size()); ++j)
                    body << "        " << code[j] << '\n';
                if (tracing) body << "        } while (false);\n";
            }
            body << "    }\n";
        }
        if (file.is_open()) file.close();
        out << "    void " << name << "(" << arg << ") {\n";
        if (wave) {
            out << "        grh_runtime::TraceBindings bindings(wave);\n";
            for (std::size_t index = 0; index < pools.size(); ++index)
                out << "        bindings.pool(net" << index + 1 << ");\n";
        }
        if (tracing && !schedule.empty()) out << "        if (!reuseTrace) prepare();\n        plan.begin(reuseTrace);\n";
        for (std::size_t i = 0; i < code.size(); i += step) {
            if (tracing && !schedule.empty()) out << "        if (plan.active[" << i / step << "]) ";
            out << "        " << name << i << "(" << (wave ? "bindings" : "") << ");\n";
        }
        out << "    }\n";
    }

public:
    Reconstruction(const Graph& graph, const std::filesystem::path& path, std::size_t threads) : graph(graph) {
        std::ifstream file(path);
        if (!file) throw std::runtime_error("Missing GRHSIM storage bindings");
        Binding record;
        std::string key;
        while (file >> record.kind >> std::quoted(key) >> std::quoted(record.value) >> std::quoted(record.type)) {
            if (record.kind == "lane") split[key].push_back(record.value);
            else bindings.insert_or_assign(key, record);
        }
        if (!file.eof()) throw std::runtime_error("Invalid GRHSIM storage bindings");
        for (const auto& port : graph.inputPorts()) inputs.emplace(port.value, "dut." + identifier(port.name));
        activity.perfCounters = false;
        if (keepHistory) {
            for (const auto op : graph.operations()) {
                if (!partition::isWrite(graph.opKind(op))) continue;
                const auto state = partition::stateDeclaration(graph, op);
                if (!bindings.contains(graph.operationDisplayName(state))) writers[state].push_back(op);
            }
        }
        if (coverage) findSites();
        if (nets) findNets(threads);
        if (!replay.empty()) historyUpdates();
    }

    void write(const std::filesystem::path& dir, std::string_view publicTop) {
        const auto top = identifier(publicTop.empty() ? graph.symbol() : publicTop);
        const auto model = "GrhSIM_" + top;
        const auto stem = "grhsim_" + top;
        const auto debug = model + "::Debug";
        std::ofstream header, out, report;
        for (auto* file : {&header, &out, &report}) file->exceptions(std::ios::failbit | std::ios::badbit);
        header.open(dir / (stem + ".hpp"), std::ios::app);
        if (!replay.empty()) header << "\n#include <functional>\n#define WOLVRIX_GRHSIM_DEBUG_HISTORY 1\n";
        header << "\nclass " << debug << " {\n    struct Data;\n    std::unique_ptr<Data> data_;\npublic:\n"
               << "    explicit Debug(" << model << "& dut);\n    ~Debug();\n    void eval();\n";
        if (!replay.empty()) header << "    void transfer_history(const std::function<void(void*, std::size_t)>& transfer, bool loading);\n";
        if (coverage) header << "    void configure_coverage(bool enabled);\n    void reset_coverage();\n"
                                "    void write_coverage(const char* path) const;\n    void resync();\n";
        if (nets) header << "    void configure_waveform(bool enabled, const char* path = nullptr);\n"
                            "    void configure_waveform(bool enabled, const char* path, const grh_runtime::WaveformOptions& options);\n"
                            "    void dump_waveform(std::uint64_t time);\n";
        header << "};\n";
        header.close();
        report.open(dir / "debug-unavailable.tsv");
        report << "kind\tsource\tarm\tinstance\treason\n";
        for (const auto& line : unavailable) report << line << '\n';
        report.close();

        if (trace.code.size() >= 16384 || connect.size() >= chunk) {
            parts = dir / (stem + "_debug");
            dataType = debug + "::Data";
        }
        out.open(dir / (stem + (parts.empty() ? "_debug.cpp" : "_debug.hpp")));
        if (!parts.empty()) out << "#pragma once\n";
        out << "#include \"" << stem << "_internal.hpp\"\n";
        if (!replay.empty()) out << "#include <cstring>\n";
        if (coverage) out << coverageRuntimeHeader;
        if (nets) out << traceBindingHeader;
        if (!schedule.empty()) out << traceRuntimeHeader;
        out << "\nstruct " << debug << "::Data {\n    " << model << "& dut;\n"
            << "    " << model << "::Impl& live;\n";
        for (const auto& field : fields) out << "    " << field << '\n';
        for (const auto& [type, pool] : pools)
            out << "    " << type << " " << pool.name << "[" << pool.count << "]{};\n";
        if (!replay.empty()) {
            out << "    std::uint64_t steps{};\n"
                << "    void checkHistory() const {\n"
                << "        if (steps != live.runtime_.evaluationCount())\n"
                << "            throw std::logic_error(\"GRHSIM history requires Debug::eval() from initialization or a matching checkpoint\");\n"
                << "    }\n";
            method(out, "fillHistory", fillHistory);
            method(out, "capture", history.code);
            method(out, "advance", update);
        }
        if (coverage) {
            out << "    grh_runtime::Coverage counts;\n    bool enabled = true, seeded = false;\n";
            method(out, "initialize", initialize);
            method(out, "before", before.code);
            method(out, "hit", hits);
            method(out, "after", after.code);
            method(out, "sample", samples);
        }
        if (nets) {
            out << "    bool reuseTrace = false, traceReady = false;\n";
            if (!schedule.empty()) {
                out << "    grh_runtime::TraceSchedule plan;\n";
                method(out, "prepare", schedule);
            }
            if (traceBytes) out << "    unsigned char traceCache[" << traceBytes << "];\n";
            method(out, "connect", connect, true);
            method(out, "trace", trace.code);
            out << "    bool attached = false;\n";
        }
        out << "    explicit Data(" << model << "& d) : dut(d), live(*d.impl_) {"
            << (replay.empty() ? "" : " fillHistory(); ")
            << (coverage ? " initialize(); " : "") << "}\n};\n";
        if (!parts.empty()) {
            out.close();
            out.open(dir / (stem + "_debug.cpp"));
            out << "#include \"" << stem << "_debug.hpp\"\n";
        }
        out << debug << "::Debug(" << model << "& d) : data_(std::make_unique<Data>(d)) {}\n"
            << debug << "::~Debug() {" << (nets ? " if (data_->attached) data_->dut.configure_waveform(false); " : "") << "}\n"
            << "void " << debug << "::eval() {\n    auto& d = *data_;\n";
        if (!replay.empty()) out << "    d.live.sync_observer();\n";
        else if (coverage) out << "    if (d.enabled) d.live.sync_observer();\n";
        if (coverage) out << "    if (d.enabled) { d.before(); d.hit(); }\n";
        if (!replay.empty()) out << "    d.checkHistory(); d.capture();\n";
        out << "    d.dut.eval();\n";
        if (!replay.empty()) out << "    d.live.sync_observer(); d.advance(); ++d.steps;\n";
        else if (coverage) out << "    if (d.enabled) d.live.sync_observer();\n";
        if (coverage) out << "    if (d.enabled) { d.after(); d.sample(); d.seeded = true; }\n";
        out << "}\n";
        if (!replay.empty()) {
            out << "void " << debug << "::transfer_history(const std::function<void(void*, std::size_t)>& transfer, bool loading) {\n"
                << "    auto& d = *data_;\n    d.live.sync_observer();\n    if (!loading) d.checkHistory();\n";
            // Store the ordered layout so a different observer fails before reading its payload.
            for (const auto& name : historyMembers) {
                out << "    { char expected[] = \"" << name << "\"; char actual[sizeof(expected)];\n"
                    << "      std::memcpy(actual, expected, sizeof(actual)); transfer(actual, sizeof(actual));\n"
                    << "      if (std::memcmp(actual, expected, sizeof(actual))) throw std::runtime_error(\"GRHSIM history layout mismatch\"); }\n";
            }
            out << "    transfer(&d.steps, sizeof(d.steps));\n    d.checkHistory();\n";
            for (const auto& name : historyMembers)
                out << "    transfer(&d." << name << ", sizeof(d." << name << "));\n";
            if (coverage) out << "    if (loading) resync();\n";
            out << "}\n";
        }
        if (coverage) {
            out << "void " << debug << "::resync() {\n"
                << "    data_->live.sync_observer();\n    data_->counts.discontinue();\n    data_->before();\n"
                << "    data_->seeded = data_->live.runtime_.evaluationCount() != 0;\n}\n"
                << "void " << debug << "::configure_coverage(bool enabled) {\n"
                << "    if (enabled && !data_->enabled) resync();\n    data_->enabled = enabled;\n}\n"
                << "void " << debug << "::reset_coverage() { data_->counts.clear(); }\n"
                << "void " << debug << "::write_coverage(const char* path) const { data_->counts.write(path); }\n";
        }
        if (nets) {
            out << "void " << debug << "::configure_waveform(bool enabled, const char* path) {\n"
                << "    configure_waveform(enabled, path, {});\n}\n"
                << "void " << debug << "::configure_waveform(bool enabled, const char* path, const grh_runtime::WaveformOptions& options) {\n"
                << "    auto& d = *data_;\n    d.dut.configure_waveform(enabled, path, options);\n"
                << "    d.traceReady = false;\n    d.attached = d.dut.waveform_enabled();\n"
                << "    if (d.attached) d.connect(*d.live.grh_waveform_);\n}\n"
                << "void " << debug << "::dump_waveform(std::uint64_t time) {\n"
                << (replay.empty() ? "" : "    if (data_->attached) data_->checkHistory();\n")
                << "    if (data_->attached) {\n"
                << "        data_->live.sync_observer();\n"
                << "        data_->reuseTrace = std::exchange(data_->traceReady, false);\n"
                << "        data_->trace();\n        data_->traceReady = true;\n"
                << "        data_->dut.dump_waveform(time);\n    }\n}\n";
        }
        out.close();
    }
};
} // namespace

void writeReconstruction(const core::Graph& graph, const std::filesystem::path& bindings,
                         const std::filesystem::path& output, std::string_view publicTop, std::size_t threads) {
    Reconstruction(graph, bindings, threads).write(output, publicTop);
}

} // namespace wolvrix::lib::transform::emit
