#include "core/transform.hpp"
#include "core/op_descriptor.hpp"

#include "transform/activity_schedule.hpp"
#include "transform/alias_analysis.hpp"
#include "transform/blackbox_guard.hpp"
#include "transform/comb_loop_elim.hpp"
#include "transform/common_expr.hpp"
#include "transform/constant_analysis.hpp"
#include "transform/dead_code_elim.hpp"
#include "transform/demo_stats.hpp"
#include "transform/hier_flatten.hpp"
#include "transform/grhsim/grh-to-grhsim.hpp"
#include "transform/grhsim/expr-opt.hpp"
#include "transform/grhsim/used-bits.hpp"
#include "ingest/node_attributes.hpp"
#include "transform/grhsim/split-event-and-output.hpp"
#include "transform/grhsim/split-nonsink-and-sink.hpp"
#include "transform/grhsim/partition-nonsink.hpp"
#include "transform/grhsim/partition-sink.hpp"
#include "transform/instance_inline.hpp"
#include "transform/latch_transparent_read.hpp"
#include "transform/memory_init_check.hpp"
#include "transform/memory_read_retime.hpp"
#include "transform/multidriven_guard.hpp"
#include "transform/mux_tree_fold.hpp"
#include "transform/register_write_normalize.hpp"
#include "transform/remove_singleton_state_axis.hpp"
#include "transform/repcut.hpp"
#include "transform/simplify.hpp"
#include "transform/slice_index_const.hpp"
#include "transform/split_nodes.hpp"
#include "transform/split_static_array.hpp"
#include "transform/pattern_detect.hpp"
#include "transform/strip_debug.hpp"
#include "transform/verify.hpp"
#include "transform/xmr_resolve.hpp"

#include <chrono>
#include <atomic>
#include <charconv>
#include <exception>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

namespace wolvrix::lib::transform
{

    namespace
    {
        bool supportsSemanticNodes(std::string_view pass)
        {
            return pass == "xmr-resolve" || pass == "hier-flatten" || pass == "remove-singleton-state-axis" ||
                pass == "comb-loop-elim" || pass == "split-static-array" || pass == "dead-code-elim" ||
                pass == "expr-opt" || pass == "used-bits" || pass == "split-nodes" || pass == "constant-analysis" || pass == "grh.verify" ||
                pass == "alias-analysis" || pass == "pattern-detect" || pass == "common-expr" ||
                pass == "stats" || pass == "memory-init-check" || pass == "multidriven-guard";
        }

        std::string semanticSupportError(std::string_view pass, const grh::Graph &graph)
        {
            if (supportsSemanticNodes(pass)) return {};
            if (graph.semanticTree())
                return "F28 SemanticTree Node membership is not supported by pass " + std::string(pass) +
                    "; supported transformation boundary ends at the fourth dead-code-elim (F34)";
            for (const auto operation : graph.operations())
                if (graph.opKind(operation) == grh::OperationKind::kCombArrayUpdate)
                    return "F30 kCombArrayUpdate is not supported by pass " + std::string(pass) +
                        "; supported transformation boundary ends at the fourth dead-code-elim (F34)";
            return {};
        }

        std::string formatContext(const wolvrix::lib::grh::Graph *graph, const wolvrix::lib::grh::Operation *op, const wolvrix::lib::grh::Value *value)
        {
            std::string ctx;
            if (graph)
            {
                ctx += graph->symbol();
            }
            if (op)
            {
                if (!ctx.empty())
                {
                    ctx += "::";
                }
                ctx.append(graph ? graph->operationDisplayName(op->id()) : std::string(op->symbolText()));
            }
            if (value)
            {
                if (!ctx.empty())
                {
                    ctx += "::";
                }
                ctx.append(graph ? graph->valueDisplayName(value->id()) : std::string(value->symbolText()));
            }
            return ctx;
        }

        std::optional<diag::SourcePosition> sourcePosition(const std::optional<grh::SrcLoc>& location)
        {
            if (!location || location->file.empty()) return {};
            return diag::SourcePosition{location->file, location->line, location->column};
        }

        constexpr int diagnosticLevel(PassDiagnosticKind kind)
        {
            switch (kind)
            {
            case PassDiagnosticKind::Debug:
                return 0;
            case PassDiagnosticKind::Info:
                return 1;
            case PassDiagnosticKind::Warning:
                return 2;
            case PassDiagnosticKind::Error:
            default:
                return 3;
            }
        }
    } // namespace

    void PassDiagnostics::error(std::string passName, std::string message, std::string context,
                                std::optional<diag::SourcePosition> position)
    {
        add(PassDiagnosticKind::Error, std::move(message), std::move(context), std::move(passName), {}, {}, std::move(position));
    }

    void PassDiagnostics::warning(std::string passName, std::string message, std::string context,
                                  std::optional<diag::SourcePosition> position)
    {
        add(PassDiagnosticKind::Warning, std::move(message), std::move(context), std::move(passName), {}, {}, std::move(position));
    }

    void PassDiagnostics::info(std::string passName, std::string message, std::string context,
                               std::optional<diag::SourcePosition> position)
    {
        add(PassDiagnosticKind::Info, std::move(message), std::move(context), std::move(passName), {}, {}, std::move(position));
    }

    void PassDiagnostics::debug(std::string passName, std::string message, std::string context,
                                std::optional<diag::SourcePosition> position)
    {
        add(PassDiagnosticKind::Debug, std::move(message), std::move(context), std::move(passName), {}, {}, std::move(position));
    }

    Pass::Pass(std::string id, std::string name, std::string description)
        : id_(std::move(id)), name_(std::move(name)), description_(std::move(description))
    {
    }

    bool Pass::shouldEmit(PassDiagnosticKind kind) const noexcept
    {
        if (!context_)
        {
            return false;
        }
        return diagnosticLevel(kind) >= static_cast<int>(context_->verbosity);
    }

    bool Pass::shouldLog(LogLevel level) const noexcept
    {
        if (!context_ || !context_->logSink)
        {
            return false;
        }
        if (static_cast<int>(level) < static_cast<int>(context_->logLevel))
        {
            return false;
        }
        return true;
    }

    void Pass::log(LogLevel level, std::string message)
    {
        const std::string_view tag = name_.empty() ? std::string_view(id_) : std::string_view(name_);
        log(level, tag, std::move(message));
    }

    void Pass::log(LogLevel level, std::string_view tag, std::string message)
    {
        if (!shouldLog(level))
        {
            return;
        }
        context_->logSink(level, tag, message);
    }

    void Pass::error(std::string message, std::string context)
    {
        if (!shouldEmit(PassDiagnosticKind::Error))
        {
            return;
        }
        diags().error(name_.empty() ? id_ : name_, std::move(message), std::move(context));
    }

    void Pass::warning(std::string message, std::string context)
    {
        if (!shouldEmit(PassDiagnosticKind::Warning))
        {
            return;
        }
        diags().warning(name_.empty() ? id_ : name_, std::move(message), std::move(context));
    }

    void Pass::info(std::string message, std::string context)
    {
        if (!shouldEmit(PassDiagnosticKind::Info))
        {
            return;
        }
        diags().info(name_.empty() ? id_ : name_, std::move(message), std::move(context));
    }

    void Pass::debug(std::string message, std::string context)
    {
        if (!shouldEmit(PassDiagnosticKind::Debug))
        {
            return;
        }
        diags().debug(name_.empty() ? id_ : name_, std::move(message), std::move(context));
    }

    void Pass::error(const wolvrix::lib::grh::Graph &graph, const wolvrix::lib::grh::Operation &op, std::string message)
    {
        if (!shouldEmit(PassDiagnosticKind::Error))
        {
            return;
        }
        diags().error(name_.empty() ? id_ : name_, std::move(message), formatContext(&graph, &op, nullptr), sourcePosition(op.srcLoc()));
    }

    void Pass::warning(const wolvrix::lib::grh::Graph &graph, const wolvrix::lib::grh::Operation &op, std::string message)
    {
        if (!shouldEmit(PassDiagnosticKind::Warning))
        {
            return;
        }
        diags().warning(name_.empty() ? id_ : name_, std::move(message), formatContext(&graph, &op, nullptr), sourcePosition(op.srcLoc()));
    }

    void Pass::info(const wolvrix::lib::grh::Graph &graph, const wolvrix::lib::grh::Operation &op, std::string message)
    {
        if (!shouldEmit(PassDiagnosticKind::Info))
        {
            return;
        }
        diags().info(name_.empty() ? id_ : name_, std::move(message), formatContext(&graph, &op, nullptr), sourcePosition(op.srcLoc()));
    }

    void Pass::debug(const wolvrix::lib::grh::Graph &graph, const wolvrix::lib::grh::Operation &op, std::string message)
    {
        if (!shouldEmit(PassDiagnosticKind::Debug))
        {
            return;
        }
        diags().debug(name_.empty() ? id_ : name_, std::move(message), formatContext(&graph, &op, nullptr), sourcePosition(op.srcLoc()));
    }

    void Pass::error(const wolvrix::lib::grh::Graph &graph, const wolvrix::lib::grh::Value &value, std::string message)
    {
        if (!shouldEmit(PassDiagnosticKind::Error))
        {
            return;
        }
        diags().error(name_.empty() ? id_ : name_, std::move(message), formatContext(&graph, nullptr, &value), sourcePosition(value.srcLoc()));
    }

    void Pass::warning(const wolvrix::lib::grh::Graph &graph, const wolvrix::lib::grh::Value &value, std::string message)
    {
        if (!shouldEmit(PassDiagnosticKind::Warning))
        {
            return;
        }
        diags().warning(name_.empty() ? id_ : name_, std::move(message), formatContext(&graph, nullptr, &value), sourcePosition(value.srcLoc()));
    }

    void Pass::info(const wolvrix::lib::grh::Graph &graph, const wolvrix::lib::grh::Value &value, std::string message)
    {
        if (!shouldEmit(PassDiagnosticKind::Info))
        {
            return;
        }
        diags().info(name_.empty() ? id_ : name_, std::move(message), formatContext(&graph, nullptr, &value), sourcePosition(value.srcLoc()));
    }

    void Pass::debug(const wolvrix::lib::grh::Graph &graph, const wolvrix::lib::grh::Value &value, std::string message)
    {
        if (!shouldEmit(PassDiagnosticKind::Debug))
        {
            return;
        }
        diags().debug(name_.empty() ? id_ : name_, std::move(message), formatContext(&graph, nullptr, &value), sourcePosition(value.srcLoc()));
    }

    void Pass::error(const wolvrix::lib::grh::Graph &graph, std::string message)
    {
        if (!shouldEmit(PassDiagnosticKind::Error))
        {
            return;
        }
        diags().error(name_.empty() ? id_ : name_, std::move(message), formatContext(&graph, nullptr, nullptr));
    }

    void Pass::warning(const wolvrix::lib::grh::Graph &graph, std::string message)
    {
        if (!shouldEmit(PassDiagnosticKind::Warning))
        {
            return;
        }
        diags().warning(name_.empty() ? id_ : name_, std::move(message), formatContext(&graph, nullptr, nullptr));
    }

    void Pass::info(const wolvrix::lib::grh::Graph &graph, std::string message)
    {
        if (!shouldEmit(PassDiagnosticKind::Info))
        {
            return;
        }
        diags().info(name_.empty() ? id_ : name_, std::move(message), formatContext(&graph, nullptr, nullptr));
    }

    void Pass::debug(const wolvrix::lib::grh::Graph &graph, std::string message)
    {
        if (!shouldEmit(PassDiagnosticKind::Debug))
        {
            return;
        }
        diags().debug(name_.empty() ? id_ : name_, std::move(message), formatContext(&graph, nullptr, nullptr));
    }

    PassManager::PassManager(PassManagerOptions options)
        : options_(options)
    {
    }

    std::vector<wolvrix::lib::grh::Graph*> Pass::graphs(bool sourceOrder) const
    {
        if (context_->graph) return {context_->graph};
        std::vector<wolvrix::lib::grh::Graph*> result;
        result.reserve(context_->design.graphs().size());
        if (sourceOrder) {
            for (const auto& name : context_->design.graphOrder())
                if (auto* graph = context_->design.findGraph(name)) result.push_back(graph);
        } else {
            for (const auto& entry : context_->design.graphs())
                if (entry.second) result.push_back(entry.second.get());
        }
        return result;
    }

    void PassManager::addPass(std::unique_ptr<Pass> pass, std::string instanceName)
    {
        PassEntry entry;
        if (pass)
        {
            if (!instanceName.empty())
            {
                pass->setName(std::move(instanceName));
            }
            else
            {
                pass->setName(pass->id());
            }
        }
        entry.instance = std::move(pass);
        pipeline_.push_back(std::move(entry));
    }

    void PassManager::clear()
    {
        pipeline_.clear();
    }

    PassManagerResult PassManager::run(wolvrix::lib::grh::Design &design, PassDiagnostics &diags)
    {
        return runImpl(design, diags, nullptr);
    }

    PassManagerResult PassManager::runGraph(wolvrix::lib::grh::Graph& graph, PassDiagnostics& diags)
    {
        for (const auto& entry : pipeline_)
            if (!entry.instance || !entry.instance->cloneGraphKernel())
                throw std::invalid_argument("runGraph requires graph-local passes");
        return runImpl(graph.owner(), diags, &graph);
    }

    PassManagerResult PassManager::runImpl(wolvrix::lib::grh::Design &design, PassDiagnostics &diags,
                                          wolvrix::lib::grh::Graph* selected, bool allowGraphThreads)
    {
        PassManagerResult result;
        SessionStore localSession;
        SessionStore *session = options_.session ? options_.session : &localSession;
        PassContext context{design, diags, options_.verbosity, options_.logLevel, options_.logSink,
                            options_.keepDeclaredSymbols, session, selected};
        bool encounteredFailure = false;
        auto emitLog = [&](LogLevel level, std::string_view tag, std::string_view message) {
            if (!options_.logSink)
            {
                return;
            }
            if (static_cast<int>(level) < static_cast<int>(options_.logLevel))
            {
                return;
            }
            options_.logSink(level, tag, message);
        };

        // Dialect admission is a property of the current design revision,
        // rather than of an individual pass. Cache the first-seen dialect
        // sequence and rebuild it only after a graph mutation.
        std::vector<std::string> dialects;
        uint64_t dialectRevision = UINT64_MAX;
        const auto refreshDialects = [&]() {
            if (dialectRevision == design.revision()) return;
            dialects.clear();
            const auto addDialect = [&](std::string_view dialect) {
                if (std::find(dialects.begin(), dialects.end(), dialect) == dialects.end())
                    dialects.emplace_back(dialect);
            };
            const auto scan = [&](const auto& graph) {
                if (graph.metadata("grhsim.stage")) addDialect("grhsim");
                for (const auto operation : graph.operations()) {
                    const auto* descriptor = wolvrix::lib::grh::findOpDescriptor(graph.opKind(operation));
                    addDialect(descriptor ? descriptor->dialect : "unknown");
                }
            };
            if (selected) scan(*selected);
            else for (const auto& [graphName, graph] : design.graphs()) scan(*graph);
            dialectRevision = design.revision();
        };

        for (auto &entry : pipeline_)
        {
            if (options_.stopOnError && diags.hasError())
            {
                encounteredFailure = true;
                break;
            }

            Pass *pass = entry.instance.get();

            if (pass == nullptr)
            {
                diags.error("unknown", "Pass instance is null", "pipeline");
                encounteredFailure = true;
                if (options_.stopOnError)
                {
                    break;
                }
                continue;
            }

            refreshDialects();
            std::string unsupported;
            for (const auto& dialect : dialects)
                if (!pass->supportsDialect(dialect)) { unsupported = dialect; break; }
            if (!unsupported.empty())
            {
                diags.error(pass->id(), "Pass does not support dialect " + unsupported, "pipeline");
                encounteredFailure = true;
                if (options_.stopOnError) break;
                continue;
            }

            std::string semanticError;
            if (selected) semanticError = semanticSupportError(pass->id(), *selected);
            else for (const auto &[name, graph] : design.graphs()) {
                semanticError = semanticSupportError(pass->id(), *graph);
                if (!semanticError.empty()) break;
            }
            if (!semanticError.empty()) {
                diags.error(pass->id(), std::move(semanticError), "semantic-tree-support");
                encounteredFailure = true;
                if (options_.stopOnError) break;
                continue;
            }

            pass->setContext(&context);
            const auto firstDiagnostic = diags.messages().size();
            if (options_.passTimingSink) options_.passTimingSink(std::nullopt);
            auto startTime = std::chrono::steady_clock::now();
            PassResult passResult;
            if (allowGraphThreads && !selected && options_.graphThreads > 1 && pass->cloneGraphKernel()) {
                PassManager workers(options_);
                workers.addPass(pass->cloneGraphKernel(), pass->name());
                const auto parallel = workers.runGraphPipeline(design, diags);
                passResult.changed = parallel.changed;
                passResult.failed = !parallel.success;
            } else {
                passResult = pass->run();
            }
            // Record retention at each changed pass so later passes and
            // checkpoint consumers observe the same stage-local metadata.
            if (!passResult.failed && passResult.changed && pass->id() != "grhsim-partition-sink") {
                const auto retain = [&](auto& graph) {
                    try { ingest::node::recordRetention(graph); }
                    catch (const std::exception& error) {
                        diags.error(pass->id(), error.what(), "firrtl-node-retention");
                        passResult.failed = true;
                    }
                };
                if (selected) retain(*selected);
                else for (const auto& [name, graph] : design.graphs()) retain(*graph);
            }
            auto endTime = std::chrono::steady_clock::now();
            const double elapsed = std::chrono::duration<double>(endTime - startTime).count();
            if (options_.passTimingSink) options_.passTimingSink(elapsed);
            result.stages.push_back({pass->id(),
                {diags.messages().begin() + static_cast<std::ptrdiff_t>(firstDiagnostic), diags.messages().end()},
                elapsed, 0, false});
            pass->clearContext();
            result.changed = result.changed || passResult.changed;

            if (options_.emitTiming)
            {
                auto durationMs =
                    std::chrono::duration_cast<std::chrono::milliseconds>(endTime - startTime)
                        .count();
                std::string message;
                message.reserve(pass->id().size() + 32);
                message.append(pass->id());
                message.append(passResult.failed ? " failed in " : " done in ");
                message.append(std::to_string(durationMs));
                message.append("ms");
                if (passResult.changed)
                {
                    message.append(" (changed)");
                }
                emitLog(LogLevel::Info, "timing", message);
            }

            if (passResult.failed)
            {
                encounteredFailure = true;
                if (options_.stopOnError)
                {
                    break;
                }
            }
            else if (options_.stopOnError && diags.hasError())
            {
                encounteredFailure = true;
                break;
            }
        }

        result.success = !encounteredFailure && !diags.hasError();
        return result;
    }

    PassManagerResult PassManager::runGraphPipeline(wolvrix::lib::grh::Design& design,
                                                   PassDiagnostics& diags, bool compactAtEnd)
    {
        if (pipeline_.empty()) return {};
        struct Log { LogLevel level; std::string tag, message; };
        struct Stage {
            PassResult result;
            PassDiagnostics diagnostics;
            std::vector<Log> logs;
            std::exception_ptr failure;
            std::optional<grh::AttributeValue> retention;
            std::string retentionError;
            double seconds = 0;
        };
        struct Task {
            wolvrix::lib::grh::Graph* graph;
            std::vector<std::unique_ptr<Stage>> stages;
        };
        SessionStore coordinatorSession;
        PassContext coordinator{design, diags, options_.verbosity, options_.logLevel, options_.logSink,
                                options_.keepDeclaredSymbols, options_.session ? options_.session : &coordinatorSession};
        for (const auto& entry : pipeline_)
            if (!entry.instance || !entry.instance->cloneGraphKernel())
                throw std::invalid_argument("runGraphPipeline requires graph-local passes");
        pipeline_.front().instance->setContext(&coordinator);
        const auto targets = pipeline_.front().instance->graphs(pipeline_.front().instance->usesSourceGraphOrder());
        pipeline_.front().instance->clearContext();
        const auto compact = [&] {
            if (!compactAtEnd) return;
            std::vector<std::exception_ptr> failures(targets.size());
            std::atomic<std::size_t> next{0};
            const auto finish = [&] {
                for (;;) {
                    const auto index = next.fetch_add(1, std::memory_order_relaxed);
                    if (index >= targets.size()) return;
                    try {
                        if (!options_.compactGraph || options_.compactGraph(*targets[index])) {
                            if (options_.prepareFlattenSources) targets[index]->compactForFlatten();
                            else targets[index]->compact();
                        }
                    }
                    catch (...) { failures[index] = std::current_exception(); }
                }
            };
            {
                auto mutation = design.parallelGraphMutation();
                const auto count = std::min(targets.size(), std::max(std::size_t{1}, options_.graphThreads));
                std::vector<std::jthread> workers;
                workers.reserve(count);
                for (std::size_t i = 0; i < count; ++i) workers.emplace_back(finish);
            }
            for (const auto& failure : failures) if (failure) std::rethrow_exception(failure);
        };
        // Arbitrary kernels can change dialects, and continue-on-error callers
        // require the failed graph to participate in later passes. Preserve
        // those stage boundaries with the ordinary serial executor.
        bool serial = !options_.stopOnError;
        std::unordered_set<std::string_view> initialDialects;
        for (const auto* graph : targets) {
            if (graph->metadata("grhsim.stage")) initialDialects.insert("grhsim");
            for (const auto op : graph->operations()) {
                const auto* descriptor = grh::findOpDescriptor(graph->opKind(op));
                initialDialects.insert(descriptor ? descriptor->dialect : "unknown");
            }
        }
        for (const auto& entry : pipeline_) {
            serial |= !entry.instance->preservesDialects();
            for (const auto dialect : initialDialects)
                if (!entry.instance->supportsDialect(dialect)) serial = true;
            for (const auto* graph : targets)
                if (!semanticSupportError(entry.instance->id(), *graph).empty()) serial = true;
        }
        if (serial || (options_.stopOnError && diags.hasError())) {
            auto result = runImpl(design, diags, nullptr, false);
            if (result.success) compact();
            return result;
        }
        std::vector<Task> tasks;
        std::unordered_map<wolvrix::lib::grh::Graph*, std::size_t> positions;
        for (auto* graph : targets) {
            positions.emplace(graph, tasks.size());
            Task task{graph, {}};
            for (std::size_t i = 0; i < pipeline_.size(); ++i) task.stages.push_back(std::make_unique<Stage>());
            tasks.push_back(std::move(task));
        }
        std::vector<std::size_t> schedule(tasks.size());
        for (std::size_t i = 0; i < schedule.size(); ++i) schedule[i] = i;
        std::stable_sort(schedule.begin(), schedule.end(), [&](auto a, auto b) {
            return tasks[a].graph->operations().size() > tasks[b].graph->operations().size();
        });
        std::atomic<std::size_t> cursor{0};
        const auto work = [&] {
            for (;;) {
                const auto next = cursor.fetch_add(1, std::memory_order_relaxed);
                if (next >= schedule.size()) return;
                auto& task = tasks[schedule[next]];
                SessionStore localSession;
                bool failed = false;
                for (std::size_t i = 0; i < pipeline_.size(); ++i) {
                    auto& stage = *task.stages[i];
                    const auto started = std::chrono::steady_clock::now();
                    try {
                        auto pass = pipeline_[i].instance->cloneGraphKernel();
                        pass->setName(pipeline_[i].instance->name());
                        PassContext context{design, stage.diagnostics, options_.verbosity, options_.logLevel,
                            [&](LogLevel level, std::string_view tag, std::string_view message) {
                                stage.logs.push_back({level, std::string(tag), std::string(message)});
                            }, options_.keepDeclaredSymbols, &localSession, task.graph};
                        pass->setContext(&context);
                        std::string unsupported;
                        for (const auto op : task.graph->operations()) {
                            const auto* descriptor = wolvrix::lib::grh::findOpDescriptor(task.graph->opKind(op));
                            const auto dialect = descriptor ? descriptor->dialect : "unknown";
                            if (!pass->supportsDialect(dialect)) { unsupported = dialect; break; }
                        }
                        const auto semanticError = semanticSupportError(pass->id(), *task.graph);
                        if (!semanticError.empty()) {
                            stage.diagnostics.error(pass->id(), semanticError, "semantic-tree-support");
                            stage.result.failed = true;
                        } else if (!unsupported.empty()) {
                            stage.diagnostics.error(pass->id(), "Pass does not support dialect " + unsupported, "pipeline");
                            stage.result.failed = true;
                        } else {
                            stage.result = pass->run();
                            if (!stage.result.failed) {
                                try {
                                    stage.retention = ingest::node::retentionCensus(*task.graph);
                                }
                                catch (const std::exception& error) {
                                    stage.retentionError = error.what();
                                }
                            }
                        }
                        pass->clearContext();
                        failed = stage.result.failed || stage.diagnostics.hasError();
                    } catch (...) { stage.failure = std::current_exception(); failed = true; }
                    stage.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
                    if (failed) break;
                }
            }
        };
        {
            auto mutation = design.parallelGraphMutation();
            const auto count = std::min(tasks.size(), std::max(std::size_t{1}, options_.graphThreads));
            std::vector<std::jthread> workers;
            workers.reserve(count);
            for (std::size_t i = 0; i < count; ++i) workers.emplace_back(work);
        }
        PassManagerResult result;
        for (std::size_t i = 0; i < pipeline_.size(); ++i) {
            auto& pass = *pipeline_[i].instance;
            pass.setContext(&coordinator);
            const auto order = pass.graphs(pass.usesSourceGraphOrder());
            std::vector<PassResult> rows;
            const auto firstDiagnostic = diags.messages().size();
            double seconds = 0;
            bool stageChanged = false, stageFailed = false;
            for (auto* graph : order) {
                auto& stage = *tasks[positions.at(graph)].stages[i];
                seconds += stage.seconds;
                if (stage.failure) { pass.clearContext(); std::rethrow_exception(stage.failure); }
                for (const auto& entry : stage.diagnostics.messages()) diags.append(entry);
                if (options_.logSink)
                    for (const auto& log : stage.logs) options_.logSink(log.level, log.tag, log.message);
                result.changed |= stage.result.changed;
                stageChanged |= stage.result.changed;
                stageFailed |= stage.result.failed;
                result.success &= !stage.result.failed && !stage.diagnostics.hasError();
                rows.push_back(std::move(stage.result));
            }
            pass.finishGraphKernels(rows);
            if (stageChanged && !stageFailed) {
                for (const auto& [name, graph] : design.graphs()) {
                    auto& stage = *tasks[positions.at(graph.get())].stages[i];
                    if (!stage.retentionError.empty()) {
                        diags.error(pass.id(), stage.retentionError, "firrtl-node-retention");
                        result.success = false;
                    } else if (stage.retention && graph->metadata("firrtl.nodeRetention") != stage.retention) {
                        graph->setMetadata("firrtl.nodeRetention", *stage.retention);
                    }
                }
            }
            result.stages.push_back({pass.id(),
                {diags.messages().begin() + static_cast<std::ptrdiff_t>(firstDiagnostic), diags.messages().end()},
                0, seconds, true});
            pass.clearContext();
            if (!result.success && options_.stopOnError) break;
        }
        result.success &= !diags.hasError();
        // Retention metadata is part of the published stage. Compact only
        // after its coordinator writes, so every returned graph is ready.
        if (result.success) compact();
        return result;
    }

    std::string normalizePassName(std::string_view name)
    {
        std::string normalized(name);
        for (char &ch : normalized)
        {
            if (ch == '_')
            {
                ch = '-';
            }
        }
        return normalized;
    }

    std::vector<std::string> availableTransformPasses()
    {
        return {
            "blackbox-guard",
            "comb-loop-elim",
            "dead-code-elim",
            "activity-schedule",
            "grh.verify",
            "expr-opt",
            "used-bits",
            "split-nodes",
            "constant-analysis",
            "alias-analysis",
            "pattern-detect",
            "common-expr",
            "comm-expr",
            // Canonical FIRRTL-to-GrhSIM names.  The grhsim-* spellings below
            // remain available as compatibility aliases for existing
            // checkpoints and clients.
            "grhsim-dialect-translate",
            "split-event-and-output",
            "split-nonsink-and-sink",
            "partition-nonsink",
            "partition-sink",
            "grh-to-grhsim",
            "grhsim-split-event-and-output",
            "grhsim-split-nonsink-and-sink",
            "grhsim-partition-nonsink",
            "grhsim-partition-sink",
            "latch-transparent-read",
            "memory-read-retime",
            "slice-index-const",
            "remove-singleton-state-axis",
            "split-static-array",
            "multidriven-guard",
            "mux-tree-fold",
            "register-write-normalize",
            "hier-flatten",
            "instance-inline",
            "xmr-resolve",
            "memory-init-check",
            "simplify",
            "stats",
            "strip-debug",
            "repcut",
        };
    }

    std::unique_ptr<Pass> makePass(std::string_view name,
                                   std::span<const std::string_view> args,
                                   std::string &error)
    {
        std::string normalized = normalizePassName(name);
        // F24 uses short, dialect-oriented names.  Normalize them at the
        // factory boundary so old Python/checkpoint callers continue to work
        // while every new pipeline can publish the canonical spelling.
        if (normalized == "grhsim-dialect-translate") normalized = "grh-to-grhsim";
        else if (normalized == "split-event-and-output") normalized = "grhsim-split-event-and-output";
        else if (normalized == "split-nonsink-and-sink") normalized = "grhsim-split-nonsink-and-sink";
        else if (normalized == "partition-nonsink") normalized = "grhsim-partition-nonsink";
        else if (normalized == "partition-sink") normalized = "grhsim-partition-sink";
        else if (normalized == "comm-expr") normalized = "common-expr";
        if (normalized == "grhsim-split-event-and-output" || normalized == "grhsim-split-nonsink-and-sink" ||
            normalized == "grhsim-partition-nonsink" || normalized == "grhsim-partition-sink")
        {
            grhsim::SplitEventAndOutputOptions eventOptions;
            grhsim::SplitNonsinkAndSinkOptions splitOptions;
            grhsim::PartitionNonsinkOptions nonsinkOptions;
            grhsim::PartitionSinkOptions sinkOptions;
            std::unordered_set<std::string> seen;
            for (const auto argument : args)
            {
                const auto separator = argument.find('=');
                if (separator == std::string_view::npos) { error = "Expected -key=value"; return nullptr; }
                const auto key = argument.substr(0, separator), value = argument.substr(separator + 1);
                if (!seen.emplace(key).second) { error = "Duplicate partition option"; return nullptr; }
                if (key == "-top")
                {
                    if (value.empty()) { error = "Empty top graph"; return nullptr; }
                    eventOptions.top = splitOptions.top = nonsinkOptions.top = sinkOptions.top = value;
                    continue;
                }
                if (normalized == "grhsim-partition-nonsink") {
                    if (key == "-max-node-work" || key == "-max-supernode-work" || key == "-fuse-leaves") {
                        error = "Retired op-work/fusion option; use -max-supernode-nodes (node count) and rebuild from nonsink-sink-split";
                        return nullptr;
                    }
                    if (key == "-firrtl-nodes" && (value == "off" || value == "prefer" || value == "auto")) {
                        nonsinkOptions.firrtlNodes = value; continue;
                    }
                    if (key == "-cost-model" && (value == "legacy" || value == "bytes")) {
                        nonsinkOptions.costModel = value; continue;
                    }
                    if (key == "-report" && !value.empty()) { nonsinkOptions.report = value; continue; }
                }
                uint64_t number = 0;
                const auto parsed = std::from_chars(value.data(), value.data() + value.size(), number);
                if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size())
                { error = "Partition options require unsigned integers or 0/1 booleans"; return nullptr; }
                if (normalized == "grhsim-split-nonsink-and-sink" && key == "-mem-min-bytes" && number <= INT64_MAX)
                    splitOptions.memMinBytes = number;
                else if (normalized == "grhsim-partition-sink" && key == "-enable-guard-min-size" && number <= UINT32_MAX)
                    sinkOptions.enableGuardMinSize = number;
                else if (normalized == "grhsim-partition-nonsink" && number <= UINT32_MAX)
                {
                    if (key == "-max-supernode-nodes" && number) nonsinkOptions.maxSupernodeNodes = number;
                    else if (key == "-segment-penalty") nonsinkOptions.segmentPenalty = number;
                    else if (key == "-semantic-nodes" && number <= 1) nonsinkOptions.semanticNodes = number;
                    else if (key == "-clone-shared" && number <= 1) nonsinkOptions.cloneShared = number;
                    else if (key == "-clone-max-fanout" && number) nonsinkOptions.cloneMaxFanout = number;
                    else if (key == "-max-clones") nonsinkOptions.maxClones = number;
                    else if (key == "-clone-lossy-compare" && number <= 1) nonsinkOptions.cloneLossyCompare = number;
                    else { error = "Invalid activity partition option: " + std::string(key); return nullptr; }
                }
                else { error = "Invalid " + normalized + " option: " + std::string(key); return nullptr; }
            }
            if (normalized == "grhsim-split-event-and-output") return std::make_unique<grhsim::SplitEventAndOutputPass>(eventOptions);
            if (normalized == "grhsim-split-nonsink-and-sink") return std::make_unique<grhsim::SplitNonsinkAndSinkPass>(splitOptions);
            if (normalized == "grhsim-partition-nonsink") return std::make_unique<grhsim::PartitionNonsinkPass>(nonsinkOptions);
            return std::make_unique<grhsim::PartitionSinkPass>(sinkOptions);
        }
        if (normalized == "expr-opt" || normalized == "used-bits" || normalized == "split-nodes" || normalized == "constant-analysis" ||
            normalized == "alias-analysis" || normalized == "pattern-detect" || normalized == "common-expr")
        {
            std::string top;
            std::string traceAliasMigrations;
            std::string traceInputSha256;
            bool twoState = false;
            const bool supportsSemantics = normalized != "alias-analysis" && normalized != "common-expr";
            for (const auto argument : args)
            {
                if (argument.starts_with("-top=")) top = argument.substr(5);
                else if (normalized == "alias-analysis" && argument.starts_with("-trace-alias-migrations="))
                    traceAliasMigrations = argument.substr(std::string_view("-trace-alias-migrations=").size());
                else if (normalized == "alias-analysis" && argument.starts_with("-trace-input-sha256="))
                    traceInputSha256 = argument.substr(std::string_view("-trace-input-sha256=").size());
                else if (supportsSemantics && argument == "-semantics=2state") twoState = true;
                else if (supportsSemantics && argument == "-semantics=4state") twoState = false;
                else { error = "Unknown " + normalized + " option: " + std::string(argument); return nullptr; }
            }
            if (normalized == "expr-opt") return std::make_unique<grhsim::ExprOptPass>(grhsim::ExprOptOptions{top, twoState});
            if (normalized == "used-bits") return std::make_unique<grhsim::UsedBitsPass>(grhsim::UsedBitsOptions{top, twoState});
            if (normalized == "split-nodes") return std::make_unique<SplitNodesPass>(SplitNodesOptions{top, twoState});
            if (normalized == "constant-analysis") return std::make_unique<ConstantAnalysisPass>(ConstantAnalysisOptions{top, twoState});
            if (normalized == "alias-analysis")
                return std::make_unique<AliasAnalysisPass>(AliasAnalysisOptions{
                    top, std::move(traceAliasMigrations), std::move(traceInputSha256)});
            if (normalized == "pattern-detect") return std::make_unique<PatternDetectPass>(PatternDetectOptions{top, twoState});
            if (normalized == "common-expr") return std::make_unique<CommonExprPass>(CommonExprOptions{top});
            throw std::logic_error("unreachable GRH transform factory branch");
        }
        if (normalized == "grh-to-grhsim")
        {
            grhsim::GrhToGrhsimOptions options;
            for (const auto argument : args)
            {
                if (argument.starts_with("-top=")) options.top = argument.substr(5);
                else if (argument == "-logic-domain=2state") options.logicDomain = wolvrix::lib::grh::LogicDomain::TwoState;
                else if (argument == "-logic-domain=4state") options.logicDomain = wolvrix::lib::grh::LogicDomain::FourState;
                else
                {
                    error = "grh-to-grhsim accepts -top=<graph> and -logic-domain=2state|4state";
                    return nullptr;
                }
            }
            return std::make_unique<grhsim::GrhToGrhsimPass>(std::move(options));
        }
        if (normalized == "xmr-resolve")
        {
            if (!args.empty())
            {
                error = "xmr-resolve does not accept arguments";
                return nullptr;
            }
            return std::make_unique<XmrResolvePass>();
        }
        if (normalized == "multidriven-guard")
        {
            if (!args.empty())
            {
                error = "multidriven-guard does not accept arguments";
                return nullptr;
            }
            return std::make_unique<MultiDrivenGuardPass>();
        }
        if (normalized == "mux-tree-fold")
        {
            if (args.size() == 1 && args[0] == "-guarded-writes=2state")
                return std::make_unique<MuxTreeFoldPass>(true);
            if (!args.empty())
            {
                error = "mux-tree-fold accepts only -guarded-writes=2state";
                return nullptr;
            }
            return std::make_unique<MuxTreeFoldPass>();
        }
        if (normalized == "register-write-normalize")
        {
            if (args.size() == 1 && args[0] == "-semantics=2state")
                return std::make_unique<RegisterWriteNormalizePass>(true);
            error = "register-write-normalize requires -semantics=2state";
            return nullptr;
        }
        if (normalized == "blackbox-guard")
        {
            if (!args.empty())
            {
                error = "blackbox-guard does not accept arguments";
                return nullptr;
            }
            return std::make_unique<BlackboxGuardPass>();
        }
        if (normalized == "grh.verify")
        {
            if (!args.empty())
            {
                error = "grh.verify does not accept arguments";
                return nullptr;
            }
            return std::make_unique<GrhVerifyPass>();
        }
        if (normalized == "slice-index-const")
        {
            if (!args.empty())
            {
                error = "slice-index-const does not accept arguments";
                return nullptr;
            }
            return std::make_unique<SliceIndexConstPass>();
        }
        if (normalized == "hier-flatten")
        {
            HierFlattenOptions options;
            for (std::size_t i = 0; i < args.size(); ++i)
            {
                const std::string_view arg = args[i];
                if (arg == "-preserve-modules")
                {
                    options.preserveFlattenedModules = true;
                }
                else if (arg == "-threads" || arg.starts_with("-threads="))
                {
                    std::string_view value;
                    if (arg == "-threads") {
                        if (++i >= args.size()) { error = "-threads expects a value"; return nullptr; }
                        value = args[i];
                    } else value = arg.substr(std::string_view("-threads=").size());
                    std::size_t threads = 0;
                    const auto parsed = std::from_chars(value.data(), value.data() + value.size(), threads);
                    if (value.empty() || parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size()) {
                        error = "-threads expects a non-negative integer";
                        return nullptr;
                    }
                    options.numThreads = threads;
                }
                else if (arg == "-sym-protect" || arg.starts_with("-sym-protect="))
                {
                    std::string_view value;
                    if (arg == "-sym-protect")
                    {
                        if (i + 1 >= args.size())
                        {
                            error = "-sym-protect expects a value";
                            return nullptr;
                        }
                        value = args[++i];
                    }
                    else
                    {
                        value = arg.substr(std::string_view("-sym-protect=").size());
                    }
                    if (value == "all")
                    {
                        options.symProtect = HierFlattenOptions::SymProtectMode::All;
                    }
                    else if (value == "hierarchy")
                    {
                        options.symProtect = HierFlattenOptions::SymProtectMode::Hierarchy;
                    }
                    else if (value == "stateful")
                    {
                        options.symProtect = HierFlattenOptions::SymProtectMode::Stateful;
                    }
                    else if (value == "none")
                    {
                        options.symProtect = HierFlattenOptions::SymProtectMode::None;
                    }
                    else
                    {
                        error = "unknown -sym-protect mode";
                        return nullptr;
                    }
                }
                else
                {
                    error = "unknown hier-flatten option";
                    return nullptr;
                }
            }
            return std::make_unique<HierFlattenPass>(options);
        }
        if (normalized == "instance-inline")
        {
            InstanceInlineOptions options;
            for (std::size_t i = 0; i < args.size(); ++i)
            {
                const std::string_view arg = args[i];
                if (arg == "-path")
                {
                    if (i + 1 >= args.size())
                    {
                        error = "-path expects a value";
                        return nullptr;
                    }
                    options.path = std::string(args[++i]);
                }
                else if (arg.starts_with("-path="))
                {
                    options.path = std::string(arg.substr(std::string_view("-path=").size()));
                }
                else
                {
                    error = "unknown instance-inline option";
                    return nullptr;
                }
            }
            if (options.path.empty())
            {
                error = "instance-inline requires -path";
                return nullptr;
            }
            return std::make_unique<InstanceInlinePass>(options);
        }
        if (normalized == "activity-schedule")
        {
            ActivityScheduleOptions options;
            for (std::size_t i = 0; i < args.size(); ++i)
            {
                const std::string_view arg = args[i];
                auto parseStringArg = [&](std::string_view name, std::string &out) -> bool {
                    if (i + 1 >= args.size())
                    {
                        error = std::string(name) + " expects a value";
                        return false;
                    }
                    out = std::string(args[++i]);
                    return true;
                };
                auto parseSizeArg = [&](std::string_view name, std::size_t &out) -> bool {
                    if (i + 1 >= args.size())
                    {
                        error = std::string(name) + " expects a value";
                        return false;
                    }
                    try
                    {
                        out = static_cast<std::size_t>(std::stoull(std::string(args[++i])));
                    }
                    catch (const std::exception &)
                    {
                        error = std::string("invalid ") + std::string(name) + " value";
                        return false;
                    }
                    return true;
                };
                auto parseBoolArg = [&](std::string_view name, bool &out) -> bool {
                    if (i + 1 >= args.size())
                    {
                        error = std::string(name) + " expects a value";
                        return false;
                    }
                    const std::string_view text = args[++i];
                    if (text == "true" || text == "1" || text == "on")
                    {
                        out = true;
                        return true;
                    }
                    if (text == "false" || text == "0" || text == "off")
                    {
                        out = false;
                        return true;
                    }
                    error = std::string("invalid ") + std::string(name) + " value";
                    return false;
                };

                if (arg == "-path")
                {
                    if (!parseStringArg("-path", options.path))
                    {
                        return nullptr;
                    }
                }
                else if (arg.starts_with("-path="))
                {
                    options.path = std::string(arg.substr(std::string_view("-path=").size()));
                }
                else if (arg == "-max-op-in-compute-supernode" ||
                         arg == "-max-compute-node-in-compute-supernode")
                {
                    if (!parseSizeArg(arg, options.maxOpInComputeSupernode))
                    {
                        return nullptr;
                    }
                }
                else if (arg.starts_with("-max-op-in-compute-supernode="))
                {
                    try
                    {
                        options.maxOpInComputeSupernode = static_cast<std::size_t>(std::stoull(std::string(
                            arg.substr(std::string_view("-max-op-in-compute-supernode=").size()))));
                    }
                    catch (const std::exception &)
                    {
                        error = "invalid -max-op-in-compute-supernode value";
                        return nullptr;
                    }
                }
                else if (arg.starts_with("-max-compute-node-in-compute-supernode="))
                {
                    try
                    {
                        options.maxOpInComputeSupernode = static_cast<std::size_t>(std::stoull(std::string(
                            arg.substr(std::string_view("-max-compute-node-in-compute-supernode=").size()))));
                    }
                    catch (const std::exception &)
                    {
                        error = "invalid -max-compute-node-in-compute-supernode value";
                        return nullptr;
                    }
                }
                else if (arg == "-max-op-in-compute-node")
                {
                    if (!parseSizeArg("-max-op-in-compute-node", options.maxOpInComputeNode))
                    {
                        return nullptr;
                    }
                }
                else if (arg.starts_with("-max-op-in-compute-node="))
                {
                    try
                    {
                        options.maxOpInComputeNode = static_cast<std::size_t>(
                            std::stoull(std::string(arg.substr(std::string_view("-max-op-in-compute-node=").size()))));
                    }
                    catch (const std::exception &)
                    {
                        error = "invalid -max-op-in-compute-node value";
                        return nullptr;
                    }
                }
                else if (arg == "-max-op-in-commit-supernode")
                {
                    if (!parseSizeArg("-max-op-in-commit-supernode", options.maxOpInCommitSupernode))
                    {
                        return nullptr;
                    }
                }
                else if (arg.starts_with("-max-op-in-commit-supernode="))
                {
                    try
                    {
                        options.maxOpInCommitSupernode = static_cast<std::size_t>(std::stoull(std::string(
                            arg.substr(std::string_view("-max-op-in-commit-supernode=").size()))));
                    }
                    catch (const std::exception &)
                    {
                        error = "invalid -max-op-in-commit-supernode value";
                        return nullptr;
                    }
                }
                else if (arg == "-local-shared-compute-max-fanout")
                {
                    if (!parseSizeArg("-local-shared-compute-max-fanout",
                                      options.localSharedComputeMaxFanout))
                    {
                        return nullptr;
                    }
                }
                else if (arg.starts_with("-local-shared-compute-max-fanout="))
                {
                    try
                    {
                        options.localSharedComputeMaxFanout = static_cast<std::size_t>(std::stoull(std::string(
                            arg.substr(std::string_view("-local-shared-compute-max-fanout=").size()))));
                    }
                    catch (const std::exception &)
                    {
                        error = "invalid -local-shared-compute-max-fanout value";
                        return nullptr;
                    }
                }
                else if (arg == "-local-shared-compute-max-width")
                {
                    if (!parseSizeArg("-local-shared-compute-max-width",
                                      options.localSharedComputeMaxWidth))
                    {
                        return nullptr;
                    }
                }
                else if (arg.starts_with("-local-shared-compute-max-width="))
                {
                    try
                    {
                        options.localSharedComputeMaxWidth = static_cast<std::size_t>(std::stoull(std::string(
                            arg.substr(std::string_view("-local-shared-compute-max-width=").size()))));
                    }
                    catch (const std::exception &)
                    {
                        error = "invalid -local-shared-compute-max-width value";
                        return nullptr;
                    }
                }
                else if (arg == "-enable-coarsen")
                {
                    if (!parseBoolArg("-enable-coarsen", options.enableCoarsen))
                    {
                        return nullptr;
                    }
                }
                else if (arg.starts_with("-enable-coarsen="))
                {
                    const std::string_view text = arg.substr(std::string_view("-enable-coarsen=").size());
                    if (text == "true" || text == "1" || text == "on")
                    {
                        options.enableCoarsen = true;
                    }
                    else if (text == "false" || text == "0" || text == "off")
                    {
                        options.enableCoarsen = false;
                    }
                    else
                    {
                        error = "invalid -enable-coarsen value";
                        return nullptr;
                    }
                }
                else if (arg == "-enable-chain-merge")
                {
                    if (!parseBoolArg("-enable-chain-merge", options.enableChainMerge))
                    {
                        return nullptr;
                    }
                }
                else if (arg.starts_with("-enable-chain-merge="))
                {
                    const std::string_view text = arg.substr(std::string_view("-enable-chain-merge=").size());
                    if (text == "true" || text == "1" || text == "on")
                    {
                        options.enableChainMerge = true;
                    }
                    else if (text == "false" || text == "0" || text == "off")
                    {
                        options.enableChainMerge = false;
                    }
                    else
                    {
                        error = "invalid -enable-chain-merge value";
                        return nullptr;
                    }
                }
                else if (arg == "-commit-guard-event-buckets")
                {
                    if (!parseBoolArg("-commit-guard-event-buckets", options.commitGuardEventBuckets))
                    {
                        return nullptr;
                    }
                }
                else if (arg.starts_with("-commit-guard-event-buckets="))
                {
                    const std::string_view text =
                        arg.substr(std::string_view("-commit-guard-event-buckets=").size());
                    if (text == "true" || text == "1" || text == "on")
                    {
                        options.commitGuardEventBuckets = true;
                    }
                    else if (text == "false" || text == "0" || text == "off")
                    {
                        options.commitGuardEventBuckets = false;
                    }
                    else
                    {
                        error = "invalid -commit-guard-event-buckets value";
                        return nullptr;
                    }
                }
                else if (arg == "-enable-local-shared-compute")
                {
                    if (!parseBoolArg("-enable-local-shared-compute", options.enableLocalSharedCompute))
                    {
                        return nullptr;
                    }
                }
                else if (arg.starts_with("-enable-local-shared-compute="))
                {
                    const std::string_view text = arg.substr(std::string_view("-enable-local-shared-compute=").size());
                    if (text == "true" || text == "1" || text == "on")
                    {
                        options.enableLocalSharedCompute = true;
                    }
                    else if (text == "false" || text == "0" || text == "off")
                    {
                        options.enableLocalSharedCompute = false;
                    }
                    else
                    {
                        error = "invalid -enable-local-shared-compute value";
                        return nullptr;
                    }
                }
                else if (arg == "-split-oversize-compute-nodes")
                {
                    if (!parseBoolArg("-split-oversize-compute-nodes", options.splitOversizeComputeNodes))
                    {
                        return nullptr;
                    }
                }
                else if (arg.starts_with("-split-oversize-compute-nodes="))
                {
                    const std::string_view text =
                        arg.substr(std::string_view("-split-oversize-compute-nodes=").size());
                    if (text == "true" || text == "1" || text == "on")
                    {
                        options.splitOversizeComputeNodes = true;
                    }
                    else if (text == "false" || text == "0" || text == "off")
                    {
                        options.splitOversizeComputeNodes = false;
                    }
                    else
                    {
                        error = "invalid -split-oversize-compute-nodes value";
                        return nullptr;
                    }
                }
                else if (arg == "-declared-value-compute-node-boundary")
                {
                    if (!parseBoolArg("-declared-value-compute-node-boundary",
                                      options.declaredValueComputeNodeBoundary))
                    {
                        return nullptr;
                    }
                }
                else if (arg.starts_with("-declared-value-compute-node-boundary="))
                {
                    const std::string_view text =
                        arg.substr(std::string_view("-declared-value-compute-node-boundary=").size());
                    if (text == "true" || text == "1" || text == "on")
                    {
                        options.declaredValueComputeNodeBoundary = true;
                    }
                    else if (text == "false" || text == "0" || text == "off")
                    {
                        options.declaredValueComputeNodeBoundary = false;
                    }
                    else
                    {
                        error = "invalid -declared-value-compute-node-boundary value";
                        return nullptr;
                    }
                }
                else if (arg == "-final-topo-policy")
                {
                    if (!parseStringArg("-final-topo-policy", options.finalTopoPolicy))
                    {
                        return nullptr;
                    }
                }
                else if (arg.starts_with("-final-topo-policy="))
                {
                    options.finalTopoPolicy =
                        std::string(arg.substr(std::string_view("-final-topo-policy=").size()));
                }
                else if (arg == "-split-oversize-compute-node-max-ops")
                {
                    if (!parseSizeArg("-split-oversize-compute-node-max-ops",
                                      options.splitOversizeComputeNodeMaxOps))
                    {
                        return nullptr;
                    }
                }
                else if (arg.starts_with("-split-oversize-compute-node-max-ops="))
                {
                    try
                    {
                        options.splitOversizeComputeNodeMaxOps = static_cast<std::size_t>(std::stoull(std::string(
                            arg.substr(std::string_view("-split-oversize-compute-node-max-ops=").size()))));
                    }
                    catch (const std::exception &)
                    {
                        error = "invalid -split-oversize-compute-node-max-ops value";
                        return nullptr;
                    }
                }
                else if (arg == "-export-compute-dag")
                {
                    if (!parseStringArg("-export-compute-dag", options.exportComputeDagPath))
                    {
                        return nullptr;
                    }
                }
                else if (arg.starts_with("-export-compute-dag="))
                {
                    options.exportComputeDagPath =
                        std::string(arg.substr(std::string_view("-export-compute-dag=").size()));
                }
                else
                {
                    error = "unknown activity-schedule option";
                    return nullptr;
                }
            }
            return std::make_unique<ActivitySchedulePass>(options);
        }
        if (normalized == "simplify")
        {
            SimplifyOptions options;
            for (std::size_t i = 0; i < args.size(); ++i)
            {
                const std::string_view arg = args[i];
                if (arg == "-max-iter")
                {
                    if (i + 1 >= args.size())
                    {
                        error = "-max-iter expects a value";
                        return nullptr;
                    }
                    try
                    {
                        options.maxIterations = std::stoi(std::string(args[++i]));
                    }
                    catch (const std::exception &)
                    {
                        error = "invalid -max-iter value";
                        return nullptr;
                    }
                }
                else if (arg == "-x-fold" || arg.starts_with("-x-fold="))
                {
                    std::string_view value;
                    if (arg == "-x-fold")
                    {
                        if (i + 1 >= args.size())
                        {
                            error = "-x-fold expects a value";
                            return nullptr;
                        }
                        value = args[++i];
                    }
                    else
                    {
                        value = arg.substr(std::string_view("-x-fold=").size());
                    }
                    if (value == "strict")
                    {
                        options.xFold = ConstantFoldOptions::XFoldMode::Strict;
                    }
                    else if (value == "known")
                    {
                        options.xFold = ConstantFoldOptions::XFoldMode::Known;
                    }
                    else if (value == "propagate")
                    {
                        options.xFold = ConstantFoldOptions::XFoldMode::Propagate;
                    }
                    else
                    {
                        error = "unknown -x-fold mode";
                        return nullptr;
                    }
                }
                else if (arg == "-semantics" || arg.starts_with("-semantics="))
                {
                    std::string_view value;
                    if (arg == "-semantics")
                    {
                        if (i + 1 >= args.size())
                        {
                            error = "-semantics expects a value";
                            return nullptr;
                        }
                        value = args[++i];
                    }
                    else
                    {
                        value = arg.substr(std::string_view("-semantics=").size());
                    }
                    if (value == "2state")
                    {
                        options.semantics = ConstantFoldOptions::Semantics::TwoState;
                    }
                    else if (value == "4state")
                    {
                        options.semantics = ConstantFoldOptions::Semantics::FourState;
                    }
                    else
                    {
                        error = "unknown -semantics mode";
                        return nullptr;
                    }
                }
                else
                {
                    error = "unknown simplify option";
                    return nullptr;
                }
            }
            return std::make_unique<SimplifyPass>(options);
        }
        if (normalized == "remove-singleton-state-axis")
        {
            if (!args.empty())
            {
                error = "remove-singleton-state-axis does not accept options";
                return nullptr;
            }
            return std::make_unique<RemoveSingletonStateAxisPass>();
        }
        if (normalized == "split-static-array")
        {
            SplitStaticArrayOptions options;
            for (std::size_t i = 0; i < args.size(); ++i)
            {
                const std::string_view arg = args[i];
                if (arg == "-trace-semantic-nodes" || arg == "-trace-node-evolution" || arg == "-trace-input-sha256" ||
                    arg == "-trace-source-endpoints") {
                    if (++i == args.size()) {
                        error = std::string(arg) + " expects a value";
                        return nullptr;
                    }
                    if (arg == "-trace-semantic-nodes") options.traceSemanticNodes = args[i];
                    else if (arg == "-trace-node-evolution") options.traceNodeEvolution = args[i];
                    else if (arg == "-trace-input-sha256") options.traceInputSha256 = args[i];
                    else if (args[i] == "true" || args[i] == "1") options.traceSourceEndpoints = true;
                    else if (args[i] == "false" || args[i] == "0") options.traceSourceEndpoints = false;
                    else {
                        error = "invalid -trace-source-endpoints value";
                        return nullptr;
                    }
                } else {
                    error = "unknown split-static-array option: " + std::string(arg);
                    return nullptr;
                }
            }
            if (!options.traceInputSha256.empty() &&
                (options.traceInputSha256.size() != 64 ||
                 options.traceInputSha256.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos)) {
                error = "-trace-input-sha256 requires a 64-digit SHA256";
                return nullptr;
            }
            return std::make_unique<SplitStaticArrayPass>(std::move(options));
        }
        if (normalized == "dead-code-elim")
        {
            DeadCodeElimOptions options;
            for (std::size_t i = 0; i < args.size(); ++i)
            {
                const std::string_view arg = args[i];
                if (arg == "-trace-semantic-nodes" || arg == "-trace-input-sha256")
                {
                    if (i + 1 >= args.size())
                    {
                        error = std::string(arg) + " expects a value";
                        return nullptr;
                    }
                    auto &value = arg == "-trace-semantic-nodes" ? options.traceSemanticNodes : options.traceInputSha256;
                    value = args[++i];
                }
                else if (arg.starts_with("-trace-semantic-nodes="))
                    options.traceSemanticNodes = arg.substr(std::string_view("-trace-semantic-nodes=").size());
                else if (arg.starts_with("-trace-input-sha256="))
                    options.traceInputSha256 = arg.substr(std::string_view("-trace-input-sha256=").size());
                else if (arg == "-output-key")
                {
                    if (i + 1 >= args.size())
                    {
                        error = "-output-key expects a value";
                        return nullptr;
                    }
                    options.outputKey = std::string(args[++i]);
                }
                else if (arg.starts_with("-output-key="))
                {
                    options.outputKey = std::string(arg.substr(std::string_view("-output-key=").size()));
                }
                else if (arg == "-sample-limit")
                {
                    if (i + 1 >= args.size())
                    {
                        error = "-sample-limit expects a value";
                        return nullptr;
                    }
                    try
                    {
                        options.sampleLimit = static_cast<std::size_t>(std::stoull(std::string(args[++i])));
                    }
                    catch (const std::exception &)
                    {
                        error = "invalid -sample-limit value";
                        return nullptr;
                    }
                }
                else if (arg.starts_with("-sample-limit="))
                {
                    try
                    {
                        options.sampleLimit = static_cast<std::size_t>(
                            std::stoull(std::string(arg.substr(std::string_view("-sample-limit=").size()))));
                    }
                    catch (const std::exception &)
                    {
                        error = "invalid -sample-limit value";
                        return nullptr;
                    }
                }
                else if (arg == "-drop-disabled-firrtl-assertions")
                {
                    options.dropDisabledFirrtlAssertions = true;
                }
                else
                {
                    error = "unknown dead-code-elim option";
                    return nullptr;
                }
            }
            if (!options.traceInputSha256.empty() &&
                (options.traceInputSha256.size() != 64 ||
                 options.traceInputSha256.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos))
            {
                error = "-trace-input-sha256 requires a 64-digit SHA256";
                return nullptr;
            }
            return std::make_unique<DeadCodeElimPass>(std::move(options));
        }
        if (normalized == "comb-loop-elim")
        {
            CombLoopElimOptions options;
            for (std::size_t i = 0; i < args.size(); ++i)
            {
                const std::string_view arg = args[i];
                if (arg == "-max-analysis-nodes" || arg == "-max-nodes" || arg.starts_with("-max-analysis-nodes=") ||
                    arg.starts_with("-max-nodes="))
                {
                    std::string_view value;
                    if (arg == "-max-analysis-nodes" || arg == "-max-nodes")
                    {
                        if (i + 1 >= args.size())
                        {
                            error = "-max-analysis-nodes expects a value";
                            return nullptr;
                        }
                        value = args[++i];
                    }
                    else if (arg.starts_with("-max-analysis-nodes="))
                    {
                        value = arg.substr(std::string_view("-max-analysis-nodes=").size());
                    }
                    else
                    {
                        value = arg.substr(std::string_view("-max-nodes=").size());
                    }
                    try
                    {
                        options.maxAnalysisNodes = static_cast<std::size_t>(std::stoull(std::string(value)));
                    }
                    catch (const std::exception &)
                    {
                        error = "invalid -max-analysis-nodes value";
                        return nullptr;
                    }
                }
                else if (arg == "-num-threads" || arg == "-threads" || arg.starts_with("-num-threads=") ||
                         arg.starts_with("-threads="))
                {
                    std::string_view value;
                    if (arg == "-num-threads" || arg == "-threads")
                    {
                        if (i + 1 >= args.size())
                        {
                            error = "-num-threads expects a value";
                            return nullptr;
                        }
                        value = args[++i];
                    }
                    else if (arg.starts_with("-num-threads="))
                    {
                        value = arg.substr(std::string_view("-num-threads=").size());
                    }
                    else
                    {
                        value = arg.substr(std::string_view("-threads=").size());
                    }
                    try
                    {
                        options.numThreads = static_cast<std::size_t>(std::stoull(std::string(value)));
                    }
                    catch (const std::exception &)
                    {
                        error = "invalid -num-threads value";
                        return nullptr;
                    }
                }
                else if (arg == "-fix-false-loops" || arg == "-no-fix-false-loops" ||
                         arg.starts_with("-fix-false-loops="))
                {
                    if (arg == "-fix-false-loops")
                    {
                        options.fixFalseLoops = true;
                    }
                    else if (arg == "-no-fix-false-loops")
                    {
                        options.fixFalseLoops = false;
                    }
                    else
                    {
                        std::string_view value = arg.substr(std::string_view("-fix-false-loops=").size());
                        if (value == "1" || value == "true" || value == "yes")
                        {
                            options.fixFalseLoops = true;
                        }
                        else if (value == "0" || value == "false" || value == "no")
                        {
                            options.fixFalseLoops = false;
                        }
                        else
                        {
                            error = "invalid -fix-false-loops value";
                            return nullptr;
                        }
                    }
                }
                else if (arg == "-max-fix-iter" || arg == "-max-fix-iterations" || arg.starts_with("-max-fix-iter=") ||
                         arg.starts_with("-max-fix-iterations="))
                {
                    std::string_view value;
                    if (arg == "-max-fix-iter" || arg == "-max-fix-iterations")
                    {
                        if (i + 1 >= args.size())
                        {
                            error = "-max-fix-iter expects a value";
                            return nullptr;
                        }
                        value = args[++i];
                    }
                    else if (arg.starts_with("-max-fix-iter="))
                    {
                        value = arg.substr(std::string_view("-max-fix-iter=").size());
                    }
                    else
                    {
                        value = arg.substr(std::string_view("-max-fix-iterations=").size());
                    }
                    try
                    {
                        options.maxFixIterations = static_cast<std::size_t>(std::stoull(std::string(value)));
                    }
                    catch (const std::exception &)
                    {
                        error = "invalid -max-fix-iter value";
                        return nullptr;
                    }
                }
                else if (arg == "-fail-on-true-loop")
                {
                    options.failOnTrueLoop = true;
                }
                else if (arg == "-enable-array-fragmentation" || arg == "-array-fragmentation")
                {
                    options.enableArrayFragmentation = true;
                }
                else if (arg == "-no-array-fragmentation" || arg == "-disable-array-fragmentation")
                {
                    options.enableArrayFragmentation = false;
                }
                else if (arg == "-fix-dynamic-array-loops")
                {
                    options.fixDynamicArrayLoops = true;
                }
                else if (arg == "-no-fix-dynamic-array-loops")
                {
                    options.fixDynamicArrayLoops = false;
                }
                else if (arg == "-max-fragments-per-value" || arg.starts_with("-max-fragments-per-value="))
                {
                    std::string_view value;
                    if (arg == "-max-fragments-per-value")
                    {
                        if (i + 1 >= args.size())
                        {
                            error = "-max-fragments-per-value expects a value";
                            return nullptr;
                        }
                        value = args[++i];
                    }
                    else
                    {
                        value = arg.substr(std::string_view("-max-fragments-per-value=").size());
                    }
                    try
                    {
                        options.maxFragmentsPerValue = static_cast<std::size_t>(std::stoull(std::string(value)));
                    }
                    catch (const std::exception &)
                    {
                        error = "invalid -max-fragments-per-value value";
                        return nullptr;
                    }
                }
                else if (arg == "-trace-semantic-nodes" || arg == "-trace-input-sha256")
                {
                    if (++i == args.size())
                    {
                        error = std::string(arg) + " expects a value";
                        return nullptr;
                    }
                    if (arg == "-trace-semantic-nodes") options.traceSemanticNodes = args[i];
                    else options.traceInputSha256 = args[i];
                }
                else if (arg == "-output-key")
                {
                    if (i + 1 >= args.size())
                    {
                        error = "-output-key expects a value";
                        return nullptr;
                    }
                    options.outputKey = std::string(args[++i]);
                }
                else if (arg.starts_with("-output-key="))
                {
                    options.outputKey = std::string(arg.substr(std::string_view("-output-key=").size()));
                }
                else if (arg == "-fragment-map-path")
                {
                    if (i + 1 >= args.size())
                    {
                        error = "-fragment-map-path expects a value";
                        return nullptr;
                    }
                    options.fragmentMapPath = std::string(args[++i]);
                }
                else if (arg.starts_with("-fragment-map-path="))
                {
                    options.fragmentMapPath = std::string(arg.substr(std::string_view("-fragment-map-path=").size()));
                }
                else
                {
                    error = "unknown comb-loop-elim option";
                    return nullptr;
                }
            }
            if (!options.traceInputSha256.empty() &&
                (options.traceInputSha256.size() != 64 ||
                 options.traceInputSha256.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos))
            {
                error = "-trace-input-sha256 requires a 64-digit SHA256";
                return nullptr;
            }
            return std::make_unique<CombLoopElimPass>(options);
        }
        if (normalized == "memory-init-check")
        {
            if (!args.empty())
            {
                error = "memory-init-check does not accept arguments";
                return nullptr;
            }
            return std::make_unique<MemoryInitCheckPass>();
        }
        if (normalized == "memory-read-retime")
        {
            if (!args.empty())
            {
                error = "memory-read-retime does not accept arguments";
                return nullptr;
            }
            return std::make_unique<MemoryReadRetimePass>();
        }
        if (normalized == "latch-transparent-read")
        {
            if (!args.empty())
            {
                error = "latch-transparent-read does not accept arguments";
                return nullptr;
            }
            return std::make_unique<LatchTransparentReadPass>();
        }
        if (normalized == "strip-debug")
        {
            StripDebugOptions options;
            for (std::size_t i = 0; i < args.size(); ++i)
            {
                const std::string_view arg = args[i];
                if (arg == "-path")
                {
                    if (i + 1 >= args.size())
                    {
                        error = "-path expects a value";
                        return nullptr;
                    }
                    options.path = std::string(args[++i]);
                }
                else if (arg.starts_with("-path="))
                {
                    options.path = std::string(arg.substr(std::string_view("-path=").size()));
                }
                else
                {
                    error = "unknown strip-debug option";
                    return nullptr;
                }
            }
            return std::make_unique<StripDebugPass>(options);
        }
        if (normalized == "stats")
        {
            StatsOptions options;
            for (std::size_t i = 0; i < args.size(); ++i)
            {
                const std::string_view arg = args[i];
                if (arg == "-output-key")
                {
                    if (i + 1 >= args.size())
                    {
                        error = "-output-key expects a value";
                        return nullptr;
                    }
                    options.outputKey = std::string(args[++i]);
                }
                else if (arg.starts_with("-output-key="))
                {
                    options.outputKey = std::string(arg.substr(std::string_view("-output-key=").size()));
                }
                else
                {
                    error = "unknown stats option";
                    return nullptr;
                }
            }
            return std::make_unique<StatsPass>(options);
        }
        if (normalized == "hrbcut")
        {
            error = "hrbcut pass has been removed";
            return nullptr;
        }
        if (normalized == "repcut")
        {
            RepcutOptions options;
            for (std::size_t i = 0; i < args.size(); ++i)
            {
                const std::string_view arg = args[i];
                auto parseStringArg = [&](std::string_view name, std::string &out) -> bool {
                    if (i + 1 >= args.size())
                    {
                        error = std::string(name) + " expects a value";
                        return false;
                    }
                    out = std::string(args[++i]);
                    return true;
                };
                auto parseSizeArg = [&](std::string_view name, std::size_t &out) -> bool {
                    if (i + 1 >= args.size())
                    {
                        error = std::string(name) + " expects a value";
                        return false;
                    }
                    try
                    {
                        out = static_cast<std::size_t>(std::stoull(std::string(args[++i])));
                    }
                    catch (const std::exception &)
                    {
                        error = std::string("invalid ") + std::string(name) + " value";
                        return false;
                    }
                    return true;
                };
                auto parseDoubleArg = [&](std::string_view name, double &out) -> bool {
                    if (i + 1 >= args.size())
                    {
                        error = std::string(name) + " expects a value";
                        return false;
                    }
                    try
                    {
                        out = std::stod(std::string(args[++i]));
                    }
                    catch (const std::exception &)
                    {
                        error = std::string("invalid ") + std::string(name) + " value";
                        return false;
                    }
                    return true;
                };

                if (arg == "-path")
                {
                    if (!parseStringArg("-path", options.path))
                    {
                        return nullptr;
                    }
                }
                else if (arg.starts_with("-path="))
                {
                    options.path = std::string(arg.substr(std::string_view("-path=").size()));
                }
                else if (arg == "-partition-count")
                {
                    if (!parseSizeArg("-partition-count", options.partitionCount))
                    {
                        return nullptr;
                    }
                }
                else if (arg.starts_with("-partition-count="))
                {
                    try
                    {
                        options.partitionCount = static_cast<std::size_t>(
                            std::stoull(std::string(arg.substr(std::string_view("-partition-count=").size()))));
                    }
                    catch (const std::exception &)
                    {
                        error = "invalid -partition-count value";
                        return nullptr;
                    }
                }
                else if (arg == "-imbalance-factor")
                {
                    if (!parseDoubleArg("-imbalance-factor", options.imbalanceFactor))
                    {
                        return nullptr;
                    }
                }
                else if (arg.starts_with("-imbalance-factor="))
                {
                    try
                    {
                        options.imbalanceFactor = std::stod(
                            std::string(arg.substr(std::string_view("-imbalance-factor=").size())));
                    }
                    catch (const std::exception &)
                    {
                        error = "invalid -imbalance-factor value";
                        return nullptr;
                    }
                }
                else if (arg == "-work-dir")
                {
                    if (!parseStringArg("-work-dir", options.workDir))
                    {
                        return nullptr;
                    }
                }
                else if (arg.starts_with("-work-dir="))
                {
                    options.workDir = std::string(arg.substr(std::string_view("-work-dir=").size()));
                }
                else if (arg == "-partitioner")
                {
                    if (!parseStringArg("-partitioner", options.partitioner))
                    {
                        return nullptr;
                    }
                }
                else if (arg.starts_with("-partitioner="))
                {
                    options.partitioner = std::string(arg.substr(std::string_view("-partitioner=").size()));
                }
                else if (arg == "-mtkahypar-preset")
                {
                    if (!parseStringArg("-mtkahypar-preset", options.mtKaHyParPreset))
                    {
                        return nullptr;
                    }
                }
                else if (arg.starts_with("-mtkahypar-preset="))
                {
                    options.mtKaHyParPreset = std::string(arg.substr(std::string_view("-mtkahypar-preset=").size()));
                }
                else if (arg == "-mtkahypar-threads")
                {
                    if (!parseSizeArg("-mtkahypar-threads", options.mtKaHyParThreads))
                    {
                        return nullptr;
                    }
                }
                else if (arg.starts_with("-mtkahypar-threads="))
                {
                    try
                    {
                        options.mtKaHyParThreads = static_cast<std::size_t>(
                            std::stoull(std::string(arg.substr(std::string_view("-mtkahypar-threads=").size()))));
                    }
                    catch (const std::exception &)
                    {
                        error = "invalid -mtkahypar-threads value";
                        return nullptr;
                    }
                }
                else if (arg == "-kahypar-path" || arg.starts_with("-kahypar-path="))
                {
                    error = "-kahypar-path has been removed; use -partitioner=mt-kahypar instead";
                    return nullptr;
                }
                else if (arg == "-keep-intermediate-files")
                {
                    options.keepIntermediateFiles = true;
                }
                else
                {
                    error = "unknown repcut option";
                    return nullptr;
                }
            }
            return std::make_unique<RepcutPass>(options);
        }
        error = "unknown pass: " + normalized;
        return nullptr;
    }

} // namespace wolvrix::lib::transform
