#ifndef WOLVRIX_TRANSFORM_HPP
#define WOLVRIX_TRANSFORM_HPP

#include "core/diagnostics.hpp"
#include "core/generation_options.hpp"
#include "core/logging.hpp"
#include "core/wolvrix.hpp"

#include <any>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace wolvrix::lib::core
{

    enum class PassVerbosity
    {
        Debug = 0,
        Info = 1,
        Warning = 2,
        Error = 3
    };

    using PassDiagnosticKind = DiagnosticKind;
    using PassDiagnostic = Diagnostic;

    class PassDiagnostics : public Diagnostics
    {
    public:
        using Diagnostics::Diagnostics;
        void append(const PassDiagnostic& entry) {
            add(entry.kind, entry.message, entry.context, entry.passName, entry.originSymbol,
                entry.location, entry.sourcePosition);
        }

        void error(std::string passName, std::string message, std::string context = {},
                   std::optional<SourcePosition> position = {});
        void warning(std::string passName, std::string message, std::string context = {},
                     std::optional<SourcePosition> position = {});
        void info(std::string passName, std::string message, std::string context = {},
                  std::optional<SourcePosition> position = {});
        void debug(std::string passName, std::string message, std::string context = {},
                   std::optional<SourcePosition> position = {});
    };

    using TransformDiagnostics = PassDiagnostics;

    struct SessionSlot
    {
        virtual ~SessionSlot() = default;
        virtual std::unique_ptr<SessionSlot> clone() const = 0;
        virtual std::string_view kind() const noexcept { return "opaque"; }
    };

    template <typename T>
    struct SessionSlotValue : SessionSlot
    {
        template <typename U>
        explicit SessionSlotValue(U &&v, std::string kind = {})
            : value(std::forward<U>(v)), kindName(std::move(kind)) {}

        T value;
        std::string kindName;

        std::unique_ptr<SessionSlot> clone() const override
        {
            return std::make_unique<SessionSlotValue<T>>(value, kindName);
        }

        std::string_view kind() const noexcept override
        {
            return kindName.empty() ? std::string_view("opaque") : std::string_view(kindName);
        }
    };

    using SessionStore = std::unordered_map<std::string, std::unique_ptr<SessionSlot>>;

    template <typename T>
    const T& requireSessionValue(const SessionStore* store, std::string_view key)
    {
        if (!store) throw std::runtime_error("A session is required for " + std::string(key));
        const auto it = store->find(std::string(key));
        if (it == store->end() || !it->second)
            throw std::runtime_error("Missing session artifact: " + std::string(key));
        const auto* slot = dynamic_cast<const SessionSlotValue<T>*>(it->second.get());
        if (!slot)
            throw std::runtime_error("Wrong session artifact type: " + std::string(key) +
                                     " (stored " + std::string(it->second->kind()) + ")");
        return slot->value;
    }

    struct DesignStamp
    {
        uint64_t instance = 0;
        uint64_t revision = 0;
        GraphId top;

        static DesignStamp capture(const Graph& graph)
        {
            return {graph.owner().instanceId(), graph.owner().revision(), graph.id()};
        }
        bool matches(const Graph& graph) const noexcept
        {
            return instance == graph.owner().instanceId() &&
                   revision == graph.owner().revision() && top == graph.id();
        }
    };

    struct PassContext
    {
        Design &design;
        PassDiagnostics &diags;
        PassVerbosity verbosity = PassVerbosity::Info;
        LogLevel logLevel = LogLevel::Warn;
        std::function<void(LogLevel, std::string_view, std::string_view)> logSink;
        // Explicit retention override. An empty value selects the pass-specific
        // default: elimination passes do not retain declarations; others do.
        std::optional<bool> keepDeclaredSymbols;
        SessionStore *session = nullptr;
        // Non-owning selection for an explicitly graph-local kernel. The
        // design catalog remains available for read-only ABI checks.
        Graph *graph = nullptr;
    };

    struct PassResult
    {
        bool changed = false;
        bool failed = false;
        std::vector<std::string> artifacts;
        std::any graphData;
    };

    class Pass
    {
    public:
        using InputValidator = std::string (*)(const Graph&);

        Pass(std::string id, std::string name, std::string description = {},
             InputValidator inputValidator = nullptr, bool keepDeclaredByDefault = true);
        virtual ~Pass() = default;

        virtual PassResult run() = 0;
        // A fresh instance owns its context and diagnostics on one worker.
        // Cross-graph/catalog-mutating passes deliberately return nullptr.
        virtual std::unique_ptr<Pass> cloneGraphKernel() const { return {}; }
        virtual void finishGraphKernels(std::span<const PassResult>) {}
        virtual bool usesSourceGraphOrder() const noexcept { return false; }
        // Kernels that can run before another graph reaches the same stage
        // may opt into a fused graph pipeline.
        virtual bool allowsFusedGraphPipeline() const noexcept { return false; }
        virtual std::string validateInput(const Graph& graph) const;
        // A pass may publish configured stage metadata before sealing its output.
        virtual bool publishesStageMetadata() const noexcept { return false; }

        const std::string &id() const noexcept { return id_; }
        const std::string &name() const noexcept { return name_; }
        const std::string &description() const noexcept { return description_; }
        void setName(std::string name) { name_ = std::move(name); }
        void setGenerationOptions(std::shared_ptr<const GenerationOptions> options) {
            generation_ = std::move(options);
        }

    protected:
        std::vector<Graph*> graphs(bool sourceOrder = false) const;
        bool graphKernel() const noexcept { return context_ && context_->graph; }
        void log(LogLevel level, std::string message);
        void log(LogLevel level, std::string_view tag, std::string message);
        void logInfo(std::string message) { log(LogLevel::Info, std::move(message)); }
        void logWarn(std::string message) { log(LogLevel::Warn, std::move(message)); }
        void logError(std::string message) { log(LogLevel::Error, std::move(message)); }
        void logDebug(std::string message) { log(LogLevel::Debug, std::move(message)); }
        Design &design() { return context_->design; }
        PassDiagnostics &diags() { return context_->diags; }
        PassVerbosity verbosity() const noexcept { return context_ ? context_->verbosity : PassVerbosity::Error; }
        bool hasSessionValue(std::string_view key) const noexcept
        {
            if (!context_ || !context_->session)
            {
                return false;
            }
            return context_->session->find(std::string(key)) != context_->session->end();
        }
        SessionSlot *getSessionSlot(std::string_view key) noexcept
        {
            if (!context_ || !context_->session)
            {
                return nullptr;
            }
            auto it = context_->session->find(std::string(key));
            return it == context_->session->end() ? nullptr : it->second.get();
        }
        const SessionSlot *getSessionSlot(std::string_view key) const noexcept
        {
            if (!context_ || !context_->session)
            {
                return nullptr;
            }
            auto it = context_->session->find(std::string(key));
            return it == context_->session->end() ? nullptr : it->second.get();
        }
        template <typename T>
        T *getSessionValue(std::string_view key) noexcept
        {
            if (auto *slot = getSessionSlot(key))
            {
                if (auto *typed = dynamic_cast<SessionSlotValue<T> *>(slot))
                {
                    return &typed->value;
                }
            }
            return nullptr;
        }
        template <typename T>
        const T *getSessionValue(std::string_view key) const noexcept
        {
            if (const auto *slot = getSessionSlot(key))
            {
                if (const auto *typed = dynamic_cast<const SessionSlotValue<T> *>(slot))
                {
                    return &typed->value;
                }
            }
            return nullptr;
        }
        template <typename T>
        void setSessionValue(std::string key, T &&value)
        {
            setSessionValue(std::move(key), std::forward<T>(value), {});
        }
        template <typename T>
        void setSessionValue(std::string key, T &&value, std::string kind)
        {
            if (!context_ || !context_->session)
            {
                return;
            }
            context_->session->insert_or_assign(
                std::move(key),
                std::make_unique<SessionSlotValue<std::decay_t<T>>>(std::forward<T>(value),
                                                                       std::move(kind)));
        }
        void eraseSessionValue(std::string_view key)
        {
            if (!context_ || !context_->session)
            {
                return;
            }
            context_->session->erase(std::string(key));
        }
        void debug(std::string message, std::string context = {});
        void error(std::string message, std::string context = {});
        void warning(std::string message, std::string context = {});
        void info(std::string message, std::string context = {});
        void error(const Graph &graph, const Operation &op, std::string message);
        void warning(const Graph &graph, const Operation &op, std::string message);
        void info(const Graph &graph, const Operation &op, std::string message);
        void debug(const Graph &graph, const Operation &op, std::string message);
        void error(const Graph &graph, const Value &value, std::string message);
        void warning(const Graph &graph, const Value &value, std::string message);
        void info(const Graph &graph, const Value &value, std::string message);
        void debug(const Graph &graph, const Value &value, std::string message);
        void error(const Graph &graph, std::string message);
        void warning(const Graph &graph, std::string message);
        void info(const Graph &graph, std::string message);
        void debug(const Graph &graph, std::string message);
        bool keepDeclaredSymbols() const noexcept
        {
            if (context_ && context_->keepDeclaredSymbols)
            {
                return *context_->keepDeclaredSymbols;
            }
            return keepDeclaredByDefault_;
        }
        SessionStore* session() noexcept { return context_ ? context_->session : nullptr; }

    private:
        friend class PassManager;

        bool shouldEmit(PassDiagnosticKind kind) const noexcept;
        bool shouldLog(LogLevel level) const noexcept;
        void setContext(PassContext *ctx) { context_ = ctx; }
        void clearContext() { context_ = nullptr; }

        std::string id_;
        std::shared_ptr<const GenerationOptions> generation_;
        std::string name_;
        std::string description_;
        InputValidator inputValidator_ = nullptr;
        bool keepDeclaredByDefault_ = true;
        PassContext *context_ = nullptr;
    };

    struct PassManagerOptions
    {
        bool stopOnError = true;
        bool emitTiming = false;
        PassVerbosity verbosity = PassVerbosity::Info;
        LogLevel logLevel = LogLevel::Warn;
        std::function<void(LogLevel, std::string_view, std::string_view)> logSink;
        // Forwarded to every PassContext. Set a boolean to override the
        // pass-specific declaration-retention default for the whole pipeline.
        std::optional<bool> keepDeclaredSymbols;
        SessionStore *session = nullptr;
        std::size_t graphThreads = 1;
        // Optional eligibility gate for final compaction (e.g. positional ABI).
        std::function<bool(const Graph&)> compactGraph;
        // Explicit compactAtEnd callers may request the legacy one-shot
        // flatten receipt. This does not enable compaction itself; the normal
        // ingest/pre-flatten endpoint leaves this preparation disabled.
        bool prepareFlattenSources = false;
        // Collect graph metadata at a successful stage that changed the design.
        std::string stageMetadataKey;
        std::function<std::optional<AttributeValue>(const Graph&)> collectStageMetadata;
        // Called at the serial native timing boundaries. The start event has
        // no duration and the end event carries the native pass wall time.
        std::function<void(std::optional<double>)> passTimingSink;
    };

    struct PassStageResult
    {
        std::string pass;
        std::vector<PassDiagnostic> diagnostics;
        double wallSeconds = 0;
        double workerSeconds = 0;
        bool overlapped = false;
    };

    struct PassManagerResult
    {
        bool success = true;
        bool changed = false;
        std::vector<PassStageResult> stages;
    };

    class PassManager
    {
    public:
        explicit PassManager(PassManagerOptions options = PassManagerOptions());

        void addPass(std::unique_ptr<Pass> pass, std::string instanceName = {});
        void clear();

        PassManagerResult run(Design &design, PassDiagnostics &diags);
        PassManagerResult runGraph(Graph& graph, PassDiagnostics& diags);
        // All entries must offer graph kernels. One worker completes the
        // ordered local chain before taking another graph. Results/diagnostics
        // are published by stage, then the original graph traversal order.
        // Continue-on-error and kernels that do not opt into fusion
        // retain serial stage barriers. A failed fused chain may have performed
        // later speculative mutations; transactional callers discard its design.
        PassManagerResult runGraphPipeline(Design& design,
                                           PassDiagnostics& diags, bool compactAtEnd = false);

        PassManagerOptions &options() noexcept { return options_; }
        const PassManagerOptions &options() const noexcept { return options_; }

    private:
        PassManagerResult runImpl(Design& design, PassDiagnostics& diags,
                                  Graph* graph, bool allowGraphThreads = true);
        struct PassEntry
        {
            std::unique_ptr<Pass> instance;
        };

        std::vector<PassEntry> pipeline_;
        PassManagerOptions options_;
    };

} // namespace wolvrix::lib::core

#endif // WOLVRIX_TRANSFORM_HPP
