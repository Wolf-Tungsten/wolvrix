#include "static-predef.hpp"
#include "../repcut-placement.hpp"

#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "transform/grhsim-guide/size.hpp"
#include "transform/grhsim-emit/shape.hpp"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cinttypes>
#include <fstream>
#include <numeric>
#include <set>
#include <stdexcept>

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
    if (!observedDepth.empty()) {
        copy(observedDepth, uint64_t{0});
        copy(shared, uint8_t{0});
        copy(uncertain, uint8_t{0});
    }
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
        price.locQ = ticksQ(std::min(8192.0, 16 * std::log2(1.0 + (price.bytes + 63) / 64)
                                          + b / 512.0 + 0.5 * std::min(ports, 128.0)));
        price.noNewExport = writers >= 64 || price.bytes >= 4096;
    }
    return price;
}

namespace {
enum class Group { Logic, Add, Mul, Compare, Mux, Shift, Slice, Reduce, Read, Indexed,
                   Write, ArrayWrite, Materialize, System, Dpi, Other, Count };

// Relative Q8 weights from task compute time regressed on class counts
// with a nonnegative intercept. Pool sparse widths, shrink to a 1/4-tick
// floor and use a common +1/8 per width step. No array-depth multiplier.
// Order matches Group. The intercept measures dispatch, not body work.
struct ClassCost { const char* name; uint32_t baseQ; };
constexpr ClassCost groups[] = {
    {"logic", 128}, {"add", 96}, {"mul", 256}, {"compare", 256},
    {"mux", 96}, {"shift", 128}, {"slice", 512}, {"reduce", 2560},
    {"read", 128}, {"indexed", 64}, {"write", 64}, {"arrayWrite", 128},
    {"materialize", 4096}, {"system", 128}, {"dpi", 12288}, {"other", 64}
};
static_assert(std::size(groups) == std::size_t(Group::Count));

struct OpCost {
    uint32_t width, bucket, bodyQ, wideQ;
    Group group;
};

Group opGroup(const core::Graph& graph, OperationId op) {
    using namespace grh::op;
    switch (graph.opKind(op)) {
    case bitAnd: case bitOr: case bitXor: case bitXnor: case bitNot:
    case logicAnd: case logicOr: case logicNot: return Group::Logic;
    case add: case sub: return Group::Add;
    case mul: case div: case mod: return Group::Mul;
    case eq: case ne: case lt: case le: case gt: case ge:
    case caseEq: case caseNe: case wildcardEq: case wildcardNe: return Group::Compare;
    case mux: case sim::op::oneHotMux: return Group::Mux;
    case shl: case lShr: case aShr: return Group::Shift;
    case sliceStatic: case sliceDynamic: case concat: case replicate: case sim::op::bitpack:
        return Group::Slice;
    case reduceAnd: case reduceNand: case reduceOr: case reduceNor: case reduceXor:
    case reduceXnor: case sim::op::popcount: case sim::op::ctz: case sim::op::clz: return Group::Reduce;
    case registerReadPort: case latchReadPort: return Group::Read;
    case registerReadArrayPort: case sliceArray: return Group::Indexed;
    case sim::op::registerWritePort: case sim::op::registerWriteMaskPort:
    case sim::op::latchWritePort: return Group::Write;
    case sim::op::registerWriteArrayPort: case sim::op::registerWriteArrayMaskPort:
        return Group::ArrayWrite;
    case arrayCreate: case combArrayUpdate: case sim::op::registerFillPort: return Group::Materialize;
    case assign:
        if (auto res = graph.opResults(op); !res.empty() && !graph.valueShape(res.front()).empty())
            return Group::Materialize;
        return Group::Other;
    case systemTask: case sim::op::systemTask: return Group::System;
    case dpicCall: case sim::op::dpicCall: return Group::Dpi;
    default: return Group::Other;
    }
}

OpCost classifyOp(const core::Graph& graph, OperationId op) {
    const auto kind = graph.opKind(op);
    const auto args = graph.opOperands(op);
    uint32_t width = 1;
    auto include = [&](core::ValueId v) {
        if (graph.valueType(v) == core::ValueType::Logic)
            width = std::max(width, uint32_t(graph.valueShape(v).empty() ? graph.valueWidth(v)
                                                                        : graph.valueLogicalType(v).leafWidth()));
    };
    if (sim::isWriter(kind)) {
        if (auto data = sim::writerDataOperandIndex(kind, args.size())) include(args[*data]);
    } else {
        for (auto v : graph.opResults(op)) include(v);
        if (kind != grh::op::sliceArray && kind != grh::op::registerReadArrayPort)
            for (auto v : args) include(v);
    }
    const auto group = opGroup(graph, op);
    const auto base = groups[std::size_t(group)].baseQ;
    const uint32_t bucket = (width > 64) + (width > 256);
    const auto body = base + bucket * (base / 8);
    return {width, bucket, body, bucket * body / 2, group};
}
} // namespace

void dumpStaticTasks(const char* path, const core::Graph& graph, const Schedule& schedule,
                     std::span<const uint32_t> localIndex, const emit::Shape* shape) {
    std::ofstream out(path);
    if (!out) throw std::runtime_error(std::string("Cannot open -gen-static-predef-dump: ") + path);
    const auto& cut = *schedule.stateCut;
    const auto* observer = cut.staticObserver.get();
    std::ofstream details;
    struct BoundaryStats { uint64_t inputs = 0, bytes = 0; };
    std::vector<BoundaryStats> boundary;
    if (observer) {
        details.open(std::string(path) + ".w2");
        if (!details) throw std::runtime_error("Cannot open static observation file");
        details << "island\ttask\tliveQ\tprivateLiveQ\tsharedLiveQ\tdepthQ\tsegments\tguarded\tinputs\tbytes"
                   "\tdispatch\tfixed\tthread\tstep";
        for (auto prefix : {"N", "W", "W2", "Floor", "Unknown"})
            for (auto group : groups)
                for (auto suffix : {"_64", "_256", "_wide"})
                    details << '\t' << prefix << '_' << group.name << suffix;
        details << '\n';
        boundary.resize(schedule.nodes.size());
        for (const auto& b : schedule.boundaries) {
            for (auto id : b.consumers) if (id < boundary.size()) ++boundary[id].inputs;
            if (b.producer < boundary.size())
                boundary[b.producer].bytes += storageBytesOf(graph.valueLogicalType(b.value));
        }
    }
    out << "island\ttask\tops\temission\tbodyQ\twideQ\tliveQ\twriters\treadStates\twrittenStates";
    for (auto group : groups)
        for (auto suffix : {"_64", "_256", "_wide"}) out << '\t' << group.name << suffix;
    out << '\n';
    for (uint32_t c = 0; c < cut.islandCount; ++c) {
        for (auto id = cut.islandTaskBegin[c]; id < cut.islandTaskEnd[c]; ++id) {
            if (localIndex[id] == UINT32_MAX) continue;
            const auto& task = schedule.mtasks->tasks[id];
            uint64_t ops = 0, emission = 0, body = 0, wide = 0, live = 0, writers = 0;
            std::array<uint64_t, 3 * std::size(groups)> hist{};
            std::set<uint32_t> reads, writes;
            std::array<std::array<double, 3 * std::size(groups)>, 4> sums{};
            uint64_t observed = 0, shared = 0, depth = 0, segments = 0, guarded = 0, inputs = 0, bytes = 0;
            for (auto slot = task.slotBegin; slot < task.slotBegin + task.slotCount; ++slot) {
                const auto node = schedule.compute[slot];
                if (observer) {
                    if (shape) {
                        const auto& layout = shape->nodeSegments.at(node);
                        segments += layout.ends.size();
                        guarded += layout.taskEnableBoundary ? layout.ends.size() :
                            std::count_if(layout.callGuards.begin(), layout.callGuards.end(),
                                          [](const auto& g) { return !g.empty(); });
                    }
                    inputs += boundary[node].inputs;
                    bytes += boundary[node].bytes;
                }
                for (auto op : schedule.nodes[node].members) {
                    const auto kind = graph.opKind(op);
                    const auto cost = classifyOp(graph, op);
                    const auto index = 3 * std::size_t(cost.group) + cost.bucket;
                    ++hist[index];
                    if (observer) {
                        const auto i = op.index;
                        const auto published = observer->wakeProb(op);
                        const auto raw = std::max(0., (published - 0.02) / 0.98);
                        sums[0][index] += raw;
                        sums[1][index] += raw * raw;
                        sums[2][index] += published;
                        if (observer->uncertain.at(i)) sums[3][index] += raw;
                        observed += observer->liveQ.at(i);
                        if (observer->shared.at(i)) shared += observer->liveQ[i];
                        depth = std::max(depth, observer->observedDepth.at(i));
                    }
                    ++ops;
                    emission += guide::estimateEmissionSize(kind, guide::emissionSizeWidth(graph, op)).value_or(1);
                    body += cost.bodyQ;
                    wide += cost.wideQ;
                    live += cut.staticPredef && op.index < cut.staticPredef->liveQ.size()
                          ? cut.staticPredef->liveQ[op.index] : cost.bodyQ;
                    if (isWrite(kind)) {
                        ++writers;
                        writes.insert(stateDeclaration(graph, op).index);
                    } else if (isRead(kind)) reads.insert(stateDeclaration(graph, op).index);
                }
            }
            if (observer) {
                details << c << '\t' << localIndex[id] << '\t' << observed << '\t' << observed - shared
                        << '\t' << shared << '\t' << depth << '\t' << segments << '\t' << guarded
                        << '\t' << inputs << '\t' << bytes << "\t1\t" << task.fixedWorker << '\t'
                        << task.thread << '\t' << task.step;
                for (auto count : hist) details << '\t' << count;
                for (auto& row : sums) for (auto value : row) details << '\t' << value;
                details << '\n';
            }
            out << c << '\t' << localIndex[id] << '\t' << ops << '\t' << emission << '\t' << body
                << '\t' << wide << '\t' << live << '\t' << writers << '\t' << reads.size() << '\t' << writes.size();
            for (auto count : hist) out << '\t' << count;
            out << '\n';
        }
    }
    if (observer && !details.flush()) throw std::runtime_error("Cannot write static observation file");
    if (!out.flush()) throw std::runtime_error(std::string("Cannot write -gen-static-predef-dump: ") + path);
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
    for (auto op : schedule.units) {
        const auto i = op.index;
        const auto kind = graph.opKind(op);
        const auto args = graph.opOperands(op);
        if (isWrite(kind)) {
            const auto decl = stateDeclaration(graph, op);
            const auto count = ++model.stateWriters[decl.index];
            if (count > 1)
                model.stateToggleQ[decl.index] = static_cast<uint16_t>(
                    std::llround(65535 * std::min(0.35, 0.10 + 0.025 * std::log2(double(count)))));
        }
        const auto cost = classifyOp(graph, op);
        const auto n = std::min(64u, (cost.width + 63) / 64);
        model.bodyQ[i] = cost.bodyQ;
        f.wideQ[i] = cost.wideQ;
        f.opLimbHeavy[i] = n > 1;
        f.opIndexed[i] = cost.group == Group::Indexed || cost.group == Group::ArrayWrite ||
                         kind == grh::op::combArrayUpdate;
        const bool task = cost.group == Group::System;
        f.opCodeUnits[i] = 1 + std::min<std::size_t>(args.size(), task ? 2 : 32)
                         + 2 * std::min(16u, n - 1) + 4 * f.opIndexed[i];
    }
    model.liveQ = model.bodyQ;
    f.featureMs = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    return f;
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
        if (dst.size() == 1) {
            v.privateQ += model.bodyQ[i];
            v.privateLiveQ += model.liveQ[i];
        }
    }
}

// A power-of-two histogram with three mantissa bits. Cap individual votes
// at the cost of a materialization so a single outlier cannot set the scale.
void StaticPlacement::liveMegas(const StaticPredefModel& model, uint32_t p, uint32_t lanes,
                                 std::span<const StaticIndices* const> sets,
                                 const std::vector<StaticIndices>& inputs) {
    std::array<uint64_t, 65 * 8> hist{};
    uint64_t total = 0, votes = 0;
    for (auto op : units) {
        const auto i = op.index;
        const auto depth = features.liveDepthQ[i];
        const unsigned shift = std::max<unsigned>(4, std::bit_width(depth)) - 4;
        const auto weight = std::min(4096u, model.liveQ[i]);
        hist[8 * shift + (depth >> shift)] += weight;
        total += model.liveQ[i];
        votes += weight;
        liveMax = std::max(liveMax, depth);
    }
    uint64_t rank = votes - votes / 20;
    for (unsigned i = 0; i < hist.size(); ++i) {
        if (hist[i] >= rank) {
            const auto shift = i < 16 ? 0 : i / 8 - 1;
            liveScale = std::max<uint64_t>(1, uint64_t(i - 8 * shift) << shift);
            break;
        }
        rank -= hist[i];
    }
    // The keys are interned by the existing hyperedge table. Only compare
    // pointers for equality. Components with equal keys can be disconnected.
    StaticIndices parent(sets.size(), none);
    auto find = [&](uint32_t i) {
        while (parent[i] != i) i = parent[i] = parent[parent[i]];
        return i;
    };
    for (auto op : units) {
        const auto i = op.index;
        if (!sets[i]) continue;
        parent[i] = i;
        for (auto d : inputs[i]) if (sets[d] == sets[i]) {
            const auto a = find(i), b = find(d);
            parent[std::max(a, b)] = std::min(a, b);
        }
    }
    struct Mass { uint64_t body = 0, live = 0, depth = 0; };
    std::vector<Mass> masses;
    StaticIndices index(sets.size(), none);
    for (auto op : units) if (sets[op.index]) {
        const auto i = op.index;
        auto& j = index[find(i)];
        if (j == none) {
            j = masses.size();
            masses.emplace_back();
        }
        auto& m = masses[j];
        m.body += model.bodyQ[i];
        m.live += model.liveQ[i];
        m.depth = std::max(m.depth, features.liveDepthQ[i]);
    }
    const double lane = std::max(1., double(total) / (p * lanes));
    struct Candidate { double score; uint32_t id; bool shared; };
    std::vector<Candidate> candidates;
    auto score = [&](uint64_t live, uint64_t depth, double pressure) {
        const double r = std::min(1., double(depth) / liveScale);
        return live / lane * (1 + 0.25 * r * r + 0.1 * std::min(1., pressure));
    };
    for (uint32_t i = 0; i < vertices.size(); ++i) {
        auto& v = vertices[i];
        v.pressure = std::max({v.count / 4096., v.code / 16384., v.heavy / 512., v.indexed / 512.});
        v.score = score(v.privateLiveQ, v.liveDepth, v.pressure);
        if (v.privateLiveQ >= 0.05 * lane) candidates.push_back({v.score, i, false});
    }
    for (auto op : units) {
        const auto i = op.index;
        if (index[i] == none) continue;
        const auto& m = masses[index[i]];
        if (m.live >= 0.05 * lane) candidates.push_back({score(m.live, m.depth, 0), i, true});
    }
    const auto count = std::min<std::size_t>(4 * p, candidates.size());
    std::partial_sort(candidates.begin(), candidates.begin() + count, candidates.end(), [](auto a, auto b) {
        if (a.score != b.score) return a.score > b.score;
        return std::tie(a.shared, a.id) < std::tie(b.shared, b.id);
    });
    auto mass = [&](uint64_t live) { return std::round(std::min(2., live / lane) * 4096) / 4096; };
    for (std::size_t j = 0; j < count; ++j) {
        const auto i = candidates[j].id;
        if (candidates[j].shared) {
            const auto& m = masses[index[i]];
            cones.push_back({*sets[i], m.body, m.live, m.depth, i, mass(m.live)});
        } else {
            mega.push_back(i);
            vertices[i].mega = mass(vertices[i].privateLiveQ);
        }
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
        v.score = 0.425 * v.body / rc + 0.20 * v.privateQ / rp + 0.20 * v.depth / rd +
                  0.025 * v.wide / ru + 0.15 * v.pressure / rz;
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
                                  const StaticIndices& state, StaticIndices& parent, std::vector<uint8_t>& protect,
                                  std::size_t primaryCount) {
    giants = std::min(primaryCount, declarations.size());
    std::size_t index = 0;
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
        const bool optional = index++ >= giants;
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
            if (scale * (pre[a] + pre[b]) > (optional ? 0.45 : limit)) {
                ok = false;
                break;
            }
            const auto oldMin = minimum[sizes[a] < sizes[b] ? b : a];
            undo.emplace_back(unite(a, b), oldMin);
        }
        if (ok) {
            if (!optional) ++admitted;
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
// Keep the small-graph budgets as floors. Scale traversal and candidate
// limits independently: sharing can make a small root set very expensive.
Budget budget(std::size_t phase, std::size_t units, std::size_t vertices) {
    const Budget limits[] = {
        {768, std::max<std::size_t>(4000000, 2 * units), 2000000},
        {std::max<std::size_t>(512, vertices / 64), std::max<std::size_t>(1500000, units), 65536},
        {std::max<std::size_t>(4096, vertices / 4), std::max<std::size_t>(2000000, 4 * units), 65536},
        {std::max<std::size_t>(512, vertices / 64), std::max<std::size_t>(1000000, units), 32768},
        {std::max<std::size_t>(1024, vertices / 16), std::max<std::size_t>(1500000, 2 * units), 32768}};
    return limits[phase];
}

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
    std::vector<uint64_t> coneMasks;
    void sharedMass(const SharedCone& cone, uint64_t mask, bool add) {
        const double m = cone.mass;
        for (; mask; mask &= mask - 1) {
            auto& a = islands[std::countr_zero(mask)];
            a.mass += add ? m : -m;
            a.squares += add ? m * m : -m * m;
        }
    }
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
    std::size_t units = 0;
    Ids visitEstimate, localGroup;
    std::vector<Ids> coupled;
    std::vector<uint8_t> locked, aborted;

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
        if (model.w2Refine) return w / mean[k];
        return (w + 0.2 * std::max(0.0, lanes * bins[c][d].depth(maxDepth[d]) - w)) / mean[k];
    }

    StaticMetrics measure() const {
        StaticMetrics m;
        m.exports = traffic.exports;
        m.bits = traffic.bits;
        m.bytes = traffic.bytes;
        m.p2 = traffic.p2;
        m.p3 = traffic.p3;
        // Width has little independent predictive value after calibration.
        // Keep it as a small stress term, outside source selection.
        const auto pi = model.w2Refine ? std::array{0.10, 0.75, 0.025, 0.125}
                      : activity       ? std::array{0.30, 0.55, 0.025, 0.125}
                                       : std::array{0.85, 0.0, 0.025, 0.125};
        double variance = 0, exposure = 0;
        for (uint32_t c = 0; c < p; ++c) {
            const auto& a = islands[c];
            m.active += a.active;
            m.work += a.work[0];
            m.live += a.work[1];
            if (model.w2Refine) {
                const double d = bins[c][1].depth(1);
                exposure = std::max(exposure, effective(c, 1) + 0.15 * d);
            }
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
        // Different islands can peak on body and live work. Reward reducing
        // either overload even when the other still sets the maximum.
        m.objective = 0.60 * weighted + 0.50 * tail + (activity ? 8.0 : 0.15) * variance / p + 0.005 * m.collision
                    + 0.06 * j2 + 0.14 * j3 + 1.50 * rep + 0.04 * norm(m.bytes, base.bytes, 4096);
        if (model.w2Refine)
            m.objective = 0.55 * weighted + 0.50 * tail + 6 * variance / p + 0.15 * exposure
                        + 0.025 * m.collision + 0.06 * j2 + 0.14 * j3 + 1.50 * rep
                        + 0.04 * norm(m.bytes, base.bytes, 4096);
        return m;
    }

    bool improves(const StaticMetrics& m) {
        const auto& b = stats.initial;
        const std::array values{m.active, m.work, m.exports, m.bits, m.bytes};
        bool blocked = false;
        for (std::size_t i = 0; i < values.size(); ++i) {
            if (values[i] <= stats.limits[i]) continue;
            blocked = true;
            if (m.objective < stats.final.objective - 1e-7) {
                ++stats.blocked[i];
                stats.maxExcess[i] = std::max(stats.maxExcess[i], values[i] - stats.limits[i]);
            }
        }
        if (blocked) {
            if (m.active > stats.limits[0] || m.work > stats.limits[1]) ++stats.ops;
            else if (m.exports > stats.limits[2]) ++stats.exp;
            else if (m.bits > stats.limits[3]) ++stats.bits;
            else ++stats.bytes;
        } else if (model.w2Refine && (m.live - std::min(m.live, b.live) > b.live / 50 ||
                                      m.peak2 - std::min(m.peak2, b.peak2) > b.peak2 / 10 ||
                                      m.peak3 - std::min(m.peak3, b.peak3) > b.peak3 / 10)) ++stats.ops;
        else if (m.skew[0] > std::max(model.w2Refine ? 1.25 : 1.12, b.peak[0]) ||
                   (activity && m.skew[1] > std::max(1.10, b.peak[1]))) ++stats.ops;
        else if (m.objective >= stats.final.objective - 1e-7) ++stats.obj;
        else return true;
        return false;
    }

    // Log every immediate reference, including those that do not flip membership.
    // A flip also determines the inverse reader update, so no second op log is needed.
    bool update(uint32_t v, uint32_t c, bool add, uint32_t cap) {
        // Charge only journaled references. Bound pending work separately.
        constexpr std::size_t stackLimit = 1u << 22;
        if (view.roots[v].size() > stackLimit) return false;
        stack = view.roots[v];
        auto& refs = view.refs[c];
        while (!stack.empty()) {
            if (opUndo.size() >= cap) return false;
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
            if (in.size() > stackLimit - stack.size()) return false;
            stack.insert(stack.end(), in.begin(), in.end());
        }
        return true;
    }

    bool tryTransaction(std::span<const StaticMove> moves, uint32_t cap) {
        ++stats.trials;
        if (moves.empty()) return false;
        if (moves.size() > 16) {
            Ids vertices;
            for (auto m : moves) vertices.push_back(m.vertex);
            std::sort(vertices.begin(), vertices.end());
            if (std::adjacent_find(vertices.begin(), vertices.end()) != vertices.end()) return false;
        }
        std::array<int, 64> delta{};
        for (std::size_t j = 0; j < moves.size(); ++j) {
            const auto [v, to] = moves[j];
            if (v >= view.part.size() || to >= p || data.vertices[v].pinned || view.part[v] == to) {
                ++stats.pin;
                return false;
            }
            if (moves.size() <= 16) {
                for (std::size_t i = 0; i < j; ++i) if (moves[i].vertex == v) return false;
            }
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
            // Compare each identity to the last committed mask. Island mass
            // is part of backup, so a rejected trial needs no inverse float updates.
            for (std::size_t j = 0; legal && j < data.cones.size(); ++j) {
                const auto& cone = data.cones[j];
                const auto before = coneMasks[j], after = view.members[cone.representative];
                if (std::popcount(after) > std::popcount(before)) {
                    ++stats.replicaRejected;
                    legal = false;
                } else if (before != after) {
                    sharedMass(cone, before, false);
                    sharedMass(cone, after, true);
                }
            }
            if (legal) {
                const auto m = measure();
                if (improves(m)) {
                    stats.final = m;
                    for (std::size_t j = 0; j < data.cones.size(); ++j)
                        coneMasks[j] = view.members[data.cones[j].representative];
                    ++stats.moves[phase];
                    if (moves.size() >= 2 && std::ranges::any_of(moves.subspan(1), [&](auto move) {
                            return view.part[moves[0].vertex] == move.dst && view.part[move.vertex] == moves[0].dst;
                        })) ++stats.swaps;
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
        // A previous single-root walk estimates shared fan-in more accurately
        // than apportioned mass. This is a search filter, never a legality test.
        const auto cap = std::min<std::size_t>(remaining.cap, remaining.visits);
        std::size_t estimate = 0;
        for (auto move : moves) {
            const auto v = move.vertex;
            if (aborted[v]) {
                ++stats.skipped;
                return false;
            }
            estimate += std::max<std::size_t>(2 * view.roots[v].size(), visitEstimate[v]);
        }
        if (estimate > cap) {
            ++stats.skipped;
            return false;
        }
        --remaining.trials;
        const auto before = stats.visits;
        const auto aborts = stats.abort;
        const bool ok = tryTransaction(moves, cap);
        const auto visits = stats.visits - before;
        if (phase == 0) stats.maxMegaVisits = std::max(stats.maxMegaVisits, visits);
        if (stats.abort != aborts) {
            if (!model.w2Refine || moves.size() == 1)
                for (auto move : moves) aborted[move.vertex] = true;
        } else if (moves.size() == 1 && visits) {
            visitEstimate[moves.front().vertex] = visits;
        }
        remaining.visits -= visits;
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
            if (k != 2 && (activity || k != 1)) peak = std::max(peak, effective(c, k));
        return 0.5 * peak + 0.3 * islands[c].mass / std::max(1.0, mass / p)
             + 0.2 * bins[c][0].depth(maxDepth[0]) / maxDepth[0];
    }

    // Local guarded arrays must move with every reader. Coalesce overlapping
    // sets for candidate generation only; the journal still checks every state.
    void localArrays() {
        const auto n = view.part.size();
        localGroup.resize(n);
        coupled.resize(n);
        locked.resize(n);
        std::iota(localGroup.begin(), localGroup.end(), 0u);
        auto find = [&](uint32_t v) {
            while (v != localGroup[v]) v = localGroup[v] = localGroup[localGroup[v]];
            return v;
        };
        bool saturated = false;
        for (uint32_t s = 0; s < data.states.size(); ++s) {
            if (!data.states[s].noNewExport) continue;
            if (data.readersSat[s]) {
                saturated |= !remote(s);
                continue;
            }
            const auto v = find(data.states[s].ownerVertex);
            for (auto u : data.readers[s]) if (view.part[u] == owner[s]) localGroup[find(u)] = v;
        }
        // A saturated read has no explicit pin list. Propagate its owner
        // through the topological DAG, merging on reconvergence. A single
        // token suffices because local guarded readers cannot split.
        if (saturated) coupleSaturated(find);
        for (uint32_t v = 0; v < n; ++v) {
            const auto g = find(v);
            if (v != g) coupled[g].push_back(v);
            if (data.vertices[v].pinned) locked[g] = true;
        }
    }

    void coupleSaturated(auto find) {
        Ids token(view.cost.size(), none);
        for (auto op : data.units) {
            auto& v = token[op.index];
            if (auto s = data.readState[op.index]; s != none && data.readersSat[s] &&
                data.states[s].noNewExport && !remote(s)) v = data.states[s].ownerVertex;
            for (auto i : view.inputs[op.index]) {
                const auto u = token[i];
                if (u == none) continue;
                if (v == none) v = u;
                else localGroup[find(u)] = find(v);
            }
        }
        for (uint32_t v = 0; v < view.part.size(); ++v)
            for (auto i : view.roots[v])
                if (token[i] != none) localGroup[find(v)] = find(token[i]);
    }

    // Candidate estimates only. The closure journal prices and validates
    // every complete group, including any return move.
    void liveSearch(bool mega) {
        using Entry = std::pair<uint64_t, uint32_t>;
        struct Group { uint64_t live = 0, body = 0, rank = 0; };
        std::vector<Group> mass(view.part.size());
        std::vector<std::vector<Entry>> live(p), cold(p);
        Ids order;
        for (uint32_t v = 0; v < view.part.size(); ++v) {
            const auto g = localGroup[v];
            const auto& x = data.vertices[v];
            mass[g].live += x.live;
            mass[g].body += x.body;
            mass[g].rank += x.privateLiveQ + (x.live - x.privateLiveQ) / 4;
        }
        for (uint32_t v = 0; v < view.part.size(); ++v) {
            if (localGroup[v] != v || locked[v]) continue;
            const auto c = view.part[v];
            live[c].emplace_back(mass[v].live, v);
            if (mass[v].live * 4 < mass[v].body)
                cold[c].emplace_back(mass[v].body, v);
            if (!mega && mass[v].rank) order.push_back(v);
        }
        for (auto& list : live) std::sort(list.begin(), list.end());
        for (auto& list : cold) std::sort(list.begin(), list.end());
        auto overload = [&](uint32_t c) {
            return 0.75 * std::max(0., effective(c, 1) - 1) + 0.15 * std::max(0., effective(c, 3) - 1)
                 + 0.10 * std::max(0., effective(c, 0) - 1.2);
        };
        if (mega) {
            for (auto v : data.mega) order.push_back(localGroup[v]);
        }
        std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) {
            const double x = overload(view.part[a]), y = overload(view.part[b]);
            if (x != y) return x > y;
            if (mass[a].rank != mass[b].rank) return mass[a].rank > mass[b].rank;
            return a < b;
        });
        order.erase(std::unique(order.begin(), order.end()), order.end());
        auto append = [&](Ids& group, uint32_t v, uint32_t src) {
            if (locked[v] || view.part[v] != src) return false;
            group.push_back(v);
            for (auto u : coupled[v]) if (view.part[u] == src) group.push_back(u);
            return true;
        };
        const auto reserve = mega ? 0 : remaining.visits / 3;
        auto relocate = [&](const Ids& group) {
            if (group.empty() || !available()) return;
            const auto src = view.part[group.front()];
            uint64_t body = 0, work = 0;
            for (auto v : group) {
                body += data.vertices[v].body;
                work += data.vertices[v].live;
            }
            const auto local = neighbor(group);
            uint64_t tried = bit(src);
            unsigned failed = 0;
            for (auto dst : {lightest(src, 1), local, mega ? lightest(src, 4) : none}) {
                if (!available() || dst == none || (tried & bit(dst))) continue;
                tried |= bit(dst);
                std::vector<StaticMove> moves;
                for (auto v : group) moves.push_back({v, dst});
                if (remaining.visits > reserve && attempt(moves)) return;
                // A rejected single move may become legal as an exchange.
                const double target = work - 0.5 * (double(islands[src].work[1]) - islands[dst].work[1]);
                Ids returns;
                auto nearest = [&](const std::vector<Entry>& list, double goal, unsigned count) {
                    auto hi = std::lower_bound(list.begin(), list.end(), goal,
                        [](Entry a, double t) { return a.first < t; });
                    auto lo = hi;
                    while (count && (lo != list.begin() || hi != list.end())) {
                        const auto u = (hi == list.end() || (lo != list.begin() &&
                            goal - (lo - 1)->first <= hi->first - goal)) ? (--lo)->second : (hi++)->second;
                        if (view.part[u] != dst || std::ranges::find(returns, u) != returns.end()) continue;
                        returns.push_back(u);
                        --count;
                    }
                };
                nearest(live[dst], target, 4);
                nearest(cold[dst], body, 2);
                if (mega) {
                    uint32_t best = none, weight = 0;
                    for (auto v : group) for (auto e : incident[v]) {
                        const auto& edge = graph.edges[e];
                        if (edge.weight <= weight || !(pinMask[e] & bit(dst))) continue;
                        for (auto u : edge.nodes) if (view.part[u] == dst && !locked[localGroup[u]]) {
                            weight = edge.weight;
                            best = localGroup[u];
                            break;
                        }
                    }
                    if (best != none && std::ranges::find(returns, best) == returns.end()) returns.push_back(best);
                }
                for (auto u : returns) {
                    if (!available() || (!mega && failed >= 6)) break;
                    Ids back;
                    if (!append(back, u, dst)) continue;
                    moves.resize(group.size());
                    for (auto r : back) moves.push_back({r, src});
                    if (attempt(moves)) return;
                    ++failed;
                }
            }
        };
        if (mega) {
            for (const auto& cone : data.cones) {
                // Move an entire occupied copy. For a large community try
                // bounded subsets. The representative mask remains exact.
                for (auto mask = view.members[cone.representative]; mask && available(); mask &= mask - 1) {
                    const uint32_t src = std::countr_zero(mask);
                    Ids group;
                    bool valid = true;
                    for (auto v : cone.consumers) {
                        if (view.part[v] != src) continue;
                        const auto g = localGroup[v];
                        if (std::ranges::find(group, g) != group.end()) continue;
                        if (!append(group, g, src)) { valid = false; break; }
                        if (cone.consumers.size() > 16 && group.size() >= 16) break;
                    }
                    if (valid) relocate(group);
                }
            }
        }
        for (auto v : order) {
            if (!available()) break;
            const auto src = view.part[v];
            if (!mega && !overload(src)) continue;
            Ids group;
            if (append(group, v, src)) relocate(group);
        }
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
                const auto g = localGroup[v];
                if (locked[g]) continue;
                if (!coupled[g].empty()) {
                    locked[g] = true;
                    std::vector<StaticMove> group{{g, 0}};
                    for (auto u : coupled[g]) group.push_back({u, 0});
                    Ids dsts(p);
                    std::iota(dsts.begin(), dsts.end(), 0u);
                    std::stable_sort(dsts.begin(), dsts.end(), [&](auto a, auto b) { return priority(a) < priority(b); });
                    for (auto dst : dsts) {
                        if (src == dst || !available()) continue;
                        for (auto& m : group) m.dst = dst;
                        if (attempt(group)) break;
                    }
                    continue;
                }
                const auto w = data.vertices[v].body;
                const std::array dest{lightest(src, activity ? 1 : 0), lightest(src, 4), neighbor(std::span(&v, 1))};
                uint64_t tried = 0;
                for (auto dst : dest) {
                    if (dst == none || (tried & bit(dst)) || !available()) continue;
                    tried |= bit(dst);
                    const auto rejects = stats.array + stats.ops;
                    if (single(v, dst)) break;
                    if (stats.array + stats.ops != rejects) continue;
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
        while (available()) {
            const auto before = stats.moves[phase];
            std::vector<std::vector<std::pair<double, uint32_t>>> order(p);
            Ids channel(p), sources(p);
            std::iota(sources.begin(), sources.end(), 0u);
            std::stable_sort(sources.begin(), sources.end(), [&](auto a, auto b) {
                return effective(a, activity ? 1 : 0) > effective(b, activity ? 1 : 0);
            });
            for (auto c : sources)
                for (uint32_t k = 1; k < 4; ++k)
                    if (k != 2 && (k != 1 || activity) && effective(c, k) > effective(c, channel[c])) channel[c] = k;
            for (uint32_t v = 0; v < view.part.size(); ++v) {
                const auto c = view.part[v];
                const auto& info = data.vertices[v];
                if (info.pinned || info.mega || localGroup[v] != v || locked[v] ||
                    effective(c, channel[c]) <= 1.0) continue;
                const auto k = channel[c];
                const double primary = k == 1 ? info.live : info.body;
                const double fraction = double(info.privateQ) / std::max<uint64_t>(1, info.body);
                double score = (primary + (k == 2 ? info.wide : 0)) * (0.1 + fraction);
                for (auto u : coupled[v]) score += data.vertices[u].privateQ;
                order[c].emplace_back(-score, v);
            }
            for (auto c : sources) {
                auto& list = order[c];
                const auto n = std::min(remaining.trials / 3 + 1, list.size());
                std::partial_sort(list.begin(), list.begin() + n, list.end());
                for (std::size_t i = 0; i < n && available(); ++i) {
                    const auto v = list[i].second;
                    const auto dst = lightest(c, channel[c]);
                    if (!coupled[v].empty()) {
                        std::vector<StaticMove> group{{v, dst}};
                        for (auto u : coupled[v]) if (view.part[u] == c) group.push_back({u, dst});
                        if (!attempt(group)) {
                            auto adj = neighbor(coupled[v]);
                            if (adj != none && adj != c && adj != dst) {
                                for (auto& m : group) m.dst = adj;
                                attempt(group);
                            }
                        }
                        continue;
                    }
                    const auto adj = neighbor(std::span(&v, 1));
                    if (single(v, dst)) continue;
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
        const auto n = std::min(remaining.trials, order.size());
        std::partial_sort(order.begin(), order.begin() + n, order.end());
        for (std::size_t j = 0; j < n && available(); ++j) {
            const auto s = order[j].second;
            if (!remote(s)) continue;
            const auto v = data.states[s].ownerVertex;
            if (visitEstimate[v] > remaining.cap || locked[localGroup[v]]) continue;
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
        for (std::size_t j = 0; j < data.cones.size(); ++j) {
            uint64_t expected = 0;
            for (auto v : data.cones[j].consumers) expected |= bit(view.part[v]);
            if (expected != coneMasks[j] || expected != rebuilt.coneMasks[j])
                throw std::logic_error("shared mega mask differs from consumer assignments");
        }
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
        for (const auto& cone : data.cones) {
            coneMasks.push_back(view.members[cone.representative]);
            sharedMass(cone, coneMasks.back(), true);
            megaNorm += cone.mass * cone.mass;
        }
        megaNorm = std::max(model.w2Refine ? 1e-12 : 1., megaNorm);
        for (uint32_t v = 0; v < view.part.size(); ++v) {
            rootBin[v][0] = std::llround(63.0 * data.vertices[v].depth / maxDepth[0]);
            rootBin[v][1] = std::llround(63.0 * data.vertices[v].liveDepth / maxDepth[1]);
            if (model.w2Refine) {
                const double r = std::min(2., double(data.vertices[v].liveDepth) / data.liveScale);
                rootBin[v][1] = std::llround(63 * std::log1p(r) / std::log(3.));
            }
            root(v, view.part[v], true);
        }
        for (uint32_t e = 0; e < graph.edges.size(); ++e)
            for (auto v : graph.edges[e].nodes) {
                incident[v].push_back(e);
                ++pins[std::size_t(e) * p + view.part[v]];
                pinMask[e] |= bit(view.part[v]);
            }
        const auto& depths = model.w2Refine ? data.features.liveDepthQ : data.features.depthQ;
        const double maxD = depths.empty() ? 1 : std::max<uint64_t>(1, *std::max_element(depths.begin(), depths.end()));
        for (uint32_t i = 0; i < view.members.size(); ++i) {
            units += view.members[i] != 0;
            const double r = model.w2Refine ? std::min(1., double(depths[i]) / data.liveScale) : depths[i] / maxD;
            depthWeight[i] = std::llround((model.w2Refine ? model.liveQ[i] : model.bodyQ[i]) * (1 + 2 * r * r));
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
        const auto& b = stats.initial;
        auto limit = [](uint64_t base, uint64_t pct) {
            const auto growth = base / 100 * pct + base % 100 * pct / 100;
            return base + std::min(UINT64_MAX - base, growth);
        };
        stats.limits = {limit(b.active, 1), limit(b.work, 4), limit(b.exports, 6),
                        limit(b.bits, 12), limit(b.bytes, 10)};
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
            localArrays();
            visitEstimate.resize(view.part.size());
            for (phase = 0; phase < stats.moves.size(); ++phase) {
                aborted.assign(view.part.size(), false);
                remaining = budget(phase, units, view.part.size());
                switch (phase) {
                case 0: model.w2Refine ? liveSearch(true) : relocateMega(); break;
                case 1: groups(true); break;
                case 2: model.w2Refine ? liveSearch(false) : balance(); break;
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
                 "satOps=%zu satMassPct=%.2f iter=%u residual=%.4g featureMs=%.1f activityMs=%.1f sanitized=%zu\n",
                 predefined ? "predefined" : "empty", int(model.activityEnabled), p, geometry.lanesPerIsland,
                 schedule.units.size(), data.states.size(), body / 256.0, live / 256.0, f.wakeMean, f.wakeP10,
                 f.wakeP50, f.wakeP90, data.satOps, 100.0 * data.satMass / std::max<uint64_t>(1, body),
                 f.sweeps, f.activityResidual, f.featureMs, f.activityMs, f.sanitized);
    if (model.activityEnabled)
        std::fprintf(stderr, "[mtask-dbg-wave2] flags=%d%d%d rho=%.4f densityResidual=%.5g cellResidual=%.5g "
            "liveQ95=%.1f liveMax=%.1f private=%zu shared=%zu replicaReject=%zu P2=%.1f P3=%.1f\n",
            int(model.w2Activity), int(model.w2Refine), int(model.w2Split), model.splitScale,
            f.densityResidual, f.cellResidual, data.liveScale / 256., data.liveMax / 256.,
            data.mega.size(), data.cones.size(), stats.replicaRejected, b.peak2 / 256., b.peak3 / 256.);
    for (const auto& cone : data.cones)
        std::fprintf(stderr, "[mtask-dbg-shared-mega] op=%u consumers=%zu live=%.1f mass=%.4f depth=%.1f\n",
            cone.representative, cone.consumers.size(), cone.liveQ / 256., cone.mass, cone.liveDepthQ / 256.);
    std::fprintf(stderr, "[mtask-dbg-static-cut] nv=%zu ne=%zu pins=%zu km1Calls=%d km1Ms=%.1f "
                 "protected=%zu gamma=%.3f megaCones=%zu giantArrays=%zu exports=%" PRIu64
                 " remoteBits=%" PRIu64 " remoteBytes=%" PRIu64 " opRep=%.3fx\n",
                 part.size(), h.edges.size(), pins, int(p > 1 && part.size() >= p), data.km1Ms, data.admitted,
                 data.gamma, data.mega.size() + data.cones.size(), data.giants, b.exports, b.bits, b.bytes, rep(b));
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
    std::fprintf(stderr, "[mtask-dbg-static-caps] skipped=%zu maxMegaVisits=%zu", stats.skipped, stats.maxMegaVisits);
    constexpr const char* names[] = {"active", "bodyQ", "exports", "remoteBits", "remoteBytes"};
    for (std::size_t i = 0; i < stats.limits.size(); ++i)
        std::fprintf(stderr, " %s(limit=%" PRIu64 " blocked=%zu maxOver=%" PRIu64 ")",
                     names[i], stats.limits[i], stats.blocked[i], stats.maxExcess[i]);
    std::fprintf(stderr, "\n");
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
        if (model.w2Refine) {
            std::fprintf(stderr, "[mtask-dbg-static-mega] v=%u isl=%u mass=%.4f privateLive=%.1f liveDepth=%.1f pinned=%d\n",
                         v, part[v], x.mega, x.privateLiveQ / 256., x.liveDepth / 256., int(x.pinned));
            continue;
        }
        std::fprintf(stderr, "[mtask-dbg-static-mega] v=%u isl=%u mass=%.4f private=%.1f depth=%.1f pinned=%d\n",
                     v, part[v], x.mega, x.privateQ / 256.0, x.depth / 256.0, int(x.pinned));
    }
}
} // namespace wolvrix::lib::transform::partition
