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

// The single resolved dependency in the FIRRTL RHS signature, in target order.
// A missing or non-unique dependency produces an empty ID.
std::vector<SemanticId> singleSemanticRhsPredecessors(const Graph& graph,
                                                      std::span<const SemanticId> targets);

struct SemanticRhsSource {
    SemanticId name = 0;
    bool boundary = false;
};

// A width-narrowed packed slice became an exact reference, but its result
// may still differ in signedness from its operand.
inline constexpr std::string_view kNarrowedSliceReference = "firrtl.narrowedSliceReference";

// Resolve an operand-0 reference by exact boundary evidence or a unique owner.
SemanticRhsSource semanticRhsSource(const Graph& graph, SemanticId target,
                                     OperationId operation, ValueId value);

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
    // Diagnostic-only observer mode. DCE decisions are unchanged; only watched
    // operation-removal callbacks are retained for a stop-after-pass probe.
    bool diagnosticOperationRemovalOnly = false;
    // Capture sparse witnesses for added dependencies and mutation-time native
    // operand boundaries for removed dependencies between surviving Nodes.
    // This requires an actual after-graph validation walk at finish().
    bool connectionEvidenceAtFinish = false;
    std::string passInstance;
};

// Export an independent native static inventory. No trace/session is required.
// Optional stable Node IDs add node-details.jsonl with current raw bindings,
// active boundaries and one-hop physical context. Physical refs are snapshot-local.
// The opt-in ID map joins physical refs to StoreJson's dense live-range IDs.
void writeSemanticSnapshot(const Graph& graph, const std::filesystem::path& directory,
                           std::string_view prefix = {}, std::string_view stage = "snapshot",
                           std::span<const SemanticId> detailNodeIds = {},
                           bool emitSerializationIdMap = false,
                           bool exportStateActions = false);

void writeSemanticStateActions(const Graph& graph, const std::filesystem::path& path,
                               std::string_view stage = "snapshot");

// Export only RHS signatures. An empty names path selects the whole inventory.
void writeSemanticRhsSignatures(const Graph& graph, const std::filesystem::path& directory,
                                std::string_view stage, const std::filesystem::path& namesPath = {});

// Native lowering provenance for the initial SemanticTree inventory.
void writeSemanticNodeOrigins(const Graph& graph, const std::filesystem::path& path);

// The graph outlives the session. Destruction without finish leaves no success footer.
class SemanticNodeExchange final : public SemanticExchangeObserver {
public:
    SemanticNodeExchange(Graph& graph, SemanticExchangeOptions options);
    ~SemanticNodeExchange() override;
    bool diagnosticOperationRemovalOnly() const noexcept override;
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
    void nodeMerged(SemanticId before, SemanticId after) override;
    void relocatedNode(const Graph& source, SemanticId before, SemanticId after,
                       std::span<const std::string> instancePath, bool reusedPort) override;
    void decision(SemanticId node, std::string_view outcome, std::string_view reason,
                  std::span<const SemanticId> blockers = {}, std::optional<uint64_t> update = {},
                  std::optional<uint64_t> axis = {}, SemanticDecisionWitness witness = {},
                  std::optional<SemanticNodeDceDeletionEvidence> deletionEvidence = {}) override;
    void livenessRoot(const SemanticLivenessRoot& root) override;
    void livenessEdge(const SemanticLivenessEdge& edge) override;
    void livenessStart(const SemanticLivenessStart& start) override;
    void livenessResidual(const SemanticLivenessResidual& residual) override;
    void livenessInputPort(const SemanticLivenessInputPort& port) override;
    void livenessBoundary(const SemanticBoundaryUse& use) override;
    void livenessBinding(const SemanticBinding& binding) override;
    void operationRemovalPreparing(OperationId operation, std::span<const SemanticId> owners) override;
    void operationRemoved(OperationId operation, std::span<const SemanticId> owners) override;
    void nodeBoundaryRetiring(const SemanticBoundaryUse& use) override;
    void nodeAnchorRetiring(SemanticId node, ValueId value) override;
    void prepareOperationRemovals(std::span<const OperationId> operations,
                                  std::span<const SemanticId> retiredNodes) override;
    void prepareOperandRewrites(OperationId operation) override;
    void operandRewritten(OperationId operation, uint32_t beforeSlot, ValueId beforeValue, uint32_t afterSlot,
                          ValueId afterValue, std::string_view reason) override;
    void finish(std::string_view stage = "final");
    bool finished() const noexcept;
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace wolvrix::lib::grh
#endif
