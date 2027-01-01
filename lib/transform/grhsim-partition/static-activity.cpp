#include "static-predef.hpp"
#include "../rewrite.hpp"
#include "dialect/grh/comb_array_update.hpp"
#include "dialect/grhsim/ops.hpp"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <ranges>

namespace wolvrix::lib::transform::partition {
namespace {
namespace grh = dialect::grh;
namespace sim = dialect::grhsim;
namespace op = grh::op;
using core::OperationId;
using core::ValueId;
using V = StaticValue;
constexpr float eps = 0x1p-20f;
constexpr uint32_t none = UINT32_MAX;

float power(float x, uint32_t n) {
    float result = 1;
    for (n = std::min(n, 64u); n; n >>= 1, x *= x)
        if (n & 1) result *= x;
    return result;
}
float nonzero(float b, uint32_t width) {
    return width == 1 ? b : 1 - power(1 - b, width);
}
float diff(float x, float y) { return x + y - 2 * x * y; }
float both(float x, float y) { return 0.75f * x * y + 0.25f * std::min(x, y); }
struct Union {
    float max = 0, sum = 0;
    void add(float x) {
        max = std::max(max, x);
        sum += x;
    }
    float value() const {
        const float r = sum - max;
        return max + 0.35f * (1 - max) * (r / (1 + r));
    }
};
float either(float x, float y, float z = 0) {
    Union u;
    u.add(x);
    u.add(y);
    u.add(z);
    return u.value();
}
float bounded(float x) { return std::clamp(x, 0.f, 1.f); }
V word(float b, float a, uint32_t width) { return {b, nonzero(b, width), a, a}; }
V predicate(float p, float wake) { return {p, p, std::min(wake, 2 * p * (1 - p))}; }
uint16_t quantize(float x) { return static_cast<uint16_t>(std::lround(65535.0 * bounded(x))); }

struct Literal {
    uint64_t bits;
    uint32_t ones, unknown;
};
struct Meta {
    uint32_t width = 0, root = 0, literal = 0;
    bool inverted = false, input = false;
};
enum class Effect : uint8_t { Pure, Writer, Call };
struct Node {
    core::OperationKind kind;
    uint32_t id, out, first, count, aux = 0;
    Effect effect = Effect::Pure;
};
struct Update {
    uint32_t enable, data, first, count;
    float fraction;
};
struct Writer {
    uint32_t state, data, mask, addresses;
    float fraction;
    bool self = false;
};
struct Feedback {
    Union any, cell, update;
    float density = 0;
    bool writable = false;
};
struct State {
    uint32_t decl, width, leaf;
    float b = 0.5f, any = 0.1f, cell = 0.1f;
    uint32_t writers = 0, firstWriter = 0;
    bool exclusive = false;
    Feedback next;
};

// All graph access (including literals, writer layouts and fire fanout) is
// confined to decode. Value index zero supplies an absent result/operand.
class Activity {
    StaticPredefModel& model;
    StaticCutFeatures& features;
    std::vector<Node> nodes;
    StaticIndices args, stateIndex, fire, producer;
    std::vector<Meta> meta;
    std::vector<V> values;
    std::vector<Literal> literals{{}};
    std::vector<State> states;
    std::vector<Writer> writers;
    std::vector<Update> updates;
    std::vector<float> opportunity, demand;
    std::vector<std::pair<uint32_t, V>> priors;
    bool tasks = false;

    std::span<const uint32_t> operands(const Node& n) const {
        return std::span(args).subspan(n.first, n.count);
    }
    uint32_t width(uint32_t v) const { return meta[v].width; }
    const Literal* literal(uint32_t v) const {
        return meta[v].literal ? &literals[meta[v].literal] : nullptr;
    }
    bool same(uint32_t x, uint32_t y) const {
        return meta[x].root == meta[y].root && meta[x].inverted == meta[y].inverted;
    }
    bool opposite(uint32_t x, uint32_t y) const {
        return meta[x].root == meta[y].root && meta[x].inverted != meta[y].inverted;
    }
    bool sameAddress(std::span<const uint32_t> a, std::span<const uint32_t> b, bool constant) const {
        if (a.size() != b.size()) return false;
        for (std::size_t i = 0; i < a.size(); ++i) {
            if (!constant && same(a[i], b[i])) continue;
            const auto x = literal(a[i]), y = literal(b[i]);
            if (!x || !y || x->unknown || y->unknown || width(a[i]) > 64 || width(b[i]) > 64 ||
                x->bits != y->bits) return false;
        }
        return true;
    }

    uint32_t state(const core::Graph& graph, OperationId decl) {
        auto& id = stateIndex[decl.index];
        if (id != none) return id;
        id = states.size();
        const auto type = grh::stateLogicalType(graph, decl);
        const auto w = uint32_t(std::max<int64_t>(1, type.width));
        const auto leaf = uint32_t(std::max<int64_t>(1, type.leafWidth()));
        const float rate = type.shape.empty() && w > 1 ? 0.15f : 0.1f;
        states.push_back({decl.index, w, leaf, 0.5f, rate, rate * leaf / w, 0, 0, false, {}});
        return id;
    }

    void source(const core::Graph& graph, ValueId value) {
        const auto v = value.index;
        if (meta[v].width) return;
        const auto w = uint32_t(std::max(1, graph.valueWidth(value)));
        meta[v] = {w, v, 0, false, graph.valueIsInput(value)};
        const auto def = graph.valueDef(value);
        values[v] = word(0.5f, meta[v].input ? (w == 1 ? 0.2f : 0.3f) : 0.25f, std::min(w, 32u));
        if (!def) return;
        const auto k = graph.opKind(def);
        if (k == op::constant) {
            if (auto bits = detail::constantBits(graph, value)) {
                const auto ones = bits->countOnes();
                const auto unknown = bits->countXs() + bits->countZs();
                meta[v].literal = literals.size();
                literals.push_back({bits->getRawPtr()[0], ones, unknown});
                values[v] = {(ones + 0.5f * unknown) / w, ones ? 1.f : nonzero(0.5f, unknown), 0, 0};
            }
        } else if (isRead(k)) {
            if (const auto decl = stateDeclaration(graph, def)) {
                const auto sid = state(graph, decl);
                producer[v] = nodes.size();
                nodes.push_back({k, def.index, v, uint32_t(args.size()), 0, sid});
            }
        } else {
            // A forward reference (e.g. across event/compute regions) must
            // see the same neutral prior at the start of every sweep.
            priors.emplace_back(v, values[v]);
        }
    }

    void decode(const core::Graph& graph, OperationId id) {
        auto k = graph.opKind(id);
        const auto results = graph.opResults(id);
        const uint32_t out = results.empty() ? 0 : results.front().index;
        const auto raw = graph.opOperands(id);
        const auto inputs = activityOperands(graph, id);
        if (isEvent(k) && k != sim::op::latchWritePort) {
            fire[id.index] = raw.front().index;
            source(graph, raw.front());
        }
        const auto first = uint32_t(args.size());
        for (auto v : inputs) {
            source(graph, v);
            args.push_back(v.index);
        }
        for (auto v : results) {
            if (k == op::constant) source(graph, v);
            else {
                const auto w = uint32_t(std::max(1, graph.valueWidth(v)));
                meta[v.index] = {w, v.index};
                if (v.index != out) values[v.index] = word(0.5f, 0.25f, w);
            }
        }
        Node n{k, id.index, out, first, uint32_t(inputs.size())};
        if (out && inputs.size() == 1) {
            const auto x = inputs.front().index;
            if (width(x) == width(out)) {
                if (k == op::assign) meta[out] = meta[x];
                if (k == op::bitNot || (k == op::logicNot && width(x) == 1)) {
                    meta[out].root = meta[x].root;
                    meta[out].inverted = !meta[x].inverted;
                }
            }
            if (k == sim::op::edgeDetect) {
                n.aux = core::readAttribute<std::string>(graph, id, "edge") == "both" ? 2 : 1;
            }
        }
        if (sim::isWriter(k)) {
            n.effect = Effect::Writer;
            const auto pos = sim::writerDataOperandIndex(k, raw.size());
            // activityOperands strips fire. Enable precedes the variable
            // number of address operands returned before the data slot.
            const auto skip = raw.size() - inputs.size();
            if (!pos || *pos <= skip) return;
            const auto sid = state(graph, sim::writerTarget(graph, id));
            auto& s = states[sid];
            const auto data = raw[*pos].index;
            const auto mask = *pos + 1 < raw.size() ? raw.back().index : 0;
            const auto count = uint32_t(*pos - skip - 1);
            n.aux = writers.size();
            Writer w{sid, data, mask, count, count ? float(width(data)) / s.width : 1.f};
            const auto read = producer[meta[data].root];
            if (!meta[data].inverted && read != none && isRead(nodes[read].kind) && nodes[read].aux == sid)
                w.self = sameAddress(operands(nodes[read]), operands(n).subspan(1, count), false);
            writers.push_back(w);
            if (!s.writers++) s.firstWriter = nodes.size();
            else s.exclusive = s.writers == 2 && opposite(args[n.first], args[nodes[s.firstWriter].first]);
        } else if (isRead(k)) {
            if (const auto decl = stateDeclaration(graph, id)) n.aux = state(graph, decl);
            else n.kind = sim::op::packedLogic;
        } else if (k == op::sliceArray) {
            n.aux = std::max<int64_t>(1, width(out) / std::max<int64_t>(1, graph.valueLogicalType(results.front()).leafWidth()));
        } else if (k == op::combArrayUpdate) {
            n.aux = updates.size();
            const grh::CombArrayUpdateView view(graph, id);
            for (const auto& entry : view) {
                const auto begin = uint32_t(entry.indices.data() - inputs.data());
                updates.push_back({entry.enable.index, entry.data.index, first + begin,
                                   uint32_t(entry.indices.size()), float(width(entry.data.index)) / width(out)});
            }
            updates.push_back({});
        } else if (isCall(k)) {
            n.effect = Effect::Call;
            tasks |= k == sim::op::systemTask;
        }
        if (out) producer[out] = nodes.size();
        nodes.push_back(n);
    }

    // Count consumers on the fire DAG, independently of ordinary value use.
    void detectors() {
        StaticIndices fanout(values.size());
        uint32_t peak = 0, live = 0;
        for (auto i : fire) if (i) ++fanout[i];
        for (const auto& n : std::views::reverse(nodes)) {
            if (!n.out || !fanout[n.out]) continue;
            if (n.kind == sim::op::edgeDetect) {
                peak = std::max(peak, fanout[n.out]);
                ++live;
            } else if (n.kind == op::assign || n.kind == op::bitOr) {
                for (auto v : operands(n))
                    fanout[v] += std::min(UINT32_MAX - fanout[v], fanout[n.out]);
            }
        }
        for (auto& n : nodes) {
            if (!n.out || !fanout[n.out]) continue;
            if (n.kind == sim::op::edgeDetect) {
                if (meta[args[n.first]].input) {
                    const bool frequent = live == 1 || fanout[n.out] >= std::max(8.0, 0.05 * peak);
                    opportunity[n.out] = frequent ? 1.f : 0.5f;
                }
            } else if (n.kind == op::assign || n.kind == op::bitOr) n.aux = 1;
        }
    }

    float event(uint32_t v) const {
        if (!v) return 1;
        return opportunity[v] < 0 ? values[v].z : opportunity[v];
    }
    float changes(std::span<const uint32_t> in) const {
        if (in.size() == 1) return values[in[0]].a;
        if (in.size() == 2) return either(values[in[0]].a, values[in[1]].a);
        Union wake;
        for (auto v : in) wake.add(values[v].a);
        return wake.value();
    }

    float write(const Node& n, float f, float enable, bool final) {
        const auto& w = writers[n.aux];
        auto& s = states[w.state];
        const auto data = values[w.data];
        const float mask = w.mask ? values[w.mask].b : 1;
        const float any = w.mask ? values[w.mask].z : 1;
        if (!final) {
            auto& u = s.next;
            const float mismatch = std::min(any, nonzero(mask * diff(data.b, s.b), std::min(width(w.data), 32u)));
            const float q = w.self ? 0 : f * enable * (0.65f * mismatch + 0.35f * any * data.a);
            u.any.add(q);
            u.cell.add(q * w.fraction);
            const float weight = w.self ? 0 : f * enable * mask * w.fraction;
            u.update.add(weight);
            u.density += weight * data.b;
            u.writable |= weight > 0;
            return 0;
        }
        Union wake;
        wake.add(values[args[n.first]].a);
        wake.add(enable * data.a);
        wake.add(enable * changes(operands(n).subspan(1, w.addresses)));
        if (w.mask) wake.add(enable * values[w.mask].a);
        return f * (0.10f + 0.90f * wake.value());
    }

    void feedback() {
        float residual = 0;
        for (auto& s : states) {
            const auto& u = s.next;
            const float old = s.any;
            if (!u.writable) {
                s.any = s.cell = 0;
            } else {
                const float b = u.density / u.update.sum;
                s.b = std::clamp(s.b + 0.5f * u.update.value() * (b - s.b), eps, 1 - eps);
                auto damp = [&](float prev, Union cand) {
                    return bounded(0.4f * prev + 0.6f * (s.exclusive ? bounded(cand.sum) : cand.value()));
                };
                s.any = damp(s.any, u.any);
                s.cell = std::min(s.any, damp(s.cell, u.cell));
            }
            residual = std::max(residual, std::abs(s.any - old));
            s.next = {};
        }
        features.activityResidual = residual;
    }

    V read(const Node& n, float& wake) const {
        const auto& s = states[n.aux];
        const auto w = width(n.out);
        const auto count = std::max(1u, w / s.leaf);
        float r = std::min(s.any, count * s.cell);
        if (n.count && s.writers == 1) {
            const auto& def = nodes[s.firstWriter];
            if (sameAddress(operands(n), operands(def).subspan(1, writers[def.aux].addresses), true))
                r = s.any;
        }
        const float a = either(r, wake * nonzero(s.b, s.width));
        wake = either(r, wake);
        return {s.b, nonzero(s.b, w), a, count == 1 ? a : s.cell};
    }

    V update(const Node& n, V base) const {
        const uint32_t w = width(n.out);
        for (auto j = n.aux; updates[j].enable; ++j) {
            const auto& u = updates[j];
            const V en = values[u.enable], d = values[u.data];
            const float index = changes(std::span(args).subspan(u.first, u.count));
            const float change = either(en.a * diff(d.b, base.b), en.z * d.a, en.z * index);
            const float weight = u.fraction * en.z;
            base.b += weight * (d.b - base.b);
            base.z = nonzero(base.b, w);
            base.a = either((1 - weight) * base.a, change);
            base.cell = either((1 - weight) * base.cell, change * u.fraction);
        }
        return base;
    }

    V compare(core::OperationKind k, uint32_t x, uint32_t y, float wake) const {
        const auto w = std::max(width(x), width(y));
        const auto a = values[x], b = values[y];
        const auto lhs = literal(x), rhs = literal(y);
        const bool wild = k == op::wildcardEq || k == op::wildcardNe;
        float equal;
        if (same(x, y)) equal = 1;
        else if (opposite(x, y)) equal = 0;
        else if (lhs && rhs && w <= 64 && !lhs->unknown && !rhs->unknown)
            equal = lhs->bits == rhs->bits;
        else if (lhs || rhs) {
            const auto& c = rhs ? *rhs : *lhs;
            const float density = rhs ? a.b : b.b;
            const auto known = w - (wild && rhs ? c.unknown : 0);
            equal = std::max(eps, power(density, c.ones) * power(1 - density, known - c.ones));
        } else equal = std::max(eps, power(1 - diff(a.b, b.b), w));
        if (k == op::eq || k == op::caseEq || k == op::wildcardEq) return predicate(equal, wake);
        if (k == op::ne || k == op::caseNe || k == op::wildcardNe) return predicate(1 - equal, wake);
        const bool inclusive = k == op::le || k == op::ge;
        float p = 0.5f * (1 + (inclusive ? equal : -equal));
        if (w <= 64 && (lhs || rhs) && !(lhs && rhs)) {
            const auto& c = rhs ? *rhs : *lhs;
            const bool less = (k == op::lt || k == op::le) == bool(rhs);
            const float step = std::ldexp(1.f, -int(w));
            const float below = float(c.bits) * step;
            p = less ? below + (inclusive ? step : 0) : 1 - below - (inclusive ? 0 : step);
        }
        return predicate(bounded(p), wake);
    }

    V compute(const Node& n, float& wake) {
        const auto k = n.kind;
        const auto in = operands(n);
        const auto w = width(n.out);
        const auto x = in.empty() ? 0 : in.front(), y = in.size() < 2 ? 0 : in[1];
        const auto a = values[x], b = values[y];
        const auto wx = width(x);
        switch (k) {
        case op::registerReadPort: case op::registerReadArrayPort: case op::latchReadPort:
            return read(n, wake);
        case op::constant:
            wake = 0;
            return values[n.out];
        case sim::op::edgeDetect: {
            const bool dual = n.aux == 2;
            if (!meta[x].input)
                opportunity[n.out] = literal(x) ? 0 : std::min(1.f, (dual ? 2 : 1) * std::max(0.02f, 2 * a.a));
            const float p = a.a * (dual ? 1 : 0.5f);
            return predicate(p, 1);
        }
        case op::assign:
            if (n.aux) opportunity[n.out] = event(x);
            return a;
        case op::bitNot: return word(1 - a.b, a.a, w);
        case op::logicNot: return predicate(1 - a.z, a.a);
        case op::logicAnd: case op::logicOr: case op::bitAnd: case op::bitOr: {
            const bool logic = k == op::logicAnd || k == op::logicOr;
            const bool isOr = k == op::bitOr || k == op::logicOr;
            if (n.aux) opportunity[n.out] = either(event(x), event(y));
            if (same(x, y)) return logic ? predicate(a.z, a.a) : a;
            if (opposite(x, y) && (!logic || wx == 1)) return word(isOr, 0, w);
            float u = logic ? a.z : a.b, v = logic ? b.z : b.b;
            if (isOr) { u = 1 - u; v = 1 - v; }
            const float p = literal(x) || literal(y) ? u * v : both(u, v);
            const auto limit = std::min(4u, w);
            const float change = either(a.a * nonzero(v, limit), b.a * nonzero(u, limit));
            return word(isOr ? 1 - p : p, change, w);
        }
        case op::bitXor: case op::bitXnor: {
            const bool invert = k == op::bitXnor;
            if (same(x, y) || opposite(x, y)) return word(invert != opposite(x, y), 0, w);
            const float p = diff(a.b, b.b);
            return word(invert ? 1 - p : p, w == 1 ? diff(a.a, b.a) : wake, w);
        }
        case op::eq: case op::ne: case op::caseEq: case op::caseNe:
        case op::wildcardEq: case op::wildcardNe: case op::lt: case op::gt: case op::le: case op::ge:
            return compare(k, x, y, wake);
        case op::reduceAnd: case op::reduceNand: case op::reduceOr: case op::reduceNor:
        case op::reduceXor: case op::reduceXnor: {
            float p = k == op::reduceAnd || k == op::reduceNand ? power(a.b, wx) :
                      k == op::reduceOr || k == op::reduceNor ? a.z : 0.5f * (1 - power(1 - 2 * a.b, wx));
            if (k == op::reduceNand || k == op::reduceNor || k == op::reduceXnor) p = 1 - p;
            return predicate(p, a.a);
        }
        case op::mux: {
            if (same(y, in[2])) return b;
            const auto c = values[in[2]];
            auto mix = [&](float t, float f) { return a.z * t + (1 - a.z) * f; };
            const float sel = a.a * nonzero(diff(b.b, c.b), std::min(w, 16u));
            return {mix(b.b, c.b), mix(b.z, c.z), either(a.z * b.a, (1 - a.z) * c.a, sel),
                    either(a.z * b.cell, (1 - a.z) * c.cell, sel)};
        }
        case op::add: case op::sub: case op::mul: case op::div: case op::mod: {
            if (k == op::sub && same(x, y)) return word(0, 0, w);
            if ((k == op::add || k == op::sub) && !b.z) return a;
            if (k == op::add && !a.z) return b;
            if (k == op::mul) {
                if (!a.z || !b.z) return word(0, 0, w);
                if (literal(x) && wx <= 64 && literal(x)->bits == 1) return b;
                if (literal(y) && width(y) <= 64 && literal(y)->bits == 1) return a;
                const float z = std::min({nonzero(0.5f, w), a.z, b.z});
                return {std::min(0.5f, z), z, wake, wake};
            }
            return word(0.5f, wake, w);
        }
        case op::sliceStatic: return word(a.b, a.a * std::min(1.f, 4.f * w / wx), w);
        case op::sliceDynamic: case op::shl: case op::lShr: case op::aShr:
            return word(a.b, either(a.a, b.a * a.z), w);
        case op::concat: case sim::op::bitpack: case op::arrayCreate: {
            float bits = 0, cells = 0;
            Union z;
            for (auto v : in) {
                bits += width(v) * values[v].b;
                cells += values[v].cell;
                z.add(values[v].z);
            }
            return {bits / w, z.value(), wake, in.empty() ? wake : cells / in.size()};
        }
        case op::replicate: return a;
        case sim::op::oneHotMux: {
            V r{0, 0, 0, 0};
            const float q = a.z / (in.size() - 1);
            for (auto v : in.subspan(1)) {
                r.b += q * values[v].b;
                r.z += q * values[v].z;
                r.a += q * values[v].a;
            }
            r.cell = r.a = either(a.a, r.a);
            return r;
        }
        case sim::op::popcount: {
            const auto expected = wx * a.b;
            const float bits = std::bit_width(uint32_t(std::ceil(expected)));
            return {0.5f * bits / w, a.z, 0.75f * a.a};
        }
        case sim::op::ctz: case sim::op::clz: {
            const float empty = power(1 - a.b, wx);
            float density = 0, tail = 1;
            for (uint32_t j = 0; j < std::min(wx, 16u); ++j) {
                density += tail * a.b * std::popcount(j);
                tail *= 1 - a.b;
            }
            density += (tail - empty) * std::popcount(std::min(wx, 16u));
            return {density / w + empty * b.b, 1 - a.b - empty * (1 - b.z), either(0.6f * a.a, empty * b.a)};
        }
        case op::sliceArray: {
            const float r = std::min(a.a, n.aux * a.cell);
            const float index = changes(in.subspan(1));
            return {a.b, nonzero(a.b, w), either(r, index * a.z), a.cell};
        }
        case op::combArrayUpdate: return update(n, a);
        default: return word(0.5f, 0.25f, w);
        }
    }

    void sanitize(V& v, uint32_t w) {
        if (!std::isfinite(v.b) || !std::isfinite(v.z) || !std::isfinite(v.a) || !std::isfinite(v.cell)) {
            ++features.sanitized;
            v = word(0.5f, 0.25f, w);
        }
        // Exact Boolean identities have zero switching, even with nonzero wake.
        v.b = v.a == 0 ? bounded(v.b) : std::clamp(v.b, eps, 1 - eps);
        v.z = w == 1 ? v.b : std::clamp(v.z, v.b, std::min(1.f, w * v.b));
        v.a = std::clamp(v.a, 0.f, std::min({1.f, 2 * v.z, 2 * w * (1 - v.b)}));
        v.cell = std::clamp(v.cell, 0.f, v.a);
    }

    template<bool final>
    void sweep() {
        for (const auto& [v, prior] : priors) values[v] = prior;
        for (const auto& n : nodes) {
            float wake;
            if (n.effect != Effect::Pure) {
                const float f = event(fire[n.id]), enable = values[args[n.first]].z;
                if (n.effect == Effect::Writer) wake = write(n, f, enable, final);
                else {
                    wake = f * (n.kind == sim::op::systemTask ? 0.08f + 0.92f * enable : 0.03f + 0.97f * enable);
                    if (n.out) values[n.out] = word(0.5f, 0.25f, width(n.out));
                }
                if constexpr (final) model.enableQ[n.id] = quantize(enable);
            } else {
                wake = changes(operands(n));
                if (n.out) {
                    V r = compute(n, wake);
                    sanitize(r, width(n.out));
                    values[n.out] = r;
                }
            }
            if constexpr (final) {
                if (!std::isfinite(wake)) { ++features.sanitized; wake = 0.25f; }
                demand[n.id] = bounded(wake);
            }
        }
    }

    void attenuate(const Schedule& schedule) {
        // -1 is unreachable, [0,1] is maximum terminal enable and 2 marks
        // functional use. Max propagation preserves any shared functional path.
        std::vector<float> reach(values.size(), -1);
        for (auto v : schedule.cones.visible) reach[v.index] = 2;
        for (const auto& n : std::views::reverse(nodes)) {
            float use = n.out ? reach[n.out] : -1;
            if (n.effect == Effect::Writer || n.kind == sim::op::dpicCall) use = 2;
            else if (n.kind == sim::op::systemTask) use = values[args[n.first]].z;
            if (use < 0) continue;
            if (use < 0.05f) demand[n.id] *= 0.75f;
            for (auto v : operands(n)) reach[v] = std::max(reach[v], use);
            if (fire[n.id]) reach[fire[n.id]] = std::max(reach[fire[n.id]], use);
        }
    }

    void publish(const Schedule& schedule) {
        // Sanitize even unscheduled sources before exporting any diagnostics.
        for (uint32_t i = 1; i < values.size(); ++i)
            if (width(i)) sanitize(values[i], width(i));
        for (auto& s : states) {
            if (!std::isfinite(s.any)) { ++features.sanitized; s.any = 0.1f; }
            model.stateToggleQ[s.decl] = quantize(s.any);
        }
        if (tasks) attenuate(schedule);
        std::vector<uint32_t> hist(65536);
        double total = 0;
        for (auto op : schedule.units) {
            const auto i = op.index;
            const double wake = std::clamp(0.02 + 0.98 * demand[i], 0.02, 1.0);
            model.wakeQ[i] = std::lround(wake * 65535);
            model.liveQ[i] = std::max(1L, std::lround(model.bodyQ[i] * wake));
            total += wake;
            ++hist[model.wakeQ[i]];
        }
        const auto count = schedule.units.size();
        auto quantile = [&](unsigned percent) {
            std::size_t rank = (count - 1) * percent / 100;
            for (uint32_t i = 0; i < hist.size(); ++i) {
                if (rank < hist[i]) return i / 65535.0;
                rank -= hist[i];
            }
            return 1.0;
        };
        if (count) {
            features.wakeMean = total / count;
            features.wakeP10 = quantile(10);
            features.wakeP50 = quantile(50);
            features.wakeP90 = quantile(90);
        }
        model.activityEnabled = true;
    }

public:
    Activity(StaticPredefModel& m, StaticCutFeatures& f) : model(m), features(f) {}

    void run(const core::Graph& graph, const Schedule& schedule, std::size_t size,
             std::vector<StaticValue>* observations) {
        const auto all = graph.values();
        const auto count = all.empty() ? 1 : std::size_t(std::ranges::max(all, {}, &ValueId::index).index) + 1;
        meta.resize(count);
        meta[0].width = 1;
        values.resize(count);
        opportunity.assign(count, -1);
        fire.resize(size);
        demand.resize(size);
        producer.assign(count, none);
        stateIndex.assign(size, none);
        nodes.reserve(schedule.units.size() + schedule.cones.event.size());
        args.reserve(2 * schedule.units.size());
        for (auto id : schedule.cones.event) decode(graph, id);
        for (auto id : schedule.units) decode(graph, id);
        // Producer and declaration maps are only needed for decode.
        StaticIndices{}.swap(producer);
        StaticIndices{}.swap(stateIndex);
        detectors();
        // Jacobi update: no writer may change another read's prior in
        // the same sweep. Publish wake only after the fourth state update.
        for (int i = 0; i < 4; ++i) {
            sweep<false>();
            feedback();
        }
        sweep<true>();
        publish(schedule);
        if (observations) *observations = std::move(values);
    }
};
} // namespace

void evaluateStaticActivity(const core::Graph& graph, const Schedule& schedule, std::size_t size,
                            StaticCutFeatures& features, StaticPredefModel& model,
                            std::vector<StaticValue>* observations) {
    const auto start = std::chrono::steady_clock::now();
    Activity(model, features).run(graph, schedule, size, observations);
    features.activityMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
}
} // namespace wolvrix::lib::transform::partition
