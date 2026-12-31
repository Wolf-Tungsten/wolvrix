#include "core/transform.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "grhsim-test-options.hpp"
#include "grhsim_guide_fixture.hpp"
#include "transform/grhsim-guide/size.hpp"
#include "../../lib/transform/grhsim-partition/state-cut.hpp"
#include "../../lib/transform/grhsim-partition/static-predef.hpp"
#include "../../lib/transform/repcut-placement.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <numeric>
#include <random>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace {
using namespace wolvrix::lib::core;
using namespace wolvrix::lib::transform::partition;
namespace transform = wolvrix::lib::transform;
namespace guide = transform::guide;
namespace grh = wolvrix::lib::dialect::grh;
namespace sim = wolvrix::lib::dialect::grhsim;
namespace fs = std::filesystem;
using Ids = StaticIndices;

void check(bool condition, std::string_view message) {
    if (!condition) throw std::runtime_error(std::string(message));
}

LogicalType logic(int64_t width, int64_t depth = 0) {
    LogicalType type{ValueType::Logic, width, false, LogicDomain::TwoState, {}};
    if (depth) {
        type.width *= depth;
        type.shape.push_back(depth);
    }
    return type;
}

struct Fixture {
    Design design;
    Graph& g = design.createGraph("top");
    Fixture() {
        design.markAsTop("top");
        g.setMetadata(transform::simplify::importMetadata, true);
        g.setMetadata("grhsim.model", std::string("event-staged"));
    }
    ValueId input(std::string_view name, int width = 1) {
        auto v = g.createValue(g.internSymbol(name), logic(width));
        g.bindInputPort(name, v);
        return v;
    }
    OperationId add(OperationKind kind, std::initializer_list<ValueId> args) {
        auto op = g.createTemporaryOperation(kind);
        for (auto v : args) g.addOperand(op, v);
        return op;
    }
    ValueId result(OperationId op, int width = 1) {
        auto v = g.createTemporaryValue(logic(width));
        g.addResult(op, v);
        return v;
    }
    void state(const std::string& name, const LogicalType& type) {
        auto op = g.createOperation(grh::op::registerDecl, g.internSymbol(name));
        grh::setStateLogicalType(g, op, type);
    }
    void populate(int n, int length) {
        std::mt19937 rng(1234);
        auto edge = add(sim::op::edgeDetect, {input("clock")});
        g.setAttr(edge, "edge", std::string("posedge"));
        g.setAttr(edge, "prevInit", std::string("1'h0"));
        g.setAttr(edge, "sampleScope", std::string("event-round"));
        g.setAttr(edge, "historyUpdate", std::string("unconditional"));
        const auto clk = result(edge), en = input("enable"), idx = input("index", 2), data = input("data", 32);
        std::vector<ValueId> reads;
        for (int i = 0; i < n; ++i) {
            const auto name = "s" + std::to_string(i);
            const bool array = i % 7 == 0;
            state(name, logic(32, array ? 4 : 0));
            auto read = array ? add(grh::op::registerReadArrayPort, {idx}) : add(grh::op::registerReadPort, {});
            g.setAttr(read, "regSymbol", name);
            reads.push_back(result(read, 32));
        }
        for (int i = 0; i < n; ++i) {
            auto v = reads[i];
            for (int j = 0; j < length; ++j) {
                auto other = j == 0 ? reads[rng() % reads.size()] : data;
                v = result(add(rng() % 2 ? grh::op::bitXor : grh::op::add, {v, other}), 32);
            }
            for (int j = 0; j <= int(i % 5 == 0); ++j) {
                auto w = i % 7 == 0 ? add(sim::op::registerWriteArrayPort, {clk, en, idx, j ? data : v})
                                    : add(sim::op::registerWritePort, {clk, en, j ? data : v});
                g.setAttr(w, "regSymbol", "s" + std::to_string(i));
                g.setAttr(w, "writerOrder", int64_t(j));
            }
            if (i < 2) {
                const auto name = "out" + std::to_string(i);
                auto out = g.createValue(g.internSymbol(name), logic(32));
                g.addResult(add(grh::op::assign, {v}), out);
                g.bindOutputPort(name, out);
            }
        }
    }
};

struct Files {
    fs::path dir = fs::temp_directory_path() / ("static-predef-" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    Files() {
        check(fs::create_directory(dir), "temporary directory");
        std::ofstream(dir / "islands") << "#GrhIslandAssign01\n#islands 4\ns0\t0\ns1\t1\ns2\t2\ns3\t3\n";
        std::ofstream profile(dir / "profile");
        profile << "#GrhWarmStartProfile01\n#islands 4\n#workloads 1 1.0\n";
        for (int c = 0; c < 4; ++c) profile << "I\t" << c << "\t10\t20\n";
        std::ofstream trace(dir / "trace", std::ios::binary);
        auto put = [&](auto x) { trace.write(reinterpret_cast<const char*>(&x), sizeof(x)); };
        trace << "GrhSrc01";
        put(std::array<uint32_t, 6>{0, 1, 1, 64, 64, 0});
        put(std::array<uint64_t, 3>{0, 64, 0});
        put(uint32_t{0});
        for (uint64_t i = 0; i < 64; ++i) {
            put(std::array<uint64_t, 19>{i, i % 2, 1, i % 4, i});
            put(uint32_t{0});
        }
    }
    ~Files() {
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
    guide::Model sampled(const Graph& g) const {
        const auto prefix = (dir / "rows").string();
        auto rows = [&](std::string suffix, uint64_t n) {
            std::ofstream out(prefix + suffix, std::ios::binary);
            auto word = [&](uint64_t x) {
                for (int i = 0; i < 8; ++i) out.put(static_cast<char>((x >> (8 * i)) & 255));
            };
            out << "GrhSig01";
            word(n);
            word(8);
            word(n);
            for (uint64_t i = 0; i < n; ++i) word(32 + 8 * n + i);
            for (uint64_t i = 0; i < n; ++i) out.put(static_cast<char>(i % 255 + 1));
        };
        rows(".signatures.bin", g.values().size());
        rows(".tru.signatures.bin", g.values().size());
        rows(".need.signatures.bin", g.operations().size());
        rows(".state.signatures.bin", g.operations().size());
        std::ofstream sizes(prefix + ".size.tsv");
        sizes << "kind\twidth\tsize\n";
        std::set<std::pair<OperationKind, std::size_t>> seen;
        for (auto op : g.operations()) {
            auto kind = g.opKind(op);
            auto w = guide::emissionSizeWidth(g, op);
            if (auto size = guide::estimateEmissionSize(kind, w); size && seen.emplace(kind, w).second)
                sizes << toString(kind) << '\t' << w << '\t' << *size << '\n';
        }
        sizes.close();
        return guide::GuideModelFixture::load(g, prefix);
    }
};

enum class Source { Null, Empty, Predefined, Placement, BoolDiff, Profile };

struct Result {
    Ids operation, island, owner, commit, begin, end, members;
    std::vector<uint64_t> closure, traffic;
    std::vector<bool> exported;
    std::vector<uint8_t> buckets;
    std::vector<CommitKind> kinds;
    std::size_t copies, islands;
    std::vector<NodeId> order;
    MTaskSchedule tasks;
    bool operator==(const Result&) const = default;
};

Result run(const Files& files, Source src, int warm, int flags, int threads, bool hier = true, bool large = false) {
    const bool traced = src == Source::BoolDiff || src == Source::Profile;
    const bool active = hier && !traced && !warm && (flags & 2);
    const TestGeneration opts{
        "-gen-hier-repcut=" + std::to_string(hier),
        "-gen-static-predef-l1=" + std::to_string(flags >> 1),
        "-gen-static-predef-l2=" + std::to_string(flags & 1),
        "-gen-w13-tree-split=4", "-gen-island-scenario-sched=1",
        warm == 1 ? "-gen-warmstart-islands=" + (files.dir / "islands").string() :
        warm == 2 ? "-gen-warmstart-profile=" + (files.dir / "profile").string() : "-gen-island-clone=0"};
    Fixture f;
    f.populate(large ? 48 : 12, large ? 12 : 3);
    auto& g = f.g;
    guide::Model model;
    if (src == Source::Profile) model = files.sampled(g);
    if (src == Source::BoolDiff) {
        guide::BoolDiffOptions options;
        options.threads = 1;
        options.traces.push_back({files.dir / "trace", 1.0});
        model = guide::GuideModelFixture::buildBoolDiff(g, options);
    }
    const bool predefined = src == Source::Predefined || src == Source::Placement;
    if (predefined) {
        model = guide::buildPredefinedModel(g);
        if (src == Source::Placement) model.setGuideUse(guide::GuideUse::PlacementOnly);
    }
    check(!traced || model.sampleCount() > 0, "missing trace samples");
    const auto vals = g.values();
    const auto ops = g.operations();
    const std::vector<ValueId> values(vals.begin(), vals.end());
    const std::vector<OperationId> originals(ops.begin(), ops.end());
    auto snapshot = [&] {
        std::vector<uint64_t> result;
        auto append = [&](guide::BitView b) {
            result.push_back(b.samples);
            result.insert(result.end(), b.words.begin(), b.words.end());
        };
        for (auto v : values) {
            append(model.tru(v));
            append(model.chg(v));
        }
        for (auto op : originals) {
            append(model.need(op));
            result.push_back(model.size(op));
            if (g.opKind(op) == grh::op::registerDecl)
                result.push_back(std::bit_cast<uint64_t>(model.stateChangeProb(op)));
        }
        return result;
    };
    const auto before = snapshot();
    Schedule s;
    s.partitionMode = PartitionMode::EventTwoLayer;
    s.simThreads = 8;
    s.cacheGroups = 4;
    s.capacity = 1;
    s.exactWakeSources = s.sameActivity = true;
    s.cones = classifyCones(g, threads, false, model.forStructuralPacking(), true);
    coarsenGraph(g, s, threads, model.forStructuralPacking());
    cutStateCones(g, s, threads, src == Source::Null ? nullptr : &model);
    check(s.stateCut && bool(s.stateCut->staticPredef) == active, "eligibility mismatch");
    if (active && predefined) check(before == snapshot(), "predefined guide changed");
    if (active) {
        const auto& costs = *s.stateCut->staticPredef;
        check(!costs.activityEnabled && costs.liveQ == costs.bodyQ, "L2 stub changed costs");
        for (auto op : s.units)
            check(op.index < costs.bodyQ.size() && costs.wakeProb(op) == 1, "missing clone costs");
    }
    partitionGraph(g, s, threads, model);
    const auto& cut = *s.stateCut;
    check(s.mtasks.has_value() || !hier, "missing mtasks");
    if (hier && src == Source::Null && !warm && !large) {
        // Simulate a filtered first task in each island. The skeleton gives
        // us the local index, not the original dense planner id.
        Ids ids(s.mtasks->tasks.size(), UINT32_MAX);
        std::vector<std::pair<uint32_t, uint32_t>> expected;
        for (uint32_t c = 0; c < cut.islandCount; ++c) {
            uint32_t next = 0;
            for (auto i = cut.islandTaskBegin[c] + 1; i < cut.islandTaskEnd[c]; ++i) {
                ids[i] = next++;
                expected.emplace_back(c, ids[i]);
            }
        }
        const auto path = files.dir / "tasks.tsv";
        dumpStaticTasks(path.c_str(), g, s, ids);
        std::ifstream in(path);
        std::string line;
        check(std::getline(in, line) && line.starts_with("island\ttask\tops\t"), "dump header");
        check(!expected.empty(), "empty dump fixture");
        for (auto [c, id] : expected) {
            check(bool(std::getline(in, line)), "missing task");
            std::istringstream fields(line);
            std::vector<uint64_t> row;
            for (uint64_t x; fields >> x;) row.push_back(x);
            check(row.size() == 58 && row[0] == c && row[1] == id, "dump task id");
            check(std::accumulate(row.begin() + 10, row.end(), uint64_t{}) == row[2], "histogram count");
            check(row[6] <= row[4] && (flags == 3 || row[6] == row[4]), "dump live cost");
        }
        check(!std::getline(in, line), "extra dump row");
    }
    Result out{cut.operation, cut.islandOfNode, cut.owner, cut.commitOwner, cut.islandTaskBegin,
               cut.islandTaskEnd, {}, cut.closure, cut.traffic, cut.exported, cut.exportHotBucket,
               cut.commitKind, cut.copies, cut.islandCount, s.compute, s.mtasks.value_or(MTaskSchedule{})};
    for (const auto& node : s.nodes) {
        out.members.push_back(node.splitGroup);
        out.members.push_back(node.members.size());
        for (auto op : node.members) out.members.push_back(op.index);
    }
    return out;
}

void matrix() {
    Files files;
    for (auto src : {Source::Null, Source::Empty, Source::Predefined, Source::Placement,
                     Source::BoolDiff, Source::Profile}) {
        for (int warm : {0, 1, 2}) {
            const auto base = run(files, src, warm, 0, 1);
            check(base == run(files, src, warm, 1, 1), "L2 without L1 changed schedule");
            const auto l1 = run(files, src, warm, 2, 1);
            check(l1 == run(files, src, warm, 3, 1), "L2 stub changed schedule");
            if (warm || src == Source::BoolDiff || src == Source::Profile)
                check(l1 == base, "legacy schedule changed");
        }
    }
    const auto flat = run(files, Source::Null, 0, 0, 1, false);
    for (int flags : {1, 2, 3})
        check(flat == run(files, Source::Null, 0, flags, 1, false), "flat schedule changed");
    const auto ref = run(files, Source::Placement, 0, 2, 1, true, true);
    // Calibrated L1 reference. Enabling support for L2 must not change it.
    check(ref.closure == std::vector<uint64_t>{19008, 18720, 18656, 18688} &&
          ref.owner == Ids{0,1,0,1,2,2,3,2,0,3,3,2,0,2,3,3,2,0,1,1,2,0,1,1,
                           0,0,2,0,3,0,3,2,1,2,3,0,2,1,3,3,1,3,1,1,1,0,3,2},
          "L1 placement regression");
    check(ref.copies > 0, "fixture must exercise cloning");
    for (int threads : {1, 2, 4, 8})
        for (int rep = 0; rep < 3; ++rep)
            check(ref == run(files, Source::Placement, 0, 2, threads, true, true), "thread determinism");
    check(ref == run(files, Source::Null, 0, 2, 1, true, true), "zero-trace paths disagree");
}

void costs() {
    Fixture f;
    Schedule s;
    auto binary = [&](OperationKind kind, int width) {
        auto a = f.input("a" + std::to_string(s.units.size()), width);
        auto op = f.add(kind, {a, a});
        f.result(op, width);
        s.units.push_back(op);
        return op;
    };
    const auto one = binary(grh::op::add, 1);
    const auto narrow = binary(grh::op::add, 64);
    const auto medium = binary(grh::op::add, 128);
    const auto wide = binary(grh::op::add, 352);
    const auto mul = binary(grh::op::mul, 2048);
    const auto div = binary(grh::op::div, 4096);
    const auto concat = binary(grh::op::concat, 2048);
    const auto idx = f.input("idx", 12);
    auto read = [&](int depth) {
        const auto name = "a_" + std::to_string(depth);
        f.state(name, logic(32, depth));
        auto op = f.add(grh::op::registerReadArrayPort, {idx});
        f.g.setAttr(op, "regSymbol", name);
        f.result(op, 32);
        s.units.push_back(op);
        return op;
    };
    auto small = read(4), big = read(4096);
    const auto en = f.input("en");
    const auto write = f.add(sim::op::registerWriteArrayPort, {en, en, idx, f.input("x", 32)});
    f.g.setAttr(write, "regSymbol", std::string("a_4096"));
    s.units.push_back(write);
    const auto task = f.add(sim::op::systemTask, {en, en, idx, idx, idx});
    s.units.push_back(task);
    StaticPredefModel model;
    const auto features = buildStaticFeatures(f.g, s, task.index + 1, model);
    check(model.bodyTicks(one) > 0 && model.bodyTicks(wide) > model.bodyTicks(medium) &&
          model.bodyTicks(medium) > model.bodyTicks(narrow), "width cost");
    check(features.wideQ[concat.index] <= model.bodyQ[concat.index], "wide cost cap");
    check(features.opCodeUnits[task.index] == 3 && features.opIndexed[write.index], "task or writer features");
    check(model.bodyTicks(mul) == model.bodyTicks(div) && model.bodyTicks(mul) < 24,
          "wide arithmetic should saturate");
    check(model.bodyTicks(small) == model.bodyTicks(big) && features.wideQ[big.index] == 0, "read depth bias");
    const auto a = priceStaticState(logic(32, 4), 1, 0.10);
    const auto b = priceStaticState(logic(32, 4096), 1, 0.10);
    const auto c = priceStaticState(logic(32, 4096), 128, 0.10);
    check(a.p2Q < b.p2Q && a.p3Q < b.p3Q && b.p2Q < c.p2Q && b.p3Q <= c.p3Q &&
          b.bytes == 16384 && b.leafBytes == 4 && b.noNewExport && !a.noNewExport, "state pricing");
    check(priceStaticState(logic(1, 4), 64, 0).noNewExport, "multi-writer guard");
    auto later = task;
    later.index += 10;
    check(model.bodyTicks(later) == 1 && model.liveTicks(later) == 1 && model.wakeProb(later) == 1 &&
          model.enableProb(later) == 1 && model.stateToggleRate(later) == 0.10 &&
          model.writerCount(later) == 1, "post-cut default");
    model.inherit(wide, later);
    check(model.bodyTicks(later) == model.bodyTicks(wide), "clone did not inherit");
}

struct Dag {
    StaticPredefModel model;
    StaticPlacement data;
    transform::detail::HyperGraph h;
    std::vector<Ids> inputs, roots;
    Ids part;
    explicit Dag(uint32_t n) : inputs(n), roots(n), part(n) {
        model.bodyQ.assign(n, 256);
        data.features.depthQ.resize(n);
        data.features.wideQ.resize(n);
        data.readState.assign(n, UINT32_MAX);
    }
    void state(uint32_t owner, bool guard) {
        auto& st = data.states.emplace_back();
        static_cast<StaticStatePrice&>(st) = priceStaticState(guard ? logic(32, 4096) : logic(64), 2, 0.125);
        st.ownerVertex = owner;
        st.bits = 8 * st.bytes;
        data.readers.emplace_back();
        data.readersSat.push_back(0);
    }
    StaticRefineStats run(uint32_t p, std::span<const StaticTrial> trials = {}) {
        std::vector<Ids> refs(p, Ids(inputs.size()));
        std::vector<uint64_t> members(inputs.size()), load(p);
        model.liveQ = model.bodyQ;
        data.vertices.resize(part.size());
        h.nodeWeights.resize(part.size());
        for (uint32_t i = 0; i < inputs.size(); ++i) {
            uint64_t depth = 0;
            for (auto d : inputs[i]) depth = std::max(depth, data.features.depthQ[d]);
            data.features.depthQ[i] = depth + model.bodyQ[i];
        }
        for (uint32_t v = 0; v < part.size(); ++v) {
            const auto c = part[v];
            auto& x = data.vertices[v];
            auto stack = roots[v];
            for (auto i : roots[v]) x.depth = std::max(x.depth, data.features.depthQ[i]);
            while (!stack.empty()) {
                auto i = stack.back();
                stack.pop_back();
                if (refs[c][i]++) continue;
                members[i] |= uint64_t{1} << c;
                load[c] += model.bodyQ[i];
                x.body += model.bodyQ[i];
                x.wide += data.features.wideQ[i];
                stack.insert(stack.end(), inputs[i].begin(), inputs[i].end());
            }
            x.privateQ = x.live = x.body;
            x.liveDepth = x.depth;
            h.nodeWeights[v] = x.body;
        }
        data.detectMega(p, false);
        return refineStatic({inputs, model.bodyQ, roots, refs, members, load, part}, h, data, model, 2, trials);
    }
};

void dispersion() {
    for (bool guard : {false, true}) {
        Dag d(128);
        d.roots.resize(20);
        d.part.resize(20);
        for (uint32_t v = 0; v < 20; ++v) {
            d.part[v] = v < 3 ? 0 : v % 4;
            if (v >= 3) {
                d.roots[v] = {100 + v};
                continue;
            }
            for (uint32_t i = v * 32; i < v * 32 + 32; ++i) {
                d.model.bodyQ[i] = 4096;
                d.data.features.wideQ[i] = 8192;
                if (i % 32) d.inputs[i] = {i - 1};
            }
            d.roots[v] = {v * 32 + 31};
        }
        if (guard) {
            d.state(0, true);
            d.data.readState[0] = d.data.readState[32] = 0;
            d.data.readers[0] = {0, 1};
            d.h.edges.push_back({{0, 1}, 1000});
        }
        auto stats = d.run(4);
        const auto& a = stats.initial;
        const auto& b = stats.final;
        check(d.data.mega.size() >= 3 && b.objective < a.objective && b.collision < a.collision,
              "mega collision was not reduced");
        check(b.exports == 0 && b.bytes == 0 && b.bits == 0 && b.active == a.active && b.work == a.work &&
              b.skew[0] <= a.peak[0], "hard cap violation");
        if (guard) {
            check(d.part[0] == d.part[1], "new private array copy");
            // Coupled proposals can avoid illegal trials entirely. Exercise
            // the guard explicitly against the final placement as well.
            const StaticTrial split{{{0, (d.part[0] + 1) % 4}}};
            check(d.run(4, std::span(&split, 1)).array == 1, "private array guard");
        }
    }
}

// Each chain alone costs more than the old 250k visit ceiling to move.
// The second chain is pinned, so only an atomic saturated-reader move works.
void largeGuardedRoot() {
    constexpr uint32_t length = 130000, readers = 160;
    Dag d(2 * length + readers + 2);
    d.part.assign(readers + 2, 0);
    d.roots.resize(d.part.size());
    d.data.vertices.resize(d.part.size());
    d.data.vertices[1].pinned = true;
    d.state(0, true);
    d.data.readersSat[0] = true;
    d.data.readState[0] = 0;
    std::vector<OperationId> units(d.inputs.size());
    for (uint32_t i = 0; i < units.size(); ++i) units[i].index = i;
    d.data.units = units;
    for (uint32_t v = 0; v < 2; ++v) {
        for (uint32_t j = 1; j < length; ++j) d.inputs[v * length + j] = {v * length + j - 1};
        d.roots[v] = {(v + 1) * length - 1};
    }
    for (uint32_t v = 2; v < d.part.size(); ++v) {
        const auto i = 2 * length + v;
        d.roots[v] = {i};
        if (v == 2) d.part[v] = 1;
        else d.inputs[i] = {0};
    }
    const auto stats = d.run(2);
    check(stats.moves[0] && stats.maxMegaVisits > 250000 && stats.final.skew[0] < 1.01 &&
          !stats.final.exports && !stats.abort && d.part[0] == 1 && d.part[1] == 0, "large guarded group");
    for (uint32_t v = 3; v < d.part.size(); ++v) check(d.part[v] == 1, "split saturated reader");
}

void oracle() {
    std::mt19937 rng(8123);
    std::size_t attempts = 0, commits = 0, aborts = 0, swaps = 0;
    for (uint32_t p = 2; p <= 8; ++p) {
        for (int repeat = 0; repeat < 10; ++repeat) {
            Dag d(80);
            d.roots.resize(24);
            d.part.resize(24);
            for (uint32_t i = 0; i < 8; ++i) {
                d.state(i, i % 4 == 0);
                d.data.readState[i] = d.data.readState[i + 8] = i;
            }
            for (uint32_t i = 16; i < 80; ++i) {
                d.model.bodyQ[i] += rng() % 5000;
                d.data.features.wideQ[i] = rng() % 4096;
                const uint32_t limit = std::min(i, 48u);
                for (int j = 0; j < 3; ++j) d.inputs[i].push_back(rng() % limit);
            }
            for (uint32_t v = 0; v < 24; ++v) {
                d.part[v] = rng() % p;
                d.roots[v] = {48 + v};
                if (v < 8) d.roots[v].push_back(72 + v);
                if (v % 5 == 0) d.roots[v].push_back(v + 20);
                d.h.edges.push_back({{v, (v + 1) % 24}, 20});
            }
            d.data.vertices.resize(24);
            d.data.vertices[0].pinned = true;
            const auto pinned = d.part[0];
            std::vector<StaticTrial> trials;
            for (unsigned j = 0; j < 360; ++j) {
                const uint32_t v = rng() % 24, u = (v + 1 + rng() % 23) % 24;
                const uint32_t dst = (d.part[v] + 1 + rng() % (p - 1)) % p;
                StaticTrial t{{{v, dst}}, j % 4 == 0 ? 2u : 32768u};
                if (j % 3 == 1) t.moves.push_back({u, dst});
                if (j % 3 == 2) t.moves = {{v, d.part[u]}, {u, d.part[v]}};
                trials.push_back(std::move(t));
            }
            auto stats = d.run(p, trials);
            check(d.part[0] == pinned, "pinned vertex moved");
            attempts += stats.trials - stats.pin;
            commits += stats.moves[0];
            aborts += stats.abort;
            swaps += stats.swaps;
        }
    }
    check(attempts >= 10000 && commits > 0 && swaps > 0 && aborts > 0, "insufficient oracle coverage");
    std::cout << "oracle transactions=" << attempts << " commits=" << commits
              << " swaps=" << swaps << " aborts=" << aborts << '\n';
    for (auto p : {1u, 64u}) {
        Dag tiny(2);
        tiny.part[0] = p - 1;
        tiny.roots[0] = {0};
        tiny.roots[1] = {1};
        check(tiny.run(p).final.active == 2, "island mask boundary");
    }
}

// TODO(L2): correlation identities, width-sensitive equality, clock fanout,
// array cell activity and terminal-only attenuation.
} // namespace

int main() {
    try {
        costs();
        dispersion();
        largeGuardedRoot();
        oracle();
        matrix();
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
