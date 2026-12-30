#include "transform/grhsim-simplify/simplify.hpp"

#include "../constant_index.hpp"
#include "core/attributes.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "dialect/grhsim/packed_logic.hpp"
#include "slang/numeric/SVInt.h"

#include <algorithm>
#include <limits>
#include <map>
#include <stdexcept>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

namespace wolvrix::lib::transform::simplify {
namespace {
using namespace core;
namespace grh = dialect::grh;
namespace op = grh::op;
using V = ValueId;
using O = OperationId;
using Args = std::vector<V>;
using Edges = std::vector<std::string>;

struct Pair {
    V a, b;
};

struct DpiLayout {
    std::vector<bool> inputs;
    std::vector<bool> outputs;
};
using DpiLayouts = std::unordered_map<O, DpiLayout, OperationIdHash>;

const DpiLayout* dpiLayout(const Graph& g, O call, const DpiLayouts& layouts) {
    if (layouts.empty() || g.opKind(call) != op::dpicCall) return nullptr;
    const auto target = g.findOperation(readAttribute<std::string>(g, call, "targetImportSymbol").value());
    const auto it = layouts.find(target);
    return it == layouts.end() ? nullptr : &it->second;
}

// Keep the original argument count and effect order. Each four-state slot
// carries {B,A} internally. The C ABI interleaves 32-bit chunks for vectors.
void mapDpiImport(Graph& g, O id, DpiLayouts& layouts) {
    auto kinds = readAttribute<Edges>(g, id, "argsType").value_or(Edges{});
    auto widths = readAttribute<std::vector<int64_t>>(g, id, "argsWidth").value_or(std::vector<int64_t>{});
    auto signs = readAttribute<std::vector<bool>>(g, id, "argsSigned").value_or(std::vector<bool>{});
    const auto directions = readAttribute<Edges>(g, id, "argsDirection").value_or(Edges{});
    const auto packed = readAttribute<std::vector<bool>>(g, id, "sv.dpiPacked");
    if (kinds.size() != directions.size()) return;
    DpiLayout layout;
    if (readAttribute<bool>(g, id, "hasReturn").value_or(false)) {
        const bool logic = readAttribute<std::string>(g, id, "returnType") == "logic";
        if (logic) {
            if (readAttribute<int64_t>(g, id, "returnWidth") != 1)
                throw std::invalid_argument("DPI packed vectors require output arguments");
            g.setAttr(id, "returnType", std::string("svLogic"));
            g.setAttr(id, "returnWidth", int64_t{2});
            g.setAttr(id, "returnSigned", false);
        }
        layout.outputs.push_back(logic);
    }
    for (size_t i = 0; i < kinds.size(); ++i) {
        auto& kind = kinds[i];
        const bool vector = widths.at(i) > 1 || (packed && packed->at(i));
        if (kind == "logic" || kind == "integer") {
            if (widths[i] < 1 || widths[i] > std::numeric_limits<int32_t>::max() / 2)
                throw std::invalid_argument("DPI logic argument width out of range");
            kind = vector ? "svLogicVecVal" : "svLogic";
            widths[i] *= 2;
            signs.at(i) = false;
        } else if (kind == "bit" && vector && widths[i] == 1) {
            kind = "svBitVecVal";
        }
    }
    if (packed || std::ranges::any_of(kinds, [](const auto& k) { return k.starts_with("sv"); })) {
        g.setAttr(id, "argsType", kinds);
        g.setAttr(id, "argsWidth", widths);
        g.setAttr(id, "argsSigned", signs);
    }
    // GRH orders inouts after all single-direction arguments.
    for (const bool inout : {false, true}) {
        for (size_t i = 0; i < kinds.size(); ++i) {
            if ((directions[i] == "inout") != inout) continue;
            const bool logic = kinds[i] == "svLogicVecVal" || kinds[i] == "svLogic";
            if (directions[i] != "output") layout.inputs.push_back(logic);
            if (directions[i] != "input") layout.outputs.push_back(logic);
        }
    }
    if (std::ranges::find(layout.inputs, true) != layout.inputs.end() ||
        std::ranges::find(layout.outputs, true) != layout.outputs.end())
        layouts.emplace(id, std::move(layout));
}

enum class Domain : uint8_t { Known, MayX, MayXZ };

Domain literalDomain(std::string_view literal) {
    if (literal.find_first_of("zZ?") != std::string_view::npos) return Domain::MayXZ;
    return literal.find_first_of("xX") != std::string_view::npos ? Domain::MayX : Domain::Known;
}

bool maskedWrite(OperationKind kind) {
    return kind == op::registerWriteMaskPort || kind == op::latchWritePort ||
           kind == op::registerWriteArrayMaskPort;
}

bool canExceed(int width, int64_t extent) {
    return width >= 63 || (int64_t{1} << width) > extent;
}

// A guarded array read is unobservable outside its valid range. Only
// discharge the bounds check when the predicate is itself known there.
bool guardedRead(const Graph& g, V result, V index, int64_t extent) {
    const auto users = g.valueUsers(result);
    if (users.size() != 1 || g.valueIsOutput(result) || g.valueSigned(index)) return false;
    const auto use = *users.begin();
    if (use.operandIndex != 1 || g.opKind(use.operation) != op::mux) return false;
    const auto test = g.valueDef(g.opOperands(use.operation)[0]);
    if (!test || g.opKind(test) != op::lt) return false;
    const auto args = g.opOperands(test);
    return args[0] == index && !g.valueSigned(args[1]) &&
           detail::boundedConstantIndex(g, args[1]) == uint64_t(extent);
}

// FIRRTL selects its invalid value on a zero divisor. The raw quotient
// is private to the true arm, possibly through a width adjustment.
bool guardedDivision(const Graph& g, V result, V divisor) {
    for (unsigned depth = 0; depth < 4; ++depth) {
        const auto users = g.valueUsers(result);
        if (users.size() != 1 || g.valueIsOutput(result)) return false;
        const auto use = *users.begin();
        const auto kind = g.opKind(use.operation);
        if (kind == op::mux && use.operandIndex == 1) {
            const auto test = g.valueDef(g.opOperands(use.operation)[0]);
            return test && g.opKind(test) == op::reduceOr && g.opOperands(test)[0] == divisor;
        }
        if (kind != op::assign && kind != op::sliceStatic) return false;
        result = g.opResults(use.operation)[0];
    }
    return false;
}

bool mayExceed(const Graph& g, V index, int64_t extent) {
    if (!canExceed(g.valueWidth(index), extent)) return false;
    const auto constant = detail::boundedConstantIndex(g, index);
    return !constant || extent <= 0 || *constant >= uint64_t(extent);
}

// State ports reject negative coordinates. An unsigned comparison with
// the first negative bit pattern checks both bounds, even for a narrow
// index. Raw sliceArray coordinates always use the full unsigned range.
int64_t stateIndexLimit(const Graph& g, V index, int64_t extent) {
    const auto width = g.valueWidth(index);
    if (g.valueSigned(index) && width <= 63)
        return std::min(extent, int64_t{1} << (width - 1));
    return extent;
}

// FIRRTL guards are decision trees of mux(condition, high, low). Only
// follow proven constant selectors. A dynamic or X/Z selector stays live.
bool disabledGuard(const Graph& g, V value) {
    for (unsigned depth = 0; depth < 64; ++depth) {
        const auto def = g.valueDef(value);
        if (!def || g.valueWidth(value) != 1) break;
        const auto args = g.opOperands(def);
        if (g.opKind(def) == op::constant) return detail::constantIndex(g, value) == 0;
        if (g.opKind(def) == op::assign) {
            value = args.front();
            continue;
        }
        if (g.opKind(def) != op::mux) break;
        const auto selector = detail::boundedConstantIndex(g, args[0]);
        if (!selector) break;
        value = args[*selector ? 1 : 2];
    }
    return false;
}

// firtool removes unreset registers whose writes are all disabled, before
// generating the random initialization block. Account for parent port
// bindings after flattening, but retain the original declaration if any
// instance of its module can still write it.
void foldUnwrittenRegisters(Graph& g, std::span<const O> original) {
    std::unordered_map<O, std::string, OperationIdHash> candidates;
    for (const auto id : original) {
        if (g.opKind(id) != op::registerDecl) continue;
        if (auto decl = readAttribute<std::string>(g, id, "firrtl.foldUnwritten"))
            candidates.emplace(id, std::move(*decl));
    }
    if (candidates.empty()) return;
    std::unordered_set<std::string> active;
    for (const auto id : original) {
        if (!grh::isRegisterWritePortKind(g.opKind(id))) continue;
        const auto state = g.findOperation(readAttribute<std::string>(g, id, "regSymbol").value());
        const auto it = candidates.find(state);
        if (it != candidates.end() && !disabledGuard(g, g.opOperands(id).front()))
            active.insert(it->second);
    }
    for (const auto& [id, decl] : candidates) {
        if (active.contains(decl)) continue;
        const auto init = grh::explicitStateInitSpec(g, id);
        if (init.size() != 1 || init.front().kind != grh::InitKind::Random || init.front().seed) continue;
        grh::InitStep zero;
        zero.value = std::to_string(grh::stateLogicalType(g, id).width) + "'b0";
        grh::setStateInitSpec(g, id, {zero});
        g.eraseAttr(id, "grhsim.randomInit");
    }
}

// Each original value can advance at most twice. Writes propagate the
// data domain to every read. Unknown controls suppress the write.
class Unknowns {
    const Graph& g;
    std::vector<Domain> marked;
    std::unordered_map<O, Args, OperationIdHash> reads;
    std::unordered_map<O, Domain, OperationIdHash> states;
    Args pending;
    bool speculative;
    std::unordered_map<O, Domain, OperationIdHash> frontier;

    void mark(V v, Domain domain = Domain::MayX) {
        if (marked[v.index] < domain && g.valueType(v) == ValueType::Logic &&
            g.valueDomain(v) == LogicDomain::FourState) {
            marked[v.index] = domain;
            pending.push_back(v);
        }
    }
    O state(O id) const {
        const auto kind = g.opKind(id);
        const auto key = kind == op::latchReadPort || kind == op::latchWritePort ? "latchSymbol" : "regSymbol";
        return g.findOperation(readAttribute<std::string>(g, id, key).value());
    }
    void seed(O id) {
        const auto kind = g.opKind(id);
        if (kind == op::registerDecl || kind == op::latch) {
            if (grh::stateLogicalType(g, id).domain == LogicDomain::FourState) {
                auto& domain = states[id];
                for (const auto& step : grh::stateInitSpec(g, id)) {
                    if (step.kind == grh::InitKind::Readmem) domain = Domain::MayXZ;
                    else if (step.kind != grh::InitKind::Random && step.kind != grh::InitKind::PlusargValue && !step.random)
                        domain = std::max(domain, literalDomain(step.value));
                }
            }
            return;
        }
        const auto results = g.opResults(id);
        if (results.size() != 1) return;
        const auto result = results.front();
        if (g.valueDomain(result) != LogicDomain::FourState) return;
        const auto args = g.opOperands(id);
        if (kind == op::constant) {
            mark(result, literalDomain(readAttribute<std::string>(g, id, "constValue").value()));
        } else if (kind == op::div || kind == op::mod) {
            if (!detail::boundedConstantIndex(g, args[1]).value_or(0) && !guardedDivision(g, result, args[1]))
                mark(result);
        } else if (kind == op::sliceDynamic) {
            if (mayExceed(g, args[1], int64_t(g.valueWidth(args[0])) - g.valueWidth(result) + 1))
                mark(result);
        } else if (kind == op::sliceArray || grh::isRegisterReadPortKind(kind) || kind == op::latchReadPort) {
            auto indices = args;
            LogicalType type;
            if (kind == op::sliceArray) {
                type = g.valueLogicalType(args.front());
                indices = args.subspan(1);
            } else {
                const auto decl = state(id);
                reads[decl].push_back(result);
                if (indices.empty()) return;
                type = grh::stateLogicalType(g, decl);
            }
            for (size_t i = 0; i < indices.size(); ++i) {
                const auto extent = type.shape.at(i);
                const auto limit = kind == op::sliceArray ? extent : stateIndexLimit(g, indices[i], extent);
                if (mayExceed(g, indices[i], limit) && !guardedRead(g, result, indices[i], limit))
                    mark(result);
            }
        }
    }
    void propagate(ValueUser use, Domain domain) {
        const auto id = use.operation;
        const auto kind = g.opKind(id);
        if (grh::isRegisterWritePortKind(kind) || kind == op::latchWritePort) {
            const auto first = grh::firstEventOperandIndex(g, id).value();
            if (use.operandIndex != first - (maskedWrite(kind) ? 2 : 1)) return;
            const auto decl = state(id);
            const auto it = states.find(decl);
            if (it != states.end() && it->second < domain) {
                if (speculative && it->second == Domain::Known && kind != op::latchWritePort) {
                    auto& next = frontier[decl];
                    next = std::max(next, domain);
                    return;
                }
                it->second = domain;
                for (auto v : reads[decl]) mark(v, domain);
            }
            return;
        }
        // Exact comparisons are known. DPI output domains come from the signature.
        if (kind == op::caseEq || kind == op::caseNe || kind == op::dpicCall || kind == op::systemTask) return;
        if (use.operandIndex == 0 && (kind == op::mux || kind == op::logicNot) &&
            readAttribute<bool>(g, id, "sv.proceduralCondition").value_or(false)) return;
        if ((kind == op::shl || kind == op::bitAnd || kind == op::bitOr) &&
            g.opAttrRange(id).find("sv.packedWrite")) {
            // The index can suppress an update, but cannot inject X into it.
            if (kind == op::bitOr || use.operandIndex == 0)
                for (auto v : g.opResults(id)) mark(v, domain);
            return;
        }
        // Routing can preserve Z. Arithmetic and logic consume it as X.
        const bool route = kind == op::assign || kind == op::concat || kind == op::arrayCreate ||
                           kind == op::replicate || kind == op::sliceStatic || kind == op::combArrayUpdate ||
                           (kind == op::mux && use.operandIndex != 0) ||
                           (use.operandIndex == 0 && (kind == op::sliceArray || kind == op::sliceDynamic ||
                            kind == op::shl || kind == op::lShr || kind == op::aShr));
        for (auto v : g.opResults(id)) mark(v, route ? domain : Domain::MayX);
    }
    void drain() {
        while (!pending.empty()) {
            const auto v = pending.back();
            pending.pop_back();
            for (auto use : g.valueUsers(v)) propagate(use, marked[v.index]);
        }
    }
public:
    Unknowns(const Graph& graph, bool guarded, const DpiLayouts& layouts) : g(graph), speculative(guarded) {
        for (auto v : g.values()) {
            if (v.index >= marked.size()) marked.resize(size_t(v.index) + 1);
            if (!speculative && g.valueIsInput(v)) mark(v, Domain::MayXZ);
        }
        for (auto id : g.operations()) {
            seed(id);
            if (const auto* layout = dpiLayout(g, id, layouts)) {
                const auto results = g.opResults(id);
                if (results.size() != layout->outputs.size()) throw std::invalid_argument("DPI result count mismatch");
                for (size_t i = 0; i < results.size(); ++i)
                    if (layout->outputs[i]) mark(results[i], Domain::MayXZ);
            }
        }
        // A power-up X may be sampled by a synchronous read pipeline.
        // Give it one more register stage than an arithmetic or index fault.
        Args faults;
        if (speculative) faults.swap(pending);
        for (const auto& [id, domain] : states)
            if (domain != Domain::Known)
                for (auto v : reads[id]) mark(v, domain);
        drain();
        if (speculative) {
            pending.swap(faults);
            for (auto [id, domain] : frontier) {
                states.at(id) = domain;
                for (auto v : reads[id]) mark(v, domain);
            }
            frontier.clear();
            drain();
        }
    }
    bool checkWrite(O id) const { return frontier.contains(id); }
    bool contains(V v) const { return marked[v.index] != Domain::Known; }
    bool contains(O id) const { return states.at(id) != Domain::Known; }
    std::vector<Domain> takeDomains() { return std::move(marked); }
};

std::pair<std::string, std::string> encode(std::string_view literal, int width) {
    // FIRRTL can initialize a whole memory with a sized fill wider than
    // the literal parser's size field. Keep these fills compact.
    const auto size = std::to_string(width);
    if (literal == size + "'bx" || literal == size + "'bX") return {"'1", "'1"};
    if (literal == size + "'bz" || literal == size + "'bZ") return {"'0", "'1"};
    if (literal == size + "'b0") return {"'0", "'0"};
    const auto prefix = std::to_string(width) + "'b";
    if (literal == "x" || literal == "X" || literal == "'x" || literal == "'X")
        return {prefix + std::string(width, '1'), prefix + std::string(width, '1')};
    auto bits = slang::SVInt(width, 0, false);
    if (literal == "'1") bits = ~bits;
    else if (literal == "z" || literal == "Z" || literal == "'z" || literal == "'Z" || literal == "?")
        bits = slang::SVInt::createFillZ(width, false);
    else if (literal != "'0") bits = slang::SVInt::fromString(literal).resize(width);
    std::string a = prefix, b = prefix;
    a.reserve(prefix.size() + width);
    b.reserve(prefix.size() + width);
    for (int i = width - 1; i >= 0; --i) {
        const auto bit = bits[i];
        a += bit.value == slang::logic_t::x.value || bit.value == 1 ? '1' : '0';
        b += bit.isUnknown() ? '1' : '0';
    }
    return {a, b};
}

class Mapper {
    Graph& g;
    DpiLayouts dpiLayouts;
    using PackedOp = grhsim_packed::Op;
    struct PackedValue {
        V bits;
        bool producer = false;
    };
    std::vector<PackedValue> packed;
    std::unordered_set<std::string> packedStates;
    std::unordered_map<V, V, ValueIdHash> upperPlanes;
    std::unordered_map<V, V, ValueIdHash> wideRoutes;
    std::unordered_map<O, V, OperationIdHash> caseMasks;
    std::vector<Domain> domains;
    std::unordered_map<V, V, ValueIdHash> masks;
    std::unordered_map<V, V, ValueIdHash> knownBits;
    std::unordered_map<V, Pair, ValueIdHash> clocks;
    std::unordered_map<std::string, std::string> states;
    std::unordered_set<std::string> checks;
    std::map<std::pair<int, bool>, V> fills;
    std::unordered_set<V, ValueIdHash> zeros;
    const LogicalType bit{ValueType::Logic, 1, false, LogicDomain::TwoState, {}};

    V make(OperationKind kind, const LogicalType& type, std::span<const V> args) {
        const auto result = g.createTemporaryValue(type);
        const auto id = g.createTemporaryOperation(kind);
        g.replaceOperands(id, args);
        g.addResult(id, result);
        return result;
    }
    V fill(int width, bool ones = false) {
        auto& value = fills[{width, ones}];
        if (!value) {
            auto type = bit;
            type.width = width;
            value = make(op::constant, type, {});
            const auto suffix = ones ? "'b" + std::string(width, '1') : "'h0";
            g.setAttr(g.valueDef(value), "constValue", std::to_string(width) + suffix);
            if (!ones) zeros.insert(value);
        }
        return value;
    }
    V maskZero(V v) {
        if (g.valueShape(v).empty() && !g.valueSigned(v)) return fill(g.valueWidth(v));
        const auto zero = make(op::constant, g.valueLogicalType(v), {});
        g.setAttr(g.valueDef(zero), "constValue", std::string("'0"));
        zeros.insert(zero);
        return zero;
    }
    V mask(V v) {
        const auto it = masks.find(v);
        if (it == masks.end()) return maskZero(v);
        return it->second;
    }
    V expr(OperationKind kind, std::initializer_list<V> args, V like = {}) {
        return make(kind, like ? g.valueLogicalType(like) : bit, args);
    }
    // The event backend represents shaped values as arrays. Keep bitwise
    // arithmetic on scalar leaves, then rebuild the original array shape.
    V bitwise(OperationKind kind, V x, V y = {}) {
        // Shared fills survive the later dead-operand-only fold. Don't turn
        // constant masks into high-fanout runtime predicates in the first place.
        if (y && (zeros.contains(x) || zeros.contains(y)) && g.valueLogicalType(x) == g.valueLogicalType(y)) {
            const bool pickZero = kind == op::bitAnd;
            return pickZero == zeros.contains(x) ? x : y;
        }
        if (g.valueShape(x).empty())
            return y ? expr(kind, {x, y}, x) : expr(kind, {x}, x);
        const auto type = g.valueLogicalType(x);
        auto part = type;
        const auto count = part.shape.front();
        part.shape.erase(part.shape.begin());
        part.width /= count;
        Args elements;
        elements.reserve(count);
        for (int64_t i = 0; i < count; ++i) {
            auto slice = [&](V v) {
                const auto result = make(op::sliceStatic, part, std::span(&v, 1));
                g.setAttr(g.valueDef(result), "sliceStart", i * part.width);
                g.setAttr(g.valueDef(result), "sliceEnd", (i + 1) * part.width - 1);
                return result;
            };
            const auto lhs = slice(x);
            elements.push_back(bitwise(kind, lhs, y ? slice(y) : V{}));
        }
        return make(op::arrayCreate, type, elements);
    }
    V inv(V x) { return bitwise(op::bitNot, x); }
    V land(V x, V y) { return bitwise(op::bitAnd, x, y); }
    V lor(V x, V y) { return bitwise(op::bitOr, x, y); }
    V diff(V x, V y) { return bitwise(op::bitXor, x, y); }
    V any(V x) {
        if (zeros.contains(x)) return fill(1);
        return g.valueWidth(x) == 1 && g.valueShape(x).empty() ? x : expr(op::reduceOr, {x});
    }
    V mux(V sel, V yes, V no) {
        if (yes == no || zeros.contains(sel)) return no;
        return expr(op::mux, {sel, yes, no}, yes);
    }
    // A two-state conversion commutes with wiring. Assemble only one
    // plane for wide bit-vector arguments, leaving logic users intact.
    V project(V v, unsigned depth = 0) {
        if (wideRoutes.empty() || g.valueWidth(v) <= (depth ? 32 : 64) || depth >= 64) return known(v);
        const auto it = wideRoutes.find(v);
        if (it == wideRoutes.end()) return known(v);
        if (!it->second) {
            const auto def = g.valueDef(v);
            const auto inputs = g.opOperands(def);
            Args parts(inputs.begin(), inputs.end());
            for (auto& part : parts) part = project(part, depth + 1);
            it->second = g.createTemporaryValue(g.valueLogicalType(v));
            copy(def, parts, it->second);
        }
        return it->second;
    }
    V known(V v) {
        if (!masks.contains(v)) return v;
        if (!packed.empty() && !mayZ(v) && !g.valueSigned(v) && g.valueShape(v).empty()) return upper(v);
        auto& value = knownBits[v];
        if (!value && v.index < packed.size() && packed[v.index].producer)
            value = packedOp(PackedOp::Known, g.valueLogicalType(v), {packed[v.index].bits});
        if (!value) value = mayZ(v) ? land(v, inv(mask(v))) : diff(v, mask(v));
        return value;
    }
    bool mayZ(V v) const { return domains[v.index] == Domain::MayXZ; }
    V possibleOne(V v) { return mayZ(v) ? lor(v, mask(v)) : v; }
    V zero(V v) { return inv(possibleOne(v)); }

    // Match a single packed word before lowering rewrites bitNot or
    // simplification splits a decoder input into its individual fields.
    struct Pattern {
        V source{};
        uint64_t ones = 0;
        uint64_t zeros = 0;
    };
    std::unordered_map<V, Pattern, ValueIdHash> patterns;
    std::map<std::pair<int, uint64_t>, V> literals;

    bool collectBits(V v, bool positive, Pattern& pattern, unsigned depth = 0) const {
        if (depth == 32 || !masks.contains(v) || !g.valueShape(v).empty()) return false;
        const auto id = g.valueDef(v);
        if (!id) return false;
        const auto kind = g.opKind(id);
        const auto args = g.opOperands(id);
        if (kind == op::concat) {
            return std::ranges::all_of(args, [&](V part) {
                return collectBits(part, positive, pattern, depth + 1);
            });
        }
        if (kind == op::assign || kind == op::bitNot) {
            if (g.valueWidth(args[0]) != g.valueWidth(v)) return false;
            return collectBits(args[0], positive != (kind == op::bitNot), pattern, depth + 1);
        }
        if (kind != op::sliceStatic || g.valueWidth(v) != 1) return false;
        const auto index = readAttribute<int64_t>(g, id, "sliceStart").value_or(-1);
        auto source = args[0];
        const auto width = g.valueWidth(source);
        if (index < 0 || index >= width || width > 64) return false;
        // Keep a concatenated source intact. Positive and inverted bits can
        // share the same input even if they came through different views.
        for (unsigned i = 0; i < 16; ++i) {
            const auto def = g.valueDef(source);
            if (!def || !masks.contains(source) || !g.valueShape(source).empty()) break;
            const auto opKind = g.opKind(def);
            if (opKind != op::assign && opKind != op::bitNot) break;
            const auto next = g.opOperands(def).front();
            if (g.valueWidth(next) != width) break;
            positive ^= opKind == op::bitNot;
            source = next;
        }
        if (!masks.contains(source) || !g.valueShape(source).empty() ||
            (pattern.source && pattern.source != source)) return false;
        pattern.source = source;
        (positive ? pattern.ones : pattern.zeros) |= uint64_t{1} << index;
        return true;
    }
    void planPatterns(std::span<const O> original) {
        for (const auto id : original) {
            const auto kind = g.opKind(id);
            const bool ones = kind == op::reduceAnd || kind == op::reduceNand;
            if (!ones && kind != op::reduceOr && kind != op::reduceNor) continue;
            const auto arg = g.opOperands(id).front(), result = g.opResults(id).front();
            if (!masks.contains(result) || g.valueWidth(arg) < 4 || g.valueWidth(arg) > 64) continue;
            Pattern pattern;
            if (collectBits(arg, ones, pattern) && pattern.source)
                patterns.emplace(result, pattern);
        }
    }
    V literalBits(int width, uint64_t bits) {
        auto& v = literals[{width, bits}];
        if (!v) {
            auto type = bit;
            type.width = width;
            v = make(op::constant, type, {});
            g.setAttr(g.valueDef(v), "constValue", std::to_string(width) + "'d" + std::to_string(bits));
        }
        return v;
    }
    Pair decode(const Pattern& pattern, bool equal) {
        const auto word = pattern.source;
        const auto width = g.valueWidth(word);
        auto literal = [&](uint64_t bits) { return literalBits(width, bits); };
        // An overlapping bit in the two sets forces a mismatch only when
        // known. With X or Z, both literals can be unknown.
        const auto used = literal(pattern.ones | pattern.zeros);
        const auto present = inv(mask(word));
        const auto conflicts = pattern.ones & pattern.zeros;
        auto different = pattern.ones ? diff(word, literal(pattern.ones)) : word;
        if (conflicts) different = lor(different, literal(conflicts));
        const auto mismatch = any(land(land(different, present), used));
        const auto possible = inv(mismatch);
        const auto unknown = any(land(mask(word), used));
        return {equal ? possible : lor(mismatch, unknown), land(possible, unknown)};
    }

    O copy(O id, const Args& args, V output = {}) {
        const auto other = g.createTemporaryOperation(g.opKind(id));
        // setAttr can grow the shared attribute pool and invalidate a span
        // even when the source and destination operations are different.
        const auto count = g.opAttrRange(id).size();
        for (size_t i = 0; i < count; ++i) {
            const auto attr = g.opAttrRange(id)[i];
            g.setAttr(other, std::string(attr.key()), attr.value().toOwned());
        }
        g.replaceOperands(other, args);
        if (output) g.addResult(other, output);
        return other;
    }
    void drive(V dest, V source) {
        auto id = g.valueDef(dest);
        if (id) g.setOpKind(id, op::assign);
        else {
            id = g.createTemporaryOperation(op::assign);
            g.addResult(id, dest);
        }
        g.replaceOperands(id, std::span(&source, 1));
    }
    // State layout is shared by every port. A shaped or projected view
    // must never see a doubled declaration through an unchanged port.
    std::unordered_set<O, OperationIdHash> excludedStates(std::span<const O> original) const {
        std::unordered_set<O, OperationIdHash> excluded;
        for (const auto id : original) {
            const auto kind = g.opKind(id);
            if (!grh::isRegisterReadPortKind(kind) && !grh::isRegisterWritePortKind(kind)) continue;
            const auto scalar = [&](V v) {
                return g.valueType(v) == ValueType::Logic && g.valueShape(v).empty();
            };
            if (kind == op::registerReadPort) {
                const auto result = g.opResults(id).front();
                if (scalar(result) && g.valueDomain(result) == LogicDomain::FourState) continue;
            } else if (kind == op::registerWritePort || kind == op::registerWriteMaskPort) {
                const auto args = g.opOperands(id);
                if (scalar(args[1]) && (!maskedWrite(kind) || scalar(args[2]))) continue;
            }
            excluded.insert(g.findOperation(readAttribute<std::string>(g, id, "regSymbol").value()));
        }
        return excluded;
    }
    void declare(O id, bool shadowNeeded, bool residualX, bool compact) {
        auto type = grh::stateLogicalType(g, id);
        if (type.domain == LogicDomain::TwoState) return;
        if (type.kind != ValueType::Logic) throw std::invalid_argument("non-Logic state");
        auto a = grh::stateInitSpec(g, id);
        type.domain = LogicDomain::TwoState;
        grh::setStateLogicalType(g, id, type);
        if (!shadowNeeded) {
            grh::setStateInitSpec(g, id, a);
            return;
        }
        const std::string name(g.symbolText(g.operationSymbol(id)));
        const auto other = name + "__bval";
        if (name.empty() || g.findOperation(other)) throw std::invalid_argument("invalid shadow state " + other);
        if (compact && residualX && g.opKind(id) == op::registerDecl &&
            type.shape.empty() && type.width <= 32 && a.size() == 1 &&
            a[0].kind == grh::InitKind::Constant && !a[0].random) {
            const auto [av, bv] = encode(a[0].value, type.width);
            const auto word = [](const std::string& text) -> uint64_t {
                if (text == "'1") return UINT64_MAX;
                return text == "'0" ? 0 : slang::SVInt::fromString(text).getRawPtr()[0];
            };
            const auto raw = grhsim_packed::apply(PackedOp::Pack, type.width, word(av), word(bv));
            type.width *= 2;
            type.isSigned = false;
            a[0].value = std::to_string(type.width) + "'d" + std::to_string(raw & (UINT64_MAX >> (64 - type.width)));
            grh::setStateLogicalType(g, id, type);
            grh::setStateInitSpec(g, id, a);
            g.setAttr(id, "grhsim.initialXPacked", true);
            packedStates.insert(name);
            return;
        }
        auto b = a;
        for (size_t i = 0; i < a.size(); ++i) {
            if (a[i].kind == grh::InitKind::Random || a[i].random) {
                b[i].kind = a[i].kind == grh::InitKind::Fill ? grh::InitKind::Fill : grh::InitKind::Constant;
                b[i].random = false;
                b[i].seed.reset();
                b[i].value = "'0";
                continue;
            }
            if (a[i].kind == grh::InitKind::PlusargValue) {
                b[i].kind = grh::InitKind::PlusargMatch;
                b[i].format.resize(b[i].format.size() - 2);
                b[i].value = "'0";
                continue;
            }
            if (a[i].kind != grh::InitKind::Constant && a[i].kind != grh::InitKind::Fill &&
                a[i].kind != grh::InitKind::PlusargMatch && a[i].kind != grh::InitKind::PlusargMiss)
                throw std::invalid_argument("unsupported four-state initializer for " + name);
            const auto width = a[i].kind == grh::InitKind::Fill ? type.leafWidth() : type.width;
            std::tie(a[i].value, b[i].value) = encode(a[i].value, width);
        }
        const auto shadow = g.createOperation(g.opKind(id), g.internSymbol(other));
        grh::setStateLogicalType(g, shadow, type);
        grh::setStateInitSpec(g, id, a);
        grh::setStateInitSpec(g, shadow, b);
        if (residualX) {
            // The end-of-time-zero write needs both storage cells, even if one
            // has no ordinary writers or would otherwise be a constant.
            g.setAttr(id, "grhsim.initialXMask", other);
            g.setAttr(shadow, "grhsim.initialXShadow", true);
        }
        states.emplace(name, other);
    }

    V invalidIndex(V index, int64_t extent) {
        auto invalid = any(mask(index));
        const auto width = g.valueWidth(index);
        if (!mayExceed(g, index, extent)) return invalid;
        auto type = g.valueLogicalType(index);
        type.isSigned = false;
        const auto limit = make(op::constant, type, {});
        g.setAttr(g.valueDef(limit), "constValue", std::to_string(width) + "'d" + std::to_string(extent));
        return lor(invalid, expr(op::ge, {index, limit}));
    }

    V invalidWindow(O id, V index, int width, int span) {
        // For multi-bit packed elements, an out-of-bounds base lane
        // rejects the whole indexed window, even when some lanes overlap.
        const auto anchor = readAttribute<int64_t>(g, id, "sv.packedAnchor");
        if (!anchor) return any(mask(index));
        if (*anchor < 0 || *anchor >= span) throw std::invalid_argument("invalid packed anchor");
        g.eraseAttr(id, "sv.packedAnchor");
        if (!*anchor) return invalidIndex(index, width);
        const auto base = expr(op::add, {index, literalBits(g.valueWidth(index), *anchor)}, index);
        return lor(any(mask(index)), invalidIndex(base, width));
    }

    void mapEvents(O id, const Args& args, size_t first, const Edges& edges, Args& out) {
        Edges mapped;
        const auto async = readAttribute<int64_t>(g, id, "firrtl.asyncResetOperand");
        for (size_t i = 0; i < edges.size(); ++i) {
            const auto clk = args[first + i];
            // Only known high can fire the existing initial async reset.
            if (async && *async == static_cast<int64_t>(first + i))
                g.setAttr(id, "firrtl.asyncResetOperand", int64_t(out.size() + masks.contains(clk)));
            if (!masks.contains(clk)) {
                mapped.push_back(edges[i]);
                out.push_back(clk);
                continue;
            }

            if (edges[i] != "posedge" && edges[i] != "negedge" && edges[i] != "both")
                throw std::invalid_argument("unsupported edge " + edges[i]);
            // A rise leaves known zero or enters known one. Import ORs simultaneous pulses.
            auto& predicates = clocks[clk];
            if (!predicates.a) predicates = {zero(clk), known(clk)};
            out.push_back(predicates.a);
            out.push_back(predicates.b);
            mapped.push_back(edges[i] == "both" ? "both" : edges[i] == "posedge" ? "negedge" : "posedge");
            mapped.push_back(edges[i]);
        }
        if (mapped.size() != edges.size()) g.eraseAttr(id, "clkPolarity");
        if (!edges.empty()) g.setAttr(id, "eventEdge", mapped);
    }

    void call(O id, const Args& args) {
        const auto edges = readAttribute<Edges>(g, id, "eventEdge").value_or(Edges{});
        if (edges.size() > args.size()) throw std::invalid_argument("event count mismatch");
        const auto first = args.size() - edges.size();
        Args out(args.begin(), args.begin() + first);
        const auto* layout = dpiLayout(g, id, dpiLayouts);
        if (layout && first != layout->inputs.size() + 1) throw std::invalid_argument("DPI input count mismatch");
        for (size_t i = 0; i < first; ++i) {
            auto& v = out[i];
            if (i && layout && layout->inputs[i - 1]) {
                const V parts[] = {mask(v), v};
                v = make(op::concat, packedType(v), parts);
            } else if (masks.contains(v)) v = project(v);
        }
        mapEvents(id, args, first, edges, out);
        g.replaceOperands(id, out);
        const auto results = g.opResults(id);
        const Args saved(results.begin(), results.end());
        for (size_t i = 0; i < saved.size(); ++i) {
            const auto v = saved[i];
            const auto width = g.valueWidth(v);
            if (layout && layout->outputs[i]) {
                const auto raw = g.createTemporaryValue(packedType(v));
                g.replaceResult(id, i, raw);
                const auto a = half(raw, width, 0), b = half(raw, width, width);
                if (masks.contains(v)) {
                    drive(v, a);
                    drive(mask(v), b);
                } else drive(v, land(a, inv(b)));
            } else if (masks.contains(v)) drive(mask(v), fill(width));
        }
    }

    void write(O id, Args args) {
        const auto kind = g.opKind(id);
        const auto key = kind == op::latchWritePort ? "latchSymbol" : "regSymbol";
        const auto name = readAttribute<std::string>(g, id, key).value();
        const auto first = grh::firstEventOperandIndex(g, id).value();
        const auto edges = readAttribute<Edges>(g, id, "eventEdge").value_or(Edges{});
        if (args.size() != first + edges.size()) throw std::invalid_argument("event count mismatch");
        const bool masked = maskedWrite(kind);
        const size_t data = first - (masked ? 2 : 1);
        Args out(args.begin(), args.begin() + first);
        out[0] = any(known(args[0]));
        if (masked) out[data + 1] = known(args[data + 1]);
        if (data > 1) {
            const auto type = grh::stateLogicalType(g, g.findOperation(name));
            for (size_t i = 1; i < data; ++i) {
                const auto invalid = invalidIndex(args[i], stateIndexLimit(g, args[i], type.shape.at(i - 1)));
                if (!zeros.contains(invalid)) out[0] = land(out[0], inv(invalid));
            }
        }
        mapEvents(id, args, first, edges, out);
        if (packedStates.contains(name)) {
            out[data] = pack(out[data]);
            // A write mask enables the same bit in both physical halves.
            if (masked) out[data + 1] = repeat(out[data + 1], 2);
        } else if (states.contains(name)) {
            auto shadow = out;
            shadow[data] = mask(out[data]);
            g.setAttr(copy(id, shadow), key, states.at(name));
        } else if (checks.contains(name) && masks.contains(out[data])) {
            auto b = mask(out[data]);
            if (masked) b = land(b, out[data + 1]);
            auto guard = g.createTemporaryOperation(op::systemTask);
            g.addOperand(guard, land(out[0], any(b)));
            for (size_t i = first; i < out.size(); ++i) g.addOperand(guard, out[i]);
            g.setAttr(guard, "eventEdge", readAttribute<Edges>(g, id, "eventEdge").value_or(Edges{}));
            g.setAttr(guard, "name", std::string("grhsim_check_known"));
            g.setAttr(guard, "procKind", std::string("always"));
            g.setAttr(guard, "hasTiming", true);
        } else out[data] = known(out[data]);
        g.replaceOperands(id, out);
    }

    Pair logic(OperationKind kind, const Args& args, V result) {
        const V x = args.at(0), xb = mask(x);
        const V y = args.size() > 1 ? args[1] : V{};
        const V yb = y ? mask(y) : V{};
        auto unknown = [&](V data, V flag) -> Pair {
            const int width = g.valueWidth(result);
            const auto bits = mux(flag, fill(width, true), fill(width));
            return {lor(data, bits), bits};
        };
        const auto combine = [&](OperationKind opKind, V a, V b) {
            if (g.valueWidth(a) != g.valueWidth(b)) return expr(opKind, {a, b}, result);
            return bitwise(opKind, a, b);
        };
        switch (kind) {
        case op::bitAnd: {
            // Z, like X, is a possible one. A known zero dominates.
            const auto a = combine(op::bitAnd, possibleOne(x), possibleOne(y));
            return {a, land(a, combine(op::bitOr, xb, yb))};
        }
        case op::bitOr: {
            const auto b = combine(op::bitOr, xb, yb);
            return {combine(op::bitOr, possibleOne(x), possibleOne(y)),
                    land(b, inv(combine(op::bitOr, known(x), known(y))))};
        }
        case op::bitNot: return {lor(inv(x), xb), xb};
        case op::bitXor:
        case op::bitXnor: {
            const auto b = combine(op::bitOr, xb, yb);
            return {lor(expr(kind, {x, y}, result), b), b};
        }
        case op::mux: {
            const auto z = args.at(2), zb = mask(z);
            if (!masks.contains(x)) {
                const auto sel = any(x);
                return {mux(sel, y, z), mux(sel, yb, zb)};
            }
            const auto yes = g.valueWidth(x) == 1 ? x : any(known(x));
            const auto uncertain = g.valueWidth(x) == 1 ? xb : land(inv(yes), any(xb));
            // Keep only matching known bits under an ambiguous select.
            // A shared mask needs correction only when both arms can hold Z.
            auto different = diff(y, z);
            if (yb != zb) different = lor(different, lor(yb, zb));
            else if (mayZ(y) && mayZ(z)) different = lor(different, yb);
            const auto correction = g.valueWidth(y) == 1 && g.valueShape(y).empty()
                ? land(uncertain, different) : mux(uncertain, different, maskZero(y));
            return {lor(mux(yes, y, z), correction),
                    lor(yb == zb ? yb : mux(yes, yb, zb), correction)};
        }
        case op::caseEq:
        case op::caseNe:
        case op::eq:
        case op::ne:
        case op::wildcardEq:
        case op::wildcardNe: {
            const bool exact = kind == op::caseEq || kind == op::caseNe;
            const bool wild = kind == op::wildcardEq || kind == op::wildcardNe;
            const bool positive = kind == op::eq || kind == op::caseEq || kind == op::wildcardEq;
            Pair lhs{x, xb}, rhs{y, yb};
            if (g.valueWidth(x) != g.valueWidth(y)) {
                // A bitwise OR with a wide zero extends both lanes using
                // the operands' shared signedness, before any mask inversion.
                const auto wide = g.valueWidth(x) > g.valueWidth(y) ? x : y;
                const auto pad = maskZero(wide);
                auto& narrow = wide == x ? rhs : lhs;
                narrow = {expr(op::bitOr, {narrow.a, pad}, wide),
                          expr(op::bitOr, {narrow.b, pad}, wide)};
            }
            auto mismatch = diff(lhs.a, rhs.a);
            auto b = fill(1);
            if (exact) mismatch = lor(mismatch, diff(lhs.b, rhs.b));
            else {
                const auto masksSet = lor(lhs.b, rhs.b);
                mismatch = land(mismatch, inv(masksSet));
                b = land(inv(any(mismatch)), any(wild ? land(lhs.b, inv(rhs.b)) : masksSet));
            }
            return {lor(positive ? inv(any(mismatch)) : any(mismatch), b), b};
        }
        case op::logicAnd:
        case op::logicOr: {
            const auto tx = any(known(x)), ty = any(known(y));
            const auto fx = inv(any(possibleOne(x))), fy = inv(any(possibleOne(y)));
            const bool isAnd = kind == op::logicAnd;
            const auto t = isAnd ? land(tx, ty) : lor(tx, ty);
            const auto f = isAnd ? lor(fx, fy) : land(fx, fy);
            return {inv(f), inv(lor(t, f))};
        }
        case op::logicNot:
        case op::reduceOr:
        case op::reduceNor:
        case op::reduceAnd:
        case op::reduceNand: {
            const bool isAnd = kind == op::reduceAnd || kind == op::reduceNand;
            const auto decisive = any(isAnd ? zero(x) : known(x));
            const auto b = land(inv(decisive), any(xb));
            const bool negate = kind == op::logicNot || kind == op::reduceNor || kind == op::reduceAnd;
            return {lor(negate ? inv(decisive) : decisive, b), b};
        }
        case op::reduceXor:
        case op::reduceXnor: return unknown(expr(kind, {x}), any(xb));
        case op::shl:
        case op::lShr:
        case op::aShr: {
            auto a = expr(kind, {x, y}, result);
            auto b = expr(kind, {xb, y}, result);
            const auto ones = fill(g.valueWidth(result), true);
            return {mux(any(yb), ones, a), mux(any(yb), ones, b)};
        }
        case op::lt:
        case op::le:
        case op::gt:
        case op::ge:
        case op::add:
        case op::sub:
        case op::mul:
        case op::div:
        case op::mod: {
            auto invalid = lor(any(xb), any(yb));
            if (kind == op::div || kind == op::mod) invalid = lor(invalid, inv(any(y)));
            return unknown(expr(kind, {x, y}, result), invalid);
        }
        default: throw std::invalid_argument("unsupported four-state operation " + std::string(toString(kind)));
        }
    }

    // Each group sees the previous array, while all RHS values remain snapshots.
    // An unknown match merges the selected subarray bit by bit.
    void updateArray(O id, const Args& args, V result) {
        const auto counts = readAttribute<std::vector<int64_t>>(g, id, "indexCounts").value();
        // With known control and coordinates both rails have the exact same
        // update pattern. Keep the compact array operation on each rail.
        size_t next = 1;
        bool knownControl = true;
        for (const auto count : counts) {
            for (int64_t i = 0; i <= count; ++i)
                if (masks.contains(args.at(next++))) knownControl = false;
            ++next;
        }
        if (knownControl) {
            auto shadow = args;
            shadow[0] = mask(args.front());
            next = 1;
            for (const auto count : counts) {
                next += count + 1;
                shadow[next] = mask(args.at(next));
                ++next;
            }
            copy(id, shadow, mask(result));
            return;
        }
        const auto type = g.valueLogicalType(result);
        Pair base{args[0], mask(args[0])};
        size_t pos = 1;
        for (const auto count : counts) {
            const auto enable = args.at(pos++);
            const auto data = args.at(pos + count);
            const auto part = g.valueLogicalType(data);
            const int rows = type.width / part.width;
            Args a, b;
            for (int row = rows - 1; row >= 0; --row) {
                auto yes = known(enable);
                auto maybe = lor(enable, mask(enable));
                int offset = row;
                for (auto axis = count; axis-- > 0;) {
                    const auto index = args.at(pos + axis);
                    const auto coordinate = offset % type.shape.at(axis);
                    offset /= type.shape.at(axis);
                    const auto width = g.valueWidth(index);
                    if (width < 63 && coordinate >= (int64_t{1} << width)) {
                        yes = maybe = fill(1);
                        break;
                    }
                    const auto n = make(op::constant, g.valueLogicalType(index), {});
                    g.setAttr(g.valueDef(n), "constValue", std::to_string(width) + "'d" + std::to_string(coordinate));
                    const auto mismatch = any(land(diff(index, n), inv(mask(index))));
                    maybe = land(maybe, inv(mismatch));
                    yes = land(yes, inv(lor(mismatch, any(mask(index)))));
                }
                auto slice = [&](V v) {
                    if (!count) return v;
                    const auto value = make(op::sliceStatic, part, std::span(&v, 1));
                    g.setAttr(g.valueDef(value), "sliceStart", int64_t(row) * part.width);
                    g.setAttr(g.valueDef(value), "sliceEnd", int64_t(row + 1) * part.width - 1);
                    return value;
                };
                const auto x = slice(base.a), y = slice(base.b);
                const auto changed = lor(diff(data, x), diff(mask(data), y));
                a.push_back(mux(yes, data, mux(maybe, lor(data, changed), x)));
                b.push_back(mux(yes, mask(data), mux(maybe, lor(mask(data), changed), y)));
            }
            pos += count + 1;
            base = count ? Pair{make(op::concat, type, a), make(op::concat, type, b)}
                         : Pair{a.front(), b.front()};
        }
        g.eraseAttr(id, "indexCounts");
        drive(result, base.a);
        drive(mask(result), base.b);
    }

    // Give each eligible scalar producer one result for both planes. Allocate
    // those results before rewriting so the graph need not be topologically
    // sorted. Materialize ordinary A/B views only at live boundaries.
    LogicalType packedType(V v) const {
        return {ValueType::Logic, 2 * g.valueWidth(v), false, LogicDomain::TwoState, {}};
    }
    V packedOp(PackedOp code, const LogicalType& type, std::initializer_list<V> args) {
        const auto result = make(dialect::grhsim::op::packedLogic, type, args);
        g.setAttr(g.valueDef(result), "packedOpcode", static_cast<int64_t>(code));
        return result;
    }
    V pack(V v) {
        auto& cell = packed.at(v.index);
        if (!cell.bits) cell.bits = packedOp(PackedOp::Pack, packedType(v), {v, mask(v)});
        return cell.bits;
    }
    bool canPack(O id, V result) const {
        const auto kind = g.opKind(id);
        const auto args = g.opOperands(id);
        const auto width = g.valueWidth(result);
        if (width > 32 || !g.valueShape(result).empty() || !masks.contains(result) || patterns.contains(result))
            return false;
        if (kind == op::registerReadPort)
            return packedStates.contains(readAttribute<std::string>(g, id, "regSymbol").value());
        if (args.empty() || !std::ranges::all_of(args, [&](V v) {
                return g.valueType(v) == ValueType::Logic && g.valueShape(v).empty() && g.valueWidth(v) <= 32;
            })) return false;
        const auto xw = g.valueWidth(args.front());
        switch (kind) {
        case op::assign: case op::bitNot: return width == xw;
        case op::replicate: case op::concat: return true;
        case op::sliceStatic: {
            const auto low = readAttribute<int64_t>(g, id, "sliceStart").value_or(-1);
            return low >= 0 && low <= xw - width;
        }
        case op::mux: return xw == 1 && g.valueWidth(args[1]) == width && g.valueWidth(args[2]) == width;
        case op::bitAnd: case op::bitOr:
            if (g.opAttrRange(id).find("sv.packedWrite")) return false;
            [[fallthrough]];
        case op::add: case op::sub: case op::mul:
        case op::bitXor: case op::bitXnor:
            return xw == width && g.valueWidth(args[1]) == width;
        case op::lt: case op::le: case op::gt: case op::ge:
        case op::eq: case op::ne: return width == 1 && xw == g.valueWidth(args[1]);
        case op::reduceXor: case op::reduceXnor:
        case op::reduceAnd: case op::reduceNand: case op::reduceOr: case op::reduceNor:
            return width == 1;
        case op::logicNot: return width == 1 && !g.opAttrRange(id).find("sv.proceduralCondition");
        default: return false;
        }
    }
    void planPacked(std::span<const O> original, std::size_t threads) {
        packed.resize(domains.size());
        g.setMetadata("grhsim.packedLogic", true);
        // Keep bit dependencies visible to the normalizer. Packing a single
        // operation in a word-level cycle can hide an acyclic bit chain.
        std::unordered_set<O, OperationIdHash> feedback;
        for (const auto& component : cyclicComponents(g, threads))
            feedback.insert(component.begin(), component.end());
        for (const auto id : original) {
            const auto results = g.opResults(id);
            // Wide four-state routes retain their original A operands
            // during lowering. Ignore shaped views and feedback paths.
            const auto kind = g.opKind(id);
            if ((kind == op::concat || kind == op::sliceStatic || kind == op::assign) &&
                g.valueWidth(results[0]) > 32 && masks.contains(results[0]) &&
                g.valueShape(results[0]).empty() && !feedback.contains(id) &&
                std::ranges::all_of(g.opOperands(id), [&](V v) { return g.valueShape(v).empty(); }))
                wideRoutes.try_emplace(results[0]);
            if (results.size() != 1 || !canPack(id, results[0]) || feedback.contains(id)) continue;
            const auto result = results[0];
            packed[result.index] = {g.createTemporaryValue(packedType(result)), true};
        }
    }
    V half(V packedWord, int width, int low) {
        auto type = bit;
        type.width = width;
        const auto part = make(op::sliceStatic, type, std::span(&packedWord, 1));
        g.setAttr(g.valueDef(part), "sliceStart", static_cast<int64_t>(low));
        g.setAttr(g.valueDef(part), "sliceEnd", static_cast<int64_t>(low + width - 1));
        return part;
    }
    V upper(V source) {
        if (!masks.contains(source)) return source;
        auto& plane = upperPlanes[source];
        if (!plane) {
            const auto& cell = packed.at(source.index);
            const auto width = g.valueWidth(source);
            plane = cell.producer ? half(cell.bits, width, width) : diff(source, mask(source));
        }
        return plane;
    }
    V repeat(V value, int count) {
        auto type = bit;
        type.width = count * g.valueWidth(value);
        const auto repeated = make(op::replicate, type, std::span(&value, 1));
        g.setAttr(g.valueDef(repeated), "rep", static_cast<int64_t>(count));
        return repeated;
    }
    void routePacked(O id, Args args, V result) {
        const auto kind = g.opKind(id);
        const auto src = args[0];
        const int width = g.valueWidth(result);
        Args planes;
        if (kind == op::sliceStatic) {
            const auto start = readAttribute<int64_t>(g, id, "sliceStart").value();
            g.eraseAttr(id, "sliceStart");
            g.eraseAttr(id, "sliceEnd");
            planes = {half(upper(src), width, start), half(src, width, start)};
        } else if (kind == op::replicate) {
            const int count = readAttribute<int64_t>(g, id, "rep").value();
            g.eraseAttr(id, "rep");
            planes = {repeat(upper(src), count), repeat(src, count)};
        } else {
            planes.reserve(2 * args.size());
            for (const auto v : args) planes.push_back(upper(v));
            planes.insert(planes.end(), args.begin(), args.end());
        }
        g.setOpKind(id, op::concat);
        g.replaceOperands(id, planes);
    }
    bool lowerPackedGate(O id, const Args& args, V result) {
        const int width = g.valueWidth(result);
        for (unsigned index : {2u, 1u}) {
            const auto constant = args[index];
            if (masks.contains(constant)) continue;
            const auto bits = detail::boundedConstantIndex(g, constant);
            if (!bits || (*bits != 0 && *bits != (uint64_t{1} << width) - 1)) continue;
            // A selected Z must survive. The caller only uses this identity
            // when neither arm nor the condition can contain Z.
            const bool ones = *bits != 0;
            auto condition = pack(args[0]);
            if (ones == (index == 2))
                condition = packedOp(PackedOp::Invert, packedType(args[0]), {condition});
            if (width > 1) {
                const V copies[] = {repeat(half(condition, 1, 1), width), repeat(half(condition, 1, 0), width)};
                condition = make(op::concat, packedType(result), copies);
            }
            g.setOpKind(id, ones ? op::bitOr : op::bitAnd);
            const V operands[] = {condition, pack(args[3 - index])};
            g.replaceOperands(id, operands);
            return true;
        }
        return false;
    }
    void lowerPacked(O id, Args args, V result) {
        const auto out = packed[result.index].bits;
        g.replaceResult(id, 0, out);
        const auto kind = g.opKind(id);
        if (kind == op::registerReadPort) return;
        if (kind == op::sliceStatic || kind == op::concat || kind == op::replicate)
            return routePacked(id, std::move(args), result);
        const auto use = [&](PackedOp opcode) {
            g.setOpKind(id, dialect::grhsim::op::packedLogic);
            g.setAttr(id, "packedOpcode", static_cast<int64_t>(opcode));
        };
        if (kind == op::mux) {
            if (g.eraseAttr(id, "sv.proceduralCondition") || !masks.contains(args[0])) {
                args[0] = known(args[0]);
            } else {
                const bool noZ = !mayZ(args[0]) && !mayZ(args[1]) && !mayZ(args[2]);
                if (noZ && lowerPackedGate(id, args, result)) return;
                use(noZ ? PackedOp::SelectX : PackedOp::Select);
                args[0] = pack(args[0]);
            }
            args[1] = pack(args[1]);
            args[2] = pack(args[2]);
        } else {
            const bool signedComparison = args.size() == 2 && g.valueSigned(args[0]) && g.valueSigned(args[1]);
            for (auto& v : args) {
                const auto source = v;
                v = pack(v);
                if ((kind == op::bitAnd || kind == op::bitOr) && mayZ(source))
                    v = packedOp(PackedOp::Normalize, packedType(source), {v});
            }
            switch (kind) {
            case op::bitNot: use(PackedOp::Invert); break;
            case op::bitXor: use(PackedOp::Xor); break;
            case op::bitXnor: use(PackedOp::Xnor); break;
            case op::add: use(PackedOp::Add); break;
            case op::sub: use(PackedOp::Sub); break;
            case op::mul: use(PackedOp::Mul); break;
            case op::gt: case op::ge: std::swap(args[0], args[1]); [[fallthrough]];
            case op::lt: case op::le:
                if (kind == op::lt || kind == op::gt)
                    use(signedComparison ? PackedOp::SignedLess : PackedOp::Less);
                else
                    use(signedComparison ? PackedOp::SignedLessEqual : PackedOp::LessEqual);
                break;
            case op::eq: use(PackedOp::Equal); break;
            case op::ne: use(PackedOp::Unequal); break;
            case op::reduceXor: use(PackedOp::ReduceXor); break;
            case op::reduceXnor: use(PackedOp::ReduceXnor); break;
            case op::reduceAnd: use(PackedOp::ReduceAnd); break;
            case op::reduceNand: use(PackedOp::ReduceNand); break;
            case op::reduceOr: use(PackedOp::ReduceOr); break;
            case op::logicNot: case op::reduceNor: use(PackedOp::ReduceNor); break;
            default: break;
            }
        }
        g.replaceOperands(id, args);
    }
    void exposePacked(std::span<const V> values) {
        for (const auto v : values) {
            const auto& cell = packed[v.index];
            if (!cell.producer) continue;
            const auto expose = [&](V dest, PackedOp code) {
                if (g.valueUsers(dest).empty() && !g.valueIsOutput(dest)) return;
                const auto id = g.createTemporaryOperation(dialect::grhsim::op::packedLogic);
                g.setAttr(id, "packedOpcode", static_cast<int64_t>(code));
                g.addOperand(id, cell.bits);
                g.addResult(id, dest);
            };
            if (!g.valueUsers(v).empty() || g.valueIsOutput(v)) {
                const auto id = g.createTemporaryOperation(op::sliceStatic);
                g.setAttr(id, "sliceStart", int64_t{0});
                g.setAttr(id, "sliceEnd", static_cast<int64_t>(g.valueWidth(v) - 1));
                g.addOperand(id, cell.bits);
                g.addResult(id, v);
            }
            expose(mask(v), PackedOp::Mask);
        }
    }

    void lower(O id) {
        const auto kind = g.opKind(id);
        if (kind == op::registerDecl || kind == op::latch) return;
        const auto inputs = g.opOperands(id);
        Args args(inputs.begin(), inputs.end());
        if (kind == op::dpicImport) return;
        if (kind == op::dpicCall || kind == op::systemTask) return call(id, args);
        if (grh::isRegisterWritePortKind(kind) || kind == op::latchWritePort) return write(id, args);
        const auto results = g.opResults(id);
        if (results.size() != 1) throw std::invalid_argument("unsupported four-state operation " + std::string(toString(kind)));
        const auto result = results.front();
        if (kind == op::caseEq && g.opAttrRange(id).find("sv.caseWildcardX")) {
            const bool matchX = readAttribute<bool>(g, id, "sv.caseWildcardX").value();
            g.eraseAttr(id, "sv.caseWildcardX");
            const auto x = args[0], y = args[1];
            if (g.valueWidth(x) != g.valueWidth(y))
                throw std::invalid_argument("unaligned wildcard case operands " + std::to_string(g.valueWidth(x)) +
                                            " and " + std::to_string(g.valueWidth(y)));
            const auto xb = mask(x), yb = mask(y);
            auto mismatch = lor(diff(x, y), diff(xb, yb));
            // casez ignores Z on either side, but X only matches X.
            // casex ignores both X and Z, including in the selector.
            const auto skip = matchX ? lor(xb, yb) : lor(land(xb, inv(x)), land(yb, inv(y)));
            mismatch = land(mismatch, inv(skip));
            if (auto it = caseMasks.find(id); it != caseMasks.end()) mismatch = land(mismatch, it->second);
            drive(result, inv(any(mismatch)));
            return;
        }
        if (!packed.empty() && packed[result.index].producer) return lowerPacked(id, std::move(args), result);
        const bool four = masks.contains(result);
        if ((kind == op::shl || kind == op::bitAnd || kind == op::bitOr) &&
            g.opAttrRange(id).find("sv.packedWrite")) {
            // Apply the same disjoint update on A and B. A normal bitwise
            // operator would turn a routed Z into X, even on untouched bits.
            const bool signedOffset = g.eraseAttr(id, "sv.packedOffset");
            const auto span = readAttribute<int64_t>(g, id, "sv.packedWrite").value();
            if (span <= 0 || span > std::numeric_limits<int32_t>::max())
                throw std::invalid_argument("invalid packed write width");
            g.eraseAttr(id, "sv.packedWrite");
            if (kind == op::shl && (signedOffset || masks.contains(args[1]) ||
                                    g.opAttrRange(id).find("sv.packedAnchor"))) {
                const auto index = args[1];
                const auto invalid = invalidWindow(id, index, g.valueWidth(result), span);
                const int bits = g.valueWidth(index);
                const auto negative = signedOffset ? half(index, 1, bits - 1) : V{};
                V clipped{};
                if (signedOffset) {
                    // Clip the destination first, then write the low
                    // bits of the RHS into the surviving part of the window.
                    const auto distance = expr(op::sub, {fill(bits), index}, index);
                    const auto width = g.valueWidth(result);
                    auto window = fill(width, true);
                    if (span < width) {
                        const V parts[] = {fill(width - span), fill(span, true)};
                        window = make(op::concat, g.valueLogicalType(result), parts);
                    }
                    clipped = expr(op::lShr, {window, distance}, result);
                }
                const auto shift = [&](V data) {
                    auto word = expr(op::shl, {data, index}, result);
                    if (signedOffset) word = mux(negative, expr(op::bitAnd, {data, clipped}, result), word);
                    return mux(invalid, maskZero(result), word);
                };
                if (four) drive(mask(result), shift(mask(args[0])));
                drive(result, shift(four ? args[0] : known(args[0])));
            } else if (four) {
                copy(id, {mask(args[0]), kind == op::bitOr ? mask(args[1]) : args[1]}, mask(result));
            } else if (masks.contains(args[0]) || masks.contains(args[1])) {
                g.replaceOperands(id, Args{known(args[0]), known(args[1])});
            }
            return;
        }
        if (four && (kind == op::reduceAnd || kind == op::reduceNand ||
                     kind == op::reduceOr || kind == op::reduceNor)) {
            if (const auto it = patterns.find(result); it != patterns.end()) {
                const auto [a, b] = decode(it->second, kind == op::reduceAnd || kind == op::reduceNor);
                drive(mask(result), b);
                drive(result, a);
                return;
            }
        }
        if (four && kind == op::combArrayUpdate) return updateArray(id, args, result);
        if (kind == op::constant) {
            if (!four) return;
            const auto [a, b] = encode(readAttribute<std::string>(g, id, "constValue").value(), g.valueWidth(result));
            g.setAttr(id, "constValue", a);
            g.setAttr(copy(id, {}, mask(result)), "constValue", b);
            return;
        }
        if (grh::isRegisterReadPortKind(kind) || kind == op::latchReadPort) {
            const auto key = kind == op::latchReadPort ? "latchSymbol" : "regSymbol";
            const auto name = readAttribute<std::string>(g, id, key).value();
            if (!four) return;
            if (args.empty()) {
                g.setAttr(copy(id, args, mask(result)), key, states.at(name));
                return;
            }
            const auto type = grh::stateLogicalType(g, g.findOperation(name));
            auto invalid = fill(1);
            for (size_t i = 0; i < args.size(); ++i)
                invalid = lor(invalid, invalidIndex(args[i], stateIndexLimit(g, args[i], type.shape.at(i))));
            if (zeros.contains(invalid)) {
                g.setAttr(copy(id, args, mask(result)), key, states.at(name));
                return;
            }
            const auto a = g.createTemporaryValue(g.valueLogicalType(result));
            g.replaceResult(id, 0, a);
            const auto b = states.contains(name) ? g.createTemporaryValue(g.valueLogicalType(result))
                                                 : fill(g.valueWidth(result));
            if (states.contains(name)) g.setAttr(copy(id, args, b), key, states.at(name));
            const auto ones = fill(g.valueWidth(result), true);
            drive(result, mux(invalid, ones, a));
            drive(mask(result), mux(invalid, ones, b));
            return;
        }
        if (four && kind == op::sliceArray) {
            const auto type = g.valueLogicalType(result);
            const auto source = g.valueLogicalType(args.at(0));
            auto invalid = fill(1);
            for (size_t i = 1; i < args.size(); ++i)
                invalid = lor(invalid, invalidIndex(args[i], source.shape.at(i - 1)));
            if (zeros.contains(invalid)) {
                args[0] = mask(args[0]);
                copy(id, args, mask(result));
                return;
            }
            const auto a = g.createTemporaryValue(type);
            const auto b = g.createTemporaryValue(type);
            g.replaceResult(id, 0, a);
            args[0] = mask(args[0]);
            copy(id, args, b);
            const auto ones = fill(type.width, true);
            drive(result, mux(invalid, ones, a));
            drive(mask(result), mux(invalid, ones, b));
            return;
        }
        if (four && kind == op::sliceDynamic) {
            const auto width = g.valueWidth(result);
            const auto source = args.at(0), index = args.at(1);
            const auto type = g.valueLogicalType(result);
            const auto a = g.createTemporaryValue(type);
            const auto b = g.createTemporaryValue(type);
            auto shadow = mask(source);
            auto validBits = fill(g.valueWidth(source), true);
            auto start = index;
            if (g.eraseAttr(id, "sv.packedOffset") && width > 1) {
                // Pad below bit zero and bias the offset by the same amount.
                // For a 4-bit select at -1 this yields {source[2:0], X}.
                const auto pad = width - 1;
                auto extended = bit;
                if (g.valueWidth(source) > std::numeric_limits<int32_t>::max() - pad)
                    throw std::invalid_argument("packed select width overflow");
                extended.width = g.valueWidth(source) + pad;
                const auto extend = [&](V v) {
                    const V parts[] = {v, fill(pad)};
                    return make(op::concat, extended, parts);
                };
                start = expr(op::add, {index, literalBits(g.valueWidth(index), pad)}, index);
                g.replaceOperand(id, 0, extend(source));
                g.replaceOperand(id, 1, start);
                shadow = extend(shadow);
                validBits = extend(validBits);
            }
            const auto reject = invalidWindow(id, index, g.valueWidth(source), width);
            g.replaceResult(id, 0, a);
            copy(id, {shadow, start}, b);
            const auto valid = expr(op::sliceDynamic, {validBits, start}, result);
            const auto invalid = mux(reject, fill(width, true), inv(valid));
            drive(result, lor(invalid, a));
            drive(mask(result), lor(invalid, b));
            return;
        }
        if (!four && std::ranges::none_of(args, [&](V arg) { return masks.contains(arg); })) {
            if (kind == op::mux || kind == op::logicNot) g.eraseAttr(id, "sv.proceduralCondition");
            return;
        }
        if (kind == op::assign || kind == op::sliceStatic || kind == op::concat ||
            kind == op::replicate || kind == op::arrayCreate) {
            for (auto& v : args) v = four ? mask(v) : project(v);
            if (four) copy(id, args, mask(result));
            else g.replaceOperands(id, args);
            return;
        }
        if (g.eraseAttr(id, "sv.proceduralCondition")) {
            const auto test = any(known(args.at(0)));
            if (kind == op::logicNot) {
                if (four) drive(mask(result), fill(1));
                drive(result, inv(test));
                return;
            }
            if (kind != op::mux) throw std::invalid_argument("invalid procedural condition");
            if (four) drive(mask(result), mux(test, mask(args.at(1)), mask(args.at(2))));
            drive(result, mux(test, four ? args.at(1) : known(args.at(1)),
                              four ? args.at(2) : known(args.at(2))));
            return;
        }
        auto [a, b] = logic(kind, args, result);
        if (four) drive(mask(result), b);
        else a = land(a, inv(b));
        drive(result, a);
    }

public:
    explicit Mapper(Graph& graph) : g(graph) {}

    bool run(std::string_view variant, PowerUp powerUp, bool compact, std::size_t threads) {
        const bool guarded = variant == "fast";
        if (!variant.empty()) g.setMetadata("grhsim.fourStateVariant", std::string(variant));
        if (!g.inoutPorts().empty()) throw std::invalid_argument("four-state inout requires driver resolution");
        const auto ops = g.operations();
        const std::vector<O> original(ops.begin(), ops.end());
        const auto vals = g.values();
        const Args values(vals.begin(), vals.end());
        // A packed read needs the high address bits for X and bounds checks.
        // Only bypass truncations introduced by ingest, never an RTL slice.
        for (auto id : original) {
            if ((g.opKind(id) == op::eq || g.opKind(id) == op::caseEq) &&
                g.opAttrRange(id).find("sv.caseWildcardX")) {
                // Read the unmasked selector before bitwise AND turns Z into X.
                if (g.eraseAttr(id, "sv.caseMasked")) {
                    const auto def = g.valueDef(g.opOperands(id).front());
                    if (!def || g.opKind(def) != op::bitAnd)
                        throw std::invalid_argument("missing wildcard case mask");
                    const auto inputs = g.opOperands(def);
                    caseMasks.emplace(id, inputs[1]);
                    g.replaceOperand(id, 0, inputs[0]);
                }
                g.setOpKind(id, op::caseEq);
            }
            if (g.opKind(id) != op::sliceDynamic) continue;
            const auto index = g.opOperands(id)[1];
            const auto def = g.valueDef(index);
            if (def && g.opKind(def) == op::sliceStatic &&
                readAttribute<bool>(g, def, "sv.packedIndexClamp").value_or(false))
                g.replaceOperand(id, 1, g.opOperands(def)[0]);
        }
        bool changed = false;
        std::unordered_set<V, ValueIdHash> outputs;
        for (const auto& p : g.outputPorts())
            if (g.valueType(p.value) == ValueType::Logic && g.valueDomain(p.value) == LogicDomain::FourState)
                outputs.insert(p.value);
        std::unordered_set<V, ValueIdHash> inputs;
        for (const auto& p : g.inputPorts())
            if (g.valueType(p.value) == ValueType::Logic && g.valueDomain(p.value) == LogicDomain::FourState)
                inputs.insert(p.value);
        if (powerUp == PowerUp::Uninitialized) {
            for (const auto id : original) {
                if (g.opKind(id) != op::registerDecl && g.opKind(id) != op::latch) continue;
                const auto type = grh::stateLogicalType(g, id);
                if (type.domain != LogicDomain::FourState || type.kind != ValueType::Logic) continue;
                // Only replace the implicit power-up fill. Explicit X/Z and
                // individual initialized rows still override that fill.
                auto init = grh::explicitStateInitSpec(g, id);
                if (!init.empty() && grh::stateInitSpec(g, id).size() == init.size()) continue;
                init.insert(init.begin(), grh::InitStep{grh::InitKind::Random});
                grh::setStateInitSpec(g, id, init);
                g.setAttr(id, "grhsim.randomInit", true);
            }
        }
        foldUnwrittenRegisters(g, original);
        if (powerUp == PowerUp::ResidualX) {
            g.setMetadata("grhsim.randomizeInitialX", true);
            // Keep FIRRTL storage unknown until the host finishes time zero.
            // Explicit user $random calls must still execute during init().
            for (auto id : original) {
                if (g.opKind(id) != op::registerDecl && g.opKind(id) != op::latch) continue;
                if (!readAttribute<bool>(g, id, "grhsim.randomInit").value_or(false) ||
                    grh::stateLogicalType(g, id).domain != LogicDomain::FourState) continue;
                auto init = grh::explicitStateInitSpec(g, id);
                if (init.empty() || init.front().kind != grh::InitKind::Random || init.front().seed) continue;
                const auto type = grh::stateLogicalType(g, id);
                init.front() = {type.shape.empty() ? grh::InitKind::Constant : grh::InitKind::Fill,
                                std::to_string(type.leafWidth()) + "'bx"};
                grh::setStateInitSpec(g, id, init);
                g.eraseAttr(id, "grhsim.randomInit");
            }
        }
        if (variant.empty())
            for (auto id : original)
                if (g.opKind(id) == op::dpicImport) mapDpiImport(g, id, dpiLayouts);
        if (!dpiLayouts.empty()) g.setMetadata("grhsim.logicDpi", true);
        Unknowns unknown(g, guarded, dpiLayouts);
        const auto excluded = compact && powerUp == PowerUp::ResidualX ?
            excludedStates(original) : std::unordered_set<O, OperationIdHash>{};
        for (auto id : original) {
            if (g.opKind(id) != op::registerDecl && g.opKind(id) != op::latch) continue;
            if (grh::stateLogicalType(g, id).domain == LogicDomain::TwoState) continue;
            declare(id, unknown.contains(id), powerUp == PowerUp::ResidualX, compact && !excluded.contains(id));
            if (unknown.checkWrite(id)) checks.emplace(g.symbolText(g.operationSymbol(id)));
            changed = true;
        }
        domains = unknown.takeDomains();
        for (const auto v : values) {
            auto type = g.valueLogicalType(v);
            if (type.kind != ValueType::Logic || type.domain == LogicDomain::TwoState) continue;
            type.domain = LogicDomain::TwoState;
            g.setValueLogicalType(v, type);
            changed = true;
            if (domains[v.index] != Domain::Known) masks.emplace(v, g.createTemporaryValue(type));
            if (!g.valueDef(v) && !g.valueIsInput(v)) {
                if (!g.valueUsers(v).empty() || g.valueIsOutput(v))
                    throw std::invalid_argument("undriven four-state value needs explicit X or Z: " + g.valueDisplayName(v));
            }
        }
        if (!changed) return false;
        planPatterns(original);
        if (compact) planPacked(original, threads);
        Edges inputMasks;
        std::unordered_set<std::string> names;
        for (auto ports : {g.inputPorts(), g.outputPorts()})
            for (const auto& p : ports) names.insert(p.name);
        auto bind = [&](std::span<const Port> ports, bool input) {
            const std::vector<Port> saved(ports.begin(), ports.end());
            for (const auto& p : saved) {
                if (!(input ? inputs : outputs).contains(p.value)) continue;
                const auto name = p.name + "__bval";
                if (!names.insert(name).second) throw std::invalid_argument("port name collision: " + name);
                if (input) {
                    inputMasks.push_back(name);
                    g.bindInputPort(name, guarded ? g.createTemporaryValue(g.valueLogicalType(p.value)) : mask(p.value));
                } else if (masks.contains(p.value)) g.bindOutputPort(name, mask(p.value));
                else {
                    const auto zero = make(op::constant, g.valueLogicalType(p.value), {});
                    g.setAttr(g.valueDef(zero), "constValue", std::string("'0"));
                    g.bindOutputPort(name, zero);
                }
            }
        };
        bind(g.inputPorts(), true);
        bind(g.outputPorts(), false);
        if (guarded) g.setMetadata("grhsim.inputMasks", inputMasks);
        int64_t site = 0;
        for (const auto id : original) {
            try {
                if (!variant.empty() && (g.opKind(id) == op::dpicCall || g.opKind(id) == op::systemTask))
                    g.setAttr(id, "grhsim.replaySite", site++);
                lower(id);
            } catch (const std::exception& error) {
                throw std::invalid_argument(g.operationDisplayName(id) + ": " + error.what());
            }
        }
        if (compact) exposePacked(values);
        return true;
    }
};

// Wildcards in a literal pattern are syntax, even when all signal values
// are projected to two states. Keep the pattern local to this comparison.
bool projectWildcard(Graph& graph, O id) {
    const auto inputs = graph.opOperands(id);
    const auto lhs = inputs[0], rhs = inputs[1];
    const auto def = graph.valueDef(rhs);
    if (!def || graph.opKind(def) != op::constant || graph.valueWidth(lhs) != graph.valueWidth(rhs))
        return false;
    const auto literal = readAttribute<std::string>(graph, def, "constValue").value();
    if (literalDomain(literal) == Domain::Known) return false;
    const auto type = graph.valueLogicalType(lhs);
    auto [pattern, care] = encode(literal, type.width);
    if (care == "'1") {
        care = pattern = "'0";
    } else {
        for (auto i = care.find('b') + 1; i < care.size(); ++i) {
            if (care[i] == '1') pattern[i] = '0';
            care[i] = care[i] == '1' ? '0' : '1';
        }
    }
    const auto constant = [&](const std::string& bits) {
        const auto value = graph.createTemporaryValue(type);
        const auto opId = graph.createTemporaryOperation(op::constant);
        graph.setAttr(opId, "constValue", bits);
        graph.addResult(opId, value);
        return value;
    };
    const auto masked = graph.createTemporaryValue(type);
    const auto andId = graph.createTemporaryOperation(op::bitAnd);
    graph.replaceOperands(andId, Args{lhs, constant(care)});
    graph.addResult(andId, masked);
    graph.setOpKind(id, graph.opKind(id) == op::wildcardEq ? op::eq : op::ne);
    graph.replaceOperands(id, Args{masked, constant(pattern)});
    return true;
}
} // namespace

bool projectTwoState(Graph& graph, std::size_t threads)
{
    const auto values = graph.values();
    const auto operations = graph.operations();
    std::vector<uint8_t> projectValue(values.size());
    enum class Action : uint8_t { None, State, Wildcard };
    std::vector<Action> actions(operations.size());
    parallelFor(values.size(), values.size() < 65536 ? 1 : threads, [&](std::size_t i) {
        projectValue[i] = graph.valueType(values[i]) == ValueType::Logic &&
                          graph.valueDomain(values[i]) == LogicDomain::FourState;
    });
    parallelFor(operations.size(), operations.size() < 65536 ? 1 : threads, [&](std::size_t i) {
        const auto kind = graph.opKind(operations[i]);
        if (kind == grh::op::registerDecl || kind == grh::op::latch) {
            const auto type = grh::stateLogicalType(graph, operations[i]);
            if (type.kind == ValueType::Logic && type.domain == LogicDomain::FourState)
                actions[i] = Action::State;
        } else if (kind == op::wildcardEq || kind == op::wildcardNe) {
            actions[i] = Action::Wildcard;
        }
    });
    bool changed = false;
    for (std::size_t i = 0; i < values.size(); ++i) {
        if (projectValue[i]) {
            auto type = graph.valueLogicalType(values[i]);
            type.domain = LogicDomain::TwoState;
            graph.setValueLogicalType(values[i], type);
            changed = true;
        }
    }
    std::vector<O> wildcards;
    for (std::size_t i = 0; i < operations.size(); ++i) {
        if (actions[i] == Action::Wildcard) {
            wildcards.push_back(operations[i]);
        } else if (actions[i] == Action::State) {
            auto type = grh::stateLogicalType(graph, operations[i]);
            type.domain = LogicDomain::TwoState;
            grh::setStateLogicalType(graph, operations[i], type);
            changed = true;
        }
    }
    for (auto id : wildcards) changed |= projectWildcard(graph, id);
    return changed;
}

bool mapFourState(core::Graph& graph, std::string_view variant, PowerUp powerUp, bool packedLogic, std::size_t threads) {
    return Mapper(graph).run(variant, powerUp, packedLogic, threads);
}
} // namespace wolvrix::lib::transform::simplify
