#ifndef WOLVRIX_TRANSFORM_NODE_EVOLUTION_HPP
#define WOLVRIX_TRANSFORM_NODE_EVOLUTION_HPP

#include "core/wolvrix.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace wolvrix::lib::transform
{

    // Native add/delete/replace evidence for the real SemanticTree leaf Nodes.
    // Callers open a reasoned transaction around an actual IR rewrite. Graph's
    // membership setters and Node edits capture its affected Nodes automatically.
    class SemanticNodeEvolution
    {
    public:
        // A public pass scope defers its connection commit until finish();
        // legacy Node evidence still records each reasoned transaction.
        SemanticNodeEvolution(core::Graph& graph, const std::string& path,
                              const std::string& pass, const std::string& inputSha256 = {},
                              bool publicPassScope = false);
        ~SemanticNodeEvolution();
        SemanticNodeEvolution(const SemanticNodeEvolution&) = delete;
        SemanticNodeEvolution& operator=(const SemanticNodeEvolution&) = delete;
        bool enabled() const noexcept { return static_cast<bool>(impl_); }
        void begin(std::string reason);
        void touch(core::SemanticId id);
        void touchOperation(core::OperationId operation, bool forcePublicTouch = true);
        void lineage(core::SemanticId before, core::SemanticId after,
                     std::span<const int64_t> coordinates = {});
        void commit();
        // The caller restores the actual IR and membership before aborting.
        void abort() noexcept;
        void cancel() noexcept { abort(); }
        void finish();
    private:
        struct Impl;
        void abortPublicPass() noexcept;
        std::unique_ptr<Impl> impl_;
        core::Graph* graph_ = nullptr;
        std::string pass_;
        bool publicPassScope_ = false;
        core::SemanticExchangeObserver* publicPassObserver_ = nullptr;
    };

    // Optional native evidence. The recorder does not infer rewrite reasons.
    class GraphEvolutionTrace
    {
    public:
        struct Ref
        {
            bool operation = false;
            uint32_t index = 0;
            uint32_t generation = 0;
            bool graph = false;
            friend bool operator==(const Ref &, const Ref &) = default;
        };

        struct Geometry
        {
            std::string kind;
            Ref base;
            std::vector<int64_t> physicalShape, coordinates;
            int64_t offset = 0, width = 0, element = -1;
        };

        GraphEvolutionTrace(core::Graph &graph, const std::string &path, const std::string &pass,
                            const std::string &inputSha256 = {}, bool sourceEndpointsOnly = false);
        ~GraphEvolutionTrace();
        GraphEvolutionTrace(const GraphEvolutionTrace &) = delete;
        GraphEvolutionTrace &operator=(const GraphEvolutionTrace &) = delete;

        static Ref ref(core::OperationId operation) noexcept;
        static Ref ref(core::ValueId value) noexcept;
        static Ref graphRef(const core::Graph &graph) noexcept;
        bool enabled() const noexcept { return static_cast<bool>(impl_); }
        void step(std::string action, std::string reason, std::vector<Ref> before,
                  std::vector<Ref> after);
        void step(std::string action, std::string reason, std::vector<Ref> before,
                  std::vector<Ref> after, Geometry geometry);
        void retain(core::OperationId operation, std::string reason);
        void finish();

    private:
        struct Impl;
        std::unique_ptr<Impl> impl_;
    };

} // namespace wolvrix::lib::transform

#endif // WOLVRIX_TRANSFORM_NODE_EVOLUTION_HPP
