#include "core/transform.hpp"

#include <chrono>
#include <atomic>
#include <exception>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

namespace wolvrix::lib::core
{

    namespace
    {
        std::string formatContext(const Graph *graph, const Operation *op, const Value *value)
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

        std::optional<SourcePosition> sourcePosition(const std::optional<SrcLoc>& location)
        {
            if (!location || location->file.empty()) return {};
            return SourcePosition{location->file, location->line, location->column};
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
                                std::optional<SourcePosition> position)
    {
        add(PassDiagnosticKind::Error, std::move(message), std::move(context), std::move(passName), {}, {}, std::move(position));
    }

    void PassDiagnostics::warning(std::string passName, std::string message, std::string context,
                                  std::optional<SourcePosition> position)
    {
        add(PassDiagnosticKind::Warning, std::move(message), std::move(context), std::move(passName), {}, {}, std::move(position));
    }

    void PassDiagnostics::info(std::string passName, std::string message, std::string context,
                               std::optional<SourcePosition> position)
    {
        add(PassDiagnosticKind::Info, std::move(message), std::move(context), std::move(passName), {}, {}, std::move(position));
    }

    void PassDiagnostics::debug(std::string passName, std::string message, std::string context,
                                std::optional<SourcePosition> position)
    {
        add(PassDiagnosticKind::Debug, std::move(message), std::move(context), std::move(passName), {}, {}, std::move(position));
    }

    Pass::Pass(std::string id, std::string name, std::string description,
               InputValidator inputValidator, bool keepDeclaredByDefault)
        : id_(std::move(id)), name_(std::move(name)), description_(std::move(description)),
          inputValidator_(inputValidator), keepDeclaredByDefault_(keepDeclaredByDefault)
    {
    }

    std::string Pass::validateInput(const Graph& graph) const
    {
        return inputValidator_ ? inputValidator_(graph) : std::string{};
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

    void Pass::error(const Graph &graph, const Operation &op, std::string message)
    {
        if (!shouldEmit(PassDiagnosticKind::Error))
        {
            return;
        }
        diags().error(name_.empty() ? id_ : name_, std::move(message), formatContext(&graph, &op, nullptr), sourcePosition(op.srcLoc()));
    }

    void Pass::warning(const Graph &graph, const Operation &op, std::string message)
    {
        if (!shouldEmit(PassDiagnosticKind::Warning))
        {
            return;
        }
        diags().warning(name_.empty() ? id_ : name_, std::move(message), formatContext(&graph, &op, nullptr), sourcePosition(op.srcLoc()));
    }

    void Pass::info(const Graph &graph, const Operation &op, std::string message)
    {
        if (!shouldEmit(PassDiagnosticKind::Info))
        {
            return;
        }
        diags().info(name_.empty() ? id_ : name_, std::move(message), formatContext(&graph, &op, nullptr), sourcePosition(op.srcLoc()));
    }

    void Pass::debug(const Graph &graph, const Operation &op, std::string message)
    {
        if (!shouldEmit(PassDiagnosticKind::Debug))
        {
            return;
        }
        diags().debug(name_.empty() ? id_ : name_, std::move(message), formatContext(&graph, &op, nullptr), sourcePosition(op.srcLoc()));
    }

    void Pass::error(const Graph &graph, const Value &value, std::string message)
    {
        if (!shouldEmit(PassDiagnosticKind::Error))
        {
            return;
        }
        diags().error(name_.empty() ? id_ : name_, std::move(message), formatContext(&graph, nullptr, &value), sourcePosition(value.srcLoc()));
    }

    void Pass::warning(const Graph &graph, const Value &value, std::string message)
    {
        if (!shouldEmit(PassDiagnosticKind::Warning))
        {
            return;
        }
        diags().warning(name_.empty() ? id_ : name_, std::move(message), formatContext(&graph, nullptr, &value), sourcePosition(value.srcLoc()));
    }

    void Pass::info(const Graph &graph, const Value &value, std::string message)
    {
        if (!shouldEmit(PassDiagnosticKind::Info))
        {
            return;
        }
        diags().info(name_.empty() ? id_ : name_, std::move(message), formatContext(&graph, nullptr, &value), sourcePosition(value.srcLoc()));
    }

    void Pass::debug(const Graph &graph, const Value &value, std::string message)
    {
        if (!shouldEmit(PassDiagnosticKind::Debug))
        {
            return;
        }
        diags().debug(name_.empty() ? id_ : name_, std::move(message), formatContext(&graph, nullptr, &value), sourcePosition(value.srcLoc()));
    }

    void Pass::error(const Graph &graph, std::string message)
    {
        if (!shouldEmit(PassDiagnosticKind::Error))
        {
            return;
        }
        diags().error(name_.empty() ? id_ : name_, std::move(message), formatContext(&graph, nullptr, nullptr));
    }

    void Pass::warning(const Graph &graph, std::string message)
    {
        if (!shouldEmit(PassDiagnosticKind::Warning))
        {
            return;
        }
        diags().warning(name_.empty() ? id_ : name_, std::move(message), formatContext(&graph, nullptr, nullptr));
    }

    void Pass::info(const Graph &graph, std::string message)
    {
        if (!shouldEmit(PassDiagnosticKind::Info))
        {
            return;
        }
        diags().info(name_.empty() ? id_ : name_, std::move(message), formatContext(&graph, nullptr, nullptr));
    }

    void Pass::debug(const Graph &graph, std::string message)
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

    std::vector<Graph*> Pass::graphs(bool sourceOrder) const
    {
        if (context_->graph) return {context_->graph};
        std::vector<Graph*> result;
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

    PassManagerResult PassManager::run(Design &design, PassDiagnostics &diags)
    {
        return runImpl(design, diags, nullptr);
    }

    PassManagerResult PassManager::runGraph(Graph& graph, PassDiagnostics& diags)
    {
        for (const auto& entry : pipeline_)
            if (!entry.instance || !entry.instance->cloneGraphKernel())
                throw std::invalid_argument("runGraph requires graph-local passes");
        return runImpl(graph.owner(), diags, &graph);
    }

    PassManagerResult PassManager::runImpl(Design &design, PassDiagnostics &diags,
                                          Graph* selected, bool allowGraphThreads)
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

            const GenerationScope generation(pass->generation_.get());
            pass->setContext(&context);
            bool valid = true;
            for (const auto* graph : pass->graphs(pass->usesSourceGraphOrder())) {
                if (auto problem = pass->validateInput(*graph); !problem.empty()) {
                    pass->error(*graph, std::move(problem));
                    valid = false;
                    break;
                }
            }
            if (!valid) {
                pass->clearContext();
                encounteredFailure = true;
                if (options_.stopOnError) break;
                continue;
            }

            const auto firstDiagnostic = diags.messages().size();
            if (options_.passTimingSink) options_.passTimingSink(std::nullopt);
            auto startTime = std::chrono::steady_clock::now();
            PassResult passResult;
            if (allowGraphThreads && !selected && options_.graphThreads > 1 && pass->cloneGraphKernel()) {
                PassManager workers(options_);
                auto kernel = pass->cloneGraphKernel();
                kernel->setGenerationOptions(pass->generation_);
                workers.addPass(std::move(kernel), pass->name());
                const auto parallel = workers.runGraphPipeline(design, diags);
                passResult.changed = parallel.changed;
                passResult.failed = !parallel.success;
            } else {
                passResult = pass->run();
            }
            if (!passResult.failed && passResult.changed && options_.collectStageMetadata &&
                !pass->publishesStageMetadata()) {
                const auto publish = [&](auto& graph) {
                    try {
                        auto value = options_.collectStageMetadata(graph);
                        if (value && graph.metadata(options_.stageMetadataKey) != value)
                            graph.setMetadata(options_.stageMetadataKey, std::move(*value));
                    }
                    catch (const std::exception& error) {
                        diags.error(pass->id(), error.what(), options_.stageMetadataKey);
                        passResult.failed = true;
                    }
                };
                if (selected) publish(*selected);
                else for (const auto& [name, graph] : design.graphs()) publish(*graph);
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

    PassManagerResult PassManager::runGraphPipeline(Design& design,
                                                   PassDiagnostics& diags, bool compactAtEnd)
    {
        if (pipeline_.empty()) return {};
        struct Log { LogLevel level; std::string tag, message; };
        struct Stage {
            PassResult result;
            PassDiagnostics diagnostics;
            std::vector<Log> logs;
            std::exception_ptr failure;
            std::optional<AttributeValue> metadata;
            std::string metadataError;
            double seconds = 0;
        };
        struct Task {
            Graph* graph;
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
        // Preserve stage barriers for kernels that need them and for
        // continue-on-error callers, which still run later stages on failed graphs.
        bool serial = !options_.stopOnError;
        for (const auto& entry : pipeline_) {
            serial |= !entry.instance->allowsFusedGraphPipeline();
            for (const auto* graph : targets)
                if (!entry.instance->validateInput(*graph).empty()) { serial = true; break; }
            if (serial) break;
        }
        if (serial || (options_.stopOnError && diags.hasError())) {
            auto result = runImpl(design, diags, nullptr, false);
            if (result.success) compact();
            return result;
        }
        std::vector<Task> tasks;
        std::unordered_map<Graph*, std::size_t> positions;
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
                        const GenerationScope generation(pipeline_[i].instance->generation_.get());
                        auto pass = pipeline_[i].instance->cloneGraphKernel();
                        pass->setName(pipeline_[i].instance->name());
                        PassContext context{design, stage.diagnostics, options_.verbosity, options_.logLevel,
                            [&](LogLevel level, std::string_view tag, std::string_view message) {
                                stage.logs.push_back({level, std::string(tag), std::string(message)});
                            }, options_.keepDeclaredSymbols, &localSession, task.graph};
                        pass->setContext(&context);
                        if (auto problem = pass->validateInput(*task.graph); !problem.empty()) {
                            pass->error(*task.graph, std::move(problem));
                            stage.result.failed = true;
                        } else {
                            stage.result = pass->run();
                            if (!stage.result.failed && options_.collectStageMetadata &&
                                !pass->publishesStageMetadata()) {
                                try {
                                    stage.metadata = options_.collectStageMetadata(*task.graph);
                                }
                                catch (const std::exception& error) {
                                    stage.metadataError = error.what();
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
                    if (!stage.metadataError.empty()) {
                        diags.error(pass.id(), stage.metadataError, options_.stageMetadataKey);
                        result.success = false;
                    } else if (stage.metadata && graph->metadata(options_.stageMetadataKey) != stage.metadata) {
                        graph->setMetadata(options_.stageMetadataKey, std::move(*stage.metadata));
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
        // Metadata is part of the published stage. Compact only
        // after its coordinator writes, so every returned graph is ready.
        if (result.success) compact();
        return result;
    }

} // namespace wolvrix::lib::core
