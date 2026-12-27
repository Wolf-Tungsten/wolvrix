#include "core/transform.hpp"
#include "ingest/ingest.hpp"
#include "transform/grhsim-emit/shape.hpp"
#include "transform/pass_factory.hpp"
#include "../../lib/transform/grhsim-event-session.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <tuple>

namespace {
using namespace wolvrix::lib;
using namespace core;
namespace fs = std::filesystem;

void require(bool ok, const std::string& why) {
    if (!ok) throw std::runtime_error(why);
}

void emitModel(const fs::path& dir, bool stateCut, bool dual = false) {
    ingest::IngestRequest request;
    request.sources.push_back({ingest::SourceLanguage::SystemVerilog, fs::path(WOLVRIX_GUARD_DATA) / "guard.sv", "test"});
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
        PassManager manager(PassManagerOptions{.keepDeclaredSymbols = false, .session = &session});
        manager.addPass(std::move(pass));
        PassDiagnostics diagnostics;
        const auto status = manager.run(design, diagnostics);
        for (const auto& entry : diagnostics.messages()) message += entry.message + "\n";
        require(status.success, std::string(name) + " " + message);
    };
    run("hier-flatten", {"-sym-protect=stateful"});
    for (auto step : {"two-state", "import", "normalize", "fold", "share", "cheapen", "state"})
        run(std::string("grhsim-simplify-") + step);
    run("grhsim-simplify-verify");
    run("grhsim-partition-cones", {"-in-memory", "-partition-mode=event-two-layer", "-capacity=64", "-sim-threads=2",
                                   dual ? "-cache-groups=2" : "-cache-groups=1"});
    run("grhsim-partition-coarsen", {"-in-memory"});
    if (stateCut)
        run("grhsim-partition-merge", {"-in-memory", "-sim-threads=2", "-exact-wake-sources", "-same-activity", "-state-cut"});
    else
        run("grhsim-partition-merge", {"-in-memory", "-sim-threads=2", "-exact-wake-sources", "-same-activity",
                                        "-semantic-ownership-output=" + (dir / "owners.tsv").string()});
    run("grhsim-partition-verify-events", {"-in-memory"});
    run("grhsim-partition-local");
    run("grhsim-partition-shape", {"-dispatch=gsim-byte", "-elide-perf-counters=1",
                                   "-segment-large-supernodes=1", "-segment-max-ops=16"});
    run("grhsim-partition-verify-plan");
    namespace staged = transform::event_staged;
    const auto& plan = requireSessionValue<staged::SessionPlan>(&session, staged::planSessionKey(*design.findGraph("top")));
    const auto& shape = *plan.shape;
    bool segmented = false;
    for (const auto& [node, cut] : shape.activity.stickyEnable)
        segmented |= cut.size() == 1 && shape.nodeSegments[node].ends.size() > 1;
    require(bool(plan.schedule.stateCut) == stateCut, "Unexpected state-cut selection");
    // Replication can place argument producers outside the task box.
    // Keep the original segmentation check and exercise both executables.
    if (!stateCut) require(segmented, "Missing multi-segment guarded task");
    run("grhsim-partition-skeleton", {"-dispatch=gsim-byte", "-elide-perf-counters=1"});
    run("grhsim-emit", {"-output=" + dir.string()});
    std::ifstream header(dir / "grhsim_top_internal.hpp");
    const std::string code{std::istreambuf_iterator<char>(header), {}};
    require(header && (code.find("_inactive_plan_") != code.npos) == dual, "Unexpected dormant reader plan");
}

void execute(const fs::path& dir) {
    const auto runner = fs::path(WOLVRIX_GUARD_DATA) / "runner.cpp";
    std::ofstream build(dir / "test.mk");
    build << "include Makefile\n"
          << "runner: $(ARCHIVE) " << runner.string() << "\n"
          << "\t$(CXX) $(CPPFLAGS) $(CXXFLAGS) -I. " << runner.string() << " $(ARCHIVE) -o $@\n"
          << "check: runner\n\t./runner > result.txt\n";
    build.close();
    const auto command = "make -C \"" + dir.string() + "\" -f test.mk -j4 CXX=clang++ check";
    require(std::system(command.c_str()) == 0, "Model build or execution failed");
    std::ifstream output(dir / "result.txt");
    // The first edge has the cut set and the call suppressed. The next
    // two keep that cut high, including across a snapshot. The last one
    // observes a payload changed while the cut was zero.
    for (const auto& [before, previous, payload] : {std::tuple{3, 3, 7}, {10, 7, 11}, {27, 22, 23}}) {
        std::string label;
        int value;
        require((output >> label >> value) && label == "sample" && value == before, "Wrong task order or old state");
        require((output >> value) && value == previous, "Wrong previous payload");
        for (int i = 0; i < 64; ++i)
            require((output >> value) && value == (payload ^ (i == 0 ? 31 : 0)), "Wrong guarded argument");
    }
    std::string extra;
    require(!(output >> extra), "Task fired on a suppressed edge");
}
} // namespace

int main() {
    try {
        setenv("WOLVRIX_GRHSIM_WAVEFORM", "0", 1);
        setenv("WOLVRIX_GRHSIM_SNAPSHOT", "1", 1);
        const auto dir = fs::path(std::getenv("TMPDIR") ? std::getenv("TMPDIR") : WOLVRIX_GUARD_ARTIFACTS) /
                         "grhsim-guard-exec";
        for (bool stateCut : {false, true}) {
            const auto model = dir / (stateCut ? "slices" : "tasks");
            fs::create_directories(model);
            emitModel(model, stateCut);
            execute(model);
        }
        const auto dual = dir / "dual";
        fs::create_directories(dual);
        emitModel(dual, false, true);
        execute(dual);
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
