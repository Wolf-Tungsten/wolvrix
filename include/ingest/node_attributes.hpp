#ifndef WOLVRIX_INGEST_NODE_ATTRIBUTES_HPP
#define WOLVRIX_INGEST_NODE_ATTRIBUTES_HPP

#include "core/wolvrix.hpp"

#include <span>
#include <deque>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace wolvrix::lib::core { struct PassManagerOptions; }

namespace wolvrix::lib::ingest::node {

inline constexpr std::string_view kMembers = "firrtl.node.members";
inline constexpr std::string_view kRoots = "firrtl.node.roots";
inline constexpr std::string_view kRootResults = "firrtl.node.rootResults";
inline constexpr std::string_view kOrigins = "firrtl.node.origins";
inline constexpr std::size_t kMaxAssociations = 64;
inline constexpr std::string_view kInventory = "firrtl.nodeInventory";
inline constexpr std::string_view kEliminated = "firrtl.nodeEliminated";

struct Identity {
    std::string sourceUnit;
    std::string circuit;
    std::string module;
    std::vector<std::string> instancePath;
    std::string name;
    std::vector<std::string> fieldPath;
    bool operator==(const Identity&) const = default;
};

std::string key(const Identity& identity);
Identity parseKey(std::string_view encoded);
bool isAttribute(std::string_view name) noexcept;
bool annotated(const core::Graph& graph, core::OperationId op);

struct Root {
    std::string key;
    int64_t result = 0;
    auto operator<=>(const Root&) const = default;
};

struct Attributes {
    std::vector<std::string> members;
    std::vector<Root> roots;
    std::vector<std::string> origins;
    bool operator==(const Attributes&) const = default;
};

using NodeKeyId = uint32_t;

// Transient canonical key storage used by flattening and other hot paths.
// Persistence still uses the existing schema-v2 strings; IDs are valid only
// for the lifetime of this interner.
class NodeKeyInterner {
public:
    NodeKeyInterner() = default;
    NodeKeyInterner(const NodeKeyInterner& other);
    NodeKeyInterner& operator=(const NodeKeyInterner& other);
    NodeKeyInterner(NodeKeyInterner&& other);
    NodeKeyInterner& operator=(NodeKeyInterner&& other);

    NodeKeyId intern(std::string_view key);
    std::string_view value(NodeKeyId id) const;
    std::size_t size() const noexcept { return values_.size(); }
    std::size_t bytes() const noexcept { return bytes_; }

private:
    struct Hash {
        using is_transparent = void;
        std::size_t operator()(std::string_view value) const noexcept { return std::hash<std::string_view>{}(value); }
        std::size_t operator()(const std::string& value) const noexcept { return (*this)(std::string_view(value)); }
    };
    struct Equal {
        using is_transparent = void;
        bool operator()(std::string_view left, std::string_view right) const noexcept { return left == right; }
    };
    // deque keeps the character storage stable while ids_ borrows it. This
    // avoids retaining a second owned copy of every canonical key.
    std::unordered_map<std::string_view, NodeKeyId, Hash, Equal> ids_;
    std::deque<std::string> values_;
    std::size_t bytes_ = 0;

    void rebuildIndex();
};

Attributes read(const core::Graph& graph, core::OperationId op);
Attributes normalize(Attributes attributes);
void write(core::Graph& graph, core::OperationId op, Attributes attributes);
// Fast path for a freshly-created operation with one already-canonical node
// key. The caller owns the proof that key() produced the canonical encoding;
// this function writes the member, origin and optional root
// attributes without re-normalizing or reparsing the key.
void writeSingleCanonical(core::Graph& graph, core::OperationId op,
                          std::string_view key, bool root = false,
                          int64_t rootResult = 0);
void copyMembers(core::Graph& graph, core::OperationId from, core::OperationId to);
// One immutable instance path per context. Cache strings own their storage;
// graph attribute edits and recursive path changes cannot invalidate them.
class QualificationContext {
public:
    struct Stats {
        std::size_t lookups = 0;
        std::size_t hits = 0;
        std::size_t misses = 0;
        std::size_t inputBytes = 0;
        std::size_t outputBytes = 0;
    };

    explicit QualificationContext(std::span<const std::string> instancePath);
    const Stats& stats() const noexcept { return stats_; }
private:
    friend void copyQualified(const core::Graph&, core::OperationId,
                              core::Graph&, core::OperationId, QualificationContext&);
    const std::vector<std::string> instancePath_;
    NodeKeyInterner sourceKeys_;
    NodeKeyInterner qualifiedKeys_;
    std::unordered_map<NodeKeyId, NodeKeyId> qualified_;
    Stats stats_;
};
void qualify(core::Graph& graph, core::OperationId op, std::span<const std::string> instancePath);
void qualify(core::Graph& graph, core::OperationId op, QualificationContext& context);
// Borrow source associations until the final qualified payload is built, then
// move it into the target. Result positions must be preserved by the clone.
void copyQualified(const core::Graph& source, core::OperationId from,
                   core::Graph& target, core::OperationId to, QualificationContext& context);
Attributes remapResults(Attributes attributes, std::span<const int64_t> oldToNew);

enum class MergeReason { SameComputation, WholeNode, ExecutionLeaf };
Attributes unite(Attributes target, const Attributes& source, MergeReason reason);
// The caller must prove whole-node equivalence; this function only moves metadata.
void mergeEquivalentOperations(core::Graph& graph, core::OperationId target,
                              core::OperationId source, std::span<const int64_t> resultMap);
// The caller proves functional equivalence and any execution constraints.
void mergeCseOperations(core::Graph& graph, core::OperationId target, core::OperationId source);

bool mayInline(const core::Graph& graph, core::OperationId consumer, core::OperationId producer);

// Update optional result associations without creating operations or values.
core::ValueId redirectRoots(core::Graph& graph, core::ValueId from, core::ValueId to);

struct RootLocation {
    core::OperationId operation;
    int64_t result = 0;
    core::ValueId value;
};

struct NodeRecord {
    std::string key;
    std::vector<core::OperationId> members;
    std::vector<RootLocation> roots;
};

struct Inspection {
    std::vector<std::string> errors;
    std::vector<NodeRecord> nodes;
    std::vector<core::OperationId> isolatedFragments;
    std::string report(const core::Graph& graph) const;
};

// A short-lived validation result cache for transformation pipelines. Graph
// mutations advance the owning design revision, so a cached result is only
// reusable while both the graph identity and revision remain unchanged.
struct ValidationCache {
    struct Entry {
        uint64_t instance = 0;
        uint64_t revision = 0;
        core::GraphId graph;
        std::vector<std::string> errors;
    };
    bool populated = false;
    std::size_t hits = 0;
    std::size_t misses = 0;
    std::unordered_map<uint64_t, Entry> entries;

    void clear() {
        populated = false;
        hits = 0;
        misses = 0;
        entries.clear();
    }
};

Inspection inspect(const core::Graph& graph);
// Validate node attributes while collecting every diagnostic, without
// materializing the inspection census (node records, roots, or fragments).
// This is the appropriate entry point for passes that only need to reject
// malformed annotations.
std::vector<std::string> scanAttributeErrors(const core::Graph& graph);
std::vector<std::string> scanAttributeErrors(const core::Graph& graph, ValidationCache& cache);
void requireValid(const core::Graph& graph);
void requireValid(const core::Graph& graph, ValidationCache& cache);

// Opt in to retention tracking by recording the current source node inventory.
void establishInventory(core::Graph& graph);
// Record only proven-dead results, before erasing their operations. Explicitly
// flush once at the graph/pass boundary, before verification or persistence.
class DeadRootBatch {
public:
    explicit DeadRootBatch(core::Graph& graph);
    void record(core::OperationId op);
    void flush();
private:
    core::Graph& graph_;
    bool enabled_;
    std::vector<std::string> pending_;
};
// Single-operation convenience; repeated deletions should share a batch.
void recordDead(core::Graph& graph, core::OperationId op);
// Own qualified imports until an explicit graph/pass boundary. Source graphs
// may be deleted before flush; no verification/persistence may precede it.
// Flush on success and explicit failure returns; destruction never publishes.
class InventoryImportBatch {
public:
    explicit InventoryImportBatch(core::Graph& target);
    void record(const core::Graph& source, std::span<const std::string> instancePath);
    void flush();
private:
    core::Graph& target_;
    bool pendingImport_ = false;
    std::vector<std::string> inventory_;
    std::vector<std::string> eliminated_;
};
// Copy the source inventory/tombstones with the same qualification as the ops.
void importInventory(const core::Graph& source, core::Graph& target,
                     std::span<const std::string> instancePath);
// Diagnostic census. Optimizations may legitimately lose optional associations.
void recordRetention(core::Graph& graph);
void configureRetention(core::PassManagerOptions& options);
// Calculate against an immutable graph; publication remains a pass boundary.
std::optional<core::AttributeValue> retentionCensus(const core::Graph& graph);

} // namespace wolvrix::lib::ingest::node

#endif // WOLVRIX_INGEST_NODE_ATTRIBUTES_HPP
