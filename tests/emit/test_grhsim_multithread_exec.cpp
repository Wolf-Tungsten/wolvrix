#include "core/transform.hpp"
#include "ingest/ingest.hpp"
#include "transform/grhsim-emit/shape.hpp"
#include "transform/grhsim-partition/partition.hpp"
#include "transform/pass_factory.hpp"
#include "../../lib/transform/grhsim-partition/effect-census.hpp"
#include "../../lib/transform/grhsim-event-session.hpp"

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
    plan.taskBytes.resize(17);
    plan.byteBySlot.resize(128);
    for (unsigned i = 0; i < 128; ++i) {
        const auto part = i >= 76 && i < 80 ? 16 : i / 8;
        plan.byteBySlot[i] = part;
        plan.taskBytes[part].mask |= 1u << (i % 8);
    }
    plan.taskBytes[9].next = 16;
    const auto split = plan.markComputeActive(target, {}, 0);
    require(split.find("Sync<false>::orByte(active_[9], 2U)") != split.npos &&
            split.find("again |= Sync::orBackwardByte(active_[16], 16U, 16U)") != split.npos &&
            plan.rearm(76).find("active_[16], 16U") != std::string::npos,
            "a logical byte must publish and rearm in distinct consumer slots");
    plan.byteBySlot.clear();
    plan.taskBytes.clear();
    plan.dynamicCounts = true;
    require(plan.markComputeActive({1, 0x101}, "bits", 0) == "countActive(1, bits);",
            "missing dynamic attempt accounting");
    plan.dynamicCounts = false;
    plan.parallel = false;
    require(plan.markComputeActive({1, 0x101}, "bits", 0) == "activateWord(1, bits);",
            "unexpected scalar dispatch expansion");
}

void emitModel(const fs::path& dir, int threads, bool all, bool counts, bool filters = false) {
    ingest::IngestRequest request;
    request.sources.push_back({ingest::SourceLanguage::SystemVerilog, fixtures / (filters ? "filters.sv" : "design.sv"), "test"});
    request.tops = {"top"};
    auto result = ingest::readSources(request);
    for (const auto& diagnostic : result.diagnostics) std::cerr << diagnostic.message << '\n';
    require(result.success(), "SV ingestion failed");
    auto& design = *result.design;
    SessionStore session;
    const auto run = [&](std::string_view name, std::initializer_list<std::string_view> args = {}) {
        std::string message;
        std::vector<std::string_view> arguments(args);
        if (name == "grhsim-partition-skeleton") arguments.push_back("-gen-snapshot=1");
        if (name == "grhsim-partition-shape") arguments.push_back("-gen-waveform=1");
        auto pass = transform::makePass(name, arguments, message);
        require(bool(pass), message);
        PassManager manager(PassManagerOptions{.session = &session});
        manager.addPass(std::move(pass));
        PassDiagnostics diagnostics;
        const auto status = manager.run(design, diagnostics);
        for (const auto& entry : diagnostics.messages()) message += entry.message + "\n";
        require(status.success, std::string(name) + " " + message);
    };
    run("hier-flatten", {"-sym-protect=stateful"});
    if (filters) run("slice-index-const");
    for (auto step : {"two-state", "import", "normalize", "fold", "share", "cheapen", "state"})
        run(std::string("grhsim-simplify-") + step);
    run("grhsim-partition-decode");
    run("grhsim-simplify-verify");
    const auto count = "-sim-threads=" + std::to_string(threads);
    if (filters) {
        run("grhsim-partition-cones", {"-partition-mode=event-two-layer", "-capacity=1", "-in-memory", count,
                                       threads == 16 ? "-cache-groups=2" : "-cache-groups=1"});
        run("grhsim-partition-coarsen", {"-in-memory"});
        run("grhsim-partition-merge", {"-in-memory"});
        run("grhsim-partition-verify-events", {"-in-memory"});
        run("grhsim-partition-local");
        run("grhsim-partition-shape", {"-dispatch=gsim-byte", "-elide-perf-counters=1", "-backdoor=1"});
        run("grhsim-partition-verify-plan");
        namespace staged = transform::event_staged;
        const auto& plan = requireSessionValue<staged::SessionPlan>(
            &session, staged::planSessionKey(*design.findGraph("top")));
        const auto& a = plan.shape->activity;
        const auto bothWidths = [](const auto& filters) {
            return std::ranges::any_of(filters, [](const auto& row) { return row.second.limbs; }) &&
                   std::ranges::any_of(filters, [](const auto& row) { return !row.second.limbs; });
        };
        require(a.leafTables.size() == 16, "missing per-leaf table ranges");
        require(bothWidths(a.stateFilters) && bothWidths(a.valueFilters), "missing bit or limb filters");
        run("grhsim-partition-skeleton", {"-dispatch=gsim-byte", "-elide-perf-counters=1"});
        run("grhsim-emit", {"-output=" + dir.string(), "-backdoor=1"});
        return;
    }
    // Keep enough independent boxes to exercise byte publication on all 16 lanes.
    run("grhsim-partition-cones", {"-partition-mode=event-two-layer", threads == 16 ? "-capacity=1" : "-capacity=4", count,
                                   threads == 4 || threads == 16 ? "-cache-groups=2" : "-cache-groups=1",
                                   all ? "-threads-dpi=all" : "-threads-dpi=none"});
    run("grhsim-partition-coarsen");
    run("grhsim-partition-merge");
    run("grhsim-partition-verify-events");
    const auto schedule = partition::readSchedule(*design.findGraph("top"));
    require(schedule.cacheGroups == (threads == 4 || threads == 16 ? 2 : 1), "lost topology");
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
    run("grhsim-partition-shape", {"-dispatch=gsim-byte", "-max-function-ops=2", "-backdoor=1", dynamic});
    run("grhsim-partition-verify-plan");
    run("grhsim-partition-skeleton", {"-dispatch=gsim-byte", "-max-function-ops=2", dynamic});
    run("grhsim-emit", {"-output=" + dir.string(), "-backdoor=1", dynamic});
    const auto runtime = read(dir / "grhsim_top_runtime.hpp");
    const auto source = read(dir / "grhsim_top_runtime.cpp");
    require((source.find("Priority::Remaining") != source.npos) == (schedule.cacheGroups > 1),
            "whole-plan selection must be confined to multi-group models");
    require((source.find("Priority::Queue") != source.npos) == (schedule.cacheGroups > 1),
            "queue-aware scheduling must be confined to multi-group models");
    require(runtime.find("#define GRHSIM_SIM_GROUPS " + std::to_string(schedule.cacheGroups) + "\n") != runtime.npos &&
            runtime.find("#define GRHSIM_SIM_GROUP_CORES " + std::to_string(threads / schedule.cacheGroups) + "\n")
                != runtime.npos, "incorrect cache topology macros");
    const auto header = read(dir / "grhsim_top_internal.hpp");
    require(header.find("using Sync = grh_runtime::Sync<(SimThreads > 1)>;") != header.npos,
            "missing unified synchronization policy");
    require((header.find("grh_runtime::ComputePlan ") != header.npos) == (threads > 1), "adaptive plans");
    require((header.find("ThreadPool mt_pool_") != header.npos) == (threads > 1), "pool membership");
    constexpr std::string_view marker = " offsets[] = {";
    const auto begin = header.find(marker);
    require((begin != header.npos) == (threads > 1), "unexpected activity layout");
    std::vector<std::size_t> offsets, heads;
    if (schedule.mtasks) {
        std::istringstream entries(header.substr(begin + marker.size()));
        constexpr std::string_view link = " parts[] = {";
        const auto pos = header.find(link, begin);
        require(pos != header.npos, "missing dynamic publication chains");
        std::istringstream parts(header.substr(pos + link.size()));
        std::set<std::size_t> seen, lines;
        const auto padded = (schedule.compute.size() + 63) / 64 * 8;
        const auto partial = std::ranges::count_if(schedule.mtasks->tasks, [](const auto& t) { return t.slotBegin % 8; });
        offsets.resize(padded + partial);
        std::vector<std::size_t> links(offsets.size());
        for (auto& offset : offsets) {
            char comma;
            require((entries >> offset >> comma) && comma == ',' && seen.insert(offset).second,
                    "missing or aliased activity byte");
        }
        for (auto& part : links) {
            char comma;
            require((parts >> part >> comma) && comma == ',', "missing byte part");
        }
        for (const auto& task : schedule.mtasks->tasks) {
            std::size_t head = 0;
            for (auto slot = task.slotBegin; slot < task.slotBegin + task.slotCount; ++slot) {
                auto b = slot / 8;
                unsigned hops = 0;
                while (!(links.at(b) & (1u << (slot % 8)))) {
                    b = links[b] >> 8;
                    require(b && ++hops < 8, "missing or cyclic activity mask");
                }
                if (slot == task.slotBegin) {
                    head = offsets[b];
                    heads.push_back(head);
                    require(head % 64 == 0, "task must start on a private cache line");
                }
                require(offsets[b] == head + (slot / 8 - task.slotBegin / 8), "fragmented task bytes");
                if ((slot == task.slotBegin || slot % 8 == 0) && offsets[b] % 64 == 0)
                    require(lines.insert(offsets[b] / 64).second, "tasks share a physical cache line");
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
    bool atomicIncoming = false, splitLines = false;
    bool groupedTests = false;
    bool groupedPublications = false;
    std::map<std::size_t, std::size_t> firstSources;
    std::string sourceTable;
    bool colocated = false;
    require(!incoming || (threads > 1 && !counts), "unexpected split notification storage");
    if (threads > 1 && !counts) require(incoming, "missing full-byte publication coverage");
    const auto manifest = read(dir / "manifest.json");
    // A previous emission may have left more translation units in this directory.
    for (const auto& file : fs::directory_iterator(dir)) {
        const auto extension = file.path().extension();
        if ((extension != ".cpp" && extension != ".hpp") ||
            manifest.find("\"" + file.path().filename().string() + "\"") == manifest.npos)
            continue;
        const auto code = read(file.path());
        require(code.find("getenv(") == code.npos, "environment lookup in " + file.path().string());
        if (extension != ".cpp") continue;
        groupedPublications |= code.find("if ((grh_active_mask_") != code.npos;
        const auto binding = code.find("p_compute_event_fast_plan_.bindSources(grh_incoming_, sources);");
        if (binding != code.npos) {
            const auto table = code.rfind(" sources{\n", binding);
            require(table != code.npos && sourceTable.empty(), "missing or duplicate prefetch table");
            sourceTable = code.substr(table, binding - table);
        }
        for (auto task = code.find("::p_compute_event_fast_task_"); task != code.npos && !colocated;
             task = code.find("::p_compute_event_fast_task_", task + 1)) {
            const auto end = code.find("\n}", task);
            const auto call = code.find("p_compute_batch_", task);
            if (end == code.npos || call >= end) continue;
            const auto batch = code.substr(call, code.find('(', call) - call);
            const auto next = code.find("::p_compute_batch_", end);
            colocated = next != code.npos && code.compare(next + 2, batch.size() + 1, batch + "(") == 0;
        }
        for (unsigned first = 1; first <= 32; first <<= 1) {
            for (unsigned width : {3U, 4U}) {
                const auto mask = ((1U << width) - 1U) * first;
                groupedTests |= code.find("if ((pendingByte & " + std::to_string(mask) + "U) != 0) {\n"
                                          "            if ((pendingByte & " + std::to_string(first) +
                                          "U) != 0) {") != code.npos;
            }
        }
        published |= code.find("Sync<false>::orByte(grh_incoming_[") != code.npos;
        atomicIncoming |= code.find("Sync::orByte(grh_incoming_[") != code.npos;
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
            constexpr std::string_view call = "Sync::drain<";
            const auto loop = body.find(call);
            require(loop != body.npos, "missing notification loop");
            const auto size = std::stoul(body.substr(loop + call.size()));
            const auto head = heads.at(owner.id);
            const auto stop = head + (owner.slotBegin + owner.slotCount + 7) / 8 - owner.slotBegin / 8;
            require(size && offsets.at(first) >= head && offsets.at(first) + size <= stop,
                    "notification loop exceeds the consumer's physical bytes");
            if (schedule.cacheGroups == 1)
                require(first * 8 >= owner.slotBegin && (first + size) * 8 <= owner.slotBegin + owner.slotCount,
                        "single-group notification loop includes a shared endpoint");
            const bool second = body.find("auto* src1") != body.npos;
            combined |= second;
            constexpr std::string_view source = "auto* src0 = &grh_incoming_[";
            const auto start = body.find(source);
            require(start != body.npos, "missing first notification source");
            const auto offset = std::stoul(body.substr(start + source.size()));
            firstSources.emplace(owner.id, offset);
            constexpr std::string_view other = "auto* src1 = &grh_incoming_[";
            const auto position = body.find(other);
            require(!second || position != body.npos, "missing second notification source");
            const auto stride = second ? std::stoul(body.substr(position + other.size())) - offset : size;
            require(stride == size || (schedule.cacheGroups == 2 && stride == (size + 63) / 64 * 64),
                    "invalid notification plane spacing");
            splitLines |= stride > size;
            const auto range = std::pair{owner.slotBegin, offset + size + second * stride};
            require(offset % 64 == 0 && spans.emplace(offset, range).first->second == range,
                    "inconsistent per-task notification range");
            for (int i = 0; i <= int(second); ++i) {
                const auto index = std::to_string(i);
                const auto addr = "src" + index + " = &grh_incoming_[" + std::to_string(offset + i * stride) + "]";
                const auto arguments = second && schedule.cacheGroups > 1 ? "src0, src1" : "src" + index;
                require(body.find(addr) != body.npos &&
                        body.find("Sync::drain<" + std::to_string(size) + ">(dst, " + arguments + ");") != body.npos,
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
    const bool dual = incoming && schedule.cacheGroups == 2;
    if (dual) require(colocated, "missing dual-group task entry before its first batch");
    require(groupedTests == dual, "incorrect dual-group pending byte guards");
    require(groupedPublications == dual, "incorrect dual-group publication guards");
    require((source.find("__builtin_prefetch(step.source") != source.npos) == (schedule.cacheGroups == 2),
            "unexpected prefetch runtime");
    require(!sourceTable.empty() == dual, "incorrect notification prefetch binding");
    if (dual) {
        std::string expected = " sources{\n";
        for (const auto& task : schedule.mtasks->tasks) {
            const auto offset = firstSources.find(task.id);
            expected += "        " + (offset == firstSources.end() ? "std::numeric_limits<std::size_t>::max()" :
                                     std::to_string(offset->second)) + ",\n";
        }
        require(sourceTable == expected + "    };\n    ", "prefetch table does not match notification sources");
    }
    require(atomicIncoming == dual && splitLines == dual, "incorrect dual-group publication coverage");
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

void execute(const fs::path& dir, int threads, bool sanitize, bool filters = false) {
    const auto runner = (fixtures / (filters ? "filters.cpp" : "runner.cpp")).string();
    std::ofstream makefile(dir / "runner.mk");
    makefile << "include Makefile\n"
             << "CPPFLAGS += -I" WOLVRIX_MT_FST_INCLUDE " -I.\n"
             << (threads > 1 ? "CPPFLAGS += -DPARALLEL_MODEL\n" : "")
             << "CXXFLAGS += " << (sanitize ? "-fsanitize=thread -O1 -g" : "") << "\n"
             << "runner: $(ARCHIVE) " << runner << "\n"
             << "\t$(CXX) $(CPPFLAGS) $(CXXFLAGS) " << runner
             << " $(ARCHIVE) " WOLVRIX_MT_FST_LIBRARY " -lz -o $@\n"
             << "check: runner\n"
             << "\t"
             << "TSAN_OPTIONS=halt_on_error=1 ./runner > output.txt\n"
             << "\tmv state.txt original.txt\n"
             << "\tTSAN_OPTIONS=halt_on_error=1 ./runner unpinned > replay.txt\n"
             << "\tcmp output.txt replay.txt && cmp original.txt state.txt\n";
    if (threads == 4 && !sanitize)
        makefile << "\t./runner resume one-cpu > single-cpu.txt\n"
                 << "\tcmp output.txt single-cpu.txt && cmp original.txt state.txt\n";
    if (threads == 16)
        makefile << "\tTSAN_OPTIONS=halt_on_error=1 ./runner grouped > grouped.txt\n"
                 << "\tcmp output.txt grouped.txt && cmp original.txt state.txt\n"
                 << "\tTSAN_OPTIONS=halt_on_error=1 ./runner flat > flat.txt\n"
                 << "\tcmp output.txt flat.txt && cmp original.txt state.txt\n";
    makefile.close();
    const auto command = "make -C \"" + dir.string() + "\" -f runner.mk -j6 CXX=clang++ check > \"" +
                         (dir / "run.log").string() + "\" 2>&1";
    if (std::system(command.c_str()) != 0) throw std::runtime_error(read(dir / "run.log"));
    const auto output = read(dir / "output.txt");
    if (!filters) {
        for (auto token : {"lane ", "step ", "replica ", "table ", "gate "})
            require(output.find(token) != std::string::npos, std::string("missing task ") + token);
    }
    require(fs::file_size(dir / "trace.fst") && fs::file_size(dir / "state.txt"), "empty trace");
    for (auto file : {"output.txt", "state.txt"})
        require(read(dir / file) == read(dir.parent_path() / "1" / file), "mismatch " + (dir / file).string());
}
} // namespace

int main(int argc, char** argv) {
    try {
        checkBytePublications();
        const bool filters = argc == 2 && std::string_view(argv[1]) == "--filters";
        const auto root = fs::path(std::getenv("TMPDIR") ? std::getenv("TMPDIR") : WOLVRIX_MT_ARTIFACTS) /
                          (filters ? "grhsim-filter-exec" : "grhsim-multithread-exec");
        if (filters) {
            for (int threads : {1, 2, 4, 8, 16}) {
                const auto dir = root / std::to_string(threads);
                fs::create_directories(dir);
                emitModel(dir, threads, false, false, true);
                execute(dir, threads, threads > 1, true);
            }
            return 0;
        }
        const auto check = [&](int threads, bool all, bool sanitize, bool counts = false) {
            const auto name = counts ? "tsan-counts" : "tsan-" + std::to_string(threads);
            const auto dir = root / (sanitize ? name : std::to_string(threads));
            fs::create_directories(dir);
            emitModel(dir, threads, all, counts);
            execute(dir, threads, sanitize);
        };
        for (int threads : {1, 2, 4, 8, 16}) check(threads, threads >= 8, false);
        // At 2T the fixture also packs a full byte with local notifications.
        check(2, false, true);
        check(4, true, true);
        check(8, true, true);
        check(16, true, true);
        check(4, false, true, true);
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
