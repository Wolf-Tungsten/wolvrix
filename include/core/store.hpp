#ifndef WOLVRIX_STORE_HPP
#define WOLVRIX_STORE_HPP

#include "core/diagnostics.hpp"
#include "core/wolvrix.hpp"

#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace wolvrix::lib::core
{

    enum class JsonPrintMode
    {
        Compact,
        PrettyCompact,
        Pretty
    };

    using StoreDiagnosticKind = DiagnosticKind;
    using StoreDiagnostic = Diagnostic;

    class StoreDiagnostics : public Diagnostics
    {
    public:
        using Diagnostics::Diagnostics;
        using Diagnostics::error;
        using Diagnostics::warning;
        using Diagnostics::info;
        using Diagnostics::debug;
    };

    struct StoreOptions
    {
        std::optional<std::string> outputDir;
        std::optional<std::string> outputFilename;
        JsonPrintMode jsonMode = JsonPrintMode::PrettyCompact;
        std::vector<std::string> topOverrides;
        bool emitDefUsers = false;
        bool emitSourceLocations = false;
    };

    struct StoreResult
    {
        bool success = true;
        std::vector<std::string> artifacts;
    };

    class Store
    {
    public:
        explicit Store(StoreDiagnostics *diagnostics = nullptr);
        virtual ~Store() = default;

        StoreResult store(const Design &design, const StoreOptions &options = StoreOptions());

    protected:
        StoreDiagnostics *diagnostics() const noexcept { return diagnostics_; }

        std::vector<const Graph *> resolveTopGraphs(const Design &design,
                                                                       const StoreOptions &options) const;
        std::filesystem::path resolveOutputDir(const StoreOptions &options) const;
        bool ensureParentDirectory(const std::filesystem::path &path) const;
        std::unique_ptr<std::ofstream> openOutputFile(const std::filesystem::path &path) const;

        void reportError(std::string message, std::string context = {}) const;
        void reportWarning(std::string message, std::string context = {}) const;

    protected:
        virtual StoreResult storeImpl(const Design &design,
                                      std::span<const Graph *const> topGraphs,
                                      const StoreOptions &options) = 0;

        bool validateTopGraphs(const std::vector<const Graph *> &topGraphs) const;

    private:
        StoreDiagnostics *diagnostics_ = nullptr;
    };

    class StoreJson : public Store
    {
    public:
        using Store::Store;

        std::optional<std::string> storeToString(const Design &design,
                                                 const StoreOptions &options = StoreOptions());

    private:
        StoreResult storeImpl(const Design &design,
                              std::span<const Graph *const> topGraphs,
                              const StoreOptions &options) override;
    };

} // namespace wolvrix::lib::core

#endif // WOLVRIX_STORE_HPP
