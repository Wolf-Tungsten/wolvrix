#include "ingest/ingest.hpp"
#include "core/detail/attribute_keys.hpp"
#include "dialect/grh/ops.hpp"

#include "ingest/firrtl.hpp"
#include "ingest/node_attributes.hpp"
#include "ingest/sv.hpp"
#include "mixed.hpp"
#include "core/transform.hpp"
#include "transform/blackbox_guard.hpp"
#include "transform/latch_transparent_read.hpp"
#include "transform/memory_read_retime.hpp"
#include "transform/multidriven_guard.hpp"
#include "transform/mux_tree_fold.hpp"
#include "transform/register_write_normalize.hpp"
#include "transform/xmr_resolve.hpp"

#include <algorithm>
#include <chrono>
#include <fstream>
#include <tuple>

namespace wolvrix::lib::ingest {

namespace {

const bool attributeKeysRegistered = [] {
    constexpr std::string_view keys[]{
        "firrtl.effectKind",
        "firrtl.effectLabel",
        "firrtl.line",
        "firrtl.memory",
        "firrtl.memoryClockHistory",
        "firrtl.memoryCollision",
        "firrtl.memoryPipeline",
        "firrtl.node.members",
        "firrtl.node.origins",
        "firrtl.node.rootResults",
        "firrtl.node.roots",
        "firrtl.readUnderWrite",
        "firrtl.resetInhibit",
        "firrtl.resetWriter",
        "firrtl.when",
        "ingest.abi.view",
        "ingest.link.kind",
    };
    core::detail::registerAttributeKeys(keys);
    return true;
}();

} // namespace

namespace detail {
IngestResult completePipeline(IngestResult result, const IngestRequest& request) {
    if (const auto* directory = core::generationOption("ingest-incremental-dir"); directory && result.success()) {
        std::ofstream dependencies;
        dependencies.exceptions(std::ios::failbit | std::ios::badbit);
        dependencies.open(std::filesystem::path(directory) / "dependencies", std::ios::binary | std::ios::app);
        for (const auto& dependency : result.dependencies) dependencies << dependency << '\0';
        dependencies.close();
    }
    const auto skipped = std::ranges::count(result.diagnostics, skippedAssertionTag, &IngestDiagnostic::passName);
    if (skipped)
        result.diagnostics.push_back({IngestSeverity::Warning,
            "Skipped concurrent assertions: " + std::to_string(skipped), {}, "ingest-sv"});
    if (request.pipeline == IngestPipeline::Ingest || !result.success()) return result;
    namespace transform = wolvrix::lib::transform;
    result.ingestDiagnosticCount = result.diagnostics.size();
    const auto started = std::chrono::steady_clock::now();
    core::PassManagerOptions options;
    node::configureRetention(options);
    options.graphThreads = std::max(std::size_t{1}, request.firrtl.lowerThreads);
    options.keepDeclaredSymbols = true;
    options.logLevel = request.logLevel;
    if (request.logSink) options.logSink = [&](auto level, auto tag, auto message) {
        request.logSink({level, std::string(tag), std::string(message)});
    };
    core::PassDiagnostics diagnostics;
    bool success = true;
    std::size_t reported = 0;
    const auto convertDiagnostic = [](const core::PassDiagnostic& entry) {
        const auto kind = entry.kind == core::DiagnosticKind::Error ? IngestSeverity::Error :
            entry.kind == core::DiagnosticKind::Warning ? IngestSeverity::Warning :
            entry.kind == core::DiagnosticKind::Info ? IngestSeverity::Info : IngestSeverity::Debug;
        std::optional<SourcePosition> position;
        if (entry.sourcePosition) position = SourcePosition{{}, entry.sourcePosition->file,
            entry.sourcePosition->line, entry.sourcePosition->column, {}, {}};
        return IngestDiagnostic{kind, entry.message, entry.context, entry.passName,
            entry.originSymbol, std::move(position)};
    };
    const auto append = [&](core::PassManagerResult stages) {
        success &= stages.success;
        for (auto& item : stages.stages) {
            IngestPrefixStage stage{item.pass, {}, item.wallSeconds, item.workerSeconds, item.overlapped};
            for (const auto& entry : item.diagnostics)
                stage.diagnostics.push_back(convertDiagnostic(entry));
            result.diagnostics.insert(result.diagnostics.end(), stage.diagnostics.begin(), stage.diagnostics.end());
            reported += stage.diagnostics.size();
            result.prefixStages.push_back(std::move(stage));
        }
        const auto messages = diagnostics.messages();
        for (; reported < messages.size(); ++reported)
            result.diagnostics.push_back(convertDiagnostic(messages[reported]));
    };
    // XMR can create cross-graph ports and writers. The local normalization
    // kernels must observe those changes, so publication is a real barrier.
    try {
    core::PassManager crossGraph(options);
    crossGraph.addPass(std::make_unique<transform::XmrResolvePass>());
    append(crossGraph.run(*result.design, diagnostics));
    if (success) {
        core::PassManager local(options);
        local.addPass(std::make_unique<transform::MuxTreeFoldPass>());
        local.addPass(std::make_unique<transform::RegisterWriteNormalizePass>(true));
        local.addPass(std::make_unique<transform::MuxTreeFoldPass>(true));
        local.addPass(std::make_unique<transform::MemoryReadRetimePass>());
        append(local.runGraphPipeline(*result.design, diagnostics));
    }
    if (success) {
        // Inout drive summaries and blackbox stub publication depend on the
        // complete catalog. Keep their original ordering between local chains.
        core::PassManager guards(options);
        guards.addPass(std::make_unique<transform::MultiDrivenGuardPass>());
        guards.addPass(std::make_unique<transform::BlackboxGuardPass>());
        append(guards.run(*result.design, diagnostics));
    }
    if (success) {
        // Flatten imports source columns directly; its callers do not need a
        // source-ID remap or a separate catalog scan before the final kernel.
        core::PassManager tail(options);
        tail.addPass(std::make_unique<transform::LatchTransparentReadPass>());
        append(tail.runGraphPipeline(*result.design, diagnostics));
    }
    } catch (const std::exception& failure) {
        result.diagnostics.push_back({IngestSeverity::Error, failure.what(), {}, "ingest-prefix"});
        success = false;
    }
    result.prefixWallSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    if (!success) result.design.reset();
    return result;
}
} // namespace detail

bool IngestResult::success() const noexcept {
    return design.has_value() &&
           std::none_of(diagnostics.begin(), diagnostics.end(), [](const IngestDiagnostic& diagnostic) {
               return diagnostic.kind == IngestSeverity::Error;
           });
}

InterfaceScanResult scanInterfaces(const IngestRequest& request) {
    const bool onlyFirrtl = !request.sources.empty() &&
                           std::all_of(request.sources.begin(), request.sources.end(),
                                       [](const IngestSource& source) {
                                           return source.language == SourceLanguage::Firrtl;
                                       });
    if (onlyFirrtl) {
        return scanFirrtlInterfaces(request);
    }
    if (std::any_of(request.sources.begin(), request.sources.end(),
                    [](const auto& source) { return source.language == SourceLanguage::Firrtl; })) {
        auto parsed = readMixedSources(request);
        InterfaceScanResult result;
        result.success = parsed.success();
        result.sourceOwners = std::move(parsed.sourceOwners);
        result.modules = std::move(parsed.modules);
        result.diagnostics = std::move(parsed.diagnostics);
        return result;
    }
    return scanSvInterfaces(request);
}

IngestResult readSources(const IngestRequest& request) {
    const core::GenerationScope generation(request.generation.empty() ? nullptr : &request.generation);
    const bool hasFirrtl = std::any_of(request.sources.begin(), request.sources.end(),
                                      [](const IngestSource& source) {
                                          return source.language == SourceLanguage::Firrtl;
                                      });
    if (hasFirrtl) {
        return detail::completePipeline(readMixedSources(request), request);
    }
    if (!request.externalBindings.empty()) {
        IngestResult result;
        result.diagnostics.push_back({IngestSeverity::Error,
                                      "external module binding is not supported yet",
                                      {}, "ingest"});
        return result;
    }
    auto result = readSystemVerilog(request);
    if (result.success()) {
        // Parallel SV conversion publishes in completion order. Canonicalize
        // request-level lists while preserving every graph's values and ops.
        auto& design = *result.design;
        design.sortGraphOrder();
        std::vector<core::SymbolId> declared(design.declaredSymbols().begin(), design.declaredSymbols().end());
        std::sort(declared.begin(), declared.end(), [&](auto left, auto right) {
            return design.symbolText(left) < design.symbolText(right);
        });
        design.clearDeclaredSymbols();
        for (const auto symbol : declared) design.addDeclaredSymbol(symbol);
        std::sort(result.modules.begin(), result.modules.end(), [](const auto& left, const auto& right) {
            return left.name < right.name;
        });
        std::sort(result.dependencies.begin(), result.dependencies.end());
        const SourcePosition empty;
        const auto diagnosticKey = [&](const IngestDiagnostic& entry) {
            const auto& location = entry.location ? *entry.location : empty;
            return std::tuple{entry.location.has_value(),
                std::tie(location.file.native(), location.line, location.column, location.unit,
                         location.sourceLine, location.sourceInfo, entry.kind, entry.passName,
                         entry.context, entry.originSymbol, entry.message)};
        };
        std::stable_sort(result.diagnostics.begin(), result.diagnostics.end(), [&](const auto& left, const auto& right) {
            return diagnosticKey(left) < diagnosticKey(right);
        });
    }
    return detail::completePipeline(std::move(result), request);
}

IngestResult specializeModule(const IngestRequest& request,
                             const ModuleSpecialization& specialization) {
    return detail::completePipeline(readSpecializedSources(request, specialization), request);
}

IngestResult linkModules(const IngestRequest& request, std::vector<IngestResult> modules) {
    IngestResult result;
    core::Design design;
    bool failed = modules.empty();
    for (const IngestResult& module : modules) {
        result.sourceOwners.insert(result.sourceOwners.end(),
                                   module.sourceOwners.begin(), module.sourceOwners.end());
        result.diagnostics.insert(result.diagnostics.end(), module.diagnostics.begin(), module.diagnostics.end());
        result.modules.insert(result.modules.end(), module.modules.begin(), module.modules.end());
        result.dependencies.insert(result.dependencies.end(), module.dependencies.begin(), module.dependencies.end());
        if (!module.success()) { failed = true; continue; }
        for (const auto& name : module.design->graphOrder()) {
            if (design.findGraph(name)) {
                result.diagnostics.push_back({IngestSeverity::Error, "duplicate implementation graph: " + name, name, "ingest-link"});
                failed = true; continue;
            }
            design.importGraph(*module.design->findGraph(name), name);
        }
    }
    for (const auto& top : request.tops) {
        if (design.findGraph(top)) design.markAsTop(top);
        else { result.diagnostics.push_back({IngestSeverity::Error, "missing linked top: " + top, top, "ingest-link"}); failed = true; }
    }
    if (request.tops.empty()) for (const auto& module : modules) if (module.design)
        for (const auto& top : module.design->topGraphs()) if (design.findGraph(top)) design.markAsTop(top);
    for (const auto& name : design.graphOrder()) {
        const auto& graph = *design.findGraph(name);
        for (const auto op : graph.operations()) {
            const auto operation = graph.getOperation(op);
            if (graph.opKind(op) != ::wolvrix::lib::dialect::grh::op::instance) continue;
            const auto module = operation.attr("moduleName");
            if (!module || !std::holds_alternative<std::string>(*module) || !design.findGraph(std::get<std::string>(*module))) {
                result.diagnostics.push_back({IngestSeverity::Error, "unresolved linked instance in " + name, name, "ingest-link"}); failed = true;
            }
        }
    }
    if (!failed && verifyLinkedDesign(design, result.diagnostics)) result.design.emplace(std::move(design));
    else if (result.diagnostics.empty()) result.diagnostics.push_back({IngestSeverity::Error, "no modules to link", {}, "ingest-link"});
    return result;
}

} // namespace wolvrix::lib::ingest
