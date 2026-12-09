#include "core/store.hpp"
#include "core/transform.hpp"
#include "emit/grhsim_cpp.hpp"
#include "ingest/ingest.hpp"
#include "ingest/node_attributes.hpp"
#include "transform/pass_factory.hpp"

#include <filesystem>
#include <initializer_list>
#include <iostream>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace {

namespace core = wolvrix::lib::core;
namespace emit = wolvrix::lib::emit;
namespace ingest = wolvrix::lib::ingest;
namespace fs = std::filesystem;

constexpr char top[] = "top_module";

void logMessage(std::string_view tag, std::string_view message) {
    if (!tag.empty()) {
        std::cerr << tag << ": ";
    }
    std::cerr << message << '\n';
}

void checkResult(bool success, const core::Diagnostics &diagnostics, const char *error) {
    for (const auto &diagnostic : diagnostics.messages()) {
        if (diagnostic.kind == core::DiagnosticKind::Info || diagnostic.kind == core::DiagnosticKind::Debug) {
            continue;
        }
        if (diagnostic.sourcePosition) {
            const auto &position = *diagnostic.sourcePosition;
            std::cerr << position.file << ':' << position.line << ':' << position.column << ": ";
        }
        logMessage(diagnostic.passName, diagnostic.message);
    }
    if (!success || diagnostics.hasError()) {
        throw std::runtime_error(error);
    }
}

void addPass(core::PassManager &manager, std::string_view name,
             std::initializer_list<std::string_view> args = {}) {
    std::string error;
    auto pass = wolvrix::lib::transform::makePass(name, std::span(args.begin(), args.size()), error);
    if (!pass) {
        throw std::runtime_error(std::string(name) + ": " + error);
    }
    manager.addPass(std::move(pass));
}

void emitDut(const fs::path &dut, const fs::path &output, const char *waveform, const char *perf) {
    ingest::IngestRequest request;
    request.sources.push_back({ingest::SourceLanguage::SystemVerilog, dut, {}});
    request.slangArgs = {"--top", top};
    request.logSink = [](const core::LogEvent &event) { logMessage(event.tag, event.message); };
    auto input = ingest::readSources(request);
    for (const auto &diagnostic : input.diagnostics) {
        // Slang already printed its source diagnostics through the log sink.
        if (diagnostic.passName == "ingest-sv" || diagnostic.kind == ingest::IngestSeverity::Info ||
            diagnostic.kind == ingest::IngestSeverity::Debug) {
            continue;
        }
        if (diagnostic.location) {
            const auto &position = *diagnostic.location;
            std::cerr << position.file.string() << ':' << position.line << ':' << position.column << ": ";
        }
        logMessage(diagnostic.passName, diagnostic.message);
    }
    if (!input.success()) {
        throw std::runtime_error("SystemVerilog ingest failed");
    }

    auto &design = *input.design;
    core::SessionStore session;
    core::PassManager manager;
    auto &options = manager.options();
    ingest::node::configureRetention(options);
    options.session = &session;
    options.keepDeclaredSymbols = true;
    options.logLevel = core::LogLevel::Info;
    options.logSink = [](core::LogLevel, std::string_view tag, std::string_view message) {
        logMessage(tag, message);
    };
    addPass(manager, "xmr-resolve");
    addPass(manager, "multidriven-guard");
    addPass(manager, "latch-transparent-read");
    addPass(manager, "hier-flatten", {"-sym-protect", "hierarchy"});
    addPass(manager, "comb-lane-pack", {"-semantics", "2state"});
    addPass(manager, "comb-loop-elim");
    addPass(manager, "slice-index-const");
    addPass(manager, "simplify", {"-semantics", "2state"});
    addPass(manager, "memory-init-check");
    addPass(manager, "stats");
    addPass(manager, "activity-schedule", {"-path", top, "-max-op-in-commit-supernode", "8192"});
    addPass(manager, "grh.verify");
    core::PassDiagnostics passDiagnostics;
    const auto passResult = manager.run(design, passDiagnostics);
    checkResult(passResult.success, passDiagnostics, "HDLBits lowering failed");

    core::StoreOptions storeOptions;
    storeOptions.outputDir = output.string();
    storeOptions.outputFilename = dut.stem().string() + ".json";
    storeOptions.topOverrides = {top};
    core::StoreDiagnostics storeDiagnostics;
    const auto stored = core::StoreJson(&storeDiagnostics).store(design, storeOptions);
    checkResult(stored.success, storeDiagnostics, "GRH JSON write failed");

    core::EmitOptions emitOptions;
    emitOptions.outputDir = output.string();
    emitOptions.topOverrides = {top};
    emitOptions.session = &session;
    emitOptions.sessionPathPrefix = top;
    emitOptions.attributes = {{"waveform", waveform}, {"perf", perf}};
    core::EmitDiagnostics emitDiagnostics;
    const auto emitted = emit::EmitGrhSimCpp(&emitDiagnostics).emit(design, emitOptions);
    checkResult(emitted.success, emitDiagnostics, "GrhSIM emission failed");
}

} // namespace

int main(int argc, char **argv) {
    if (argc != 5) {
        std::cerr << "usage: hdlbits-grhsim DUT_FILE OUTPUT_DIR WAVEFORM PERF\n";
        return 1;
    }
    try {
        emitDut(argv[1], argv[2], argv[3], argv[4]);
    } catch (const std::exception &error) {
        logMessage("hdlbits-grhsim", error.what());
        return 1;
    }
}
