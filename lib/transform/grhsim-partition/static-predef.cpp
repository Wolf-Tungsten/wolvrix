#include "static-predef.hpp"
#include "../repcut-placement.hpp"

#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim-guide/size.hpp"

#include <algorithm>
#include <bit>
#include <stdexcept>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cinttypes>
#include <numeric>

namespace wolvrix::lib::transform::partition {
using core::OperationId;
namespace grh = dialect::grh;
namespace sim = dialect::grhsim;
namespace {
using Clock = std::chrono::steady_clock;
constexpr uint32_t none = UINT32_MAX;

uint32_t ticksQ(double ticks) noexcept {
    return static_cast<uint32_t>(std::llround(256.0 * ticks));
}
} // namespace

double StaticPredefModel::bodyTicks(OperationId op) const noexcept {
    return op.index < bodyQ.size() ? bodyQ[op.index] / 256.0 : 1.0;
}
double StaticPredefModel::liveTicks(OperationId op) const noexcept {
    return op.index < liveQ.size() ? liveQ[op.index] / 256.0 : 1.0;
}
double StaticPredefModel::wakeProb(OperationId op) const noexcept {
    return op.index < wakeQ.size() ? wakeQ[op.index] / 65535.0 : 1.0;
}
double StaticPredefModel::enableProb(OperationId op) const noexcept {
    return op.index < enableQ.size() ? enableQ[op.index] / 65535.0 : 1.0;
}
double StaticPredefModel::stateToggleRate(OperationId op) const noexcept {
    return op.index < stateToggleQ.size() ? stateToggleQ[op.index] / 65535.0 : 0.10;
}
uint32_t StaticPredefModel::writerCount(OperationId op) const noexcept {
    return op.index < stateWriters.size() ? std::max(1u, stateWriters[op.index]) : 1u;
}

uint64_t StaticPredefModel::clusterLiveTicks(std::span<const OperationId> members) const noexcept {
    double body = 0, live = 0, peak = 0;
    for (auto op : members) {
        body += bodyTicks(op);
        if (activityEnabled) {
            live += liveTicks(op);
            peak = std::max(peak, wakeProb(op));
        }
    }
    return 4 + std::llround(activityEnabled ? 0.8 * live + 0.2 * body * peak : body);
}

void StaticPredefModel::reserveOps(std::size_t count) {
    bodyQ.reserve(count);
    liveQ.reserve(count);
    wakeQ.reserve(count);
    enableQ.reserve(count);
    stateToggleQ.reserve(count);
    stateWriters.reserve(count);
}

void StaticPredefModel::inherit(OperationId original, OperationId clone) {
    auto copy = [&](auto& values, auto fallback) {
        if (clone.index >= values.size()) values.resize(std::size_t(clone.index) + 1, fallback);
        values[clone.index] = original.index < values.size() ? values[original.index] : fallback;
    };
    copy(bodyQ, 256u);
    copy(liveQ, 256u);
    copy(wakeQ, uint16_t{65535});
    copy(enableQ, uint16_t{65535});
    copy(stateToggleQ, uint16_t{6554});
    copy(stateWriters, 1u);
}

uint64_t storageBytesOf(const core::LogicalType& lt) noexcept {
    if (lt.kind == core::ValueType::Real) return 8u;
    if (lt.kind == core::ValueType::String) return 32u;
    auto uintBytes = [](int64_t w) noexcept -> uint64_t {
        if (w <= 8) return 1u;
        if (w <= 16) return 2u;
        if (w <= 32) return 4u;
        if (w <= 64) return 8u;
        return static_cast<uint64_t>((w + 63) / 64) * 8u;
    };
    if (!lt.shape.empty()) {
        const int64_t lw = std::max<int64_t>(1, lt.leafWidth());
        const uint64_t elems = static_cast<uint64_t>(std::max<int64_t>(1, lt.width / lw));
        return elems * uintBytes(lw);
    }
    return uintBytes(lt.width);
}

StaticStatePrice priceStaticState(const core::LogicalType& type, uint32_t writers,
                                  double toggleRate, bool provenImmutable) noexcept {
    StaticStatePrice price;
    price.isArray = !type.shape.empty();
    price.bytes = storageBytesOf(type);
    if (price.isArray) price.elements = std::max<int64_t>(1, type.width / type.leafWidth());
    price.leafBytes = price.bytes / price.elements;
    const double b = double(price.bytes), ports = std::max(1u, writers);
    const double rate = provenImmutable ? 0 : std::max(1.0 / 1024, toggleRate);
    const double commit = price.isArray
        ? 24 + 0.5 * ports + rate * (64 + 0.55 * std::min(b, 4096.0) + 1.5 * ports)
        : 2 + rate * (12 + 0.5 * std::min(b, 64.0));
    price.p2Q = ticksQ(std::min(8192.0, commit));
    price.p3Q = ticksQ(std::min(8192.0, 1.5 + b / 1024 + rate * (12 + b / 16)));
    if (price.isArray) {
        price.locQ = ticksQ(2 * std::log2(1.0 + (price.bytes + 63) / 64) + 0.25 * std::min(ports, 128.0));
        price.noNewExport = writers >= 128 || price.bytes >= 8192;
    }
    return price;
}

StaticCutFeatures buildStaticFeatures(const core::Graph& graph, const Schedule& schedule,
                                      std::size_t size, StaticPredefModel& model) {
    const auto start = Clock::now();
    StaticCutFeatures f;
    f.wideQ.resize(size);
    f.opCodeUnits.resize(size);
    f.opLimbHeavy.resize(size);
    f.opIndexed.resize(size);
    f.depthQ.resize(size);
    f.liveDepthQ.resize(size);
    model.activityEnabled = false;
    model.bodyQ.assign(size, 256);
    model.wakeQ.assign(size, 65535);
    model.enableQ.assign(size, 65535);
    model.stateToggleQ.assign(size, 6554);
    model.stateWriters.assign(size, 0);
    auto leaf = [&](core::ValueId value) -> uint32_t {
        if (graph.valueType(value) != core::ValueType::Logic) return 1;
        return graph.valueShape(value).empty() ? graph.valueWidth(value) : graph.valueLogicalType(value).leafWidth();
    };
    for (auto op : schedule.units) {
        const auto i = op.index;
        const auto kind = graph.opKind(op);
        const auto args = graph.opOperands(op);
        const auto res = graph.opResults(op);
        const auto cost = guide::estimateZen4OpCost(graph, op);
        double t = std::isfinite(cost.bodyTicks) && cost.bodyTicks > 0 ? cost.bodyTicks : 1;
        if ((kind == grh::op::mul || kind == grh::op::div || kind == grh::op::mod) && cost.limbCount > 16)
            t *= 16.0 / cost.limbCount;

        uint64_t bytes = 0;
        if (isWrite(kind)) {
            const auto decl = stateDeclaration(graph, op);
            const auto count = ++model.stateWriters[decl.index];
            if (count > 1)
                model.stateToggleQ[decl.index] = static_cast<uint16_t>(
                    std::llround(65535 * std::min(0.35, 0.10 + 0.025 * std::log2(double(count)))));
            if (kind == sim::op::registerFillPort) {
                bytes = storageBytesOf(grh::stateLogicalType(graph, decl));
                t = std::max(t, std::min(2048.0, 4 + bytes / 32.0));
            }
        } else if (!res.empty() && (kind == grh::op::arrayCreate ||
                   ((kind == grh::op::assign || kind == grh::op::combArrayUpdate) &&
                    !graph.valueShape(res.front()).empty()))) {
            bytes = storageBytesOf(graph.valueLogicalType(res.front()));
            const auto floor = kind == grh::op::combArrayUpdate ? 2 + bytes / 64.0 : bytes / 32.0;
            t = std::max(t, std::min(1024.0, floor));
        }

        const bool read = kind == grh::op::sliceArray || kind == grh::op::registerReadArrayPort;
        const bool write = kind == sim::op::registerWriteArrayPort || kind == sim::op::registerWriteArrayMaskPort;
        uint32_t width = 1;
        if (write) {
            if (auto pos = sim::writerDataOperandIndex(kind, args.size()))
                width = std::max(1, graph.valueWidth(args[*pos]));
        } else {
            for (auto v : res) width = std::max(width, leaf(v));
            if (!read) for (auto v : args) width = std::max(width, leaf(v));
        }
        const auto n = std::min(64u, (width + 63) / 64);
        const auto body = ticksQ(std::clamp(t, 0.0625, 4096.0));
        model.bodyQ[i] = body;
        f.wideQ[i] = (body * std::min(12u, n - 1) + 2) / 4 + 256 * std::min<uint64_t>(256, bytes / 64);
        f.opLimbHeavy[i] = n > 1;
        f.opIndexed[i] = read || write || kind == grh::op::combArrayUpdate;
        const bool task = kind == sim::op::systemTask || kind == grh::op::systemTask;
        f.opCodeUnits[i] = 1 + std::min<std::size_t>(args.size(), task ? 2 : 32)
                         + 2 * std::min(16u, n - 1) + 4 * f.opIndexed[i];
    }
    model.liveQ = model.bodyQ;
    f.featureMs = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    return f;
}

void evaluateStaticActivity(const core::Graph&, const Schedule&, std::size_t,
                            StaticCutFeatures&, StaticPredefModel& model) {
    // TODO(L2): replace the unit-wake prior initialized by buildStaticFeatures.
    model.activityEnabled = false;
}

void StaticPlacement::accumulate(const StaticPredefModel& model, uint32_t i, std::span<const uint32_t> dst) {
    auto share = [&](uint32_t w, std::size_t j) {
        return w / dst.size() + (j < w % dst.size());
    };
    for (std::size_t j = 0; j < dst.size(); ++j) {
        auto& v = vertices[dst[j]];
        v.body += share(model.bodyQ[i], j);
        v.live += share(model.liveQ[i], j);
        v.wide += share(features.wideQ[i], j);
        v.count += share(1, j);
        v.code += share(features.opCodeUnits[i], j);
        v.heavy += share(features.opLimbHeavy[i], j);
        v.indexed += share(features.opIndexed[i], j);
        if (dst.size() == 1) v.privateQ += model.bodyQ[i];
    }
}

void StaticPlacement::detectMega(uint32_t p, bool activity) {
    double rc = 0, ra = 0, rp = 0, ru = 0, rd = 1, rz = 1;
    for (auto& v : vertices) {
        v.pressure = std::max({v.count / 4096.0, v.code / 16384.0, v.heavy / 512.0, v.indexed / 512.0});
        rc += v.body;
        ra += v.live;
        rp += v.privateQ;
        ru += v.wide;
        rd = std::max(rd, double(v.depth));
        rz = std::max(rz, v.pressure);
    }
    for (auto ref : {&rc, &ra, &rp, &ru}) *ref = std::max(1.0, *ref / p);

    std::vector<double> scores;
    for (auto& v : vertices) {
        v.score = 0.30 * v.body / rc + 0.20 * v.privateQ / rp + 0.20 * v.depth / rd +
                  0.15 * v.wide / ru + 0.15 * v.pressure / rz;
        if (activity) v.score = 0.70 * v.score + 0.30 * v.live / ra;
        if (v.score > 0) scores.push_back(v.score);
    }
    if (scores.empty()) return;
    auto mid = scores.begin() + scores.size() / 2;
    std::nth_element(scores.begin(), mid, scores.end());
    const double median = scores.size() % 2 ? *mid : (*mid + *std::max_element(scores.begin(), mid)) / 2;
    StaticIndices candidates;
    for (uint32_t i = 0; i < vertices.size(); ++i) {
        const auto& v = vertices[i];
        if (v.body && (v.body >= 0.02 * rc || v.privateQ >= 0.02 * rp ||
                       v.depth >= 0.25 * rd || v.pressure >= 0.5) &&
            (v.score >= 2 * median || v.pressure >= 1))
            candidates.push_back(i);
    }
    const auto rank = [&](auto field) {
        return [&, field](uint32_t a, uint32_t b) {
            const auto x = vertices[a].*field, y = vertices[b].*field;
            return x != y ? x > y : a < b;
        };
    };
    auto take = [&](auto field, uint32_t n) {
        const auto end = candidates.begin() + std::min<std::size_t>(n, candidates.size());
        std::partial_sort(candidates.begin(), end, candidates.end(), rank(field));
        mega.insert(mega.end(), candidates.begin(), end);
    };
    take(&StaticVertex::score, 2 * p);
    take(&StaticVertex::privateQ, p);
    take(&StaticVertex::wide, p);
    take(&StaticVertex::depth, p);
    take(&StaticVertex::pressure, p);
    std::sort(mega.begin(), mega.end(), rank(&StaticVertex::score));
    mega.erase(std::unique(mega.begin(), mega.end()), mega.end());
    if (mega.size() > 4 * p) mega.resize(4 * p);
    for (auto v : mega) vertices[v].mega = vertices[v].score / vertices[mega.front()].score;
}

// Represent a demand set as a shared union tree. Chains carry a single token,
// and accepted subtrees never have to be walked again for another declaration.
void StaticPlacement::admitGiants(const Schedule& schedule, uint32_t p, const StaticIndices& body,
                                  const std::vector<StaticIndices>& inputs, const StaticIndices& vertex,
                                  const std::vector<std::pair<uint32_t, uint32_t>>& outputs,
                                  const std::vector<std::pair<uint64_t, uint32_t>>& declarations,
                                  const StaticIndices& state, StaticIndices& parent, std::vector<uint8_t>& protect) {
    giants = declarations.size();
    const auto n = static_cast<uint32_t>(parent.size());
    StaticIndices demand(body.size(), none), arcs(body.size());
    std::vector<std::pair<uint32_t, uint32_t>> joins;
    auto merge = [&](uint32_t& token, uint32_t other) {
        if (token == none) token = other;
        else if (token != other) {
            joins.emplace_back(token, other);
            token = n + static_cast<uint32_t>(joins.size() - 1);
        }
    };
    auto consume = [&](uint32_t i, uint32_t token) {
        if (vertex[i] == none) {
            ++arcs[i];
            merge(demand[i], token);
        }
    };
    for (auto [v, i] : outputs) consume(i, v);
    StaticIndices giantRoots(n, none);
    for (auto [bits, decl] : declarations) giantRoots[state[decl]] = state[decl];
    for (auto it = schedule.units.rbegin(); it != schedule.units.rend(); ++it) {
        const auto i = it->index;
        if (vertex[i] != none) demand[i] = vertex[i];
        if (demand[i] == none) continue;
        const auto decl = readState[i];
        if (decl != none && state[decl] != none && giantRoots[state[decl]] != none)
            merge(giantRoots[state[decl]], demand[i]);
        for (auto d : inputs[i]) consume(d, demand[i]);
    }

    // Divide remaining mass by remaining arcs, assigning the remainder first.
    std::vector<uint64_t> mass(body.size()), pre(n);
    auto take = [&](uint32_t i) -> uint64_t {
        if (!arcs[i]) return 0;
        const auto w = (mass[i] + arcs[i] - 1) / arcs[i];
        mass[i] -= w;
        --arcs[i];
        return w;
    };
    for (auto op : schedule.units) {
        const auto i = op.index;
        if (demand[i] == none) continue;
        mass[i] = body[i];
        for (auto d : inputs[i]) mass[i] += take(d);
        if (vertex[i] != none) pre[vertex[i]] += mass[i];
    }
    for (auto [v, i] : outputs) pre[v] += take(i);

    // Incremental trial DSU. In the all-admitted case this is one traversal.
    // Union by size permits cheap rollback without logging path compression.
    StaticIndices rep(n), sizes(n, 1), minimum(n);
    std::iota(rep.begin(), rep.end(), 0u);
    minimum = rep;
    auto find = [&](uint32_t a) {
        while (rep[a] != a) a = rep[a];
        return a;
    };
    auto unite = [&](uint32_t a, uint32_t b) {
        if (sizes[a] < sizes[b]) std::swap(a, b);
        rep[b] = a;
        sizes[a] += sizes[b];
        minimum[a] = std::min(minimum[a], minimum[b]);
        pre[a] += pre[b];
        return b;
    };
    const double scale = double(p) / std::max<uint64_t>(1, std::accumulate(pre.begin(), pre.end(), uint64_t{}));
    const double g = scale * *std::max_element(pre.begin(), pre.end());
    for (uint32_t v = 0; v < n; ++v) {
        const auto a = find(v), b = find(parent[v]);
        if (a != b) unite(a, b);
    }
    gamma = scale * *std::max_element(pre.begin(), pre.end());
    const double limit = std::max(1.05 * gamma, 0.85 + std::min(0.15, g));
    StaticIndices cached(joins.size(), none), stack, fresh;
    std::vector<std::pair<uint32_t, uint32_t>> undo;
    for (auto [bits, decl] : declarations) {
        const auto owner = state[decl];
        stack.assign(1, giantRoots[owner]);
        fresh.clear();
        undo.clear();
        bool ok = true;
        while (!stack.empty()) {
            auto v = stack.back();
            stack.pop_back();
            if (v >= n) {
                auto& root = cached[v - n];
                if (root == none) {
                    root = owner;
                    fresh.push_back(v - n);
                    auto [a, b] = joins[v - n];
                    stack.push_back(a);
                    stack.push_back(b);
                    continue;
                }
                v = root;
            }
            const auto a = find(owner), b = find(v);
            if (a == b) continue;
            if (scale * (pre[a] + pre[b]) > limit) {
                ok = false;
                break;
            }
            const auto oldMin = minimum[sizes[a] < sizes[b] ? b : a];
            undo.emplace_back(unite(a, b), oldMin);
        }
        if (ok) {
            ++admitted;
            protect[decl] = 1;
            gamma = std::max(gamma, scale * pre[find(owner)]);
        } else {
            for (auto j : fresh) cached[j] = none;
            for (auto it = undo.rbegin(); it != undo.rend(); ++it) {
                const auto b = it->first, a = rep[b];
                sizes[a] -= sizes[b];
                pre[a] -= pre[b];
                minimum[a] = it->second;
                rep[b] = b;
            }
        }
    }
    for (uint32_t v = 0; v < n; ++v) parent[v] = minimum[find(v)];
}

namespace {
using Ids = StaticIndices;
using Channels = std::array<uint64_t, 4>;
constexpr uint64_t bit(uint32_t c) { return uint64_t{1} << c; }

struct Traffic {
    uint64_t exports = 0, bits = 0, bytes = 0, p2 = 0, p3 = 0;
    bool operator==(const Traffic&) const = default;
};
struct Island {
    Channels work{};
    uint64_t active = 0, roots = 0;
    uint64_t p2 = 0, p3 = 0, exportBytes = 0, readBytes = 0;
    double mass = 0, squares = 0;
    bool operator==(const Island&) const = default;
};
struct DepthBins {
    std::array<uint32_t, 64> count{};
    uint64_t mask = 0;
    void update(uint32_t bin, bool add) {
        if (add) {
            if (!count[bin]++) mask |= bit(bin);
        } else if (!--count[bin]) mask &= ~bit(bin);
    }
    double depth(double max) const {
        return mask ? (63 - std::countl_zero(mask)) * (max / 63.0) : 0;
    }
    bool operator==(const DepthBins&) const = default;
};
struct StateUndo {
    uint32_t sid, owner;
    uint64_t remote;
};
struct Budget {
    std::size_t trials, visits;
    uint32_t cap;
};
constexpr Budget budgets[] = {{768, 4000000, 250000}, {512, 1500000, 32768}, {4096, 2000000, 32768},
                              {512, 1000000, 32768}, {1024, 1500000, 32768}};

class StaticRefiner {
    StaticClosureView view;
    const detail::HyperGraph& graph;
    const StaticPlacement& data;
    const StaticPredefModel& model;
    const uint32_t p, lanes;
    const bool activity;
    StaticRefineStats stats;
    std::vector<Island> islands, backup;
    std::vector<std::array<DepthBins, 2>> bins;
    std::vector<std::array<uint8_t, 2>> rootBin;
    std::array<double, 2> maxDepth{1, 1};
    std::array<double, 4> mean{};
    double megaNorm = 0;
    Traffic traffic;
    std::vector<Ids> owned, incident;
    std::vector<uint8_t> pins; // At most 128 reader pins plus the owner.
    std::vector<uint64_t> pinMask;
    Ids depthWeight, readerRefs, owner, stamp, stack;
    std::vector<uint64_t> readerMask, opUndo;
    std::vector<StateUndo> touched;
    uint32_t epoch = 0;
    std::size_t phase = 0;
    Budget remaining{};

    uint64_t remote(uint32_t s) const { return readerMask[s] & ~bit(owner[s]); }

    void touch(uint32_t s) {
        if (stamp[s] == epoch) return;
        stamp[s] = epoch;
        touched.push_back({s, owner[s], remote(s)});
    }

    void reader(uint32_t s, uint32_t c, bool add) {
        auto& count = readerRefs[std::size_t(s) * p + c];
        if (add ? count++ == 0 : --count == 0) readerMask[s] ^= bit(c);
    }

    void transfer(uint32_t s, uint32_t from, uint64_t mask, bool add) {
        if (!mask) return;
        const auto& info = data.states[s];
        auto adjust = [add](uint64_t& x, uint64_t delta) { if (add) x += delta; else x -= delta; };
        const auto n = std::popcount(mask);
        adjust(traffic.exports, 1);
        adjust(traffic.bits, n * info.bits);
        adjust(traffic.bytes, n * info.bytes);
        adjust(traffic.p2, info.p2Q);
        adjust(traffic.p3, uint64_t(n) * info.p3Q);
        adjust(islands[from].p2, info.p2Q);
        adjust(islands[from].exportBytes, info.bytes);
        for (; mask; mask &= mask - 1) {
            auto& dst = islands[std::countr_zero(mask)];
            adjust(dst.p3, info.p3Q);
            adjust(dst.readBytes, info.bytes);
        }
    }

    void root(uint32_t v, uint32_t c, bool add) {
        auto& island = islands[c];
        if (add) ++island.roots;
        else --island.roots;
        const double m = data.vertices[v].mega;
        island.mass += add ? m : -m;
        island.squares += add ? m * m : -m * m;
        bins[c][0].update(rootBin[v][0], add);
        if (activity) bins[c][1].update(rootBin[v][1], add);
    }

    void account(uint32_t i, uint32_t c, bool add) {
        auto& island = islands[c];
        const auto body = model.bodyQ[i];
        auto adjust = [add](uint64_t& x, uint32_t delta) { if (add) x += delta; else x -= delta; };
        adjust(island.active, 1);
        adjust(island.work[0], body);
        if (activity) adjust(island.work[1], model.liveQ[i]);
        adjust(island.work[2], body + data.features.wideQ[i]);
        adjust(island.work[3], depthWeight[i]);
    }

    double effective(uint32_t c, uint32_t k) const {
        const auto d = k == 1 && activity ? 1 : 0;
        const double w = islands[c].work[k];
        return (w + 0.2 * std::max(0.0, lanes * bins[c][d].depth(maxDepth[d]) - w)) / mean[k];
    }

    StaticMetrics measure() const {
        StaticMetrics m;
        m.exports = traffic.exports;
        m.bits = traffic.bits;
        m.bytes = traffic.bytes;
        m.p2 = traffic.p2;
        m.p3 = traffic.p3;
        const std::array<double, 4> pi = activity ? std::array{0.25, 0.45, 0.15, 0.15}
                                                  : std::array{0.60, 0.0, 0.20, 0.20};
        double variance = 0;
        for (uint32_t c = 0; c < p; ++c) {
            const auto& a = islands[c];
            m.active += a.active;
            m.work += a.work[0];
            m.peak2 = std::max(m.peak2, a.p2);
            m.peak3 = std::max(m.peak3, a.p3);
            m.exportBytes = std::max(m.exportBytes, a.exportBytes);
            m.readBytes = std::max(m.readBytes, a.readBytes);
            m.maxMega = std::max(m.maxMega, a.mass);
            m.collision += a.mass * a.mass - a.squares;
            m.cp = std::max(m.cp, bins[c][0].depth(maxDepth[0]));
            for (uint32_t k = 0; k < 4; ++k) {
                if (!pi[k]) continue;
                m.skew[k] = std::max(m.skew[k], a.work[k] / mean[k]);
                const double z = effective(c, k);
                m.peak[k] = std::max(m.peak[k], z);
                if (z > 1) variance += pi[k] * (z - 1) * (z - 1);
            }
        }
        m.collision /= megaNorm;
        std::array<uint32_t, 4> order{0, 1, 2, 3};
        std::sort(order.begin(), order.end(), [&](auto a, auto b) {
            return m.peak[a] != m.peak[b] ? m.peak[a] > m.peak[b] : a < b;
        });
        double weighted = 0, tail = 0, left = 0.5;
        for (auto k : order) {
            weighted += pi[k] * m.peak[k];
            const double portion = std::min(left, pi[k]);
            tail += portion * m.peak[k];
            left -= portion;
        }
        const auto& base = stats.initial;
        auto norm = [](uint64_t a, uint64_t b, uint64_t floor = 1) {
            return (double(a) - double(b)) / std::max(b, floor);
        };
        const double j2 = 0.45 * norm(m.p2, base.p2) + 0.50 * norm(m.peak2, base.peak2)
                        + 0.05 * norm(m.exportBytes, base.exportBytes, 64);
        const double j3 = 0.45 * norm(m.p3, base.p3) + 0.50 * norm(m.peak3, base.peak3)
                        + 0.05 * norm(m.readBytes, base.readBytes, 64);
        const double rep = 0.5 * (norm(m.active, base.active) + norm(m.work, base.work));
        m.objective = 0.60 * weighted + 0.50 * tail + 0.15 * variance / p + 0.06 * m.collision
                    + 0.06 * j2 + 0.14 * j3 + 0.10 * rep + 0.04 * norm(m.bytes, base.bytes, 4096);
        return m;
    }

    bool improves(const StaticMetrics& m) {
        const auto& b = stats.initial;
        if (m.active > b.active + b.active * 35 / 1000 || m.work > b.work + b.work / 25 ||
            m.skew[0] > std::max(1.12, b.peak[0]) || (activity && m.skew[1] > std::max(1.10, b.peak[1])))
            ++stats.ops;
        else if (m.exports > b.exports + b.exports * 6 / 100) ++stats.exp;
        else if (m.bits > b.bits + b.bits / 100 * 12 + b.bits % 100 * 12 / 100) ++stats.bits;
        else if (m.bytes > b.bytes + b.bytes / 10) ++stats.bytes;
        else if (m.objective >= stats.final.objective - 1e-7) ++stats.obj;
        else return true;
        return false;
    }

    // Log every immediate reference, including those that do not flip membership.
    // A flip also determines the inverse reader update, so no second op log is needed.
    bool update(uint32_t v, uint32_t c, bool add, uint32_t cap) {
        if (view.roots[v].size() > cap - opUndo.size()) return false;
        stack = view.roots[v];
        auto& refs = view.refs[c];
        while (!stack.empty()) {
            const auto i = stack.back();
            stack.pop_back();
            const bool flip = add ? refs[i]++ == 0 : --refs[i] == 0;
            opUndo.push_back((uint64_t(i) << 8) | (uint64_t(c) << 2) | (uint64_t(flip) << 1) | add);
            if (!flip) continue;
            view.members[i] ^= bit(c);
            if (add) view.load[c] += view.cost[i];
            else view.load[c] -= view.cost[i];
            account(i, c, add);
            if (auto s = data.readState[i]; s != none) {
                touch(s);
                reader(s, c, add);
            }
            const auto& in = view.inputs[i];
            if (stack.size() + in.size() > cap - opUndo.size()) return false;
            stack.insert(stack.end(), in.begin(), in.end());
        }
        return true;
    }

    bool tryTransaction(std::span<const StaticMove> moves, uint32_t cap) {
        ++stats.trials;
        if (moves.empty()) return false;
        std::array<int, 64> delta{};
        for (std::size_t j = 0; j < moves.size(); ++j) {
            const auto [v, to] = moves[j];
            if (v >= view.part.size() || to >= p || data.vertices[v].pinned || view.part[v] == to) {
                ++stats.pin;
                return false;
            }
            for (std::size_t i = 0; i < j; ++i) if (moves[i].vertex == v) return false;
            --delta[view.part[v]];
            ++delta[to];
        }
        for (uint32_t c = 0; c < p; ++c)
            if (delta[c] < 0 && islands[c].roots <= uint64_t(-delta[c])) {
                ++stats.pin;
                return false;
            }

        backup = islands;
        const auto oldTraffic = traffic;
        opUndo.clear();
        touched.clear();
        if (!++epoch) {
            std::fill(stamp.begin(), stamp.end(), 0);
            ++epoch;
        }
        bool complete = true;
        for (bool add : {false, true}) {
            for (auto [v, dst] : moves) {
                if (!update(v, add ? dst : view.part[v], add, cap)) {
                    complete = false;
                    break;
                }
            }
            if (!complete) break;
        }
        stats.visits += opUndo.size();
        if (!complete) ++stats.abort;
        else {
            for (auto [v, dst] : moves) {
                root(v, view.part[v], false);
                root(v, dst, true);
                for (auto s : owned[v]) {
                    touch(s);
                    owner[s] = dst;
                }
            }
            bool legal = true;
            for (auto [s, from, before] : touched) {
                const auto after = remote(s);
                const auto& info = data.states[s];
                if ((info.protectedGiant && after) ||
                    (info.noNewExport && std::popcount(after) > std::popcount(before))) {
                    ++stats.array;
                    legal = false;
                    break;
                }
                if (from != owner[s] || before != after) {
                    transfer(s, from, before, false);
                    transfer(s, owner[s], after, true);
                }
            }
            if (legal) {
                const auto m = measure();
                if (improves(m)) {
                    stats.final = m;
                    ++stats.moves[phase];
                    if (moves.size() == 2 && view.part[moves[0].vertex] == moves[1].dst &&
                        view.part[moves[1].vertex] == moves[0].dst) ++stats.swaps;
                    for (auto [v, to] : moves) {
                        for (auto e : incident[v]) {
                            const auto from = view.part[v];
                            if (!--pins[std::size_t(e) * p + from]) pinMask[e] &= ~bit(from);
                            if (!pins[std::size_t(e) * p + to]++) pinMask[e] |= bit(to);
                        }
                        view.part[v] = to;
                    }
                    return true;
                }
            }
            for (auto [v, dst] : moves) {
                root(v, dst, false);
                root(v, view.part[v], true);
            }
        }
        for (auto it = opUndo.rbegin(); it != opUndo.rend(); ++it) {
            const uint32_t i = *it >> 8, c = (*it >> 2) & 63;
            const bool add = *it & 1;
            if (add) --view.refs[c][i];
            else ++view.refs[c][i];
            if (*it & 2) {
                view.members[i] ^= bit(c);
                if (add) view.load[c] -= view.cost[i];
                else view.load[c] += view.cost[i];
                if (auto s = data.readState[i]; s != none) reader(s, c, !add);
            }
        }
        for (auto entry : touched) owner[entry.sid] = entry.owner;
        traffic = oldTraffic;
        islands.swap(backup);
        return false;
    }

    bool available() const { return remaining.trials && remaining.visits; }
    bool attempt(std::span<const StaticMove> moves) {
        if (!available()) return false;
        --remaining.trials;
        const auto before = stats.visits;
        const bool ok = tryTransaction(moves, std::min<std::size_t>(remaining.cap, remaining.visits));
        remaining.visits -= stats.visits - before;
        return ok;
    }
    bool single(uint32_t v, uint32_t dst) {
        const StaticMove m{v, dst};
        return attempt(std::span(&m, 1));
    }
    bool exchange(uint32_t a, uint32_t b) {
        return attempt(std::array{StaticMove{a, view.part[b]}, StaticMove{b, view.part[a]}});
    }

    uint32_t lightest(uint32_t src, uint32_t channel = 0) const {
        uint32_t best = none;
        for (uint32_t c = 0; c < p; ++c) {
            if (c == src) continue;
            auto cost = [&](uint32_t i) { return channel == 4 ? islands[i].mass : double(islands[i].work[channel]); };
            if (best == none || cost(c) < cost(best)) best = c;
        }
        return best;
    }

    uint32_t neighbor(std::span<const uint32_t> group) const {
        std::array<uint64_t, 64> gain{};
        const auto src = view.part[group.front()];
        for (auto v : group)
            for (auto e : incident[v]) {
                for (auto mask = pinMask[e] & ~bit(src); mask; mask &= mask - 1)
                    gain[std::countr_zero(mask)] += graph.edges[e].weight;
            }
        const auto it = std::max_element(gain.begin(), gain.begin() + p);
        return *it ? static_cast<uint32_t>(it - gain.begin()) : none;
    }

    double priority(uint32_t c) const {
        double peak = 0, mass = 0;
        for (auto& a : islands) mass += a.mass;
        for (uint32_t k = 0; k < 4; ++k)
            if (activity || k != 1) peak = std::max(peak, effective(c, k));
        return 0.5 * peak + 0.3 * islands[c].mass / std::max(1.0, mass / p)
             + 0.2 * bins[c][0].depth(maxDepth[0]) / maxDepth[0];
    }

    void relocateMega() {
        for (int pass = 0; pass < 2 && available(); ++pass) {
            auto order = data.mega;
            std::stable_sort(order.begin(), order.end(), [&](auto a, auto b) {
                return priority(view.part[a]) > priority(view.part[b]);
            });
            // Index by weight once per pass, then search outward from the ideal swap weight.
            using Entry = std::pair<uint64_t, uint32_t>;
            std::vector<std::vector<Entry>> byMass(p);
            for (uint32_t v = 0; v < view.part.size(); ++v)
                if (!data.vertices[v].pinned) byMass[view.part[v]].emplace_back(data.vertices[v].body, v);
            for (auto& list : byMass) std::sort(list.begin(), list.end());
            const auto before = stats.moves[phase];
            for (auto v : order) {
                if (!available()) return;
                if (data.vertices[v].pinned) continue;
                const auto src = view.part[v];
                const auto w = data.vertices[v].body;
                const std::array dest{lightest(src, activity ? 1 : 0), lightest(src, 4), neighbor(std::span(&v, 1))};
                uint64_t tried = 0;
                for (auto dst : dest) {
                    if (dst == none || (tried & bit(dst)) || !available()) continue;
                    tried |= bit(dst);
                    if (single(v, dst)) break;
                    if (w <= 0.12 * mean[0]) {
                        Ids edges;
                        for (auto e : incident[v])
                            if (graph.edges[e].nodes.size() <= 8) edges.push_back(e);
                        std::stable_sort(edges.begin(), edges.end(), [&](auto a, auto b) {
                            return graph.edges[a].weight > graph.edges[b].weight;
                        });
                        std::vector<StaticMove> moves{{v, dst}};
                        auto total = w;
                        for (auto e : edges) {
                            for (auto u : graph.edges[e].nodes) {
                                if (view.part[u] != src || data.vertices[u].pinned ||
                                    total + data.vertices[u].body > 0.12 * mean[0]) continue;
                                if (std::none_of(moves.begin(), moves.end(), [u](auto m) { return m.vertex == u; })) {
                                    moves.push_back({u, dst});
                                    total += data.vertices[u].body;
                                }
                                if (moves.size() == 16) break;
                            }
                            if (moves.size() == 16) break;
                        }
                        if (moves.size() > 1 && attempt(moves)) break;
                    }

                    const auto& list = byMass[dst];
                    const double target = double(w) - 0.5 * (double(islands[src].work[0]) - islands[dst].work[0]);
                    const auto end = std::lower_bound(list.begin(), list.end(), Entry{w, 0});
                    auto hi = std::lower_bound(list.begin(), end, target,
                        [](Entry a, double t) { return a.first < t; });
                    auto lo = hi;
                    unsigned count = 0;
                    while (count < 4 && (lo != list.begin() || hi != end) && available()) {
                        const auto u = (hi == end || (lo != list.begin() && target - (lo - 1)->first <= hi->first - target))
                            ? (--lo)->second : (hi++)->second;
                        if (view.part[u] != dst) continue;
                        ++count;
                        if (exchange(v, u)) break;
                    }
                    if (view.part[v] != src) break;
                }
            }
            if (stats.moves[phase] == before) break;
        }
    }

    void groups(bool community) {
        Ids best;
        if (community) {
            best.assign(view.part.size(), none);
            auto affinity = [&](uint32_t e) {
                return double(graph.edges[e].weight) / (graph.edges[e].nodes.size() - 1);
            };
            for (uint32_t v = 0; v < view.part.size(); ++v)
                for (auto e : incident[v])
                    if (graph.edges[e].nodes.size() <= 16 &&
                        (best[v] == none || affinity(e) > affinity(best[v]))) best[v] = e;
        }
        struct Group { double rank; uint32_t edge, src; };
        std::vector<Group> candidates;
        auto eligible = [&](uint32_t v, uint32_t e) {
            return !data.vertices[v].pinned && (!community || best[v] == e);
        };
        for (uint32_t e = 0; e < graph.edges.size(); ++e) {
            const auto& edge = graph.edges[e];
            if (edge.nodes.size() > (community ? 16u : 32u)) continue;
            std::array<uint64_t, 64> mass{};
            std::array<uint8_t, 64> count{};
            uint64_t mask = 0;
            for (auto v : edge.nodes) if (eligible(v, e)) {
                const auto c = view.part[v];
                mask |= bit(c);
                ++count[c];
                mass[c] += data.vertices[v].body;
            }
            for (; mask; mask &= mask - 1) {
                const auto c = static_cast<uint32_t>(std::countr_zero(mask));
                if (count[c] < 2 || (!community && count[c] > 16)) continue;
                candidates.push_back({community ? double(mass[c]) : double(edge.weight) / edge.nodes.size(), e, c});
            }
        }
        const auto n = std::min(candidates.size(), remaining.trials);
        std::partial_sort(candidates.begin(), candidates.begin() + n, candidates.end(), [](auto a, auto b) {
            if (a.rank != b.rank) return a.rank > b.rank;
            return a.edge == b.edge ? a.src < b.src : a.edge < b.edge;
        });
        Ids cluster;
        std::vector<StaticMove> moves;
        for (std::size_t j = 0; j < n && available(); ++j) {
            const auto [rank, e, src] = candidates[j];
            cluster.clear();
            for (auto v : graph.edges[e].nodes)
                if (view.part[v] == src && eligible(v, e)) cluster.push_back(v);
            if (cluster.size() < 2 || cluster.size() > 16) continue;
            auto dst = neighbor(cluster);
            if (dst == none) dst = lightest(src);
            moves.clear();
            for (auto v : cluster) moves.push_back({v, dst});
            attempt(moves);
        }
    }

    void balance() {
        for (int pass = 0; pass < 2 && available(); ++pass) {
            const auto before = stats.moves[phase];
            std::vector<std::vector<std::pair<double, uint32_t>>> order(p);
            Ids channel(p), sources(p);
            std::iota(sources.begin(), sources.end(), 0u);
            std::stable_sort(sources.begin(), sources.end(), [&](auto a, auto b) { return priority(a) > priority(b); });
            for (auto c : sources)
                for (uint32_t k = 1; k < 4; ++k)
                    if ((k != 1 || activity) && effective(c, k) > effective(c, channel[c])) channel[c] = k;
            for (uint32_t v = 0; v < view.part.size(); ++v) {
                const auto c = view.part[v];
                const auto& info = data.vertices[v];
                if (info.pinned || effective(c, channel[c]) <= 1.0) continue;
                uint64_t cut = 0;
                for (auto e : incident[v])
                    if (pins[std::size_t(e) * p + c] < graph.edges[e].nodes.size()) cut += graph.edges[e].weight;
                const auto k = channel[c];
                const auto primary = k == 1 ? info.live : info.body;
                const double score = primary + info.privateQ + (k == 3 ? 2 : 1) * info.depth
                                   + (k == 2 ? 2 : 1) * info.wide + cut;
                order[c].emplace_back(-score, v);
            }
            for (auto c : sources) {
                auto& list = order[c];
                const auto n = std::min<std::size_t>(256, list.size());
                std::partial_sort(list.begin(), list.begin() + n, list.end());
                for (std::size_t i = 0; i < n && available(); ++i) {
                    const auto v = list[i].second;
                    const auto dst = lightest(c, channel[c]);
                    if (single(v, dst)) continue;
                    const auto adj = neighbor(std::span(&v, 1));
                    if (adj != none && adj != dst) single(v, adj);
                }
            }
            if (before == stats.moves[phase]) return;
        }
    }

    void pullBack() {
        std::vector<std::pair<double, uint32_t>> order;
        for (uint32_t s = 0; s < data.states.size(); ++s) {
            const auto count = std::popcount(remote(s));
            if (!count) continue;
            const auto& st = data.states[s];
            order.emplace_back(-(st.p2Q + count * (st.p3Q + st.bytes / 4.0)), s);
        }
        const auto n = std::min<std::size_t>(1024, order.size());
        std::partial_sort(order.begin(), order.begin() + n, order.end());
        for (std::size_t j = 0; j < n && available(); ++j) {
            const auto s = order[j].second;
            if (!remote(s)) continue;
            const auto v = data.states[s].ownerVertex;
            const auto home = owner[s];
            auto dst = none;
            for (auto mask = remote(s); mask; mask &= mask - 1) {
                const uint32_t c = std::countr_zero(mask);
                const auto offset = std::size_t(s) * p;
                if (dst == none || readerRefs[offset + c] > readerRefs[offset + dst]) dst = c;
            }
            if (single(v, dst) || data.readersSat[s]) continue;
            std::vector<StaticMove> cluster, together;
            for (auto u : data.readers[s]) {
                if (u == v || data.vertices[u].pinned) continue;
                if (view.part[u] == dst) cluster.push_back({u, home});
                if (view.part[u] != home) together.push_back({u, home});
            }
            if (cluster.empty()) continue;
            if (cluster.size() <= 16 && attempt(cluster)) continue;
            if (exchange(v, cluster.front().vertex)) continue;
            if (data.states[s].isArray && together.size() > cluster.size() && together.size() <= 16)
                attempt(together);
        }
    }

    // Test-only differential check. Rebuild from root assignments without the journal.
    void verifyConsistency() const {
        std::vector<Ids> refs(p, Ids(view.cost.size()));
        std::vector<uint64_t> members(view.cost.size()), load(p);
        Ids work;
        for (uint32_t v = 0; v < view.part.size(); ++v) {
            const auto c = view.part[v];
            work = view.roots[v];
            for (std::size_t j = 0; j < work.size(); ++j) {
                const auto i = work[j];
                if (refs[c][i]++) continue;
                members[i] |= bit(c);
                load[c] += view.cost[i];
                work.insert(work.end(), view.inputs[i].begin(), view.inputs[i].end());
            }
        }
        if (refs != view.refs || members != view.members || load != view.load)
            throw std::logic_error("static closure differs from root traversal");
        StaticRefiner rebuilt({view.inputs, view.cost, view.roots, refs, members, load, view.part},
                              graph, data, model, lanes);
        if (readerRefs != rebuilt.readerRefs || readerMask != rebuilt.readerMask || owner != rebuilt.owner ||
            traffic != rebuilt.traffic || bins != rebuilt.bins || pins != rebuilt.pins || pinMask != rebuilt.pinMask)
            throw std::logic_error("static traffic, depth or pin mismatch");
        for (uint32_t c = 0; c < p; ++c) {
            auto a = rebuilt.islands[c];
            if (std::abs(a.mass - islands[c].mass) > 1e-10 || std::abs(a.squares - islands[c].squares) > 1e-10)
                throw std::logic_error("static mega mass mismatch");
            a.mass = islands[c].mass;
            a.squares = islands[c].squares;
            if (a != islands[c]) throw std::logic_error("static island load mismatch");
        }
    }

public:
    StaticRefiner(StaticClosureView closure, const detail::HyperGraph& h, const StaticPlacement& placement,
                  const StaticPredefModel& costs, uint32_t width)
        : view(closure), graph(h), data(placement), model(costs), p(view.load.size()), lanes(width),
          activity(model.activityEnabled), islands(p), bins(p), rootBin(view.part.size()),
          owned(view.part.size()), incident(view.part.size()), pins(graph.edges.size() * p),
          pinMask(graph.edges.size()), depthWeight(view.cost.size()), readerRefs(data.states.size() * p),
          owner(data.states.size()),
          stamp(data.states.size()), readerMask(data.states.size()) {
        for (auto& v : data.vertices) {
            maxDepth[0] = std::max(maxDepth[0], double(v.depth));
            maxDepth[1] = std::max(maxDepth[1], double(v.liveDepth));
            megaNorm += v.mega * v.mega;
        }
        megaNorm = std::max(1.0, megaNorm);
        for (uint32_t v = 0; v < view.part.size(); ++v) {
            rootBin[v][0] = std::llround(63.0 * data.vertices[v].depth / maxDepth[0]);
            rootBin[v][1] = std::llround(63.0 * data.vertices[v].liveDepth / maxDepth[1]);
            root(v, view.part[v], true);
        }
        for (uint32_t e = 0; e < graph.edges.size(); ++e)
            for (auto v : graph.edges[e].nodes) {
                incident[v].push_back(e);
                ++pins[std::size_t(e) * p + view.part[v]];
                pinMask[e] |= bit(view.part[v]);
            }
        const auto& depths = data.features.depthQ;
        const double maxD = depths.empty() ? 1 : std::max<uint64_t>(1, *std::max_element(depths.begin(), depths.end()));
        for (uint32_t i = 0; i < view.members.size(); ++i) {
            const double r = depths[i] / maxD;
            depthWeight[i] = std::llround(model.bodyQ[i] * (1 + 2 * r * r));
            for (auto mask = view.members[i]; mask; mask &= mask - 1) {
                const uint32_t c = std::countr_zero(mask);
                account(i, c, true);
                if (auto s = data.readState[i]; s != none) reader(s, c, true);
            }
        }
        for (uint32_t s = 0; s < data.states.size(); ++s) {
            const auto v = data.states[s].ownerVertex;
            owned[v].push_back(s);
            owner[s] = view.part[v];
            transfer(s, owner[s], remote(s), true);
        }
        for (uint32_t k = 0; k < 4; ++k) {
            for (const auto& island : islands) mean[k] += island.work[k];
            mean[k] = std::max(1.0, mean[k] / p);
        }
        stats.initial = measure();
        stats.final = stats.initial = measure(); // freeze traffic and replication references
    }

    StaticRefineStats run(std::span<const StaticTrial> oracle) {
        if (!oracle.empty()) {
            verifyConsistency();
            for (const auto& t : oracle) {
                tryTransaction(t.moves, t.cap);
                verifyConsistency();
            }
        } else if (p > 1 && !view.part.empty()) {
            for (phase = 0; phase < stats.moves.size(); ++phase) {
                remaining = budgets[phase];
                switch (phase) {
                case 0: relocateMega(); break;
                case 1: groups(true); break;
                case 2: balance(); break;
                case 3: groups(false); break;
                case 4: pullBack(); break;
                }
            }
#ifndef NDEBUG
            verifyConsistency();
#endif
        }
        for (auto& island : islands) stats.islandWork.push_back(island.work);
        return stats;
    }
};
} // namespace

StaticRefineStats refineStatic(StaticClosureView view, const detail::HyperGraph& h,
                               const StaticPlacement& data, const StaticPredefModel& model,
                               uint32_t lanes, std::span<const StaticTrial> oracle) {
    const auto start = Clock::now();
    auto stats = StaticRefiner(view, h, data, model, lanes).run(oracle);
    stats.refineMs = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    return stats;
}

void logStaticPlacement(const Schedule& schedule, const detail::HyperGraph& h, const StaticIndices& part,
                        const StaticPlacement& data, const StaticPredefModel& model, const HierGeometry& geometry,
                        const StaticRefineStats& stats, bool predefined) {
    const auto p = geometry.logicalIslands;
    const auto& f = data.features;
    const auto& a = stats.initial;
    const auto& b = stats.final;
    uint64_t body = 0, live = 0;
    for (auto op : schedule.units) {
        body += model.bodyQ[op.index];
        live += model.liveQ[op.index];
    }
    std::size_t pins = 0;
    for (const auto& e : h.edges) pins += e.nodes.size();
    const auto rep = [&](const auto& m) { return double(m.active) / std::max<std::size_t>(1, schedule.units.size()); };
    std::fprintf(stderr, "[mtask-dbg-static-predef] path=%s l1=1 l2=%d I=%u B=%u units=%zu states=%zu "
                 "bodyTicks=%.0f liveTicks=%.0f wakeMean=%.3f wakeP10=%.3f wakeP50=%.3f wakeP90=%.3f "
                 "satOps=%zu satMassPct=%.2f iter=%u residual=%.4g featureMs=%.1f activityMs=%.1f\n",
                 predefined ? "predefined" : "empty", int(model.activityEnabled), p, geometry.lanesPerIsland,
                 schedule.units.size(), data.states.size(), body / 256.0, live / 256.0, f.wakeMean, f.wakeP10,
                 f.wakeP50, f.wakeP90, data.satOps, 100.0 * data.satMass / std::max<uint64_t>(1, body),
                 model.activityEnabled ? 4u : 0u, f.activityResidual, f.featureMs, f.activityMs);
    std::fprintf(stderr, "[mtask-dbg-static-cut] nv=%zu ne=%zu pins=%zu km1Calls=%d km1Ms=%.1f "
                 "protected=%zu gamma=%.3f megaCones=%zu giantArrays=%zu exports=%" PRIu64
                 " remoteBits=%" PRIu64 " remoteBytes=%" PRIu64 " opRep=%.3fx\n",
                 part.size(), h.edges.size(), pins, int(p > 1 && part.size() >= p), data.km1Ms, data.admitted,
                 data.gamma, data.mega.size(), data.giants, b.exports, b.bits, b.bytes, rep(b));
    std::fprintf(stderr, "[mtask-dbg-static-refine] J=%.4f->%.4f uSkew=%.3f->%.3f aSkew=%.3f->%.3f "
                 "wSkew=%.3f->%.3f dSkew=%.3f->%.3f cpPeak=%.1fk->%.1fk megaColl=%.4f->%.4f "
                 "maxIslMega=%.2f->%.2f exports=%" PRIu64 "->%" PRIu64 " remoteBits=%" PRIu64 "->%" PRIu64
                 " remoteBytes=%" PRIu64 "->%" PRIu64 " opRep=%.3fx->%.3fx refineMs=%.1f\n",
                 a.objective, b.objective, a.skew[0], b.skew[0], a.skew[1], b.skew[1], a.skew[2], b.skew[2],
                 a.skew[3], b.skew[3], a.cp / 256000, b.cp / 256000, a.collision, b.collision, a.maxMega, b.maxMega,
                 a.exports, b.exports, a.bits, b.bits, a.bytes, b.bytes, rep(a), rep(b), stats.refineMs);
    std::fprintf(stderr, "[mtask-dbg-static-moves] M=%zu swaps=%zu B1=%zu A=%zu B=%zu C=%zu trials=%zu "
                 "visits=%zu reject(pin=%zu arr=%zu ops=%zu exp=%zu bits=%zu bytes=%zu obj=%zu abort=%zu)\n",
                 stats.moves[0], stats.swaps, stats.moves[1], stats.moves[2], stats.moves[3], stats.moves[4],
                 stats.trials, stats.visits, stats.pin, stats.array, stats.ops, stats.exp, stats.bits, stats.bytes,
                 stats.obj, stats.abort);
    std::vector<StaticVertex> sums(p);
    for (uint32_t v = 0; v < part.size(); ++v) {
        auto& sum = sums[part[v]];
        const auto& x = data.vertices[v];
        sum.depth = std::max(sum.depth, x.depth);
        sum.mega += x.mega;
    }
    for (uint32_t c = 0; c < p; ++c)
        std::fprintf(stderr, "[mtask-dbg-static-isl] isl=%u body=%.1f live=%.1f wide=%.1f depth=%.1f cp=%.1f mega=%.3f\n",
                     c, stats.islandWork[c][0] / 256.0, stats.islandWork[c][model.activityEnabled ? 1 : 0] / 256.0,
                     stats.islandWork[c][2] / 256.0, stats.islandWork[c][3] / 256.0, sums[c].depth / 256.0, sums[c].mega);
    for (std::size_t j = 0; j < std::min<std::size_t>(16, data.mega.size()); ++j) {
        const auto v = data.mega[j];
        const auto& x = data.vertices[v];
        std::fprintf(stderr, "[mtask-dbg-static-mega] v=%u isl=%u mass=%.4f private=%.1f depth=%.1f pinned=%d\n",
                     v, part[v], x.mega, x.privateQ / 256.0, x.depth / 256.0, int(x.pinned));
    }
}
} // namespace wolvrix::lib::transform::partition
