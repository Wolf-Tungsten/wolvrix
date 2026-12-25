#include "core/attributes.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "core/transform.hpp"
#include "ingest/ingest.hpp"
#include "transform/grhsim-emit/shape.hpp"
#include "transform/grhsim-partition/partition.hpp"
#include "transform/pass_factory.hpp"
#include "../../lib/transform/grhsim-event-session.hpp"
#include "transform/grhsim-partition/shape.hpp"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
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

enum class CutMode { Flag, Environment, Default };

void emitModel(const fs::path& dir, int threads, bool observe, bool dual = false, CutMode mode = CutMode::Flag) {
    ingest::IngestRequest request;
    request.sources.push_back({ingest::SourceLanguage::SystemVerilog, fixtures / "cut.sv", "test"});
    request.tops = {"top"};
    auto result = ingest::readSources(request);
    for (const auto& diagnostic : result.diagnostics)
        std::cerr << diagnostic.message << '\n';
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
        for (const auto& entry : diagnostics.messages())
            message += entry.message + "\n";
        require(status.success, std::string(name) + " " + message);
    };
    run("hier-flatten", {"-sym-protect=stateful"});
    for (auto step : {"two-state", "import", "normalize", "fold", "share", "cheapen", "state"})
        run(std::string("grhsim-simplify-") + step);
    run("grhsim-partition-decode");
    run("grhsim-simplify-verify");
    const auto count = "-sim-threads=" + std::to_string(threads);
    // Keep enough independent batches to select the sparse falling-edge projection.
    run("grhsim-partition-cones",
        {"-in-memory", "-partition-mode=event-two-layer", "-capacity=1", count,
         dual ? "-cache-groups=2" : "-cache-groups=1", "-threads-dpi=all"});
    run("grhsim-partition-coarsen", {"-in-memory"});
    if (mode == CutMode::Flag)
        run("grhsim-partition-merge", {"-in-memory", "-same-activity", "-exact-wake-sources", "-state-cut"});
    else
        run("grhsim-partition-merge", {"-in-memory", "-same-activity", "-exact-wake-sources"});
    run("grhsim-partition-verify-events", {"-in-memory"});
    const auto schedule = requireSessionValue<partition::SessionSchedule>(
                              &session, partition::scheduleSessionKey(*design.findGraph("top")))
                              .schedule;
    if (mode == CutMode::Default) {
        require(!schedule.stateCut, "state cut must be opt-in");
        return;
    }
    if (observe) {
        require(!schedule.stateCut, "deep tracing needs the original netlist");
        return;
    }
    if (threads > 1) {
        require(schedule.stateCut && schedule.stateCut->exports > 0, "missing shared state");
        const auto& cut = *schedule.stateCut;
        const auto expected = dual && threads == 16 ? 32 : 4 * threads;
        require(cut.sliceCount() == std::size_t(expected), "wrong slice count");
        require(cut.traffic.size() == cut.sliceCount() * cut.sliceCount(), "wrong traffic dimensions");
        const auto& graph = *design.findGraph("top");
        std::uint64_t swaps = 0;
        for (std::size_t i = 0; i < schedule.states.size(); ++i) {
            const auto symbol = graph.symbolText(graph.operationSymbol(schedule.states[i].declaration));
            if (symbol == "counter") require(cut.exported[i], "finish must test a shared counter");
            if (symbol == "left" || symbol == "right") swaps |= UINT64_C(1) << cut.owner[i];
        }
        if (threads == 4 || threads == 8)
            require((swaps & (swaps - 1)) != 0, "missing cross-slice negedge swap");
        require(schedule.stateCut->copies > 0, "missing local cone replicas");
        require(schedule.mtasks && !schedule.mtasks->crossThreadWaits, "unexpected predecessor waits");
        for (const auto& wire : schedule.boundaries)
            if (wire.producer != partition::noNode)
                for (auto user : wire.consumers)
                    require(schedule.stateCut->lane[wire.producer] == schedule.stateCut->lane[user],
                            "shared combinational boundary");
    }
    const auto dynamic = "-dynamic-counts=0";
    run("grhsim-partition-local");
    run("grhsim-partition-shape", {"-dispatch=gsim-byte", "-max-function-ops=1", "-elide-perf-counters=1", "-backdoor=1", dynamic});
    run("grhsim-partition-verify-plan");
    run("grhsim-partition-skeleton", {"-dispatch=gsim-byte", "-max-function-ops=1", "-elide-perf-counters=1", dynamic});
    run("grhsim-emit", {"-output=" + dir.string(), "-backdoor=1", dynamic});
    if (threads > 1) {
        const auto header = read(dir / "grhsim_top_internal.hpp");
        if (threads == 4 || threads == 8)
            require(header.find("p_compute_event_sparse()") != header.npos &&
                    header.find("p_compute_event_sparse_plan_") == header.npos &&
                    header.find("p_compute_top_run_plan_") == header.npos, "missing inline projected dispatch");
        require(header.find("StateCutPlan ") != header.npos && header.find("RoundFlags, SliceCount>") != header.npos,
                "missing per-slice execution");
        require(header.find("using Sync = grh_runtime::Sync<false>") != header.npos &&
                header.find("ComputePlan ") == header.npos, "unexpected synchronization policy");
    }
}

void execute(const fs::path& dir, int threads) {
    std::ofstream file(dir / "check.mk");
    file << "include Makefile\n"
         << "CPPFLAGS += -I" WOLVRIX_MT_FST_INCLUDE " -I.\n"
         << "CXXFLAGS += " << (threads > 1 ? "-fsanitize=thread -O1 -g" : "") << "\n"
         << "check: $(ARCHIVE)\n"
         << "\t$(CXX) $(CPPFLAGS) $(CXXFLAGS) " << (fixtures / "cut.cpp").string()
         << " $(ARCHIVE) " WOLVRIX_MT_FST_LIBRARY " -lz -o runner\n"
         << "\tTSAN_OPTIONS=halt_on_error=1 ./runner > output.txt\n";
    if (threads > 1) file << "\tTSAN_OPTIONS=halt_on_error=1 ./runner finish\n";
    file.close();
    auto command = "make -C \"" + dir.string() + "\" -f check.mk -j6 CXX=clang++ check > \"" +
                   (dir / "run.log").string() + "\" 2>&1";
    if (std::system(command.c_str())) throw std::runtime_error(read(dir / "run.log"));
    auto output = read(dir / "output.txt");
    require(output.find("first ") != output.npos, "missing ordered task");
    require(output == read(dir.parent_path() / "1/output.txt"), "task ordering changed");
    require(fs::file_size(dir / "trace.fst") != 0, "empty waveform");
    if (threads > 1) {
        const auto dump = read(dir / "finish.txt");
        const auto at = dump.find("counter=");
        require(at != dump.npos && std::stoul(dump.substr(at + 8), nullptr, 16) == 13, "commit before finish");
    }
}
} // namespace

int main() {
    try {
        unsetenv("WOLVRIX_GRHSIM_ACCUMULATE_BANK");
        setenv("WOLVRIX_GRHSIM_WAVEFORM", "1", 1);
        setenv("WOLVRIX_GRHSIM_SNAPSHOT", "1", 1);
        const auto root =
            fs::path(std::getenv("TMPDIR") ? std::getenv("TMPDIR") : WOLVRIX_MT_ARTIFACTS) / "grhsim-state-cut-exec";
        unsetenv("WOLVRIX_GRHSIM_STATE_CUT");
        unsetenv("WOLVRIX_GRHSIM_NETS");
        emitModel(root, 4, false, false, CutMode::Default);
        setenv("WOLVRIX_GRHSIM_NETS", "*", 1);
        emitModel(root, 4, true);
        unsetenv("WOLVRIX_GRHSIM_NETS");
        for (int threads : {1, 2, 4, 8, 16}) {
            auto dir = root / std::to_string(threads);
            fs::create_directories(dir);
            emitModel(dir, threads, false, threads == 4);
            execute(dir, threads);
        }
        fs::create_directories(root / "dual");
        setenv("WOLVRIX_GRHSIM_STATE_CUT", "1", 1);
        emitModel(root / "dual", 16, false, true, CutMode::Environment);
        unsetenv("WOLVRIX_GRHSIM_STATE_CUT");
        execute(root / "dual", 16);
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
