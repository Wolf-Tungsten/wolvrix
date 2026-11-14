#ifndef WOLVRIX_SEMANTIC_EXCHANGE_HPP
#define WOLVRIX_SEMANTIC_EXCHANGE_HPP

#include "core/grh.hpp"

#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

namespace wolvrix::lib::grh {

struct SemanticConnection {
    std::optional<SemanticId> source;
    SemanticId target = 0;
    std::string kind = "dependency";
    std::vector<SemanticId> candidates;
    std::string reason;
    bool resolved() const noexcept { return source.has_value(); }
    friend bool operator==(const SemanticConnection&, const SemanticConnection&) = default;
    friend bool operator<(const SemanticConnection& a, const SemanticConnection& b) {
        return std::tie(a.target, a.source, a.kind, a.candidates, a.reason) <
               std::tie(b.target, b.source, b.kind, b.candidates, b.reason);
    }
};

struct SemanticConnectionSnapshot {
    // Unique connections in target-first order, independent of target selection order.
    std::vector<SemanticConnection> connections;
    // A target is complete only when every reachable reference has native evidence.
    bool complete = true;
    std::map<std::string, bool> kindComplete;
};

// Native GRH traversal; an empty target list means the complete live inventory.
SemanticConnectionSnapshot semanticConnections(const Graph& graph,
                                               std::span<const SemanticId> targets = {});

struct SemanticExchangeOptions {
    std::filesystem::path directory;
    std::string pass = "comb-loop-elim,split-static-array";
    std::string initialStage = "flatten";
    std::string inputSha256;
    std::string runId;
    std::string sessionId;
    // Large exports can delegate completeness checking to the public replay
    // consumer, avoiding a second full native graph walk at finish().
    bool validateAtFinish = true;
};

// Export an independent native static inventory. No trace/session is required.
void writeSemanticSnapshot(const Graph& graph, const std::filesystem::path& directory,
                           std::string_view prefix = {}, std::string_view stage = "snapshot");

// The graph outlives the session. Destruction without finish leaves no success footer.
class SemanticNodeExchange final : public SemanticExchangeObserver {
public:
    SemanticNodeExchange(Graph& graph, SemanticExchangeOptions options);
    ~SemanticNodeExchange() override;
    SemanticNodeExchange(const SemanticNodeExchange&) = delete;
    SemanticNodeExchange& operator=(const SemanticNodeExchange&) = delete;
    void begin(std::string_view pass, std::string_view reason) override;
    void touch(SemanticId id, bool forced = false) override;
    void valueDependenciesChanged(ValueId value) override;
    void added(SemanticId id) override;
    void commit() override;
    void commitFinal() override;
    void abort() noexcept override;
    void boundary(std::string_view stage, std::string_view pass) override;
    void lineage(SemanticId before, SemanticId after, std::span<const int64_t> coordinates = {}) override;
    void decision(SemanticId node, std::string_view outcome, std::string_view reason,
                  std::span<const SemanticId> blockers = {}, std::optional<uint64_t> update = {},
                  std::optional<uint64_t> axis = {}) override;
    void finish(std::string_view stage = "final");
    bool finished() const noexcept;
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace wolvrix::lib::grh
#endif
