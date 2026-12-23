#include "core/transform.hpp"
#include "ingest/ingest.hpp"
#include "transform/grhsim-emit/shape.hpp"
#include "transform/grhsim-partition/partition.hpp"
#include "transform/pass_factory.hpp"
#include "../../lib/transform/grhsim-partition/effect-census.hpp"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>

namespace {
using namespace wolvrix::lib;
using namespace core;
namespace fs = std::filesystem;
namespace partition = transform::partition;

const fs::path fixtures = WOLVRIX_MT_FIXTURES;

void require(bool ok, const std::string& why) {
    if (!ok) throw std::runtime_error(why);
}

std::string read(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    require(bool(file), path.string());
    return {std::istreambuf_iterator<char>(file), {}};
}

void checkBytePublications() {
    using transform::emit::ActivityPlan;
    ActivityPlan plan;
    plan.gsimByteDispatch = true;
    plan.eventTwoLayer = true;
    plan.parallel = true;
    // The publisher owns slots [0, 76). Byte 8 is private, byte 9 is
    // shared, and byte 15 has multiple unordered external producers.
    plan.taskEnd.assign(76, 76);
    plan.taskEnd.resize(128, 128);
    plan.orderedByte.resize(16, false);
    const ActivityPlan::WordMask target{1, 0x8000000000001201ULL, 0x1000};
    const auto direct = plan.markComputeActive(target, {}, 0);
    require(direct.find("Sync<false>::orByte(active_[8], 1U)") != direct.npos &&
            direct.find("again |= Sync::orBackwardByte(active_[9], 18U, 16U)") != direct.npos &&
            direct.find("Sync::orByte(active_[15], 128U)") != direct.npos,
            "cross-word byte ownership or backward mask mismatch");
    const auto aggregate = plan.flushAccumulator(target, "bits", 0);
    require(aggregate.find("(bits) >> 8") != aggregate.npos &&
            aggregate.find("(bits) >> 56") != aggregate.npos &&
            aggregate.find("active_[10]") == aggregate.npos &&
            aggregate.find("pendingByte") == aggregate.npos, "incorrect remote mask extraction");
    const auto change = plan.publishWord(target, 0, {}, {}, "mask", "changed");
    require(change.find("changed << 7") != change.npos && change.find("active_[9]") != change.npos,
            "missing remote change publication");
    plan.dynamicCounts = true;
    require(plan.markComputeActive({1, 0x101}, "bits", 0) == "countActive(1, bits);",
            "missing dynamic attempt accounting");
    plan.dynamicCounts = false;
    plan.parallel = false;
    require(plan.markComputeActive({1, 0x101}, "bits", 0) == "activateWord(1, bits);",
            "unexpected scalar dispatch expansion");
}

void emitModel(const fs::path& dir, int threads, bool all, bool counts) {
    ingest::IngestRequest request;
    request.sources.push_back({ingest::SourceLanguage::SystemVerilog, fixtures / "design.sv", "test"});
    request.tops = {"top"};
    auto result = ingest::readSources(request);
    for (const auto& diagnostic : result.diagnostics) std::cerr << diagnostic.message << '\n';
    require(result.success(), "SV ingestion failed");
    auto& design = *result.design;
    SessionStore session;
    const auto run = [&](std::string_view name, std::initializer_list<std::string_view> args = {}) {
        std::string message;
        auto pass = transform::makePass(name, {args.begin(), args.size()}, message);
        require(bool(pass), message);
        PassManager manager(PassManagerOptions{.session = &session});
        manager.addPass(std::move(pass));
        PassDiagnostics diagnostics;
        const auto status = manager.run(design, diagnostics);
        for (const auto& entry : diagnostics.messages()) message += entry.message + "\n";
        require(status.success, std::string(name) + " " + message);
    };
    run("hier-flatten", {"-sym-protect=stateful"});
    for (auto step : {"two-state", "import", "normalize", "fold", "share", "cheapen", "state"})
        run(std::string("grhsim-simplify-") + step);
    run("grhsim-partition-decode");
    run("grhsim-simplify-verify");
    const auto count = "-sim-threads=" + std::to_string(threads);
    run("grhsim-partition-cones", {"-partition-mode=event-two-layer", "-capacity=4", count,
                                   all ? "-threads-dpi=all" : "-threads-dpi=none"});
    run("grhsim-partition-coarsen");
    run("grhsim-partition-merge");
    run("grhsim-partition-verify-events");
    const auto schedule = partition::readSchedule(*design.findGraph("top"));
    std::cerr << threads << "T slots " << schedule.compute.size() << " NBA "
              << std::ranges::count_if(schedule.states, [](auto& s) { return !s.nba.empty(); }) << '\n';
    require(std::ranges::any_of(schedule.states, [](auto& s) { return !s.nba.empty() && !s.writers.empty(); }),
            "missing cyclic NBA suffix");
    require(std::ranges::any_of(schedule.states, [](auto& s) { return s.writers.size() > 1; }),
            "missing in-place writer order");
    if (threads > 1) {
        require(schedule.mtasks && schedule.mtasks->crossThreadWaits, "no cross-thread synchronization");
        require(std::ranges::any_of(schedule.mtasks->tasks, [](auto& m) { return m.slotBegin % 8; }),
                "missing partial-byte boundary");
    }
    const auto& graph = *design.findGraph("top");
    std::set<std::string_view> required{"swap_a", "swap_b", "step_q", "masked", "priority_q"};
    for (const auto& state : schedule.states) {
        const auto symbol = graph.symbolText(graph.operationSymbol(state.declaration));
        if (!required.erase(symbol)) continue;
        if (symbol == "masked" || symbol == "priority_q")
            require(state.writers.size() > 1, "missing write priority after partitioning");
        if (symbol == "step_q" && threads > 1)
            require(std::ranges::any_of(state.readers, [&](auto u) {
                return schedule.nodes[u].snEvent->kind == partition::EventKind::Top;
            }), "missing Top reader");
    }
    require(required.empty(), "missing test register");
    const auto dynamic = counts ? "-dynamic-counts=1" : "-dynamic-counts=0";
    run("grhsim-partition-local");
    run("grhsim-partition-shape", {"-dispatch=gsim-byte", "-max-function-ops=2", dynamic});
    run("grhsim-partition-verify-plan");
    run("grhsim-partition-skeleton", {"-dispatch=gsim-byte", "-max-function-ops=2", dynamic});
    run("grhsim-emit", {"-output=" + dir.string(), dynamic});
    const auto header = read(dir / "grhsim_top_internal.hpp");
    require(header.find("using Sync = grh_runtime::Sync<(SimThreads > 1)>;") != header.npos,
            "missing unified synchronization policy");
    require((header.find("grh_runtime::ComputePlan ") != header.npos) == (threads > 1), "adaptive plans");
    require((header.find("ThreadPool mt_pool_") != header.npos) == (threads > 1), "pool membership");
    constexpr std::string_view marker = "static constexpr std::size_t offsets[] = {";
    const auto begin = header.find(marker);
    require((begin != header.npos) == (threads > 2), "unexpected activity layout");
    if (threads > 2 && schedule.mtasks) {
        std::istringstream entries(header.substr(begin + marker.size()));
        std::set<std::size_t> seen;
        std::vector<std::size_t> offsets((schedule.compute.size() + 63) / 64 * 8);
        for (auto& offset : offsets) {
            char comma;
            require((entries >> offset >> comma) && comma == ',' && seen.insert(offset).second,
                    "missing or aliased activity byte");
        }
        for (const auto& task : schedule.mtasks->tasks) {
            const auto first = (task.slotBegin + 7) / 8;
            const auto end = (task.slotBegin + task.slotCount) / 8;
            for (auto b = first; b < end; ++b) {
                require(offsets[first] % 64 == 0 && offsets[b] == offsets[first] + (b - first),
                        "unaligned or fragmented whole-byte activity span");
            }
        }
    }
    require((header.find("p_event_run_1()") != header.npos) == (threads > 1 && !counts),
            "event sequence missing or instrumented event dispatched in parallel");
    if (schedule.mtasks) {
        // Rebuild dependencies without the initial assignment. A future
        // schedule can run formerly local predecessors on another lane.
        std::map<unsigned, unsigned> fanout;
        for (auto u : schedule.compute)
            for (auto op : schedule.nodes[u].snEvent->detectors) ++fanout[op.index];
        for (auto mode : {"full", "top", "sparse"}) {
            const bool sparse = std::string_view(mode) == "sparse";
            if (sparse && header.find("p_compute_event_sparse()") == header.npos) continue;
            using namespace partition;
            const auto& tasks = schedule.mtasks->tasks;
            std::vector<NodeId> owner(schedule.nodes.size(), noNode);
            std::vector<bool> keep(tasks.size());
            std::vector<std::set<NodeId>> before(tasks.size());
            std::map<unsigned, NodeId> effect;
            const auto link = [&](NodeId u, NodeId v) {
                if (u == noNode || v == noNode || u == v) return;
                require(u < v, "backward projected edge");
                before[v].insert(u);
            };
            for (const auto& task : tasks) {
                const auto nodes = std::span(schedule.compute).subspan(task.slotBegin, task.slotCount);
                bool retained = std::string_view(mode) == "full" || task.hasTop;
                if (sparse) {
                    for (auto u : nodes)
                        for (auto op : schedule.nodes[u].snEvent->detectors)
                            retained |= fanout.at(op.index) <= 64;
                }
                if (!retained) continue;
                keep[task.id] = true;
                for (auto u : nodes) {
                    owner[u] = task.id;
                    for (auto op : schedule.nodes[u].members) effect[op.index] = task.id;
                }
            }
            for (const auto& net : schedule.boundaries)
                if (net.producer != noNode)
                    for (auto u : net.consumers) link(owner[net.producer], owner[u]);
            for (const auto& state : schedule.states) {
                for (auto w : state.writers) {
                    for (auto r : state.readers) link(owner[r], owner[w]);
                    for (auto prev : state.writers) {
                        if (prev == w) break;
                        link(owner[prev], owner[w]);
                    }
                }
            }
            NodeId prev = noNode;
            for (auto op : orderedEffects(graph)) {
                if (!effect.contains(op.index) || relaxEffectOrder(graph, op, schedule.threadsDpi)) continue;
                link(prev, effect.at(op.index));
                prev = effect.at(op.index);
            }
            const auto pred = projectMTaskPredecessors(graph, schedule, keep);
            for (const auto& task : tasks) {
                auto& ancestors = before[task.id];
                const auto direct = ancestors;
                std::set<NodeId> indirect;
                for (auto id : direct) indirect.insert(before[id].begin(), before[id].end());
                ancestors.insert(indirect.begin(), indirect.end());
                auto reduced = direct;
                for (auto id : indirect) reduced.erase(id);
                require(std::equal(pred[task.id].begin(), pred[task.id].end(), reduced.rbegin(), reduced.rend()),
                        "incorrect reduced task graph for " + std::string(mode));
            }
        }
    }
    bool workerEvent = false, serialProjection = false;
    bool scalarReduction = false;
    const bool incoming = header.find("grh_incoming_{}") != header.npos;
    std::map<std::size_t, std::pair<std::size_t, std::size_t>> spans;
    bool published = false, drained = false, initialized = false, combined = false;
    bool archived = false, sparseRead = false, sharedWrite = false;
    require(!incoming || (threads > 1 && !counts), "unexpected split notification storage");
    if (threads > 1 && !counts) require(incoming, "missing full-byte publication coverage");
    const auto manifest = read(dir / "manifest.json");
    // A previous emission may have left more translation units in this directory.
    for (const auto& file : fs::directory_iterator(dir)) {
        if (file.path().extension() != ".cpp" ||
            manifest.find("\"" + file.path().filename().string() + "\"") == manifest.npos)
            continue;
        const auto code = read(file.path());
        published |= code.find("Sync<false>::orByte(grh_incoming_[") != code.npos;
        drained |= code.find("auto* src0 = &grh_incoming_[") != code.npos;
        initialized |= code.find("grh_incoming_.fill(0)") != code.npos;
        archived |= code.find("archive.field(grh_incoming_)") != code.npos;
        sparseRead |= code.find(" | grh_incoming_[") != code.npos;
        sharedWrite |= code.find("orByte(grh_incoming_[static_cast") != code.npos;
        require(code.find("orBackwardByte(grh_incoming_") == code.npos, "split backward notification");
        constexpr std::string_view drain = "auto* dst = &active_[";
        for (auto pos = code.find(drain); pos != code.npos; pos = code.find(drain, pos + drain.size())) {
            const auto task = code.rfind("_task_", pos);
            require(schedule.mtasks && task != code.npos, "drain outside a task");
            const auto& owner = schedule.mtasks->tasks.at(std::stoul(code.substr(task + 6)));
            const auto first = std::stoul(code.substr(pos + drain.size()));
            const auto body = code.substr(pos, code.find("\n    }", pos) - pos);
            const auto loop = body.find("i < ");
            require(loop != body.npos, "missing notification loop");
            const auto size = std::stoul(body.substr(loop + 4));
            require(size && first * 8 >= owner.slotBegin &&
                    (first + size) * 8 <= owner.slotBegin + owner.slotCount,
                    "notification loop includes a shared endpoint or another task");
            const bool second = body.find("auto* src1") != body.npos;
            combined |= second;
            require(body.find(second ? "dst[i] |= src0[i] | src1[i];" : "dst[i] |= src0[i];") != body.npos,
                    "missing incoming byte contribution");
            constexpr std::string_view source = "auto* src0 = &grh_incoming_[";
            const auto start = body.find(source);
            require(start != body.npos, "missing first notification source");
            const auto offset = std::stoul(body.substr(start + source.size()));
            const auto range = std::pair{owner.slotBegin, offset + size * (1 + second)};
            require(offset % 64 == 0 && spans.emplace(offset, range).first->second == range,
                    "inconsistent per-task notification range");
            for (int i = 0; i <= int(second); ++i) {
                const auto index = std::to_string(i);
                const auto addr = "src" + index + " = &grh_incoming_[" + std::to_string(offset + i * size) + "]";
                require(body.find(addr) != body.npos &&
                        body.find("std::memset(src" + index + ", 0, " + std::to_string(size) + ");") != body.npos,
                        "notification merge and clear ranges differ");
            }
        }
        scalarReduction |= code.find(" |= scalarActivityMask(change_mask & ") != code.npos;
        if (threads > 1) {
            for (const std::string name : {"p_compute_top_run", "p_compute_event_sparse"}) {
                const auto start = code.find("::" + name + "()");
                if (start == code.npos) continue;
                const auto body = code.substr(start, code.find("\n}", start) - start);
                const auto prefix = "again |= " + name + "_task_";
                if (body.find(prefix) == body.npos) continue;
                serialProjection = true;
                require(body.find("> tasks{{") != body.npos && body.find("> pred{") != body.npos &&
                        body.find(".call(this)") == body.npos && body.find(".run(mt_pool_") == body.npos,
                        "serial projection must retain both tables and call tasks directly");
                auto next = body.find("> pred{");
                const auto child = "->" + name + "_task_";
                for (auto pos = body.find(child); pos != body.npos; pos = body.find(child, pos + 1)) {
                    const auto begin = pos + 2;
                    const auto call = body.substr(begin, body.find(';', begin) - begin);
                    next = body.find("again |= " + call + ";", next);
                    require(next != body.npos, "serial task omitted or out of order");
                    ++next;
                }
            }
        }
        if (const auto start = code.find("::p_event_run_1()"); start != code.npos) {
            const auto end = code.find("\n}", start);
            workerEvent |= code.find("p_event_scope_", start) < end;
        }
    }
    require(published == incoming && drained == incoming && initialized == incoming &&
            combined == incoming && archived == incoming,
            "incomplete split notification lifecycle");
    if (incoming && threads == 2)
        require(sparseRead && sharedWrite, "missing sparse guard or shared publication coverage");
    std::size_t end = 0;
    for (const auto& [offset, range] : spans) {
        require(end <= offset, "overlapping notification buffers");
        end = range.second;
    }
    if (incoming)
        require(header.find("std::array<std::uint8_t, " + std::to_string(end) + "> grh_incoming_{}") != header.npos,
                "notification ranges do not match allocated storage");
    require(scalarReduction == !counts, "multi-byte change masks must keep independent scalar contributions");
    if (threads > 1 && !counts)
        require(workerEvent, "worker Event sequence contains no scopes");
    if (threads > 1) {
        require(serialProjection, "missing direct dispatch for small projected graph");
        for (auto token : {"p_compute_event_fast_", "p_compute_event_slow_", "p_compute_batch_",
                           "event_dirty_", "output_dirty_", "output_port_dirty_"})
            require(header.find(token) != std::string::npos, std::string("missing ") + token);
    }
    require((manifest.find("\"sim_threads\": " + std::to_string(threads)) != std::string::npos) == (threads > 1),
            "sim_threads in manifest");
    require((read(dir / "Makefile").find("-pthread") != std::string::npos) == (threads > 1), "thread flags");
}

void execute(const fs::path& dir, int threads, bool sanitize) {
    std::ofstream makefile(dir / "runner.mk");
    makefile << "include Makefile\n"
             << "CPPFLAGS += -I" WOLVRIX_MT_FST_INCLUDE " -I.\n"
             << (threads > 1 ? "CPPFLAGS += -DPARALLEL_MODEL\n" : "")
             << "CXXFLAGS += " << (sanitize ? "-fsanitize=thread -O1 -g" : "") << "\n"
             << "runner: $(ARCHIVE) " << (fixtures / "runner.cpp").string() << "\n"
             << "\t$(CXX) $(CPPFLAGS) $(CXXFLAGS) " << (fixtures / "runner.cpp").string()
             << " $(ARCHIVE) " WOLVRIX_MT_FST_LIBRARY " -lz -o $@\n"
             << "check: runner\n"
             << "\tTSAN_OPTIONS=halt_on_error=1 ./runner > output.txt\n"
             << "\tmv state.txt original.txt\n"
             << "\tGRHSIM_NO_PIN=1 TSAN_OPTIONS=halt_on_error=1 ./runner resume > replay.txt\n"
             << "\tcmp output.txt replay.txt && cmp original.txt state.txt\n";
    if (threads == 4 && !sanitize)
        makefile << "\t./runner resume one-cpu > single-cpu.txt\n"
                 << "\tcmp output.txt single-cpu.txt && cmp original.txt state.txt\n";
    makefile.close();
    const auto command = "make -C \"" + dir.string() + "\" -f runner.mk -j6 CXX=clang++ check > \"" +
                         (dir / "run.log").string() + "\" 2>&1";
    if (std::system(command.c_str()) != 0) throw std::runtime_error(read(dir / "run.log"));
    const auto output = read(dir / "output.txt");
    for (auto token : {"lane ", "step ", "replica ", "table ", "gate "})
        require(output.find(token) != std::string::npos, std::string("missing task ") + token);
    require(fs::file_size(dir / "trace.fst") && fs::file_size(dir / "state.txt"), "empty trace");
    for (auto file : {"output.txt", "state.txt"})
        require(read(dir / file) == read(dir.parent_path() / "1" / file), "mismatch " + (dir / file).string());
}
} // namespace

int main() {
    try {
        checkBytePublications();
        setenv("WOLVRIX_GRHSIM_SNAPSHOT", "1", 1);
        setenv("WOLVRIX_GRHSIM_WAVEFORM", "1", 1);
        const auto root = fs::path(std::getenv("TMPDIR") ? std::getenv("TMPDIR") : WOLVRIX_MT_ARTIFACTS) /
                          "grhsim-multithread-exec";
        const auto check = [&](int threads, bool all, bool sanitize, bool counts = false) {
            const auto name = counts ? "tsan-counts" : "tsan-" + std::to_string(threads);
            const auto dir = root / (sanitize ? name : std::to_string(threads));
            fs::create_directories(dir);
            emitModel(dir, threads, all, counts);
            execute(dir, threads, sanitize);
        };
        for (int threads : {1, 2, 4, 8}) check(threads, threads == 8, false);
        // At 2T the fixture also packs a full byte with local notifications.
        check(2, false, true);
        check(4, true, true);
        check(8, true, true);
        check(4, false, true, true);
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
