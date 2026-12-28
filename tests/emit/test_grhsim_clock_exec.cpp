#include "dialect/grh/ops.hpp"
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

namespace {
using namespace wolvrix::lib;
using namespace core;
namespace fs = std::filesystem;

void require(bool ok, const std::string& why) {
    if (!ok) throw std::runtime_error(why);
}

void check(const fs::path& root, std::string name, int threads, bool canDefer, const fs::path& bindings = {}) {
    ingest::IngestRequest request;
    request.sources.push_back({ingest::SourceLanguage::SystemVerilog, fs::path(WOLVRIX_CLOCK_DATA) / (name + ".sv"), "test"});
    request.tops = {"top"};
    auto result = ingest::readSources(request);
    for (const auto& diagnostic : result.diagnostics) std::cerr << diagnostic.message << '\n';
    require(result.success(), "SV ingestion failed");
    auto& design = *result.design;
    SessionStore session;
    const auto run = [&](std::string_view name, std::initializer_list<std::string_view> args = {}) {
        std::string message;
        std::vector<std::string_view> arguments(args);
        arguments.push_back("-gen-snapshot=1");
        arguments.push_back("-gen-waveform=1");
        const auto binding = "-gen-bindings=" + bindings.string();
        if (!bindings.empty()) arguments.push_back(binding);
        auto pass = transform::makePass(name, arguments, message);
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
    if (name == "cascade") {
        auto& graph = *design.findGraph("top");
        for (auto op : graph.operations())
            require(graph.opKind(op) != dialect::grh::op::latch, "Unfolded clock gate");
    }
    run("grhsim-simplify-verify");
    const auto dir = root / (name + std::to_string(threads));
    fs::create_directories(dir);
    const auto lanes = "-sim-threads=" + std::to_string(threads);
    run("grhsim-partition-cones", {"-in-memory", "-partition-mode=event-two-layer", "-capacity=8", lanes});
    run("grhsim-partition-coarsen", {"-in-memory"});
    run("grhsim-partition-merge", {"-in-memory", lanes, "-exact-wake-sources", "-same-activity"});
    run("grhsim-partition-verify-events", {"-in-memory"});
    run("grhsim-partition-local");
    run("grhsim-partition-shape", {"-dispatch=gsim-byte", "-elide-perf-counters=1", "-backdoor=1"});
    run("grhsim-partition-verify-plan");
    namespace staged = transform::event_staged;
    const auto& plan = requireSessionValue<staged::SessionPlan>(&session, staged::planSessionKey(*design.findGraph("top")));
    const auto& clock = plan.shape->primaryClock;
    require(bool(clock && clock->defer) == canDefer, "Invalid clock proof for " + name);
    if (name == "cascade") require(clock.has_value(), "Missing direct clock with reset");
    run("grhsim-partition-skeleton", {"-dispatch=gsim-byte", "-elide-perf-counters=1"});
    run("grhsim-emit", {"-output=" + dir.string(), "-backdoor=1"});

    std::ofstream build(dir / "check.mk");
    build << "include Makefile\n"
          << "CPPFLAGS += -I" WOLVRIX_CLOCK_FST_INCLUDE " -I.\n"
          << "check: $(ARCHIVE)\n"
          << "\t$(CXX) $(CPPFLAGS) $(CXXFLAGS) " WOLVRIX_CLOCK_DATA "/"
          << (name == "cascade" ? "cascade.cpp " : "runner.cpp ")
          << "$(ARCHIVE) " WOLVRIX_CLOCK_FST_LIBRARY " -lz -o runner\n"
          << "\t./runner " << name << "\n";
    build.close();
    const auto command = "make -C \"" + dir.string() + "\" -f check.mk -j4 CXX=clang++ check";
    require(std::system(command.c_str()) == 0, "Clock model failed for " + name);
}
} // namespace

int main() {
    try {
        const auto root = fs::path(std::getenv("TMPDIR") ? std::getenv("TMPDIR") : WOLVRIX_CLOCK_ARTIFACTS) /
                          "grhsim-clock-exec";
        check(root, "cascade", 1, false);
        const auto bindings = root / "observer.tsv";
        fs::remove(bindings);
        check(root, "cascade", 2, false, bindings);
        fs::remove(bindings);
        check(root, "internal", 1, true, bindings);
        check(root, "internal", 2, true);
        check(root, "visible", 1, false);
        check(root, "derived", 2, false);
        check(root, "positive", 2, true);
        check(root, "observer", 2, false);
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
