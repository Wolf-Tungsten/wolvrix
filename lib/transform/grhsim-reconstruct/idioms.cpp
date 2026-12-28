#include "transform/grhsim-reconstruct/reconstruct.hpp"
#include "transform/grhsim-progsynth/cost-model.hpp"
#include "transform/grhsim-progsynth/idiom-emit.hpp"

#include "../scalar-logic.hpp"
#include "core/attributes.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim-simplify/simplify.hpp"

#include <algorithm>
#include <bit>
#include <optional>
#include <stdexcept>
#include <vector>

namespace wolvrix::lib::transform::reconstruct {
namespace {
using namespace core;
namespace op = dialect::grh::op;
namespace sim = dialect::grhsim;
using Inputs = std::vector<ValueId>;

struct Matcher {
    Graph& g;
    Statistics stats{};
    static constexpr size_t limit = 64;

    bool word(ValueId v) const {
        return detail::scalarIndex(g, v) && !g.valueSigned(v) && g.valueWidth(v) <= int(limit);
    }

    OperationId producer(ValueId v, OperationKind kind) const {
        const auto d = g.valueDef(v);
        return d && g.opKind(d) == kind ? d : OperationId{};
    }

    std::optional<uint64_t> constant(ValueId v) const {
        if (!producer(v, op::constant) || !word(v)) return {};
        const auto bits = detail::scalarLogicLiteral(g, v, 64);
        if (!bits || bits->hasUnknown()) return {};
        return bits->as<uint64_t>();
    }

    ValueId make(OperationKind kind, int width, const Inputs& args) {
        const auto d = g.createTemporaryOperation(kind);
        const auto v = g.createTemporaryValue(width, false, ValueType::Logic, {}, LogicDomain::TwoState);
        for (auto a : args) g.addOperand(d, a);
        g.addResult(d, v);
        return v;
    }

    ValueId literal(int width, uint64_t value) {
        auto v = make(op::constant, width, {});
        g.setAttr(g.valueDef(v), "constValue", std::to_string(width) + "'d" + std::to_string(value));
        return v;
    }

    void replace(OperationId d, OperationKind kind, const Inputs& args) {
        g.replaceOperands(d, args);
        g.setOpKind(d, kind);
    }

    // A priority chain may omit the last bit and encode it in the default.
    // Only a population count is invariant under arbitrary bit permutations.
    ValueId sequence(const Inputs& bits, bool descending = false, bool unordered = false) {
        ValueId source{};
        int64_t first = 0;
        int64_t low = limit;
        uint64_t seen = 0;
        for (size_t i = 0; i < bits.size(); ++i) {
            const auto d = producer(bits[i], op::sliceStatic);
            if (!d || g.valueWidth(bits[i]) != 1) return {};
            const auto x = g.opOperands(d).front();
            const auto index = readAttribute<int64_t>(g, d, "sliceStart").value_or(-1);
            if (!i) {
                source = x;
                first = index;
            }
            if (x != source || !word(x) || index < 0 || index >= g.valueWidth(x)) return {};
            if (!unordered && index != first + (descending ? -int64_t(i) : int64_t(i))) return {};
            low = std::min(index, low);
            seen |= uint64_t{1} << index;
        }
        const auto width = static_cast<int>(bits.size());
        if ((seen >> low) != detail::indexMask(width)) return {};
        if (width == g.valueWidth(source)) return source;
        const auto slice = make(op::sliceStatic, width, {source});
        g.setAttr(g.valueDef(slice), "sliceStart", low);
        g.setAttr(g.valueDef(slice), "sliceEnd", low + width - 1);
        return slice;
    }

    ValueId pack(const Inputs& bits, bool unordered = false) {
        if (auto x = sequence(bits, false, unordered)) return x;
        ++stats.packed;
        return make(sim::op::bitpack, int(bits.size()), bits);
    }

    // R-01 and R-02. The false arm retains the original no-hit value.
    // Phase-2 Zen-4 Cost Gate: contiguous `sequence(bits)` stays >= 3 arms,
    // while discrete `bitpack` feeding `ctz` requires >= 8 arms (ctz4 ternary
    // is 1.90x faster and 17% smaller .text than shift-OR bitpack + tzcnt).
    void priority(OperationId root, ValueId out) {
        Inputs bits;
        auto tail = out;
        bool count = true, isolate = true;
        const int width = g.valueWidth(out);
        while (bits.size() < limit) {
            const auto d = producer(tail, op::mux);
            if (!d) break;
            const auto a = g.opOperands(d);
            if (!word(a[0]) || g.valueWidth(a[0]) != 1 || !g.sameValueType(a[1], out) ||
                !g.sameValueType(a[2], out)) break;
            const auto c = constant(a[1]);
            if (!c) break;
            const bool index = count && *c == bits.size();
            const bool mask = isolate && *c == (uint64_t{1} << bits.size());
            if (!index && !mask) break;
            count = index;
            isolate = mask;
            bits.push_back(a[0]);
            tail = a[2];
        }
        if (bits.size() >= 3 && tail != out) {
            if (count) {
                if (auto x = sequence(bits, true)) {
                    replace(root, sim::op::clz, {x, tail});
                    ++stats.leading;
                    return;
                }
                if (auto x = sequence(bits, false)) {
                    replace(root, sim::op::ctz, {x, tail});
                    ++stats.trailing;
                    return;
                }
                const progsynth::Zen4KernelCostModel costModel;
                const bool gateDiscrete = progsynth::progsynthEnvEnabled("GRHSIM_PROGSYNTH_IDIOM_COST", true);
                if (!gateDiscrete || costModel.shouldPackDiscreteCtz(bits.size())) {
                    replace(root, sim::op::ctz, {pack(bits), tail});
                    ++stats.trailing;
                }
                return;
            }
            if (int(bits.size()) == width && constant(tail) == 0) {
                const auto x = pack(bits);
                replace(root, op::bitAnd, {x, make(op::sub, width, {tail, x})});
                ++stats.isolated;
                return;
            }
        }
        // Balanced binary-tree priority encoder fallback for contiguous `sequence(bits)` (>= 4 arms):
        // Chisel PriorityEncoder often emits `mux(or(b0..b_{k-1}), tree_lo, tree_hi)`.
        priorityTree(root, out);
    }

    // Collect balanced binary-tree priority encoder where every mux condition is
    // the OR-reduction of the low-priority half's bits and leaves are sequential constants 0..N-1.
    bool collectOrLeaves(ValueId v, std::vector<ValueId>& outBits, unsigned depth) const {
        if (!depth || outBits.size() >= limit || !word(v) || g.valueWidth(v) != 1) return false;
        if (const auto d = producer(v, op::bitOr)) {
            for (const auto a : g.opOperands(d))
                if (!collectOrLeaves(a, outBits, depth - 1)) return false;
            return true;
        }
        outBits.push_back(v);
        return true;
    }

    bool collectPriorityTree(ValueId v, ValueId outSample, Inputs& bits, ValueId& fallback,
                             uint64_t expectedBase, unsigned depth) const {
        if (!depth || bits.size() >= limit) return false;
        const auto d = producer(v, op::mux);
        if (!d) {
            if (const auto c = constant(v); c && *c == expectedBase) return false;
            return false;
        }
        const auto a = g.opOperands(d);
        if (!word(a[0]) || g.valueWidth(a[0]) != 1 || !g.sameValueType(a[1], outSample) ||
            !g.sameValueType(a[2], outSample)) return false;
        // Leaf mux: `mux(bit_k, k, fallback_or_next)`
        if (const auto c1 = constant(a[1]); c1 && *c1 == expectedBase) {
            bits.push_back(a[0]);
            if (const auto c2 = constant(a[2]); c2 && *c2 == expectedBase + 1) {
                // Terminal pair `(k, k+1)` — only valid if a[2] is the final fallback constant.
                fallback = a[2];
                return true;
            }
            if (producer(a[2], op::mux))
                return collectPriorityTree(a[2], outSample, bits, fallback, expectedBase + 1, depth - 1);
            fallback = a[2];
            return true;
        }
        // Internal balanced split: `mux(or(leftBits), leftTree, rightTree)`
        std::vector<ValueId> condBits;
        if (!collectOrLeaves(a[0], condBits, 16) || condBits.size() < 2) return false;
        const std::size_t before = bits.size();
        ValueId leftFb{};
        if (!collectPriorityTree(a[1], outSample, bits, leftFb, expectedBase, depth - 1)) return false;
        const std::size_t leftCount = bits.size() - before;
        // Left tree either produced `condBits.size()` bits directly, or `condBits.size() - 1` bits
        // plus its final constant `expectedBase + leftCount` covered by the remaining bit in `condBits`.
        if (leftCount == condBits.size()) {
            for (std::size_t k = 0; k < leftCount; ++k) {
                if (std::ranges::find(condBits, bits[before + k]) == condBits.end()) return false;
            }
        } else if (leftCount + 1 == condBits.size()) {
            const auto cFb = constant(leftFb);
            if (!cFb || *cFb != expectedBase + leftCount) return false;
            ValueId missing{};
            for (const auto cb : condBits) {
                if (std::ranges::find(bits.begin() + static_cast<std::ptrdiff_t>(before), bits.end(), cb) == bits.end()) {
                    if (missing) return false;
                    missing = cb;
                }
            }
            if (!missing) return false;
            bits.push_back(missing);
        } else {
            return false;
        }
        const uint64_t nextBase = expectedBase + (bits.size() - before);
        if (producer(a[2], op::mux))
            return collectPriorityTree(a[2], outSample, bits, fallback, nextBase, depth - 1);
        fallback = a[2];
        return true;
    }

    void priorityTree(OperationId root, ValueId out) {
        if (!progsynth::progsynthEnvEnabled("GRHSIM_PROGSYNTH_BALANCED_PE", true)) return;
        Inputs bits;
        ValueId fallback{};
        if (!collectPriorityTree(out, out, bits, fallback, 0, 12) || bits.size() < 4 || !fallback) return;
        if (auto x = sequence(bits, true)) {
            replace(root, sim::op::clz, {x, fallback});
            ++stats.leading;
        } else if (auto x = sequence(bits, false)) {
            replace(root, sim::op::ctz, {x, fallback});
            ++stats.trailing;
        }
    }

    // Literal comparisons of the same unsigned value prove mutual exclusion.
    std::optional<uint64_t> decode(ValueId bit, ValueId& index) const {
        const auto d = producer(bit, op::eq);
        if (!d || g.valueWidth(bit) != 1 || !word(bit)) return {};
        auto a = g.opOperands(d);
        const bool left = bool(producer(a[0], op::constant));
        const auto input = a[left ? 1 : 0];
        if (!word(input) || (index && index != input)) return {};
        index = input;
        return constant(a[left ? 0 : 1]);
    }

    // R-02. Zero extension before shifting keeps the shift in the result width.
    void assembly(OperationId root, ValueId out) {
        const auto args = g.opOperands(root);
        const int width = g.valueWidth(out);
        if (args.size() < 2 || args.size() > limit || !word(args[0])) return;
        const auto first = args[0];
        const int step = g.valueWidth(first);
        if (step > 1 && int(args.size()) * step == width &&
            std::ranges::all_of(args, [&](auto x) { return x == first; })) {
            const auto factor = detail::indexMask(width) / detail::indexMask(step);
            replace(root, op::mul, {make(op::concat, width, {literal(width - step, 0), first}), literal(width, factor)});
            ++stats.broadcast;
            return;
        }
        if (int(args.size()) != width) return;
        ValueId index{};
        for (size_t i = 0; i < args.size(); ++i)
            if (decode(args[args.size() - i - 1], index) != i) return;
        replace(root, op::shl, {literal(width, 1), index});
        ++stats.decoded;
    }

    // R-03. Bound every partial sum independently, including intervening truncations.
    bool leaves(ValueId v, Inputs& bits, bool& shared, unsigned depth = 32) const {
        if (!depth || bits.size() == limit || !word(v)) return false;
        const auto before = bits.size();
        if (g.valueWidth(v) == 1) {
            bits.push_back(v);
            return true;
        }
        const auto d = g.valueDef(v);
        if (!d) return false;
        // A view of a partial sum can keep the add alive just as a direct use can.
        if (depth != 32 && (g.valueUsers(v).size() != 1 || g.valueIsOutput(v) || g.valueIsInout(v)))
            shared = true;
        const auto k = g.opKind(d);
        auto a = g.opOperands(d);
        if (k == op::add) {
            if (!leaves(a[0], bits, shared, depth - 1) || !leaves(a[1], bits, shared, depth - 1)) return false;
        } else if (k == op::concat && a.size() == 2 && constant(a[0]) == 0) {
            if (!leaves(a[1], bits, shared, depth - 1)) return false;
        } else if (k == op::assign || (k == op::sliceStatic && readAttribute<int64_t>(g, d, "sliceStart") == 0)) {
            if (!leaves(a[0], bits, shared, depth - 1)) return false;
        } else return false;
        return bits.size() - before <= detail::indexMask(g.valueWidth(v));
    }

    // R-04. A masked OR is a selection only when distinct decode keys prove exclusion.
    bool terms(ValueId v, ValueId& index, Inputs& bits, Inputs& data,
               std::vector<uint64_t>& keys, unsigned depth) const {
        if (!depth || bits.size() == limit || !word(v)) return false;
        if (auto d = producer(v, op::bitOr)) {
            for (auto x : g.opOperands(d))
                if (!g.sameValueType(v, x) || !terms(x, index, bits, data, keys, depth - 1)) return false;
            return true;
        }
        ValueId gate{}, payload{};
        if (auto d = producer(v, op::mux)) {
            const auto a = g.opOperands(d);
            if (constant(a[2]) != 0) return false;
            gate = a[0];
            payload = a[1];
        } else if (auto d = producer(v, op::bitAnd)) {
            const auto a = g.opOperands(d);
            for (unsigned i = 0; i < 2; ++i) {
                if (!g.sameValueType(v, a[i])) return false;
                if (auto rep = producer(a[i], op::replicate)) {
                    auto bit = g.opOperands(rep).front();
                    if (g.valueWidth(bit) == 1 && producer(bit, op::eq)) {
                        gate = bit;
                        payload = a[1 - i];
                    }
                }
            }
        }
        if (!gate || !g.sameValueType(v, payload)) return false;
        const auto key = decode(gate, index);
        if (!key || std::ranges::find(keys, *key) != keys.end()) return false;
        keys.push_back(*key);
        bits.push_back(gate);
        data.push_back(payload);
        return true;
    }

    void visit(OperationId d) {
        const auto k = g.opKind(d);
        if (k != op::mux && k != op::concat && k != op::add && k != op::bitOr) return;
        const auto out = g.opResults(d).front();
        if (!word(out) || (g.valueUsers(out).empty() && !g.valueIsOutput(out))) return;
        if (k == op::mux) return priority(d, out);
        if (k == op::concat) return assembly(d, out);
        Inputs bits;
        if (k == op::add) {
            bool shared = false;
            if (!leaves(out, bits, shared) || bits.size() < 3) return;
            auto input = sequence(bits, false, true);
            if (!input) {
                if (bits.size() < 8 || shared) return;
                input = make(sim::op::bitpack, int(bits.size()), bits);
                ++stats.packed;
            }
            replace(d, sim::op::popcount, {input});
            ++stats.population;
        } else {
            Inputs data;
            ValueId index{};
            std::vector<uint64_t> keys;
            if (terms(out, index, bits, data, keys, 64) && bits.size() >= 2) {
                // Canonicalize dense decode rows to their integer address.
                if (std::ranges::max(keys) == keys.size() - 1) {
                    Inputs ordered(data.size());
                    for (size_t i = 0; i < keys.size(); ++i) ordered[keys[i]] = data[i];
                    data = std::move(ordered);
                    const int width = static_cast<int>(keys.size());
                    data.insert(data.begin(), make(op::shl, width, {literal(width, 1), index}));
                } else {
                    data.insert(data.begin(), pack(bits));
                }
                replace(d, sim::op::oneHotMux, data);
                g.setAttr(d, "atMostOneHot", true);
                ++stats.selected;
            }
        }
    }
};

class ReconstructPass final : public Pass {
public:
    ReconstructPass(std::string_view name, std::string top)
        : Pass(std::string(name), std::string(name)), verify_(name.ends_with("-verify")), top_(std::move(top)) {}

    PassResult run() override {
        PassResult result;
        try {
            auto selected = graphs();
            if (!top_.empty()) {
                auto* graph = design().findGraph(top_);
                if (!graph) throw std::invalid_argument("Unknown reconstruction top " + top_);
                selected = {graph};
            }
            for (auto* graph : selected) {
                if (verify_) {
                    for (const auto d : graph->operations()) {
                        if (!sim::isWordOperation(graph->opKind(d))) continue;
                        if (auto problem = verifyOpDefinition(*graph, d); !problem.empty())
                            throw std::invalid_argument(graph->operationDisplayName(d) + ": " + problem);
                    }
                    continue;
                }
                const auto s = raiseIdioms(*graph);
                if (s.trailing + s.leading + s.isolated + s.decoded + s.broadcast + s.population + s.selected) {
                    result.changed = true;
                    // Re-prove dynamic array bounds after changing the defining index expression.
                    if (graph->metadata(simplify::importMetadata) == AttributeValue(true))
                        simplify::refreshReadAccesses(*graph);
                    info(*graph, "ctz=" + std::to_string(s.trailing) + " clz=" + std::to_string(s.leading) +
                         " isolate=" + std::to_string(s.isolated) + " shift=" + std::to_string(s.decoded) +
                         " broadcast=" + std::to_string(s.broadcast) + " popcount=" + std::to_string(s.population) +
                         " bitpack=" + std::to_string(s.packed) + " oneHotMux=" + std::to_string(s.selected));
                }
            }
        } catch (const std::exception& ex) {
            error(ex.what());
            result.failed = true;
        }
        return result;
    }
private:
    bool verify_;
    std::string top_;
};
} // namespace

Statistics raiseIdioms(core::Graph& graph) {
    Matcher matcher{graph};
    const auto operations = graph.operations();
    // Snapshot the IDs before inserting helper operations. Visit roots before their inputs.
    const std::vector<OperationId> order(operations.begin(), operations.end());
    for (auto it = order.rbegin(); it != order.rend(); ++it) matcher.visit(*it);
    return matcher.stats;
}

std::unique_ptr<core::Pass> makePass(std::string_view name, std::span<const std::string_view> args,
                                     std::string& error) {
    if (name != "grhsim-reconstruct-idioms" && name != "grhsim-reconstruct-verify") {
        error = "Unknown reconstruction pass";
        return {};
    }
    std::string top;
    for (auto arg : args) {
        if (arg.starts_with("-top=") && arg.size() > 5 && top.empty()) top = arg.substr(5);
        else {
            error = "Invalid reconstruction option " + std::string(arg);
            return {};
        }
    }
    return std::make_unique<ReconstructPass>(name, std::move(top));
}

} // namespace wolvrix::lib::transform::reconstruct
