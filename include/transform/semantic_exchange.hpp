#ifndef WOLVRIX_SEMANTIC_EXCHANGE_HPP
#define WOLVRIX_SEMANTIC_EXCHANGE_HPP

#include "core/wolvrix.hpp"

#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

namespace wolvrix::lib::transform {

struct SemanticConnection {
    std::optional<core::SemanticId> source;
    core::SemanticId target = 0;
    std::string kind = "dependency";
    std::vector<core::SemanticId> candidates;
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
SemanticConnectionSnapshot semanticConnections(const core::Graph& graph,
                                               std::span<const core::SemanticId> targets = {});

// The single resolved dependency in the FIRRTL RHS signature, in target order.
// A missing or non-unique dependency produces an empty ID.
std::vector<core::SemanticId> singleSemanticRhsPredecessors(const core::Graph& graph,
                                                      std::span<const core::SemanticId> targets);

struct SemanticRhsSource {
    core::SemanticId name = 0;
    bool boundary = false;
};

// A width-narrowed packed slice became an exact reference, but its result
// may still differ in signedness from its operand.
inline constexpr std::string_view kNarrowedSliceReference = "firrtl.narrowedSliceReference";

// Resolve an operand-0 reference by exact boundary evidence or a unique owner.
SemanticRhsSource semanticRhsSource(const core::Graph& graph, core::SemanticId target,
                                     core::OperationId operation, core::ValueId value);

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
void writeSemanticSnapshot(const core::Graph& graph, const std::filesystem::path& directory,
                           std::string_view prefix = {}, std::string_view stage = "snapshot",
                           std::span<const core::SemanticId> detailNodeIds = {},
                           bool emitSerializationIdMap = false,
                           bool exportStateActions = false);

void writeSemanticStateActions(const core::Graph& graph, const std::filesystem::path& path,
                               std::string_view stage = "snapshot");

// Export only RHS signatures. An empty names path selects the whole inventory.
void writeSemanticRhsSignatures(const core::Graph& graph, const std::filesystem::path& directory,
                                std::string_view stage, const std::filesystem::path& namesPath = {});

// Native lowering provenance for the initial SemanticTree inventory.
void writeSemanticNodeOrigins(const core::Graph& graph, const std::filesystem::path& path);

// The graph outlives the session. Destruction without finish leaves no success footer.
class SemanticNodeExchange final : public core::SemanticExchangeObserver {
public:
    SemanticNodeExchange(core::Graph& graph, SemanticExchangeOptions options);
    ~SemanticNodeExchange() override;
    bool diagnosticOperationRemovalOnly() const noexcept override;
    SemanticNodeExchange(const SemanticNodeExchange&) = delete;
    SemanticNodeExchange& operator=(const SemanticNodeExchange&) = delete;
    void begin(std::string_view pass, std::string_view reason) override;
    void touch(core::SemanticId id, bool forced = false) override;
    void valueDependenciesChanged(core::ValueId value) override;
    void added(core::SemanticId id) override;
    void commit() override;
    void commitFinal() override;
    void abort() noexcept override;
    void boundary(std::string_view stage, std::string_view pass) override;
    void lineage(core::SemanticId before, core::SemanticId after, std::span<const int64_t> coordinates = {}) override;
    void nodeMerged(core::SemanticId before, core::SemanticId after) override;
    void relocatedNode(const core::Graph& source, core::SemanticId before, core::SemanticId after,
                       std::span<const std::string> instancePath, bool reusedPort) override;
    void decision(core::SemanticId node, std::string_view outcome, std::string_view reason,
                  std::span<const core::SemanticId> blockers = {}, std::optional<uint64_t> update = {},
                  std::optional<uint64_t> axis = {}, core::SemanticDecisionWitness witness = {},
                  std::optional<core::SemanticNodeDceDeletionEvidence> deletionEvidence = {}) override;
    void livenessRoot(const core::SemanticLivenessRoot& root) override;
    void livenessEdge(const core::SemanticLivenessEdge& edge) override;
    void livenessStart(const core::SemanticLivenessStart& start) override;
    void livenessResidual(const core::SemanticLivenessResidual& residual) override;
    void livenessInputPort(const core::SemanticLivenessInputPort& port) override;
    void livenessBoundary(const core::SemanticBoundaryUse& use) override;
    void livenessBinding(const core::SemanticBinding& binding) override;
    void operationRemovalPreparing(core::OperationId operation, std::span<const core::SemanticId> owners) override;
    void operationRemoved(core::OperationId operation, std::span<const core::SemanticId> owners) override;
    void nodeBoundaryRetiring(const core::SemanticBoundaryUse& use) override;
    void nodeAnchorRetiring(core::SemanticId node, core::ValueId value) override;
    void prepareOperationRemovals(std::span<const core::OperationId> operations,
                                  std::span<const core::SemanticId> retiredNodes) override;
    void prepareOperandRewrites(core::OperationId operation) override;
    void operandRewritten(core::OperationId operation, uint32_t beforeSlot, core::ValueId beforeValue, uint32_t afterSlot,
                          core::ValueId afterValue, std::string_view reason) override;
    void finish(std::string_view stage = "final");
    bool finished() const noexcept;
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace wolvrix::lib::transform
#endif
