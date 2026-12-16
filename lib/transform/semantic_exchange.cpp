#include "transform/semantic_exchange.hpp"
#include "core/attributes.hpp"
#include "core/detail/serialization_ids.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "constant_index.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <deque>
#include <exception>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iterator>
#include <limits>
#include <numeric>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <tuple>
#include <type_traits>
#include <unordered_set>
#include <utility>
#include <vector>

namespace wolvrix::lib::transform {
using namespace core;

namespace {
constexpr std::string_view nodeHeader = "node_id\tname_path_json\tnative_name\n";
constexpr std::string_view connectionHeader = "connection_id\tsource_node_id\ttarget_node_id\tkind\tresolution\tcandidate_sources_json\treason\n";
constexpr std::string_view evolutionHeader = "record\tseq\tordinal\taction\treason\tsubject\tside\tobject_id\tdetail_json\n";
constexpr const char* kinds[] = {"dependency", "state_update", "storage_read", "storage_write", "external_binding", "unknown"};

bool exchangeProgressEnabled() {
    const auto* path = std::getenv("WOLVRIX_SPLIT_STATIC_ARRAY_PROGRESS_MARKER");
    return path && *path;
}
void writeExchangeProgress(std::string_view stage) {
    const auto* path = std::getenv("WOLVRIX_SPLIT_STATIC_ARRAY_PROGRESS_MARKER");
    if (!path || !*path) return;
    std::ofstream output(path, std::ios::app);
    output << std::to_string(std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count())
           << ' ' << stage << '\n';
}

std::string quote(std::string_view text) {
    constexpr char hex[] = "0123456789abcdef";
    std::string result = "\"";
    for (const unsigned char ch : text) {
        switch (ch) {
        case '\\': result += "\\\\"; break;
        case '"': result += "\\\""; break;
        case '\n': result += "\\n"; break;
        case '\r': result += "\\r"; break;
        case '\t': result += "\\t"; break;
        default:
            if (ch < 32) { result += "\\u00"; result += hex[ch >> 4]; result += hex[ch & 15]; }
            else result += static_cast<char>(ch);
        }
    }
    return result + '"';
}
std::string tsv(std::string_view text) {
    std::string result;
    for (const char ch : text) {
        switch (ch) {
        case '\\': result += "\\\\"; break;
        case '\t': result += "\\t"; break;
        case '\n': result += "\\n"; break;
        case '\r': result += "\\r"; break;
        default: result += ch;
        }
    }
    return result;
}
template<class T> std::string integers(const T& values) {
    std::string result = "[";
    bool first = true;
    for (const auto value : values) {
        if (!first) result += ',';
        first = false;
        result += std::to_string(value);
    }
    return result + ']';
}
struct PublicNode {
    SemanticId id;
    std::vector<std::string> path;
    std::string name;
    friend bool operator==(const PublicNode&, const PublicNode&) = default;
};
PublicNode publicNode(const Graph& graph, SemanticId id) {
    const auto* tree = graph.semanticTree();
    std::vector<std::string> path;
    const auto& node = tree->node(id);
    if (node.parent != tree->root()) {
        path = tree->path(id);
        if (!path.empty()) path.erase(path.begin());
    }
    return {id, std::move(path), std::string(tree->name(id))};
}
std::string names(std::span<const std::string> path) {
    std::string result = "[";
    for (std::size_t i = 0; i < path.size(); ++i) {
        if (i) result += ',';
        result += quote(path[i]);
    }
    return result + ']';
}
std::string names(const PublicNode& node) {
    return node.path.empty() ? names(std::span<const std::string>(&node.name, 1)) : names(node.path);
}
std::string nodeJson(const PublicNode& node) {
    return "{\"node_id\":" + std::to_string(node.id) + ",\"name_path_json\":" + names(node) +
           ",\"native_name\":" + quote(node.name) + '}';
}
std::string connectionJson(uint64_t id, const SemanticConnection& edge) {
    return "{\"connection_id\":" + std::to_string(id) + ",\"source_node_id\":" +
           (edge.source ? std::to_string(*edge.source) : "null") + ",\"target_node_id\":" +
           std::to_string(edge.target) + ",\"kind\":" + quote(edge.kind) + ",\"resolution\":" +
           quote(edge.resolved() ? "resolved" : "unresolved") + ",\"candidate_sources_json\":" +
           integers(edge.candidates) + ",\"reason\":" + (edge.reason.empty() ? "null" : quote(edge.reason)) + '}';
}
void writeNode(std::ostream& out, const PublicNode& node) {
    out << node.id << '\t' << tsv(names(node)) << '\t' << tsv(node.name) << '\n';
}
void writeConnection(std::ostream& out, uint64_t id, const SemanticConnection& edge) {
    out << id << '\t';
    if (edge.source) out << *edge.source; else out << "\\N";
    out << '\t' << edge.target << '\t' << tsv(edge.kind) << '\t'
        << (edge.resolved() ? "resolved" : "unresolved") << '\t' << integers(edge.candidates) << '\t';
    if (edge.reason.empty()) out << "\\N"; else out << tsv(edge.reason);
    out << '\n';
}
void check(const std::ios& stream) {
    if (!stream) throw std::runtime_error("cannot write public SemanticNode exchange evidence");
}
std::string sessionIdentity() {
    static std::atomic<uint64_t> counter{0};
    return std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "-" +
           std::to_string(++counter);
}
std::string coverageJson(const SemanticConnectionSnapshot& snapshot) {
    std::string result = "{";
    bool first = true;
    for (const auto kind : kinds) {
        uint64_t resolved = 0, unresolved = 0;
        for (const auto& edge : snapshot.connections) if (edge.kind == kind) {
            if (edge.resolved()) ++resolved; else ++unresolved;
        }
        if (!first) result += ',';
        first = false;
        result += quote(kind) + ":{\"status\":" + quote(snapshot.kindComplete.contains(kind) && snapshot.kindComplete.at(kind) ? "complete" : "partial") +
                  ",\"resolved\":" + std::to_string(resolved) + ",\"unresolved\":" + std::to_string(unresolved) + '}';
    }
    return result + '}';
}
std::string snapshotMetadata(const Graph& graph, std::string_view runId, std::string_view sessionId,
                             std::string_view snapshotId, std::string_view stage, std::string_view table) {
    return "{\"schema\":\"semantic-node-exchange.v1\",\"engine\":\"grh\",\"run_id\":" + quote(runId) +
           ",\"graph_id\":" + quote(std::to_string(graph.id().index)) + ",\"exchange_session_id\":" + quote(sessionId) +
           ",\"snapshot_id\":" + quote(snapshotId) + ",\"stage\":" + quote(stage) + ",\"table\":" + quote(table) + '}';
}
std::string publicKind(std::string_view kind) {
    if (kind == "data" || kind == "clock" || kind == "reset" || kind == "predicate") return "dependency";
    if (kind == "state-update") return "state_update";
    for (const auto known : kinds) if (kind == known) return std::string(kind);
    return "unknown";
}

struct FallbackRead { uint32_t value; SemanticId target; };

struct ConnectionWorkspace {
    std::vector<uint32_t> visitedOperations;
    std::vector<uint32_t> reachedValues;
    std::vector<uint32_t> fallbackValues;
    std::vector<uint32_t> observedFallbackValues;
    std::vector<std::size_t> referenceOrdinalsByValue;
    uint32_t epoch = 0;

    uint32_t nextEpoch() {
        if (++epoch == 0) {
            std::fill(visitedOperations.begin(), visitedOperations.end(), 0);
            std::fill(reachedValues.begin(), reachedValues.end(), 0);
            std::fill(fallbackValues.begin(), fallbackValues.end(), 0);
            std::fill(observedFallbackValues.begin(), observedFallbackValues.end(), 0);
            epoch = 1;
        }
        return epoch;
    }

    bool markOperation(uint32_t index, uint32_t current) {
        if (index >= visitedOperations.size()) visitedOperations.resize(static_cast<std::size_t>(index) + 1);
        if (visitedOperations[index] == current) return false;
        visitedOperations[index] = current;
        return true;
    }

    bool operationVisited(uint32_t index, uint32_t current) const {
        return index < visitedOperations.size() && visitedOperations[index] == current;
    }

    void markValue(uint32_t index, uint32_t current) {
        if (index >= reachedValues.size()) reachedValues.resize(static_cast<std::size_t>(index) + 1);
        reachedValues[index] = current;
    }

    bool valueReached(uint32_t index, uint32_t current) const {
        return index < reachedValues.size() && reachedValues[index] == current;
    }

    bool markFallbackValue(uint32_t index, uint32_t current) {
        if (index >= fallbackValues.size()) fallbackValues.resize(static_cast<std::size_t>(index) + 1);
        if (fallbackValues[index] == current) return false;
        fallbackValues[index] = current;
        return true;
    }
    bool markFallbackRead(uint32_t index, uint32_t current) {
        if (index >= observedFallbackValues.size()) observedFallbackValues.resize(static_cast<std::size_t>(index) + 1);
        if (observedFallbackValues[index] == current) return false;
        observedFallbackValues[index] = current;
        return true;
    }
};

std::size_t connectionHash(const SemanticConnection& connection) {
    std::size_t seed = std::hash<bool>{}(connection.source.has_value());
    const auto mix = [&](std::size_t value) {
        seed ^= value + 0x9e3779b97f4a7c15ULL + (seed << 6) + (seed >> 2);
    };
    mix(std::hash<SemanticId>{}(connection.source.value_or(0)));
    mix(std::hash<SemanticId>{}(connection.target));
    mix(std::hash<std::string_view>{}(connection.kind));
    mix(connection.candidates.size());
    for (const auto id : connection.candidates) mix(std::hash<SemanticId>{}(id));
    mix(std::hash<std::string_view>{}(connection.reason));
    return seed;
}
struct ConnectionHash {
    std::size_t operator()(const SemanticConnection* connection) const { return connectionHash(*connection); }
};
struct ConnectionEqual {
    bool operator()(const SemanticConnection* left, const SemanticConnection* right) const { return *left == *right; }
};
using ConnectionMap = slang::flat_hash_map<const SemanticConnection*, uint64_t, ConnectionHash, ConnectionEqual>;
}

namespace {
bool strictlyIncreasingTargets(std::span<const SemanticId> targets) {
    return std::adjacent_find(targets.begin(), targets.end(), std::greater_equal<SemanticId>{}) == targets.end();
}

enum class ConnectionCauseKind : uint8_t { none, boundaryUse, fallbackOwner, missingBoundary, externalOperation };
enum class BoundarySelection : uint8_t { exact, selectedRead, named, direct };

struct ConnectionCauseContext {
    ConnectionCauseKind kind = ConnectionCauseKind::none;
    BoundarySelection selection = BoundarySelection::exact;
    ValueId value;
    OperationId user;
    OperationId definition;
    uint32_t operand = std::numeric_limits<uint32_t>::max();
    bool root = false;
    SemanticId directSource = 0;
    SemanticId directTarget = 0;
    std::string_view boundaryKind;
    std::size_t path = std::numeric_limits<std::size_t>::max();
};

struct ConnectionEvidenceRequest {
    SemanticConnection connection;
    uint64_t connectionId = 0;
};

struct ConnectionPathValue {
    uint32_t value = 0, valueGeneration = 0;
    uint32_t user = 0, userGeneration = 0;
    uint32_t operand = std::numeric_limits<uint32_t>::max();
    friend bool operator==(const ConnectionPathValue&, const ConnectionPathValue&) = default;
    friend bool operator<(const ConnectionPathValue& a, const ConnectionPathValue& b) {
        return std::tie(a.value, a.valueGeneration, a.user, a.userGeneration, a.operand) <
               std::tie(b.value, b.valueGeneration, b.user, b.userGeneration, b.operand);
    }
};

struct ConnectionEvidence {
    uint64_t connectionId = 0;
    SemanticId supportingNode = 0;
    SemanticId referenceTarget = 0;
    uint32_t value = 0;
    uint32_t valueGeneration = 0;
    uint32_t operation = 0;
    uint32_t operationGeneration = 0;
    uint32_t referenceOperation = 0;
    uint32_t referenceOperationGeneration = 0;
    uint32_t referenceOperand = std::numeric_limits<uint32_t>::max();
    uint32_t valueDefinition = 0;
    uint32_t valueDefinitionGeneration = 0;
    uint32_t operand = std::numeric_limits<uint32_t>::max();
    uint8_t kind = 0;
    std::string boundaryKind;
    std::vector<ConnectionPathValue> path;
    SemanticId connectionTarget = 0;
    friend bool operator==(const ConnectionEvidence&, const ConnectionEvidence&) = default;
    friend bool operator<(const ConnectionEvidence& a, const ConnectionEvidence& b) {
        return std::tie(a.connectionId, a.supportingNode, a.referenceTarget, a.value, a.valueGeneration,
                        a.operation, a.operationGeneration, a.operand, a.referenceOperation,
                        a.referenceOperationGeneration, a.referenceOperand, a.valueDefinition,
                        a.valueDefinitionGeneration, a.kind, a.boundaryKind, a.path, a.connectionTarget) <
               std::tie(b.connectionId, b.supportingNode, b.referenceTarget, b.value, b.valueGeneration,
                        b.operation, b.operationGeneration, b.operand, b.referenceOperation,
                        b.referenceOperationGeneration, b.referenceOperand, b.valueDefinition,
                        b.valueDefinitionGeneration, b.kind, b.boundaryKind, b.path, b.connectionTarget);
    }
};

struct OperationTargetVisit {
    uint32_t operation = 0;
    SemanticId target = 0;
    friend bool operator==(const OperationTargetVisit&, const OperationTargetVisit&) = default;
    friend bool operator<(const OperationTargetVisit& left, const OperationTargetVisit& right) {
        return std::tie(left.operation, left.target) < std::tie(right.operation, right.target);
    }
};

struct OperandUseKey {
    uint32_t operation = 0, operationGeneration = 0, slot = 0, value = 0, valueGeneration = 0;
    friend bool operator==(const OperandUseKey&, const OperandUseKey&) = default;
};

struct OperandUseKeyHash {
    std::size_t operator()(const OperandUseKey& key) const noexcept {
        std::size_t seed = key.operation;
        const auto mix = [&](std::size_t value) {
            seed ^= value + 0x9e3779b97f4a7c15ULL + (seed << 6) + (seed >> 2);
        };
        mix(key.operationGeneration);
        mix(key.slot);
        mix(key.value);
        mix(key.valueGeneration);
        return seed;
    }
};

std::string_view connectionEvidenceKind(uint8_t kind) {
    switch (static_cast<ConnectionCauseKind>(kind)) {
    case ConnectionCauseKind::boundaryUse: return "boundary_use";
    case ConnectionCauseKind::fallbackOwner: return "fallback_value_owner";
    case ConnectionCauseKind::missingBoundary: return "missing_native_boundary";
    case ConnectionCauseKind::externalOperation: return "external_operation";
    case ConnectionCauseKind::none: return "missing_native_boundary";
    }
    return "missing_native_boundary";
}

bool deadAnchorDiagnosticEnabled() {
    const auto* path = std::getenv("WOLVRIX_DEAD_ANCHOR_DIAGNOSTIC");
    return path && *path;
}
bool deadAnchorDiagnosticNoLivenessEnabled() {
    const auto* value = std::getenv("WOLVRIX_DEAD_ANCHOR_DIAGNOSTIC_NO_LIVENESS");
    return value && std::string_view(value) == "1";
}
void writeDeadAnchorDiagnostic(std::string_view record) {
    const auto* path = std::getenv("WOLVRIX_DEAD_ANCHOR_DIAGNOSTIC");
    if (!path || !*path) return;
    std::ofstream output(path, std::ios::app);
    check(output);
    output << record << '\n';
    output.flush();
    check(output);
}

SemanticConnectionSnapshot semanticConnectionsImpl(const Graph& graph, std::span<const SemanticId> targets,
                                                    ConnectionWorkspace& workspace, std::size_t reserveHint = 0,
                                                    bool reportProgress = true,
                                                    std::vector<FallbackRead>* fallbackReads = nullptr,
                                                    std::span<const ConnectionEvidenceRequest> evidenceRequests = {},
                                                    std::vector<ConnectionEvidence>* connectionEvidence = nullptr,
                                                    bool captureEvidencePath = true,
                                                    std::vector<OperationTargetVisit>* operationTargetVisits = nullptr,
                                                    bool rhsPredecessors = false) {
    SemanticConnectionSnapshot result;
    for (const auto kind : kinds) result.kindComplete[kind] = true;
    const auto* tree = graph.semanticTree();
    if (!tree) { result.complete = false; return result; }
    std::vector<SemanticConnection> edges;
    edges.reserve(reserveHint);
    const bool progress = reportProgress && exchangeProgressEnabled();
    std::size_t processedTargets = 0, rawEmits = 0;
    std::size_t rawCandidates = 0, canonicalCandidates = 0, maxRawCandidates = 0, maxCanonicalCandidates = 0;
    std::size_t resolvedEmits = 0, unresolvedEmits = 0, maxTargetEmits = 0;
    SemanticId maxRawCandidateTarget = 0, maxCanonicalCandidateTarget = 0, maxEmitTarget = 0;
    constexpr auto noPath = std::numeric_limits<std::size_t>::max();
    struct ValueWork {
        ValueId value;
        OperationId user;
        uint32_t operand;
        bool root;
        std::size_t parent = std::numeric_limits<std::size_t>::max();
    };
    struct OperationWork {
        OperationId operation;
        std::size_t parent = std::numeric_limits<std::size_t>::max();
    };
    struct PathEntry {
        ConnectionPathValue value;
        std::size_t parent = std::numeric_limits<std::size_t>::max();
    };
    std::vector<ValueWork> valueWork;
    std::vector<OperationWork> operationWork;
    std::vector<OperationId> targetOperations;
    std::vector<PathEntry> pathValues;
    // Index chains survive growth of the shared connection vector.
    slang::flat_hash_map<std::size_t, std::size_t, std::hash<std::size_t>> emissionHeads;
    std::vector<std::size_t> emissionLinks;
    constexpr auto noEmission = std::numeric_limits<std::size_t>::max();
    std::size_t evidenceRequestCursor = 0;

    const auto process = [&](SemanticId target) {
        if (!tree->contains(target)) return;
        ++processedTargets;
        if (progress && (processedTargets & ((1U << 20) - 1)) == 0)
            writeExchangeProgress("semantic-connections:progress; targets=" + std::to_string(processedTargets) +
                                  "; raw=" + std::to_string(rawEmits));
        const auto firstEmission = edges.size();
        const auto firstRawEmission = rawEmits;
        bool targetHasDependency = false;
        std::size_t targetRequestBegin = 0, targetRequestEnd = 0;
        if (!evidenceRequests.empty()) {
            while (evidenceRequestCursor < evidenceRequests.size() &&
                   evidenceRequests[evidenceRequestCursor].connection.target < target)
                ++evidenceRequestCursor;
            targetRequestBegin = evidenceRequestCursor;
            while (evidenceRequestCursor < evidenceRequests.size() &&
                   evidenceRequests[evidenceRequestCursor].connection.target == target)
                ++evidenceRequestCursor;
            targetRequestEnd = evidenceRequestCursor;
        }
        emissionHeads.clear();
        emissionLinks.clear();
        const uint32_t epoch = workspace.nextEpoch();
        const auto referenceIndexes = graph.semanticBoundaryUseIndicesForNode(target);
        const auto allReferences = graph.semanticBoundaryUses();
        const auto valueLess = [](const ValueId& left, const ValueId& right) {
            return std::tie(left.index, left.generation, left.graph.index, left.graph.generation) <
                   std::tie(right.index, right.generation, right.graph.index, right.graph.generation);
        };
        auto& referenceOrdinals = workspace.referenceOrdinalsByValue;
        referenceOrdinals.resize(referenceIndexes.size());
        std::iota(referenceOrdinals.begin(), referenceOrdinals.end(), std::size_t{0});
        std::sort(referenceOrdinals.begin(), referenceOrdinals.end(), [&](std::size_t left, std::size_t right) {
            const auto& leftValue = allReferences[referenceIndexes[left]].value;
            const auto& rightValue = allReferences[referenceIndexes[right]].value;
            // Preserve the original reference order within each value: the
            // last applicable reference still determines its public kind.
            return leftValue == rightValue ? left < right : valueLess(leftValue, rightValue);
        });
        valueWork.clear();
        operationWork.clear();
        targetOperations.clear();
        pathValues.clear();
        const bool capturePath = captureEvidencePath && connectionEvidence && targetRequestBegin != targetRequestEnd;
        const auto reportEmits = [&] {
            if (progress && (rawEmits & ((1U << 20) - 1)) == 0)
                writeExchangeProgress("semantic-connections:emits; target=" + std::to_string(target) +
                                      "; targets=" + std::to_string(processedTargets) +
                                      "; raw=" + std::to_string(rawEmits) +
                                      "; unique=" + std::to_string(edges.size()) +
                                      "; target-raw=" + std::to_string(rawEmits - firstRawEmission) +
                                      "; target-unique=" + std::to_string(emissionLinks.size()));
        };
        const auto emit = [&](std::vector<SemanticId> candidates, std::string kind, std::string reason = {},
                              ConnectionCauseContext cause = {}) {
            ++rawEmits;
            if (progress) {
                rawCandidates += candidates.size();
                if (candidates.size() > maxRawCandidates) {
                    maxRawCandidates = candidates.size();
                    maxRawCandidateTarget = target;
                }
            }
            std::erase_if(candidates, [&](const auto id) { return !tree->contains(id); });
            std::sort(candidates.begin(), candidates.end());
            candidates.erase(std::unique(candidates.begin(), candidates.end()), candidates.end());
            const bool resolved = candidates.size() == 1 && reason.empty() && kind != "unknown";
            if (progress) {
                canonicalCandidates += candidates.size();
                if (candidates.size() > maxCanonicalCandidates) {
                    maxCanonicalCandidates = candidates.size();
                    maxCanonicalCandidateTarget = target;
                }
                if (resolved) ++resolvedEmits;
                else ++unresolvedEmits;
            }
            if (!resolved) {
                result.complete = false;
                result.kindComplete[kind] = false;
                if (reason.empty()) reason = candidates.empty() ? "missing-native-boundary" : "ambiguous-native-boundary";
            }
            SemanticConnection connection{resolved ? std::optional<SemanticId>(candidates.front()) : std::nullopt,
                                          target, std::move(kind),
                                          resolved ? std::vector<SemanticId>{} : std::move(candidates),
                                          resolved ? std::string{} : std::move(reason)};
            targetHasDependency |= connection.kind == "dependency";
            const auto request = connectionEvidence
                ? std::lower_bound(evidenceRequests.begin() + static_cast<std::ptrdiff_t>(targetRequestBegin),
                                   evidenceRequests.begin() + static_cast<std::ptrdiff_t>(targetRequestEnd), connection,
                    [](const ConnectionEvidenceRequest& lhs, const SemanticConnection& rhs) {
                        return lhs.connection < rhs;
                    })
                : evidenceRequests.end();
            if (connectionEvidence && request != evidenceRequests.begin() + static_cast<std::ptrdiff_t>(targetRequestEnd) &&
                request->connection == connection) {
                const auto addWitness = [&](SemanticId support, SemanticId referenceTarget, ValueId value,
                                            OperationId operation, uint32_t operand,
                                            OperationId referenceOperation, uint32_t referenceOperand,
                                            uint8_t witnessKind,
                                            std::string_view boundaryKind) {
                    const auto definition = value ? graph.valueDef(value) : OperationId{};
                    ConnectionEvidence witness{request->connectionId, support, referenceTarget,
                        value.index, value.generation, operation.index, operation.generation,
                        referenceOperation.index, referenceOperation.generation, referenceOperand,
                        definition.index, definition.generation, operand, witnessKind, std::string(boundaryKind), {}};
                    witness.connectionTarget = request->connection.target;
                    for (auto index = cause.path; index != noPath; index = pathValues[index].parent)
                        witness.path.push_back(pathValues[index].value);
                    std::reverse(witness.path.begin(), witness.path.end());
                    connectionEvidence->push_back(std::move(witness));
                };
                const auto sourceMatches = [&](SemanticId source) {
                    return connection.source == source ||
                        std::find(connection.candidates.begin(), connection.candidates.end(), source) != connection.candidates.end();
                };
                std::vector<SemanticId> supported;
                const auto remember = [&](SemanticId source, SemanticId referenceTarget, ValueId value,
                                          OperationId referenceOperation, uint32_t referenceOperand,
                                          std::string_view refKind) {
                    if (!sourceMatches(source)) return;
                    addWitness(source, referenceTarget, value, cause.user, cause.operand,
                               referenceOperation, referenceOperand,
                               static_cast<uint8_t>(ConnectionCauseKind::boundaryUse), refKind);
                    supported.push_back(source);
                };
                if (cause.kind == ConnectionCauseKind::boundaryUse) {
                    if (cause.selection == BoundarySelection::direct) {
                        remember(cause.directSource, cause.directTarget, cause.value, cause.user,
                                 cause.operand, cause.boundaryKind);
                    } else {
                        const auto first = std::lower_bound(referenceOrdinals.begin(), referenceOrdinals.end(), cause.value,
                            [&](std::size_t ordinal, const ValueId& key) {
                                return valueLess(allReferences[referenceIndexes[ordinal]].value, key);
                            });
                        for (auto position = first; position != referenceOrdinals.end(); ++position) {
                            const auto& ref = allReferences[referenceIndexes[*position]];
                            if (ref.value != cause.value) break;
                            const bool selectedRead = ref.user && ref.user == graph.valueDef(cause.value) &&
                                ref.operandIndex == std::numeric_limits<uint32_t>::max();
                            bool matches = false;
                            switch (cause.selection) {
                            case BoundarySelection::exact:
                                matches = ref.user == cause.user && !selectedRead &&
                                    (ref.operandIndex == std::numeric_limits<uint32_t>::max() ||
                                     ref.operandIndex == cause.operand);
                                break;
                            case BoundarySelection::selectedRead:
                                matches = selectedRead && ref.user != cause.user;
                                break;
                            case BoundarySelection::named:
                                matches = !ref.user;
                                break;
                            case BoundarySelection::direct:
                                break;
                            }
                            if (matches && publicKind(ref.kind) == connection.kind &&
                                !(cause.root && ref.source == target))
                                remember(ref.source, ref.target, ref.value, ref.user, ref.operandIndex, ref.kind);
                        }
                    }
                } else if (cause.kind == ConnectionCauseKind::fallbackOwner) {
                    for (const auto source : connection.source ? std::vector<SemanticId>{*connection.source} : connection.candidates)
                        addWitness(source, 0, cause.value, cause.user, cause.operand, {},
                                   std::numeric_limits<uint32_t>::max(),
                                   static_cast<uint8_t>(ConnectionCauseKind::fallbackOwner), {});
                } else if (cause.kind == ConnectionCauseKind::externalOperation) {
                    addWitness(0, 0, {}, cause.user, std::numeric_limits<uint32_t>::max(), {},
                               std::numeric_limits<uint32_t>::max(),
                               static_cast<uint8_t>(ConnectionCauseKind::externalOperation), {});
                }
                std::vector<SemanticId> edgeSources;
                if (connection.source) edgeSources.push_back(*connection.source);
                else edgeSources = connection.candidates;
                std::sort(supported.begin(), supported.end());
                supported.erase(std::unique(supported.begin(), supported.end()), supported.end());
                for (const auto source : edgeSources)
                    if (!std::binary_search(supported.begin(), supported.end(), source) &&
                        cause.kind == ConnectionCauseKind::boundaryUse)
                        addWitness(source, 0, cause.value, cause.user, cause.operand, {},
                                   std::numeric_limits<uint32_t>::max(),
                                   static_cast<uint8_t>(ConnectionCauseKind::missingBoundary), {});
            }
            const auto [head, inserted] = emissionHeads.try_emplace(connectionHash(connection), noEmission);
            (void)inserted;
            for (auto index = head->second; index != noEmission; index = emissionLinks[index - firstEmission]) {
                // Hash collisions still require complete connection equality.
                if (edges[index] == connection) { reportEmits(); return; }
            }
            emissionLinks.push_back(head->second);
            head->second = edges.size();
            edges.push_back(std::move(connection));
            reportEmits();
        };
        for (const auto anchor : tree->anchors(target))
            valueWork.push_back({ValueId{anchor.index, anchor.generation, graph.id()}, {}, 0, true});
        for (const auto member : tree->operations(target)) {
            const OperationId operation{member.index, member.generation, graph.id()};
            if (graph.opResults(operation).empty()) operationWork.push_back({operation});
        }
        while (!valueWork.empty() || !operationWork.empty()) {
            if (valueWork.empty()) {
                const auto operationContext = operationWork.back();
                const auto operation = operationContext.operation;
                operationWork.pop_back();
                if (!workspace.markOperation(operation.index, epoch)) continue;
                if (operationTargetVisits) targetOperations.push_back(operation);
                const auto kind = graph.opKind(operation);
                if (kind == ::wolvrix::lib::dialect::grh::op::instance || kind == ::wolvrix::lib::dialect::grh::op::blackbox) {
                    // There is no public blackbox object/port identity to guess here.
                    ConnectionCauseContext cause;
                    cause.kind = ConnectionCauseKind::externalOperation;
                    cause.user = operation;
                    emit({}, "external_binding", "external-port-boundary-not-recorded", cause);
                    continue;
                }
                const auto operands = graph.opOperands(operation);
                // FIRRTL's synthesized inhibit keeps the ordinary writer from
                // executing during reset. The reset writer owns that read in
                // the SemanticTree. Other reads of the same signal still
                // participate in the ordinary writer's dependencies.
                if (kind == ::wolvrix::lib::dialect::grh::op::bitNot &&
                    core::readAttribute<bool>(graph, operation, "firrtl.resetInhibit").value_or(false))
                    continue;
                std::optional<int64_t> resetEvent;
                if (dialect::grh::isRegisterWritePortKind(kind)) {
                    resetEvent = core::readAttribute<int64_t>(graph, operation, "firrtl.asyncResetOperand");
                    if (resetEvent && graph.opAttrRange(operation).find("firrtl.resetWriter"))
                        resetEvent.reset();
                }
                for (std::size_t i = operands.size(); i-- > 0;) {
                    if (resetEvent == static_cast<int64_t>(i)) continue;
                    valueWork.push_back({operands[i], operation, static_cast<uint32_t>(i), false, operationContext.parent});
                }
                continue;
            }
            const auto work = valueWork.back();
            valueWork.pop_back();
            const auto value = work.value;
            const auto user = work.user;
            const auto operand = work.operand;
            const bool root = work.root;
            if (rhsPredecessors && user) {
                const auto clock = graph.opAttrRange(user).find("firrtl.clockOperand");
                if (clock && clock->value().get<int64_t>() == static_cast<int64_t>(operand)) continue;
            }
            auto currentPath = noPath;
            if (capturePath) {
                currentPath = pathValues.size();
                pathValues.push_back({{value.index, value.generation, user.index, user.generation,
                                       user ? operand : std::numeric_limits<uint32_t>::max()}, work.parent});
            }
            workspace.markValue(value.index, epoch);
            std::vector<SemanticId> exact, selected, named;
            std::string kind = "dependency";
            bool eventOperand = false;
            const auto firstReference = std::lower_bound(referenceOrdinals.begin(), referenceOrdinals.end(), value,
                [&](std::size_t ordinal, const ValueId& key) {
                    return valueLess(allReferences[referenceIndexes[ordinal]].value, key);
                });
            const bool hasValueReferences = firstReference != referenceOrdinals.end() &&
                allReferences[referenceIndexes[*firstReference]].value == value;
            for (auto position = firstReference; position != referenceOrdinals.end(); ++position) {
                const auto referenceIndex = referenceIndexes[*position];
                const auto& ref = allReferences[referenceIndex];
                if (ref.value != value) break;
                const bool selectedRead = ref.user && ref.user == graph.valueDef(value) &&
                                          ref.operandIndex == std::numeric_limits<uint32_t>::max();
                if (ref.user && !selectedRead && (ref.user != user ||
                    (ref.operandIndex != std::numeric_limits<uint32_t>::max() && ref.operandIndex != operand))) continue;
                if (rhsPredecessors && user && ref.user == user && ref.operandIndex == operand &&
                    (ref.kind == "clock" || ref.kind == "reset")) {
                    eventOperand = true;
                    break;
                }
                if (ref.source == target && root) continue;
                if (selectedRead && ref.user != user) selected.push_back(ref.source);
                else if (ref.user) exact.push_back(ref.source);
                else named.push_back(ref.source);
                kind = publicKind(ref.kind);
            }
            if (eventOperand) continue;
            const bool producerBoundary = exact.empty() && !selected.empty();
            const auto selection = !exact.empty() ? BoundarySelection::exact :
                !selected.empty() ? BoundarySelection::selectedRead : BoundarySelection::named;
            auto evidence = !exact.empty() ? std::move(exact) : !selected.empty() ? std::move(selected) : std::move(named);
            if (!evidence.empty()) {
                ConnectionCauseContext cause;
                cause.kind = ConnectionCauseKind::boundaryUse;
                cause.selection = selection;
                cause.value = value;
                cause.user = user;
                cause.operand = operand;
                cause.root = root;
                cause.path = currentPath;
                emit(std::move(evidence), kind, {}, cause);
                // A native state read names its storage through regSymbol;
                // its actual index/guard operands still belong to this use.
                if (producerBoundary) operationWork.push_back({graph.valueDef(value), currentPath});
                continue;
            }
            if (!root) {
                const auto definition = graph.valueDef(value);
                if (definition && graph.opKind(definition) == ::wolvrix::lib::dialect::grh::op::constant &&
                    user && graph.opKind(user) == ::wolvrix::lib::dialect::grh::op::assign &&
                    core::readAttribute<bool>(graph, user, "firrtl.constantAssignment").value_or(false)) {
                    // Constant assignments can share one literal across named Nodes.
                    // The literal's owner only supplies a dependency via a recorded use.
                    continue;
                }
                // Without native use evidence, fallback depends only on this
                // value and target. Keep root and contextual-reference visits.
                if (!hasValueReferences && !workspace.markFallbackValue(value.index, epoch)) continue;
                if (fallbackReads && (!hasValueReferences || workspace.markFallbackRead(value.index, epoch)))
                    fallbackReads->push_back({value.index, target});
                const auto valueOwners = graph.valueSemanticIds(value);
                // Multiple names can anchor the same computation. An internal
                // visit to our own anchor follows its producer, just like the
                // root visit. A recorded boundary above still takes precedence.
                if (std::ranges::find(valueOwners, target) == valueOwners.end()) {
                    std::vector<SemanticId> owners;
                    for (const auto id : valueOwners)
                        if (tree->contains(id)) owners.push_back(id);
                    if (!owners.empty()) {
                        ConnectionCauseContext cause;
                        cause.kind = ConnectionCauseKind::fallbackOwner;
                        cause.value = value;
                        cause.user = user;
                        cause.operand = operand;
                        cause.definition = definition;
                        cause.path = currentPath;
                        emit(std::move(owners), "dependency", {}, cause);
                        continue;
                    }
                }
            }
            const auto def = graph.valueDef(value);
            if (def) operationWork.push_back({def, currentPath});
            else if (!root) {
                ConnectionCauseContext cause;
                cause.kind = ConnectionCauseKind::missingBoundary;
                cause.value = value;
                cause.user = user;
                cause.operand = operand;
                emit({}, "dependency", graph.valueIsInput(value) ?
                    "missing-native-input-boundary" : "unowned-undriven-value", cause);
            }
        }
        for (const auto referenceIndex : referenceIndexes) {
            const auto& ref = allReferences[referenceIndex];
            const auto kind = publicKind(ref.kind);
            if (kind != "dependency" && kind != "unknown" && (!ref.value || kind == "state_update") && tree->contains(ref.source)) {
                ConnectionCauseContext cause;
                cause.kind = ConnectionCauseKind::boundaryUse;
                cause.selection = BoundarySelection::direct;
                cause.value = ref.value;
                cause.user = ref.user;
                cause.operand = ref.operandIndex;
                cause.directSource = ref.source;
                cause.directTarget = ref.target;
                cause.boundaryKind = ref.kind;
                emit({ref.source}, kind, {}, cause);
            } else if (ref.user && !workspace.operationVisited(ref.user.index, epoch)) {
                // Stale unreachable provenance is not an active connection.
                continue;
            } else if (ref.value && !workspace.valueReached(ref.value.index, epoch)) {
                continue;
            } else if (kind == "unknown") {
                ConnectionCauseContext cause;
                cause.kind = ConnectionCauseKind::boundaryUse;
                cause.selection = BoundarySelection::direct;
                cause.value = ref.value;
                cause.user = ref.user;
                cause.operand = ref.operandIndex;
                cause.directSource = ref.source;
                cause.directTarget = ref.target;
                cause.boundaryKind = ref.kind;
                emit({ref.source}, kind, "unsupported-native-boundary-kind", cause);
            }
        }
        if (operationTargetVisits && targetHasDependency)
            for (const auto operation : targetOperations)
                operationTargetVisits->push_back({operation.index, target});
        if (progress && rawEmits - firstRawEmission > maxTargetEmits) {
            maxTargetEmits = rawEmits - firstRawEmission;
            maxEmitTarget = target;
        }
        // The emission hash chains refer to vector indices until this target
        // finishes. Sort only after its final native reference has emitted.
        std::sort(edges.begin() + firstEmission, edges.end());
    };
    if (targets.empty()) {
        for (std::size_t raw = 1; raw < tree->nodeCapacity(); ++raw) {
            const auto target = static_cast<SemanticId>(raw);
            if (tree->contains(target)) process(target);
        }
    } else {
        for (const auto target : targets) process(target);
    }
    const auto rawCount = rawEmits;
    if (progress)
        writeExchangeProgress("semantic-connections:collected; targets=" + std::to_string(processedTargets) +
                              "; raw=" + std::to_string(rawCount) +
                              "; resolved=" + std::to_string(resolvedEmits) +
                              "; unresolved=" + std::to_string(unresolvedEmits) +
                              "; raw-candidates=" + std::to_string(rawCandidates) +
                              "; canonical-candidates=" + std::to_string(canonicalCandidates) +
                              "; max-raw-candidates=" + std::to_string(maxRawCandidates) +
                              "; max-raw-target=" + std::to_string(maxRawCandidateTarget) +
                              "; max-canonical-candidates=" + std::to_string(maxCanonicalCandidates) +
                              "; max-canonical-target=" + std::to_string(maxCanonicalCandidateTarget) +
                              "; max-target-emits=" + std::to_string(maxTargetEmits) +
                              "; max-emit-target=" + std::to_string(maxEmitTarget) +
                              "; compacted=" + std::to_string(edges.size()));
    // Target-local hashing already removed duplicates. Strictly increasing
    // target ranges concatenate directly in the public target-first order.
    if (!strictlyIncreasingTargets(targets)) {
        std::sort(edges.begin(), edges.end());
        edges.erase(std::unique(edges.begin(), edges.end()), edges.end());
    }
    if (connectionEvidence) {
        std::sort(connectionEvidence->begin(), connectionEvidence->end());
        connectionEvidence->erase(std::unique(connectionEvidence->begin(), connectionEvidence->end()),
                                  connectionEvidence->end());
        std::vector<uint64_t> witnessedConnectionIds;
        witnessedConnectionIds.reserve(connectionEvidence->size());
        for (const auto& evidence : *connectionEvidence)
            if (witnessedConnectionIds.empty() || witnessedConnectionIds.back() != evidence.connectionId)
                witnessedConnectionIds.push_back(evidence.connectionId);
        for (const auto& request : evidenceRequests) {
            if (!std::binary_search(witnessedConnectionIds.begin(), witnessedConnectionIds.end(), request.connectionId))
                connectionEvidence->push_back({request.connectionId, 0, 0, 0, 0, 0, 0, 0, 0,
                    std::numeric_limits<uint32_t>::max(), 0, 0,
                    std::numeric_limits<uint32_t>::max(),
                    static_cast<uint8_t>(ConnectionCauseKind::missingBoundary), {}});
        }
        std::sort(connectionEvidence->begin(), connectionEvidence->end());
        connectionEvidence->erase(std::unique(connectionEvidence->begin(), connectionEvidence->end()),
                                  connectionEvidence->end());
    }
    if (operationTargetVisits) {
        std::sort(operationTargetVisits->begin(), operationTargetVisits->end());
        operationTargetVisits->erase(std::unique(operationTargetVisits->begin(), operationTargetVisits->end()),
                                     operationTargetVisits->end());
    }
    if (progress)
        writeExchangeProgress("semantic-connections:deduplicated; targets=" + std::to_string(processedTargets) +
                              "; raw=" + std::to_string(rawCount) + "; unique=" + std::to_string(edges.size()));
    result.connections = std::move(edges);
    return result;
}

SemanticConnectionSnapshot parallelSemanticConnections(const Graph& graph, std::span<const SemanticId> targets,
                                                        std::size_t reserveHint,
                                                        std::vector<FallbackRead>* fallbackReads = nullptr) {
    constexpr std::size_t workerCount = 4;
    if (targets.size() < workerCount || !strictlyIncreasingTargets(targets))
        throw std::logic_error("parallel public SemanticNode traversal requires at least four strictly increasing targets");
    struct Worker {
        ConnectionWorkspace workspace;
        SemanticConnectionSnapshot snapshot;
        std::vector<FallbackRead> fallbackReads;
        std::exception_ptr failure;
    };
    std::array<Worker, workerCount> results;
    const bool progress = exchangeProgressEnabled();
    // This getter builds its target index lazily. Complete it before readers
    // start; no graph or exchange cache mutation overlaps the worker scope.
    (void)graph.semanticBoundaryUseIndicesForNode(targets.front());
    if (progress) writeExchangeProgress("semantic-exchange:parallel-connections-start; workers=" +
                                       std::to_string(workerCount) + "; targets=" + std::to_string(targets.size()));
    const auto collect = [&](std::size_t worker) {
        auto& result = results[worker];
        try {
            const auto begin = targets.size() * worker / workerCount;
            const auto end = targets.size() * (worker + 1) / workerCount;
            const auto hint = reserveHint / workerCount + (worker == 0 ? reserveHint % workerCount : 0);
            result.snapshot = semanticConnectionsImpl(graph, targets.subspan(begin, end - begin),
                                                       result.workspace, hint, false,
                                                       fallbackReads ? &result.fallbackReads : nullptr);
        } catch (...) { result.failure = std::current_exception(); }
    };
    {
        std::vector<std::jthread> workers;
        workers.reserve(workerCount - 1);
        for (std::size_t worker = 1; worker < workerCount; ++worker)
            workers.emplace_back([&, worker] { collect(worker); });
        collect(0);
    }
    for (const auto& result : results) if (result.failure) std::rethrow_exception(result.failure);
    if (progress) writeExchangeProgress("semantic-exchange:parallel-connections-collected");
    SemanticConnectionSnapshot snapshot;
    for (const auto kind : kinds) snapshot.kindComplete[kind] = true;
    std::size_t total = 0;
    for (const auto& result : results) {
        const auto& local = result.snapshot;
        if (local.connections.size() > snapshot.connections.max_size() - total)
            throw std::length_error("too many public SemanticNode connections");
        total += local.connections.size();
        snapshot.complete &= local.complete;
        for (const auto kind : kinds) snapshot.kindComplete[kind] =
            snapshot.kindComplete[kind] && local.kindComplete.at(kind);
    }
    snapshot.connections.reserve(total);
    if (fallbackReads) {
        std::size_t totalReads = 0;
        for (const auto& result : results) {
            if (result.fallbackReads.size() > fallbackReads->max_size() - totalReads)
                throw std::length_error("too many public SemanticNode fallback reads");
            totalReads += result.fallbackReads.size();
        }
        fallbackReads->reserve(totalReads);
    }
    // Contiguous slices of strictly increasing targets are disjoint sorted
    // runs in worker order, so merging and cross-worker dedup are unnecessary.
    for (auto& result : results) {
        auto& local = result.snapshot.connections;
        snapshot.connections.insert(snapshot.connections.end(),
                                    std::make_move_iterator(local.begin()), std::make_move_iterator(local.end()));
    }
    if (fallbackReads)
        for (auto& result : results)
            fallbackReads->insert(fallbackReads->end(), result.fallbackReads.begin(), result.fallbackReads.end());
    if (progress) writeExchangeProgress("semantic-exchange:parallel-connections-merged; workers=" +
                                       std::to_string(workerCount) + "; targets=" + std::to_string(targets.size()) +
                                       "; unique=" + std::to_string(snapshot.connections.size()));
    return snapshot;
}
}

SemanticConnectionSnapshot semanticConnections(const Graph& graph, std::span<const SemanticId> targets) {
    ConnectionWorkspace workspace;
    return semanticConnectionsImpl(graph, targets, workspace);
}

struct SemanticNodeExchange::Impl {
    struct Decision {
        SemanticId node;
        uint32_t pass, reason;
        SemanticDecisionWitness witness;
        // A single blocker is stored inline; larger lists share one arena.
        uint64_t blockersData, update, axis;
        uint32_t blockerCount;
        uint8_t outcome, ordinals;
    };
    static_assert(sizeof(Decision) <= 64);
    enum class LivenessKind : uint8_t {
        OutputPort, DeclaredValue, DeclaredStorage, ObservableOperation,
        ValueDefinition, OperationOperand, StateFamily, Anchor, OwnedOperation,
        Unresolved, BoundaryUse, ZeroWidthBinding, Residual, InputPort,
    };
    struct LivenessRecord {
        std::array<uint32_t, 8> values{};
        uint32_t text = std::numeric_limits<uint32_t>::max();
        uint16_t operationKind = 0;
        LivenessKind kind = LivenessKind::OutputPort;
        uint8_t flags = 0;
    };
    static_assert(sizeof(LivenessRecord) == 40 && std::is_trivially_copyable_v<LivenessRecord>);
    struct Lineage { SemanticId before, after; std::vector<int64_t> coordinates; bool merge = false; };
    struct OperationRemovalSummary {
        uint32_t count = 0;
        uint32_t first = 0;
        uint32_t last = 0;
        uint64_t hash = 14695981039346656037ULL;
    };
    struct OperationRemovalUndo {
        SemanticId node = 0;
        OperationRemovalSummary previous;
    };
    struct OperandMutation {
        uint64_t id = 0;
        OperationId operation;
        uint32_t beforeSlot = std::numeric_limits<uint32_t>::max();
        ValueId beforeValue;
        uint32_t afterSlot = std::numeric_limits<uint32_t>::max();
        ValueId afterValue;
        uint32_t ownerSet = 0;
        uint32_t reason = 0;
    };
    struct OperandOwnerSet {
        std::size_t offset = 0;
        uint32_t count = 0;
    };
    struct RetiredBoundary {
        SemanticId source = 0, target = 0;
        ValueId value;
        OperationId user;
        uint32_t operand = std::numeric_limits<uint32_t>::max(), kind = 0;
        uint64_t event = 0;
    };
    struct PrunedOperandSupport {
        uint32_t kind = 0, boundaryKind = 0;
        SemanticId referenceTarget = 0;
        uint32_t referenceOperation = 0, referenceOperationGeneration = 0;
        uint32_t referenceOperand = std::numeric_limits<uint32_t>::max();
        uint32_t valueDefinition = 0, valueDefinitionGeneration = 0;
        friend bool operator==(const PrunedOperandSupport&, const PrunedOperandSupport&) = default;
        friend bool operator<(const PrunedOperandSupport& left, const PrunedOperandSupport& right) {
            return std::tie(left.kind, left.boundaryKind, left.referenceTarget, left.referenceOperation,
                            left.referenceOperationGeneration, left.referenceOperand, left.valueDefinition,
                            left.valueDefinitionGeneration) <
                   std::tie(right.kind, right.boundaryKind, right.referenceTarget, right.referenceOperation,
                            right.referenceOperationGeneration, right.referenceOperand, right.valueDefinition,
                            right.valueDefinitionGeneration);
        }
    };
    static_assert(sizeof(PrunedOperandSupport) == 32);
    struct PrunedOperandPathStep {
        uint32_t value = 0, valueGeneration = 0;
        uint32_t definition = 0, definitionGeneration = 0, operand = 0;
        uint32_t operandValue = 0, operandValueGeneration = 0;
        friend bool operator==(const PrunedOperandPathStep&, const PrunedOperandPathStep&) = default;
        friend bool operator<(const PrunedOperandPathStep& left, const PrunedOperandPathStep& right) {
            return std::tie(left.value, left.valueGeneration, left.definition, left.definitionGeneration,
                            left.operand, left.operandValue, left.operandValueGeneration) <
                   std::tie(right.value, right.valueGeneration, right.definition, right.definitionGeneration,
                            right.operand, right.operandValue, right.operandValueGeneration);
        }
    };
    static_assert(sizeof(PrunedOperandPathStep) == 28);
    struct PrunedOperandBoundary {
        uint64_t connection = 0, mutation = 0;
        SemanticId source = 0, target = 0;
        uint32_t erasedIndex = 0;
        PrunedOperandSupport support;
        uint32_t pathOffset = 0, pathCount = 0;
        friend bool operator==(const PrunedOperandBoundary&, const PrunedOperandBoundary&) = default;
    };
    static_assert(sizeof(PrunedOperandBoundary) == 72);
    struct PrunedOperandWitness {
        uint64_t connection = 0;
        uint32_t value = 0, valueGeneration = 0, operand = 0;
        SemanticId source = 0, target = 0;
        PrunedOperandSupport support;
        uint32_t pathOffset = 0, pathCount = 0;
        friend bool operator==(const PrunedOperandWitness&, const PrunedOperandWitness&) = default;
        friend bool operator<(const PrunedOperandWitness& left, const PrunedOperandWitness& right) {
            return std::tie(left.operand, left.value, left.valueGeneration, left.source, left.target,
                            left.connection, left.support) <
                   std::tie(right.operand, right.value, right.valueGeneration, right.source, right.target,
                            right.connection, right.support);
        }
    };
    static_assert(sizeof(PrunedOperandWitness) == 72);
    struct AnchorRemoval {
        SemanticId node = 0;
        OperationId operation;
        ValueId value;
        uint32_t pass = 0;
    };
    struct PreparedAnchorRemoval {
        AnchorRemoval removal;
        uint32_t firstWitness = 0, witnessCount = 0;
    };
    struct PreparedOperationPathRemoval {
        OperationId operation;
        ConnectionEvidence evidence;
        uint32_t erasedIndex = 0;
    };
    using LineageKey = std::tuple<SemanticId, SemanticId, std::vector<int64_t>, bool>;
    struct LineageKeyHash {
        std::size_t operator()(const LineageKey& key) const noexcept {
            std::size_t seed = std::hash<SemanticId>{}(std::get<0>(key));
            const auto mix = [&](std::size_t value) {
                seed ^= value + 0x9e3779b97f4a7c15ULL + (seed << 6) + (seed >> 2);
            };
            mix(std::hash<SemanticId>{}(std::get<1>(key)));
            const auto& coordinates = std::get<2>(key);
            mix(coordinates.size());
            for (const auto coordinate : coordinates) mix(std::hash<int64_t>{}(coordinate));
            mix(std::get<3>(key));
            return seed;
        }
    };
    struct JournalEvent {
        struct CandidatePrune {
            std::size_t sourceIndex = 0;
            std::size_t createdIndex = 0;
            std::vector<SemanticId> deletedNodes;
        };
        uint64_t sequence = 0;
        std::string pass, reason;
        std::vector<PublicNode> beforeNodes, afterNodes;
        std::vector<SemanticConnection> erasedConnections, createdConnections;
        std::vector<uint64_t> erasedConnectionIds, createdConnectionIds;
        std::vector<CandidatePrune> candidatePrunes;
        std::vector<PrunedOperandBoundary> prunedOperandBoundaries;
        std::vector<PrunedOperandPathStep> prunedOperandPaths;
        std::vector<PrunedOperandBoundary> deadAnchorBoundaries;
        std::vector<PrunedOperandPathStep> deadAnchorPaths;
        std::vector<PreparedOperationPathRemoval> operationPathRemovals;
        std::vector<Lineage> lineages;
    };
    static_assert(std::is_nothrow_move_constructible_v<JournalEvent>);
    Graph& graph;
    SemanticExchangeOptions options;
    std::filesystem::path spoolPath;
    std::filesystem::path livenessSpoolPath;
    std::filesystem::path relocationSpoolPath;
    std::ofstream livenessSpool;
    std::ofstream relocationSpool;
    uint64_t relocationCount = 0, relocationCheckpoint = 0;
    std::uintmax_t relocationSpoolCheckpoint = 0;
    std::array<LivenessRecord, 16384> livenessBuffer;
    std::size_t livenessBuffered = 0;
    std::vector<SemanticBinding> livenessBindings;
    std::size_t livenessBindingCheckpoint = 0;
    std::vector<SemanticId> livenessResidualOwners;
    std::size_t livenessResidualOwnerCheckpoint = 0;
    uint64_t livenessProvenanceCount = 0, livenessProvenanceCheckpoint = 0;
    std::uintmax_t livenessSpoolCheckpoint = 0;
    // Both caches borrow immutable records from the initial inventory or a
    // journal event. The initial owner buffers never grow after construction.
    std::vector<PublicNode> initialNodes;
    std::vector<const PublicNode*> nodes;
    std::size_t cachedNodeCount = 0;
    // Cache keys point into this preimage or immutable journal event buffers.
    // Vector moves transfer those buffers without relocating their elements.
    std::vector<SemanticConnection> initialConnections;
    std::vector<OperationTargetVisit> operationTargetVisits;
    ConnectionMap edges;
    std::vector<OperationId> diagnosticWatchedOperations;
    using IncomingIndex = slang::flat_hash_map<SemanticId, std::vector<SemanticConnection>, std::hash<SemanticId>>;
    using ConsumerIndex = slang::flat_hash_map<SemanticId,
        slang::flat_hash_map<SemanticId, uint64_t, std::hash<SemanticId>>, std::hash<SemanticId>>;
    IncomingIndex incoming;
    ConsumerIndex consumers;
    struct FallbackDependency { SemanticId target = 0; uint32_t revision = 0, next = 0; };
    static constexpr uint32_t fallbackNotified = uint32_t{1} << 31;
    static constexpr uint32_t fallbackEntryMask = fallbackNotified - 1;
    std::vector<uint32_t> fallbackHeads, fallbackRevisions, notifiedFallbackValues;
    std::vector<FallbackDependency> fallbackDependencies{FallbackDependency{}};
    std::optional<std::vector<SemanticId>> deferredFallbackTargets;
    ConnectionWorkspace connectionWorkspace;
    static constexpr uint8_t nodeLive = 1, nodeDirty = 2, nodeForced = 4;
    std::vector<uint8_t> nodeFlags;
    std::vector<OperationRemovalSummary> operationRemovals;
    std::vector<uint32_t> operationRemovalEpochs;
    std::vector<OperationRemovalUndo> operationRemovalUndo;
    std::vector<OperandMutation> operandMutations;
    std::vector<PrunedOperandBoundary> pendingPrunedOperandBoundaries;
    std::vector<PrunedOperandPathStep> pendingPrunedOperandPaths;
    OperationId preparedOperandOperation;
    bool preparedOperandBatch = false;
    std::vector<PrunedOperandWitness> preparedOperandWitnesses;
    std::vector<PrunedOperandPathStep> preparedOperandPaths;
    std::vector<AnchorRemoval> anchorRemovals;
    std::vector<PreparedAnchorRemoval> preparedAnchorRemovals;
    std::vector<PrunedOperandBoundary> preparedDeadAnchorBoundaries;
    std::vector<PrunedOperandPathStep> preparedDeadAnchorPaths;
    slang::flat_hash_map<uint32_t, std::vector<uint32_t>, std::hash<uint32_t>> preparedAnchorsByOperation;
    std::vector<PreparedOperationPathRemoval> preparedOperationPathRemovals;
    slang::flat_hash_map<uint64_t, std::vector<uint32_t>, std::hash<uint64_t>> preparedOperationPathsByOperation;
    std::vector<PreparedOperationPathRemoval> pendingOperationPathRemovals;
    std::vector<PrunedOperandBoundary> pendingDeadAnchorBoundaries;
    std::vector<PrunedOperandPathStep> pendingDeadAnchorPaths;
    std::vector<RetiredBoundary> retiredBoundaries;
    std::size_t retiredBoundaryCheckpoint = 0;
    std::vector<SemanticId> operandMutationOwnerIds;
    std::vector<OperandOwnerSet> operandMutationOwnerSets;
    slang::flat_hash_map<uint64_t, uint32_t, std::hash<uint64_t>> operandOwnerSetByOperation;
    std::vector<SemanticId> pendingIds;
    std::vector<SemanticId> lastRecomputedTargets;
    std::vector<Lineage> lineages;
    slang::flat_hash_set<LineageKey, LineageKeyHash> lineageKeys;
    std::vector<JournalEvent> journal;
    std::vector<Decision> decisions;
    std::vector<SemanticId> decisionBlockers;
    std::deque<std::string> decisionTexts;
    slang::flat_hash_map<std::string_view, uint32_t, std::hash<std::string_view>> decisionTextIds;
    std::string_view lastDecisionReason;
    uint32_t decisionPass = 0, lastDecisionReasonId = 0;
    std::size_t decisionCheckpoint = 0, decisionBlockerCheckpoint = 0, operationRemovalCheckpoint = 0,
                operandMutationCheckpoint = 0, operandOwnerIdCheckpoint = 0,
                operandOwnerSetCheckpoint = 0, anchorRemovalCheckpoint = 0, initialNodeCapacity = 0;
    uint32_t operationRemovalEpoch = 0;
    uint64_t sequence = 0, nextConnection = 1, beforeNodes = 0, beforeEdges = 0;
    bool active = false, done = false, observing = false, derivedIndexDirty = false, publicationFailed = false;
    std::string pass, reason;
    std::string beforeSnapshot, afterSnapshot, rootName;

    Impl(Graph& source, SemanticExchangeOptions settings) : graph(source), options(std::move(settings)) {
        if (!graph.semanticTree()) throw std::invalid_argument("SemanticNode exchange requires a SemanticTree");
        if (options.directory.empty()) throw std::invalid_argument("SemanticNode exchange directory is empty");
        if (options.connectionEvidenceAtFinish && !options.validateAtFinish)
            throw std::invalid_argument("connection evidence requires actual after-graph validation");
        if (options.diagnosticOperationRemovalOnly &&
            (!deadAnchorDiagnosticEnabled() || options.validateAtFinish || options.connectionEvidenceAtFinish ||
             !deadAnchorDiagnosticNoLivenessEnabled()))
            throw std::invalid_argument("operation-removal-only mode requires the guarded dead-anchor diagnostic");
        if (!options.inputSha256.empty() && (options.inputSha256.size() != 64 ||
            !std::all_of(options.inputSha256.begin(), options.inputSha256.end(), [](unsigned char ch) {
                return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F');
            }))) throw std::invalid_argument("SemanticNode exchange input SHA256 must have 64 hex digits");
        if (graph.semanticExchangeObserver()) throw std::logic_error("graph already has a SemanticNode exchange session");
        if (options.runId.empty()) options.runId = std::to_string(graph.owner().instanceId());
        if (options.sessionId.empty()) options.sessionId = sessionIdentity();
        beforeSnapshot = options.sessionId + ":before";
        afterSnapshot = options.sessionId + ":after";
        rootName = graph.symbol();
        std::filesystem::create_directories(options.directory);
        std::filesystem::remove(options.directory / "evolution.tsv");
        std::filesystem::remove(options.directory / "after.nodes.tsv");
        std::filesystem::remove(options.directory / "after.connections.tsv");
        std::filesystem::remove(options.directory / "verification-differences.tsv");
        std::filesystem::remove(options.directory / "relocations.tsv");
        spoolPath = options.directory / ".evolution.pending";
        livenessSpoolPath = options.directory / ".liveness.pending";
        relocationSpoolPath = options.directory / ".relocations.pending";
        std::filesystem::remove(spoolPath);
        std::filesystem::remove(livenessSpoolPath);
        std::filesystem::remove(relocationSpoolPath);
        journal.reserve(8);
        nodeFlags.resize(graph.semanticTree()->nodeCapacity());
        initialNodeCapacity = nodeFlags.size();
        operationRemovals.resize(initialNodeCapacity);
        operationRemovalEpochs.resize(initialNodeCapacity);
        const auto initialTargets = graph.semanticTree()->nodeIds();
        // DCE emits one disposition per initial Node. Avoid relocating the
        // complete native evidence inventory for its additional rewrite rows.
        const auto initialDecisions = initialTargets.size();
        if (initialDecisions > decisions.max_size())
            throw std::length_error("too many public SemanticNode decisions");
        decisions.reserve(initialDecisions + std::min(initialDecisions / 32,
            decisions.max_size() - initialDecisions));
        initialNodes.reserve(initialTargets.size());
        nodes.resize(initialNodeCapacity);
        for (const auto id : initialTargets) {
            initialNodes.push_back(publicNode(graph, id));
            nodes[id] = &initialNodes.back();
            ++cachedNodeCount;
            nodeFlags[id] = nodeLive;
        }
        std::vector<FallbackRead> fallbackReads;
        auto snapshot = semanticConnectionsImpl(graph, {}, connectionWorkspace, 0, true, &fallbackReads,
            {}, nullptr, true, options.connectionEvidenceAtFinish ? &operationTargetVisits : nullptr);
        const auto coverage = coverageJson(snapshot);
        prepareFallbackReplacement(initialTargets, fallbackReads);
        publishFallbackReplacement(initialTargets, fallbackReads);
        if (exchangeProgressEnabled())
            writeExchangeProgress("semantic-exchange:fallback-index-ready; reads=" + std::to_string(fallbackReads.size()) +
                                  "; operation-target-visits=" + std::to_string(operationTargetVisits.size()) +
                                  "; operation-target-visit-capacity-bytes=" +
                                  std::to_string(operationTargetVisits.capacity() * sizeof(OperationTargetVisit)));
        initialConnections = std::move(snapshot.connections);
        const auto initialCount = initialConnections.size();
        const auto reserveMaximum = edges.max_size();
        if (initialCount > reserveMaximum)
            throw std::length_error("too many public SemanticNode connections for cache");
        // Split memberization normally grows the public edge inventory. Leave
        // room for that growth to avoid rebuilding the pointer table at commit.
        const auto reserveExtra = std::min(initialCount / 4, reserveMaximum - initialCount);
        edges.reserve(initialCount + reserveExtra);
        for (const auto& edge : initialConnections) addEdge(edge);
        beforeNodes = cachedNodeCount; beforeEdges = edges.size();
        writeInitialDeadAnchorDiagnostic();
        writeInventory("before.", edges, beforeSnapshot, options.initialStage, coverage);
    }
    void writeInitialDeadAnchorDiagnostic() {
        if (!deadAnchorDiagnosticEnabled()) return;
        constexpr std::array<SemanticId, 2> diagnosticTargets{5650183, 7713035};
        const auto* tree = graph.semanticTree();
        for (const auto target : diagnosticTargets) {
            if (!tree->contains(target) || !hasCachedNode(target)) continue;
            std::string anchorsJson = "[";
            bool firstAnchor = true;
            for (const auto anchor : tree->anchors(target)) {
                const ValueId value{anchor.index, anchor.generation, graph.id()};
                const auto definition = graph.valueDef(value);
                if (!firstAnchor) anchorsJson += ',';
                firstAnchor = false;
                anchorsJson += "{\"value_id\":" + std::to_string(value.index) +
                    ",\"value_generation\":" + std::to_string(value.generation) +
                    ",\"definition_operation_id\":" + std::to_string(definition.index) +
                    ",\"definition_operation_generation\":" + std::to_string(definition.generation) + '}';
            }
            anchorsJson += ']';
            std::string ownedJson = "[";
            bool firstOwned = true;
            for (const auto member : tree->operations(target)) {
                const OperationId operation{member.index, member.generation, graph.id()};
                if (!firstOwned) ownedJson += ',';
                firstOwned = false;
                ownedJson += "{\"operation_id\":" + std::to_string(operation.index) +
                    ",\"operation_generation\":" + std::to_string(operation.generation) +
                    ",\"operation_kind\":" + quote(toString(graph.opKind(operation))) +
                    ",\"result_count\":" + std::to_string(graph.opResults(operation).size()) + '}';
            }
            ownedJson += ']';
            writeDeadAnchorDiagnostic("{\"record\":\"target_roots\",\"target_node_id\":" +
                std::to_string(target) + ",\"anchors\":" + anchorsJson +
                ",\"owned_operations\":" + ownedJson + '}');
        }

        std::vector<ConnectionEvidenceRequest> requests;
        for (const auto target : diagnosticTargets)
            if (const auto found = incoming.find(target); found != incoming.end())
                for (const auto& edge : found->second) {
                    if (edge.kind != "dependency") continue;
                    const auto cached = edges.find(&edge);
                    if (cached != edges.end() && cached->second <= beforeEdges)
                        requests.push_back({edge, cached->second});
                }
        std::sort(requests.begin(), requests.end(), [](const auto& left, const auto& right) {
            return left.connection < right.connection;
        });
        std::vector<ConnectionEvidence> witnesses;
        (void)semanticConnectionsImpl(graph, diagnosticTargets, connectionWorkspace, 0, false, nullptr,
            requests, &witnesses);
        slang::flat_hash_map<uint64_t, const SemanticConnection*, std::hash<uint64_t>> connectionsById;
        connectionsById.reserve(requests.size());
        for (const auto& request : requests) {
            connectionsById.emplace(request.connectionId, &request.connection);
            const auto& edge = request.connection;
            writeDeadAnchorDiagnostic("{\"record\":\"old_connection\",\"connection_id\":" +
                std::to_string(request.connectionId) + ",\"source_node_id\":" +
                (edge.source ? std::to_string(*edge.source) : std::string("null")) +
                ",\"target_node_id\":" + std::to_string(edge.target) +
                ",\"candidate_sources\":" + integers(edge.candidates) +
                ",\"kind\":" + quote(edge.kind) + ",\"reason\":" +
                (edge.reason.empty() ? std::string("null") : quote(edge.reason)) + '}');
        }
        for (const auto& witness : witnesses) {
            const auto watchOperation = [&](uint32_t id, uint32_t generation) {
                if (!id) return;
                const OperationId operation{id, generation, graph.id()};
                if (std::find(diagnosticWatchedOperations.begin(), diagnosticWatchedOperations.end(), operation) ==
                    diagnosticWatchedOperations.end()) diagnosticWatchedOperations.push_back(operation);
            };
            for (const auto& step : witness.path) watchOperation(step.user, step.userGeneration);
            watchOperation(witness.operation, witness.operationGeneration);
            watchOperation(witness.valueDefinition, witness.valueDefinitionGeneration);
            std::string path = "[";
            for (const auto& step : witness.path) {
                if (path.size() != 1) path += ',';
                path += "{\"value_id\":" + std::to_string(step.value) +
                    ",\"value_generation\":" + std::to_string(step.valueGeneration) +
                    ",\"user_operation_id\":" + std::to_string(step.user) +
                    ",\"user_operation_generation\":" + std::to_string(step.userGeneration) +
                    ",\"operand_index\":" + (step.user ? std::to_string(step.operand) : std::string("null")) + '}';
            }
            path += ']';
            const auto rootKind = witness.path.empty() ? "none" : witness.path.front().user ? "operation" : "value";
            const auto rootId = witness.path.empty() ? 0 : witness.path.front().user ?
                witness.path.front().user : witness.path.front().value;
            const auto found = connectionsById.find(witness.connectionId);
            if (found == connectionsById.end()) continue;
            const auto& edge = *found->second;
            writeDeadAnchorDiagnostic("{\"record\":\"canonical_witness\",\"connection_id\":" +
                std::to_string(witness.connectionId) + ",\"target_node_id\":" +
                std::to_string(witness.connectionTarget) + ",\"source_node_id\":" +
                (edge.source ? std::to_string(*edge.source) : std::string("null")) +
                ",\"candidate_sources\":" + integers(edge.candidates) +
                ",\"root_kind\":" + quote(rootKind) + ",\"root_entity_id\":" + std::to_string(rootId) +
                ",\"supporting_node_id\":" + std::to_string(witness.supportingNode) +
                ",\"support_kind\":" + quote(connectionEvidenceKind(witness.kind)) +
                ",\"boundary_kind\":" + (witness.boundaryKind.empty() ? std::string("null") : quote(witness.boundaryKind)) +
                ",\"value_id\":" + std::to_string(witness.value) +
                ",\"value_generation\":" + std::to_string(witness.valueGeneration) +
                ",\"operation_id\":" + std::to_string(witness.operation) +
                ",\"operation_generation\":" + std::to_string(witness.operationGeneration) +
                ",\"operand_index\":" + (witness.operand == std::numeric_limits<uint32_t>::max() ?
                    std::string("null") : std::to_string(witness.operand)) +
                ",\"reference_operation_id\":" + std::to_string(witness.referenceOperation) +
                ",\"reference_operand_index\":" + (witness.referenceOperand == std::numeric_limits<uint32_t>::max() ?
                    std::string("null") : std::to_string(witness.referenceOperand)) +
                ",\"value_definition_operation_id\":" + std::to_string(witness.valueDefinition) +
                ",\"path\":" + path + '}');
        }
    }
    bool hasCachedNode(SemanticId id) const noexcept { return id < nodes.size() && nodes[id]; }
    uint32_t internDecisionText(std::string_view text) {
        if (const auto found = decisionTextIds.find(text); found != decisionTextIds.end()) return found->second;
        if (decisionTexts.size() >= std::numeric_limits<uint32_t>::max())
            throw std::length_error("too many public SemanticNode decision templates");
        const auto id = static_cast<uint32_t>(decisionTexts.size());
        decisionTexts.emplace_back(text);
        try { decisionTextIds.emplace(decisionTexts.back(), id); }
        catch (...) { decisionTexts.pop_back(); throw; }
        return id;
    }
    void flushLiveness() {
        if (!livenessBuffered) return;
        if (!livenessSpool.is_open())
            livenessSpool.open(livenessSpoolPath, std::ios::app | std::ios::binary);
        check(livenessSpool);
        livenessSpool.write(reinterpret_cast<const char*>(livenessBuffer.data()),
                            static_cast<std::streamsize>(livenessBuffered * sizeof(LivenessRecord)));
        check(livenessSpool);
        livenessBuffered = 0;
    }
    void appendLiveness(const LivenessRecord& record) {
        if (!active || done)
            throw std::logic_error("invalid public SemanticNode liveness provenance record");
        if (livenessProvenanceCount == std::numeric_limits<uint64_t>::max())
            throw std::length_error("too many public SemanticNode liveness provenance records");
        if (livenessBuffered == livenessBuffer.size()) flushLiveness();
        livenessBuffer[livenessBuffered++] = record;
        ++livenessProvenanceCount;
    }
    void livenessRoot(const SemanticLivenessRoot& root) {
        LivenessRecord record;
        record.kind = root.kind == SemanticLivenessRootKind::OutputPort ? LivenessKind::OutputPort :
            root.kind == SemanticLivenessRootKind::DeclaredValue ? LivenessKind::DeclaredValue :
            root.kind == SemanticLivenessRootKind::DeclaredStorage ? LivenessKind::DeclaredStorage :
            LivenessKind::ObservableOperation;
        record.values = {root.entity, root.generation, root.identity, root.identityGeneration,
                         root.clockOperand.value_or(std::numeric_limits<uint32_t>::max())};
        record.operationKind = static_cast<uint16_t>(root.operationKind);
        if (!root.storageSymbol.empty()) record.text = internDecisionText(root.storageSymbol);
        appendLiveness(record);
    }
    void livenessEdge(const SemanticLivenessEdge& edge) {
        LivenessRecord record;
        record.kind = edge.kind == SemanticLivenessEdgeKind::ValueDefinition ? LivenessKind::ValueDefinition :
            edge.kind == SemanticLivenessEdgeKind::OperationOperand ? LivenessKind::OperationOperand :
            LivenessKind::StateFamily;
        record.values = {edge.from, edge.fromGeneration, edge.to, edge.toGeneration,
                         edge.slot.value_or(std::numeric_limits<uint32_t>::max())};
        record.flags = edge.clockOperand ? 1 : 0;
        if (!edge.storageSymbol.empty()) record.text = internDecisionText(edge.storageSymbol);
        appendLiveness(record);
    }
    void livenessStart(const SemanticLivenessStart& start) {
        LivenessRecord record;
        record.kind = start.kind == SemanticLivenessStartKind::Anchor ? LivenessKind::Anchor :
            start.kind == SemanticLivenessStartKind::OwnedOperation ? LivenessKind::OwnedOperation :
            LivenessKind::Unresolved;
        record.values = {start.node, start.entity, start.generation, start.ownerCount};
        appendLiveness(record);
    }
    void livenessResidual(const SemanticLivenessResidual& residual) {
        residual.operation.assertGraph(graph.id());
        const auto owners = graph.opSemanticIds(residual.operation);
        if (owners.empty() || !std::equal(owners.begin(), owners.end(),
                                        residual.owners.begin(), residual.owners.end()))
            throw std::invalid_argument("residual provenance must preserve the complete operation owner set");
        const auto maximum = static_cast<std::size_t>(std::numeric_limits<uint32_t>::max());
        if (owners.size() > maximum - livenessResidualOwners.size())
            throw std::length_error("too many public residual operation owners");
        const auto offset = livenessResidualOwners.size();
        LivenessRecord record;
        record.kind = LivenessKind::Residual;
        record.values = {residual.operation.index, residual.operation.generation,
                         static_cast<uint32_t>(offset), static_cast<uint32_t>(owners.size())};
        livenessResidualOwners.insert(livenessResidualOwners.end(), owners.begin(), owners.end());
        try { appendLiveness(record); }
        catch (...) { livenessResidualOwners.resize(offset); throw; }
    }
    void livenessInputPort(const SemanticLivenessInputPort& port) {
        LivenessRecord record;
        record.kind = LivenessKind::InputPort;
        record.values = {port.node, port.value.index, port.value.generation};
        record.text = internDecisionText(port.portName);
        record.flags = port.inout ? 1 : 0;
        appendLiveness(record);
    }
    void livenessBoundary(const SemanticBoundaryUse& use) {
        LivenessRecord record;
        record.kind = LivenessKind::BoundaryUse;
        record.values = {use.source, use.target, use.value.index, use.value.generation,
                         use.user.index, use.user.generation, use.operandIndex};
        record.text = internDecisionText(use.kind);
        appendLiveness(record);
    }
    void livenessBinding(const SemanticBinding& binding) {
        if (livenessBindings.size() >= std::numeric_limits<uint32_t>::max())
            throw std::length_error("too many public liveness binding facts");
        LivenessRecord record;
        record.kind = LivenessKind::ZeroWidthBinding;
        record.values = {binding.semantic, static_cast<uint32_t>(livenessBindings.size())};
        livenessBindings.push_back(binding);
        try { appendLiveness(record); }
        catch (...) { livenessBindings.pop_back(); throw; }
    }
    std::pair<std::string_view, std::string> encodeLiveness(const LivenessRecord& record) const {
        const auto& value = record.values;
        constexpr auto noSlot = std::numeric_limits<uint32_t>::max();
        const auto text = [&]() -> std::string_view {
            if (record.text >= decisionTexts.size())
                throw std::logic_error("invalid pending liveness text identity");
            return decisionTexts[record.text];
        };
        const auto entity = [](std::string_view kind, uint32_t id, uint32_t generation) {
            return ",\"entity_kind\":" + quote(kind) + ",\"entity_id\":" + std::to_string(id) +
                ",\"generation\":" + std::to_string(generation);
        };
        if (record.kind == LivenessKind::InputPort) {
            return {"start", "{\"relation\":\"start\",\"node_id\":" + std::to_string(value[0]) +
                ",\"start_kind\":\"input_port\"" + entity("value", value[1], value[2]) +
                ",\"port_name\":" + quote(text()) + ",\"port_kind\":" +
                quote((record.flags & 1) ? "inout" : "input") + '}'};
        }
        if (record.kind == LivenessKind::Residual) {
            return {"residual", "{\"relation\":\"residual\"" + entity("operation", value[0], value[1]) +
                ",\"owner_ids\":" + integers(std::span<const SemanticId>(livenessResidualOwners).subspan(
                    value[2], value[3])) +
                ",\"ordinary_retained_owner_count\":0,\"retention_rule\":\"preserve_original_owner_set\"}"};
        }
        if (record.kind <= LivenessKind::ObservableOperation) {
            const bool operation = record.kind == LivenessKind::DeclaredStorage ||
                record.kind == LivenessKind::ObservableOperation;
            const std::string_view root = record.kind == LivenessKind::OutputPort ? "output_port" :
                record.kind == LivenessKind::DeclaredValue ? "declared_value" :
                record.kind == LivenessKind::DeclaredStorage ? "declared_storage" : "observable_operation";
            std::string detail = "{\"relation\":\"root\"" + entity(operation ? "operation" : "value", value[0], value[1]) +
                ",\"root_kind\":" + quote(root);
            if (operation) {
                detail += ",\"operation_kind\":" + quote(toString(static_cast<OperationKind>(record.operationKind))) +
                    ",\"root_identity\":" + std::to_string(value[2]) +
                    ",\"root_identity_generation\":" + std::to_string(value[3]);
                if (record.kind == LivenessKind::DeclaredStorage) detail += ",\"storage_symbol\":" + quote(text());
                if (value[4] != noSlot) detail += ",\"clock_operand\":" + std::to_string(value[4]);
            }
            return {"root", detail + '}'};
        }
        if (record.kind <= LivenessKind::StateFamily) {
            const std::string_view kind = record.kind == LivenessKind::ValueDefinition ? "value_definition" :
                record.kind == LivenessKind::OperationOperand ? "operation_operand" : "state_family";
            std::string detail = "{\"relation\":\"edge\",\"edge_kind\":" + quote(kind) +
                ",\"from_kind\":" + quote(record.kind == LivenessKind::ValueDefinition ? "value" : "operation") +
                ",\"from_id\":" + std::to_string(value[0]) + ",\"from_generation\":" + std::to_string(value[1]) +
                ",\"to_kind\":" + quote(record.kind == LivenessKind::OperationOperand ? "value" : "operation") +
                ",\"to_id\":" + std::to_string(value[2]) + ",\"to_generation\":" + std::to_string(value[3]) +
                ",\"slot\":" + (value[4] == noSlot ? std::string("null") : std::to_string(value[4]));
            if (record.kind == LivenessKind::StateFamily) detail += ",\"storage_symbol\":" + quote(text());
            if (record.flags & 1) detail += ",\"operand_role\":\"clock\"";
            return {"edge", detail + '}'};
        }
        const std::string_view start = record.kind == LivenessKind::Anchor ? "anchor" :
            record.kind == LivenessKind::OwnedOperation ? "owned_operation" :
            record.kind == LivenessKind::Unresolved ? "unresolved" :
            record.kind == LivenessKind::BoundaryUse ? "boundary_use" : "zero_width_binding";
        std::string detail = "{\"relation\":\"start\",\"node_id\":" + std::to_string(value[0]) +
            ",\"start_kind\":" + quote(start);
        switch (record.kind) {
        case LivenessKind::Anchor:
        case LivenessKind::OwnedOperation:
            detail += entity(record.kind == LivenessKind::Anchor ? "value" : "operation", value[1], value[2]);
            if (record.kind == LivenessKind::OwnedOperation)
                detail += ",\"owner_count\":" + std::to_string(value[3]);
            break;
        case LivenessKind::BoundaryUse:
            detail += entity("operation", value[4], value[5]) +
                ",\"boundary\":{\"source\":" + std::to_string(value[0]) +
                ",\"target\":" + std::to_string(value[1]) + ",\"value\":" + std::to_string(value[2]) +
                ",\"value_generation\":" + std::to_string(value[3]) + ",\"user\":" + std::to_string(value[4]) +
                ",\"user_generation\":" + std::to_string(value[5]) + ",\"operand_index\":" +
                std::to_string(value[6]) + ",\"kind\":" + quote(text()) + '}';
            break;
        case LivenessKind::ZeroWidthBinding: {
            const auto& binding = livenessBindings.at(value[1]);
            detail += ",\"binding\":{\"role\":" + quote(toString(binding.role)) +
                ",\"source_width\":" + std::to_string(binding.sourceWidth) + ",\"shape\":" +
                integers(binding.shape) + ",\"shape_field_depths\":" + integers(binding.shapeFieldDepths) +
                ",\"projection\":" + integers(binding.projection) + '}';
            break;
        }
        case LivenessKind::Unresolved: break;
        default: throw std::logic_error("invalid pending liveness record kind");
        }
        return {"start", detail + '}'};
    }
    std::span<const SemanticId> decisionBlockerSpan(const Decision& decision) const {
        if (decision.blockerCount <= 1) return {};
        return std::span<const SemanticId>(decisionBlockers).subspan(
            static_cast<std::size_t>(decision.blockersData), decision.blockerCount);
    }
    const PublicNode& cachedNodeAt(SemanticId id) const {
        if (!hasCachedNode(id)) throw std::out_of_range("public SemanticNode is absent from cache");
        return *nodes[id];
    }
    std::string headerJson() const {
        return "{\"schema\":\"semantic-node-exchange.v1\",\"engine\":\"grh\",\"run_id\":" +
            quote(options.runId) + ",\"graph_id\":" + quote(std::to_string(graph.id().index)) +
            ",\"exchange_session_id\":" + quote(options.sessionId) + ",\"root_name\":" + quote(rootName) +
            ",\"pass\":" + quote(options.pass) +
            (options.passInstance.empty() ? std::string{} : ",\"pass_instance\":" + quote(options.passInstance)) +
            ",\"mode\":\"trace\",\"before_snapshot_id\":" + quote(beforeSnapshot) +
            ",\"after_snapshot_id\":" + quote(afterSnapshot) + ",\"input_sha256\":" +
            (options.inputSha256.empty() ? "null" : quote(options.inputSha256)) +
            (options.connectionEvidenceAtFinish ? ",\"connection_evidence\":\"postpass-native-walk\"" : std::string{}) +
            (livenessProvenanceCount ? ",\"liveness_provenance\":\"dce-causality.v1\"" : std::string{}) +
            (relocationCount ? ",\"relocation_trace\":\"hier-flatten-relocation.v1\"" : std::string{}) +
            ",\"mutation_trace\":\"operand-rewrite.v1\",\"connection_transition_trace\":\"candidate-prune.v1\"" +
            (options.connectionEvidenceAtFinish ? ",\"boundary_retirement_trace\":\"boundary-retirement.v1\","
                "\"connection_removal_trace\":\"pruned-operand-support.v2\","
                "\"connection_anchor_removal_trace\":\"dead-anchor-cone.v1\","
                "\"connection_operation_removal_trace\":\"removed-operation-path.v1\"" : std::string{}) + '}';
    }
    ~Impl() {
        if (observing) graph.setSemanticExchangeObserver(nullptr);
        nodes.clear();
        edges.clear();
        journal.clear();
        initialNodes.clear();
        initialConnections.clear();
        operationTargetVisits.clear();
        if (livenessSpool.is_open()) livenessSpool.close();
        if (relocationSpool.is_open()) relocationSpool.close();
        std::error_code ignored;
        std::filesystem::remove(spoolPath, ignored);
        std::filesystem::remove(livenessSpoolPath, ignored);
        std::filesystem::remove(relocationSpoolPath, ignored);
    }
    static void row(std::ostream& out, uint64_t sequence, uint64_t& ordinal,
                    std::string_view record, std::string_view action, std::string_view why,
                    std::string_view subject, std::string_view side, std::string_view id, std::string_view detail) {
        const auto cell = [](std::string_view value) { return value.empty() ? std::string("\\N") : tsv(value); };
        out << record << '\t' << sequence << '\t' << ordinal++ << '\t' << cell(action) << '\t' << cell(why)
            << '\t' << cell(subject) << '\t' << cell(side) << '\t' << cell(id) << '\t' << cell(detail) << '\n';
        check(out);
    }
    void checkFallbackReplacement(std::span<const SemanticId> targets, std::span<const FallbackRead> reads) const {
        const auto maximum = static_cast<std::size_t>(fallbackEntryMask) + 1;
        if (reads.size() > maximum - fallbackDependencies.size())
            throw std::length_error("SemanticNode fallback dependency index capacity exceeded");
        for (const auto target : targets)
            if (target < fallbackRevisions.size() && fallbackRevisions[target] == std::numeric_limits<uint32_t>::max())
                throw std::overflow_error("SemanticNode fallback dependency revision overflow");
    }
    void prepareFallbackReplacement(std::span<const SemanticId> targets, std::span<const FallbackRead> reads) {
        checkFallbackReplacement(targets, reads);
        SemanticId maxTarget = 0;
        for (const auto target : targets) maxTarget = std::max(maxTarget, target);
        uint32_t maxValue = 0;
        for (const auto& read : reads) {
            if (read.target > maxTarget) throw std::logic_error("fallback dependency target absent from replacement");
            maxValue = std::max(maxValue, read.value);
        }
        if (maxTarget >= fallbackRevisions.size()) fallbackRevisions.resize(static_cast<std::size_t>(maxTarget) + 1);
        if (maxValue >= fallbackHeads.size()) fallbackHeads.resize(static_cast<std::size_t>(maxValue) + 1);
        const auto wanted = fallbackDependencies.size() + reads.size();
        if (wanted > fallbackDependencies.capacity()) {
            const auto maximum = static_cast<std::size_t>(fallbackEntryMask) + 1;
            const auto grown = fallbackDependencies.size() + std::min(fallbackDependencies.size() / 2,
                                                                      maximum - fallbackDependencies.size());
            fallbackDependencies.reserve(std::max(wanted, grown));
        }
    }
    void publishFallbackReplacement(std::span<const SemanticId> targets, std::span<const FallbackRead> reads) noexcept {
        for (const auto target : targets) ++fallbackRevisions[target];
        for (const auto& read : reads) {
            auto& head = fallbackHeads[read.value];
            fallbackDependencies.push_back({read.target, fallbackRevisions[read.target], head & fallbackEntryMask});
            head = (head & fallbackNotified) | static_cast<uint32_t>(fallbackDependencies.size() - 1);
        }
    }
    void clearPreparedOperandRewrites() noexcept {
        preparedOperandOperation = {};
        preparedOperandBatch = false;
        preparedOperandWitnesses.clear();
        preparedOperandPaths.clear();
    }
    static uint32_t appendPrunedOperandPath(std::vector<PrunedOperandPathStep>& arena,
                                           std::span<const PrunedOperandPathStep> path) {
        if (path.empty()) return 0;
        if (path.size() > std::numeric_limits<uint32_t>::max() - arena.size())
            throw std::length_error("too many native pruned operand path steps");
        const auto offset = static_cast<uint32_t>(arena.size());
        arena.insert(arena.end(), path.begin(), path.end());
        return offset;
    }
    void valueDependenciesChanged(ValueId value) {
        if (options.diagnosticOperationRemovalOnly) return;
        if (!active || done) throw std::logic_error("public SemanticNode dependency change requires an active transaction");
        clearPreparedOperandRewrites();
        value.assertGraph(graph.id());
        if (value.index >= fallbackHeads.size()) return;
        const auto head = fallbackHeads[value.index];
        if (!head || (head & fallbackNotified)) return;
        notifiedFallbackValues.push_back(value.index);
        // Reused physical value indices can mark an extra old reader; they
        // cannot hide a reader of the value that is changing now.
        for (auto index = head; index; index = fallbackDependencies[index].next) {
            const auto& dependency = fallbackDependencies[index];
            if (dependency.revision == fallbackRevisions[dependency.target]) touch(dependency.target, false);
        }
        fallbackHeads[value.index] |= fallbackNotified;
    }
    void ensureDerivedIndexes() {
        if (!derivedIndexDirty && !deferredFallbackTargets) return;
        // A failed reconstruction cannot publish a success footer. This runs
        // before begin() activates the next transaction and mutates the graph.
        publicationFailed = true;
        IncomingIndex nextIncoming;
        ConsumerIndex nextConsumers;
        if (derivedIndexDirty) {
            nextIncoming.reserve(incoming.size());
            nextConsumers.reserve(consumers.size());
            for (const auto& [edge, id] : edges) {
                (void)id;
                nextIncoming[edge->target].push_back(*edge);
                if (edge->source) ++nextConsumers[*edge->source][edge->target];
                for (const auto source : edge->candidates) ++nextConsumers[source][edge->target];
            }
            for (auto& [target, bucket] : nextIncoming) {
                (void)target;
                std::sort(bucket.begin(), bucket.end());
            }
        }
        std::vector<FallbackRead> fallbackReads;
        if (deferredFallbackTargets) {
            std::vector<SemanticId> liveTargets;
            liveTargets.reserve(deferredFallbackTargets->size());
            const auto* tree = graph.semanticTree();
            for (const auto target : *deferredFallbackTargets)
                if (tree->contains(target)) liveTargets.push_back(target);
            // An empty target span means the whole graph to the native walker.
            if (!liveTargets.empty())
                (void)semanticConnectionsImpl(graph, liveTargets, connectionWorkspace, 0, false, &fallbackReads);
            // Deleted targets also advance their revision, retiring old reads.
            prepareFallbackReplacement(*deferredFallbackTargets, fallbackReads);
        }
        if (derivedIndexDirty) {
            incoming.swap(nextIncoming);
            consumers.swap(nextConsumers);
            derivedIndexDirty = false;
        }
        if (deferredFallbackTargets) {
            publishFallbackReplacement(*deferredFallbackTargets, fallbackReads);
            deferredFallbackTargets.reset();
        }
        publicationFailed = false;
    }
    uint64_t addEdge(const SemanticConnection& edge, bool indexIncoming = true, bool indexConsumers = true) {
        const auto entry = edges.emplace(&edge, nextConnection++).first;
        if (indexIncoming) incoming[edge.target].push_back(edge);
        if (indexConsumers) {
            if (edge.source) ++consumers[*edge.source][edge.target];
            for (const auto id : edge.candidates) ++consumers[id][edge.target];
        }
        return entry->second;
    }
    uint64_t eraseEdge(const SemanticConnection& edge, bool indexConsumers = true) {
        const auto foundEdge = edges.find(&edge);
        if (foundEdge == edges.end()) throw std::out_of_range("public SemanticNode connection is absent from cache");
        const auto id = foundEdge->second;
        edges.erase(foundEdge);
        if (!indexConsumers) return id;
        const auto removeConsumer = [&](SemanticId source) {
            auto& targets = consumers.at(source);
            const auto found = targets.find(edge.target);
            if (--found->second == 0) targets.erase(found);
            if (targets.empty()) consumers.erase(source);
        };
        if (edge.source) removeConsumer(*edge.source);
        for (const auto id : edge.candidates) removeConsumer(id);
        return id;
    }
    void writeInventory(std::string_view prefix, const ConnectionMap& connections, std::string_view snapshotId,
                        std::string_view stage, std::string_view coverage) {
        const auto nodePath = options.directory / (std::string(prefix) + "nodes.tsv");
        const auto edgePath = options.directory / (std::string(prefix) + "connections.tsv");
        const auto pendingNodes = options.directory / ("." + std::string(prefix) + "nodes.pending");
        const auto pendingEdges = options.directory / ("." + std::string(prefix) + "connections.pending");
        try {
            std::ofstream nodeOut(pendingNodes), edgeOut(pendingEdges);
            check(nodeOut); check(edgeOut);
            nodeOut << "#meta\t" << snapshotMetadata(graph, options.runId, options.sessionId, snapshotId, stage, "nodes") << '\n' << nodeHeader;
            edgeOut << "#meta\t" << snapshotMetadata(graph, options.runId, options.sessionId, snapshotId, stage, "connections") << '\n' << connectionHeader;
            for (const auto* node : nodes) if (node) writeNode(nodeOut, *node);
            std::vector<std::pair<uint64_t, const SemanticConnection*>> ordered;
            ordered.reserve(connections.size());
            for (const auto& [edge, id] : connections) ordered.emplace_back(id, edge);
            std::sort(ordered.begin(), ordered.end(), [](const auto& left, const auto& right) {
                return left.first < right.first;
            });
            for (const auto& [id, edge] : ordered) writeConnection(edgeOut, id, *edge);
            nodeOut << "#footer\t{\"complete\":true,\"rowCount\":" << cachedNodeCount << ",\"nodeInventoryComplete\":true}\n";
            edgeOut << "#footer\t{\"complete\":true,\"rowCount\":" << connections.size() << ",\"connectionCoverage\":" << coverage << "}\n";
            nodeOut.flush(); edgeOut.flush(); check(nodeOut); check(edgeOut);
            nodeOut.close(); edgeOut.close(); check(nodeOut); check(edgeOut);
            std::filesystem::rename(pendingNodes, nodePath);
            std::filesystem::rename(pendingEdges, edgePath);
        } catch (...) {
            std::error_code ignored;
            std::filesystem::remove(pendingNodes, ignored);
            std::filesystem::remove(pendingEdges, ignored);
            throw;
        }
    }
    void touch(SemanticId id, bool force) {
        if (options.diagnosticOperationRemovalOnly) return;
        if (!active || done) throw std::logic_error("public SemanticNode change requires an active transaction");
        clearPreparedOperandRewrites();
        if (!id) return;
        if (id >= nodeFlags.size() || !(nodeFlags[id] & (nodeLive | nodeDirty)))
            throw std::logic_error("unrecorded public SemanticNode identity");
        auto& flags = nodeFlags[id];
        if (!(flags & nodeDirty)) {
            pendingIds.push_back(id);
            flags |= nodeDirty;
        }
        if (force) flags |= nodeForced;
    }
    void operationRemovalPreparing(OperationId operation, std::span<const SemanticId> owners) {
        if (!active || done || !operation || operation.graph != graph.id())
            throw std::logic_error("operation removal preparation requires an active transaction");
        if (!options.diagnosticOperationRemovalOnly) clearPreparedOperandRewrites();
        (void)owners;
    }
    void operationRemoved(OperationId operation, std::span<const SemanticId> owners) {
        if (!active || done || !operation || operation.graph != graph.id())
            throw std::logic_error("operation removal evidence requires an active public SemanticNode transaction");
        constexpr SemanticId diagnosticTargets[] = {5650183, 7713035};
        const bool diagnosticTargetOwner = std::any_of(owners.begin(), owners.end(), [&](SemanticId owner) {
                return std::find(std::begin(diagnosticTargets), std::end(diagnosticTargets), owner) !=
                    std::end(diagnosticTargets);
            });
        const bool diagnosticWatched = std::find(diagnosticWatchedOperations.begin(),
            diagnosticWatchedOperations.end(), operation) != diagnosticWatchedOperations.end();
        if (deadAnchorDiagnosticEnabled() && (diagnosticTargetOwner || diagnosticWatched)) {
            writeDeadAnchorDiagnostic("{\"record\":\"operation_removed\",\"operation_id\":" +
                std::to_string(operation.index) + ",\"operation_generation\":" +
                std::to_string(operation.generation) + ",\"owner_node_ids\":" + integers(owners) +
                ",\"target_owner_match\":" + (diagnosticTargetOwner ? "true" : "false") +
                ",\"canonical_path_match\":" + (diagnosticWatched ? "true" : "false") + '}');
        }
        if (options.diagnosticOperationRemovalOnly) return;
        const auto operationKey = (static_cast<uint64_t>(operation.generation) << 32) | operation.index;
        if (const auto prepared = preparedOperationPathsByOperation.find(operationKey);
            prepared != preparedOperationPathsByOperation.end()) {
            for (const auto index : prepared->second)
                pendingOperationPathRemovals.push_back(std::move(preparedOperationPathRemovals[index]));
            preparedOperationPathsByOperation.erase(prepared);
        }
        if (const auto prepared = preparedAnchorsByOperation.find(operation.index);
            prepared != preparedAnchorsByOperation.end()) {
            for (const auto index : prepared->second) {
                const auto& anchor = preparedAnchorRemovals[index];
                const auto& removal = anchor.removal;
                if (removal.operation != operation) continue;
                anchorRemovals.push_back(removal);
                const auto removalId = static_cast<uint64_t>(anchorRemovals.size());
                for (std::size_t ordinal = anchor.firstWitness;
                     ordinal < static_cast<std::size_t>(anchor.firstWitness) + anchor.witnessCount; ++ordinal) {
                    auto fact = preparedDeadAnchorBoundaries[ordinal];
                    fact.mutation = removalId;
                    const auto path = std::span<const PrunedOperandPathStep>(preparedDeadAnchorPaths).subspan(
                        fact.pathOffset, fact.pathCount);
                    fact.pathOffset = appendPrunedOperandPath(pendingDeadAnchorPaths, path);
                    pendingDeadAnchorBoundaries.push_back(fact);
                }
            }
            preparedAnchorsByOperation.erase(prepared);
        }
        for (const auto id : owners) {
            // The operation-removal decision describes an owner in the
            // before snapshot. A Node introduced by this pass has no such row.
            if (id >= initialNodeCapacity && id < nodeFlags.size() &&
                (nodeFlags[id] & (nodeLive | nodeDirty))) continue;
            if (id >= initialNodeCapacity || !hasCachedNode(id))
                throw std::logic_error("removed operation owner is outside the initial SemanticNode inventory");
            if (operationRemovalEpochs[id] != operationRemovalEpoch) {
                operationRemovalUndo.push_back({id, operationRemovals[id]});
                operationRemovalEpochs[id] = operationRemovalEpoch;
            }
            auto& summary = operationRemovals[id];
            if (summary.count == std::numeric_limits<uint32_t>::max())
                throw std::length_error("too many removed operations for one public SemanticNode");
            if (summary.count == 0) summary.first = operation.index;
            summary.last = operation.index;
            ++summary.count;
            summary.hash ^= operation.index;
            summary.hash *= 1099511628211ULL;
        }
    }
    void clearPreparedOperationRemovals() noexcept {
        preparedAnchorRemovals.clear();
        preparedDeadAnchorBoundaries.clear();
        preparedDeadAnchorPaths.clear();
        preparedAnchorsByOperation.clear();
        preparedOperationPathRemovals.clear();
        preparedOperationPathsByOperation.clear();
    }
    void prepareOperationRemovals(std::span<const OperationId> operations,
                                  std::span<const SemanticId> retiredNodes) {
        if (options.diagnosticOperationRemovalOnly) return;
        if (!active || done) throw std::logic_error("operation removal preparation requires an active SemanticNode transaction");
        clearPreparedOperationRemovals();
        if (!options.connectionEvidenceAtFinish) return;
        std::vector<SemanticId> retired(retiredNodes.begin(), retiredNodes.end()), targets;
        std::sort(retired.begin(), retired.end());
        slang::flat_hash_map<uint64_t, uint32_t, std::hash<uint64_t>> anchors;
        const auto anchorKey = [](SemanticId target, uint32_t value) {
            return (static_cast<uint64_t>(target) << 32) | value;
        };
        for (const auto operation : operations) {
            operation.assertGraph(graph.id());
            for (const auto value : graph.opResults(operation)) {
                if (graph.valueDef(value) != operation) continue;
                for (const auto target : graph.valueSemanticIds(value)) {
                    if (!target || target >= initialNodeCapacity || !hasCachedNode(target) ||
                        std::binary_search(retired.begin(), retired.end(), target)) continue;
                    if (preparedAnchorRemovals.size() >= std::numeric_limits<uint32_t>::max())
                        throw std::length_error("too many prepared native anchor removals");
                    const auto index = static_cast<uint32_t>(preparedAnchorRemovals.size());
                    if (!anchors.emplace(anchorKey(target, value.index), index).second) continue;
                    preparedAnchorRemovals.push_back({{target, operation, value, decisionPass}, 0, 0});
                    targets.push_back(target);
                }
            }
        }
        const auto operationLess = [](const OperationId& left, const OperationId& right) {
            return std::tie(left.index, left.generation) < std::tie(right.index, right.generation);
        };
        std::vector<OperationId> removedOperations(operations.begin(), operations.end());
        std::sort(removedOperations.begin(), removedOperations.end(), operationLess);
        removedOperations.erase(std::unique(removedOperations.begin(), removedOperations.end()), removedOperations.end());
        auto anchorTargets = targets;
        std::sort(anchorTargets.begin(), anchorTargets.end());
        anchorTargets.erase(std::unique(anchorTargets.begin(), anchorTargets.end()), anchorTargets.end());
        std::vector<SemanticId> pathTargets;
        auto removed = removedOperations.begin();
        for (const auto& visit : operationTargetVisits) {
            while (removed != removedOperations.end() && removed->index < visit.operation)
                ++removed;
            if (removed == removedOperations.end()) break;
            if (removed->index == visit.operation) pathTargets.push_back(visit.target);
        }
        std::sort(pathTargets.begin(), pathTargets.end());
        pathTargets.erase(std::unique(pathTargets.begin(), pathTargets.end()), pathTargets.end());
        targets.insert(targets.end(), pathTargets.begin(), pathTargets.end());
        std::sort(targets.begin(), targets.end());
        targets.erase(std::unique(targets.begin(), targets.end()), targets.end());
        if (targets.empty()) return;
        std::vector<ConnectionEvidenceRequest> requests;
        for (const auto target : targets) {
            const bool operationPathOnly = std::binary_search(pathTargets.begin(), pathTargets.end(), target) &&
                !std::binary_search(anchorTargets.begin(), anchorTargets.end(), target);
            if (const auto found = incoming.find(target); found != incoming.end())
                for (const auto& edge : found->second) {
                    if (edge.kind != "dependency") continue;
                    if (operationPathOnly &&
                        (std::binary_search(retired.begin(), retired.end(), edge.target) ||
                         (edge.source && std::binary_search(retired.begin(), retired.end(), *edge.source)) ||
                         (!edge.source && (edge.candidates.empty() ||
                            std::any_of(edge.candidates.begin(), edge.candidates.end(), [&](SemanticId source) {
                                return std::binary_search(retired.begin(), retired.end(), source);
                            }))))) continue;
                    const auto cached = edges.find(&edge);
                    if (cached != edges.end() && cached->second <= beforeEdges)
                        requests.push_back({edge, cached->second});
                }
        }
        if (requests.empty()) return;
        std::sort(requests.begin(), requests.end(), [](const auto& left, const auto& right) {
            return left.connection < right.connection;
        });
        std::vector<ConnectionEvidence> witnesses;
        const bool reportRewalk = exchangeProgressEnabled();
        const auto rewalkStart = reportRewalk ? std::chrono::steady_clock::now() :
            std::chrono::steady_clock::time_point{};
        (void)semanticConnectionsImpl(graph, targets, connectionWorkspace, 0, false, nullptr, requests, &witnesses);
        if (reportRewalk) {
            const auto rewalkSeconds = std::chrono::duration<double>(
                std::chrono::steady_clock::now() - rewalkStart).count();
            writeExchangeProgress("semantic-exchange:operation-removal-rewalk; operations=" +
                std::to_string(removedOperations.size()) + "; path-targets=" + std::to_string(pathTargets.size()) +
                "; targets=" + std::to_string(targets.size()) + "; requests=" + std::to_string(requests.size()) +
                "; witnesses=" + std::to_string(witnesses.size()) +
                "; operation-target-visits=" + std::to_string(operationTargetVisits.size()) +
                "; operation-target-visit-capacity-bytes=" +
                    std::to_string(operationTargetVisits.capacity() * sizeof(OperationTargetVisit)) +
                "; elapsed-s=" + std::to_string(rewalkSeconds));
        }
        slang::flat_hash_set<uint64_t, std::hash<uint64_t>> removedOperationKeys;
        removedOperationKeys.reserve(removedOperations.size());
        for (const auto operation : removedOperations)
            removedOperationKeys.insert((static_cast<uint64_t>(operation.generation) << 32) | operation.index);
        for (const auto& witness : witnesses) {
            const bool boundary = witness.kind == static_cast<uint8_t>(ConnectionCauseKind::boundaryUse);
            const bool fallback = witness.kind == static_cast<uint8_t>(ConnectionCauseKind::fallbackOwner);
            if ((!boundary && !fallback) || !witness.connectionId || !witness.supportingNode ||
                witness.supportingNode >= initialNodeCapacity || !witness.connectionTarget ||
                witness.path.empty() ||
                (boundary && (witness.referenceTarget != witness.connectionTarget ||
                    (witness.boundaryKind != "data" && witness.boundaryKind != "clock" &&
                     witness.boundaryKind != "reset" && witness.boundaryKind != "predicate")))) continue;
            const auto& terminal = witness.path.back();
            if (terminal.value != witness.value || terminal.valueGeneration != witness.valueGeneration ||
                terminal.user != witness.operation || terminal.userGeneration != witness.operationGeneration ||
                terminal.operand != witness.operand || !witness.operation ||
                witness.operand >= graph.opOperands(OperationId{witness.operation, witness.operationGeneration, graph.id()}).size() ||
                graph.opOperands(OperationId{witness.operation, witness.operationGeneration, graph.id()})[witness.operand] !=
                    ValueId{witness.value, witness.valueGeneration, graph.id()}) continue;
            bool validPath = true;
            OperationId removedOperation;
            for (std::size_t index = 0; index < witness.path.size(); ++index) {
                const auto& step = witness.path[index];
                if (step.user) {
                    const OperationId user{step.user, step.userGeneration, graph.id()};
                    const auto operands = graph.opOperands(user);
                    if (step.operand >= operands.size() ||
                        operands[step.operand] != ValueId{step.value, step.valueGeneration, graph.id()}) {
                        validPath = false;
                        break;
                    }
                    const auto key = (static_cast<uint64_t>(user.generation) << 32) | user.index;
                    if (!removedOperation && removedOperationKeys.contains(key)) removedOperation = user;
                } else if (step.operand != std::numeric_limits<uint32_t>::max()) {
                    validPath = false;
                    break;
                }
                if (index + 1 == witness.path.size()) continue;
                const auto& next = witness.path[index + 1];
                const ValueId value{step.value, step.valueGeneration, graph.id()};
                const OperationId definition{next.user, next.userGeneration, graph.id()};
                if (!definition || graph.valueDef(value) != definition) {
                    validPath = false;
                    break;
                }
            }
            if (!validPath || !removedOperation) continue;
            if (preparedOperationPathRemovals.size() >= std::numeric_limits<uint32_t>::max())
                throw std::length_error("too many prepared native operation-path witnesses");
            const auto index = static_cast<uint32_t>(preparedOperationPathRemovals.size());
            const auto key = (static_cast<uint64_t>(removedOperation.generation) << 32) | removedOperation.index;
            preparedOperationPathRemovals.push_back({removedOperation, witness});
            preparedOperationPathsByOperation[key].push_back(index);
        }
        std::vector<PrunedOperandPathStep> path;
        for (const auto& witness : witnesses) {
            const bool boundary = witness.kind == static_cast<uint8_t>(ConnectionCauseKind::boundaryUse);
            const bool fallback = witness.kind == static_cast<uint8_t>(ConnectionCauseKind::fallbackOwner);
            if ((!boundary && !fallback) || witness.path.size() < 2 || !witness.supportingNode ||
                witness.supportingNode >= initialNodeCapacity || witness.path.front().user ||
                (boundary && (witness.referenceTarget != witness.connectionTarget ||
                    (witness.boundaryKind != "data" && witness.boundaryKind != "clock" &&
                     witness.boundaryKind != "reset" && witness.boundaryKind != "predicate")))) continue;
            const auto anchor = anchors.find(anchorKey(witness.connectionTarget, witness.path.front().value));
            if (anchor == anchors.end()) continue;
            const auto& removal = preparedAnchorRemovals[anchor->second].removal;
            if (witness.path.front().valueGeneration != removal.value.generation) continue;
            const auto& terminal = witness.path.back();
            if (terminal.value != witness.value || terminal.valueGeneration != witness.valueGeneration ||
                terminal.user != witness.operation || terminal.userGeneration != witness.operationGeneration ||
                terminal.operand != witness.operand) continue;
            path.clear();
            bool validPath = true;
            for (auto position = witness.path.begin(); position + 1 != witness.path.end(); ++position) {
                const auto next = position + 1;
                const ValueId value{position->value, position->valueGeneration, graph.id()};
                const OperationId definition{next->user, next->userGeneration, graph.id()};
                if (!definition || graph.valueDef(value) != definition ||
                    next->operand >= graph.opOperands(definition).size() ||
                    graph.opOperands(definition)[next->operand] != ValueId{next->value, next->valueGeneration, graph.id()}) {
                    validPath = false;
                    break;
                }
                path.push_back({position->value, position->valueGeneration, next->user, next->userGeneration,
                    next->operand, next->value, next->valueGeneration});
            }
            if (!validPath || path.front().definition != removal.operation.index ||
                path.front().definitionGeneration != removal.operation.generation) continue;
            const PrunedOperandSupport support{witness.kind, boundary ? internDecisionText(witness.boundaryKind) : 0,
                witness.referenceTarget, witness.referenceOperation, witness.referenceOperationGeneration,
                witness.referenceOperand, witness.valueDefinition, witness.valueDefinitionGeneration};
            const auto offset = appendPrunedOperandPath(preparedDeadAnchorPaths, path);
            preparedDeadAnchorBoundaries.push_back({witness.connectionId, static_cast<uint64_t>(anchor->second) + 1,
                witness.supportingNode, witness.connectionTarget, 0, support, offset, static_cast<uint32_t>(path.size())});
        }
        std::sort(preparedDeadAnchorBoundaries.begin(), preparedDeadAnchorBoundaries.end(),
            [](const auto& left, const auto& right) { return left.mutation < right.mutation; });
        for (std::size_t index = 0; index < preparedDeadAnchorBoundaries.size(); ++index) {
            if (index > std::numeric_limits<uint32_t>::max())
                throw std::length_error("too many prepared native anchor witnesses");
            const auto anchor = static_cast<uint32_t>(preparedDeadAnchorBoundaries[index].mutation - 1);
            auto& prepared = preparedAnchorRemovals[anchor];
            if (!prepared.witnessCount) {
                prepared.firstWitness = static_cast<uint32_t>(index);
                preparedAnchorsByOperation[prepared.removal.operation.index].push_back(anchor);
            }
            ++prepared.witnessCount;
        }
    }
    bool cachedDependencyUsesSource(SemanticId source, SemanticId target) const {
        const auto found = incoming.find(target);
        if (found == incoming.end()) return false;
        return std::any_of(found->second.begin(), found->second.end(), [&](const auto& edge) {
            return edge.kind == "dependency" && (edge.source == source ||
                std::binary_search(edge.candidates.begin(), edge.candidates.end(), source));
        });
    }
    void nodeBoundaryRetiring(const SemanticBoundaryUse& use) {
        if (options.diagnosticOperationRemovalOnly) return;
        clearPreparedOperandRewrites();
        if (!options.connectionEvidenceAtFinish) return;
        if (!active || done) throw std::logic_error("boundary retirement requires an active SemanticNode transaction");
        constexpr auto noSlot = std::numeric_limits<uint32_t>::max();
        if (!use.value || use.source >= initialNodeCapacity || use.target >= initialNodeCapacity ||
            publicKind(use.kind) != "dependency" ||
            (use.user && use.operandIndex == noSlot && use.user == graph.valueDef(use.value)) ||
            !cachedDependencyUsesSource(use.source, use.target)) return;
        retiredBoundaries.push_back({use.source, use.target, use.value, use.user, use.operandIndex,
                                     internDecisionText(use.kind), sequence + 1});
    }
    void nodeAnchorRetiring(SemanticId source, ValueId value) {
        if (options.diagnosticOperationRemovalOnly) return;
        clearPreparedOperandRewrites();
        if (!options.connectionEvidenceAtFinish) return;
        if (!active || done) throw std::logic_error("anchor retirement requires an active SemanticNode transaction");
        if (source >= initialNodeCapacity || value.index >= fallbackHeads.size()) return;
        const auto references = graph.semanticBoundaryUses();
        for (auto index = fallbackHeads[value.index] & fallbackEntryMask; index;
             index = fallbackDependencies[index].next) {
            const auto& read = fallbackDependencies[index];
            if (read.target >= initialNodeCapacity || read.revision != fallbackRevisions[read.target] ||
                !cachedDependencyUsesSource(source, read.target)) continue;
            // A named/native reference takes precedence over the owner
            // fallback. Do not claim its removal from an anchor fact.
            const auto targetReferences = graph.semanticBoundaryUseIndicesForNode(read.target);
            if (std::any_of(targetReferences.begin(), targetReferences.end(), [&](auto reference) {
                    return references[reference].value == value;
                })) continue;
            retiredBoundaries.push_back({source, read.target, value, {}, std::numeric_limits<uint32_t>::max(),
                                         internDecisionText("value_owner"), sequence + 1});
        }
    }
    void prepareOperandRewrites(OperationId operation, bool batch = true) {
        if (options.diagnosticOperationRemovalOnly) return;
        if (!active || done || !operation || operation.graph != graph.id())
            throw std::logic_error("operand rewrite preparation requires an active SemanticNode transaction");
        clearPreparedOperandRewrites();
        preparedOperandOperation = operation;
        preparedOperandBatch = batch;
        if (!options.connectionEvidenceAtFinish) return;
        const auto operands = graph.opOperands(operation);
        const auto currentOwners = graph.opSemanticIds(operation);
        std::vector<SemanticId> owners(currentOwners.begin(), currentOwners.end());
        std::sort(owners.begin(), owners.end());
        std::vector<SemanticId> targets;
        const auto* tree = graph.semanticTree();
        for (const auto owner : owners)
            if (owner && owner < initialNodeCapacity && hasCachedNode(owner) && tree->contains(owner))
                targets.push_back(owner);
        std::sort(targets.begin(), targets.end());
        targets.erase(std::unique(targets.begin(), targets.end()), targets.end());
        if (targets.empty()) return;
        std::vector<ConnectionEvidenceRequest> requests;
        for (const auto target : targets) {
            const auto found = incoming.find(target);
            if (found == incoming.end()) continue;
            for (const auto& edge : found->second) {
                if (edge.kind != "dependency") continue;
                const auto cached = edges.find(&edge);
                if (cached != edges.end() && cached->second <= beforeEdges)
                    requests.push_back({edge, cached->second});
            }
        }
        if (requests.empty()) return;
        std::sort(requests.begin(), requests.end(), [](const auto& left, const auto& right) {
            return left.connection < right.connection;
        });
        std::vector<ConnectionEvidence> witnesses;
        // Request exact old keys from the native walker. Membership in an
        // incoming source set does not prove which use emitted that edge.
        (void)semanticConnectionsImpl(graph, targets, connectionWorkspace, 0, false, nullptr,
                                      requests, &witnesses);
        std::vector<PrunedOperandPathStep> path;
        for (const auto& witness : witnesses) {
            const bool boundary = witness.kind == static_cast<uint8_t>(ConnectionCauseKind::boundaryUse);
            const bool fallback = witness.kind == static_cast<uint8_t>(ConnectionCauseKind::fallbackOwner);
            if ((!boundary && !fallback) ||
                witness.path.empty() ||
                !witness.supportingNode || !witness.connectionTarget ||
                witness.supportingNode >= initialNodeCapacity || witness.connectionTarget >= initialNodeCapacity ||
                !std::binary_search(owners.begin(), owners.end(), witness.connectionTarget)) continue;
            if (boundary && (witness.referenceTarget != witness.connectionTarget ||
                (witness.boundaryKind != "data" && witness.boundaryKind != "clock" &&
                 witness.boundaryKind != "reset" && witness.boundaryKind != "predicate"))) continue;
            const PrunedOperandSupport support{witness.kind,
                boundary ? internDecisionText(witness.boundaryKind) : 0, witness.referenceTarget,
                witness.referenceOperation, witness.referenceOperationGeneration, witness.referenceOperand,
                witness.valueDefinition, witness.valueDefinitionGeneration};
            const auto& terminal = witness.path.back();
            if (terminal.value != witness.value || terminal.valueGeneration != witness.valueGeneration ||
                terminal.user != witness.operation || terminal.userGeneration != witness.operationGeneration ||
                terminal.operand != witness.operand) continue;
            for (auto start = witness.path.begin(); start != witness.path.end(); ++start) {
                if (start->user != operation.index || start->userGeneration != operation.generation ||
                    start->operand >= operands.size() || operands[start->operand].index != start->value ||
                    operands[start->operand].generation != start->valueGeneration) continue;
                path.clear();
                bool validPath = true;
                for (auto position = start; position + 1 != witness.path.end(); ++position) {
                    const auto next = position + 1;
                    const ValueId value{position->value, position->valueGeneration, graph.id()};
                    const OperationId definition{next->user, next->userGeneration, graph.id()};
                    if (!definition || graph.valueDef(value) != definition ||
                        next->operand >= graph.opOperands(definition).size() ||
                        graph.opOperands(definition)[next->operand] !=
                            ValueId{next->value, next->valueGeneration, graph.id()}) {
                        validPath = false;
                        break;
                    }
                    path.push_back({position->value, position->valueGeneration, next->user, next->userGeneration,
                        next->operand, next->value, next->valueGeneration});
                }
                if (!validPath) continue;
                const auto offset = appendPrunedOperandPath(preparedOperandPaths, path);
                preparedOperandWitnesses.push_back({witness.connectionId, start->value, start->valueGeneration,
                    start->operand, witness.supportingNode, witness.connectionTarget, support,
                    offset, static_cast<uint32_t>(path.size())});
            }
        }
        const auto pathOf = [&](const auto& witness) {
            return std::span<const PrunedOperandPathStep>(preparedOperandPaths).subspan(witness.pathOffset, witness.pathCount);
        };
        std::sort(preparedOperandWitnesses.begin(), preparedOperandWitnesses.end(), [&](const auto& left, const auto& right) {
            if (left < right) return true;
            if (right < left) return false;
            const auto a = pathOf(left), b = pathOf(right);
            return std::lexicographical_compare(a.begin(), a.end(), b.begin(), b.end());
        });
        preparedOperandWitnesses.erase(std::unique(preparedOperandWitnesses.begin(), preparedOperandWitnesses.end(),
            [&](const auto& left, const auto& right) {
                const auto a = pathOf(left), b = pathOf(right);
                return !(left < right) && !(right < left) && std::equal(a.begin(), a.end(), b.begin(), b.end());
            }), preparedOperandWitnesses.end());
    }
    void operandRewritten(OperationId operation, uint32_t beforeSlot, ValueId beforeValue, uint32_t afterSlot,
                          ValueId afterValue, std::string_view reason) {
        if (options.diagnosticOperationRemovalOnly) return;
        constexpr auto noSlot = std::numeric_limits<uint32_t>::max();
        if (!active || done || !operation || operation.graph != graph.id() || reason.empty() ||
            (beforeSlot == noSlot) != !beforeValue.valid() ||
            (afterSlot == noSlot) != !afterValue.valid() ||
            (beforeSlot == noSlot && afterSlot == noSlot))
            throw std::logic_error("invalid public DCE operand rewrite evidence");
        if (beforeValue) beforeValue.assertGraph(graph.id());
        if (afterValue) afterValue.assertGraph(graph.id());
        if (preparedOperandOperation != operation) clearPreparedOperandRewrites();
        const uint64_t operationKey = (static_cast<uint64_t>(operation.generation) << 32) | operation.index;
        auto ownerSet = operandOwnerSetByOperation.find(operationKey);
        if (ownerSet == operandOwnerSetByOperation.end()) {
            if (operandMutationOwnerSets.size() >= std::numeric_limits<uint32_t>::max())
                throw std::length_error("too many public DCE operand owner sets");
            const auto owners = graph.opSemanticIds(operation);
            std::vector<SemanticId> ownerIds(owners.begin(), owners.end());
            std::sort(ownerIds.begin(), ownerIds.end());
            ownerIds.erase(std::unique(ownerIds.begin(), ownerIds.end()), ownerIds.end());
            for (const auto owner : ownerIds)
                if (!hasCachedNode(owner)) throw std::logic_error("operand rewrite owner is outside the before inventory");
            const auto setId = static_cast<uint32_t>(operandMutationOwnerSets.size() + 1);
            const auto offset = operandMutationOwnerIds.size();
            operandMutationOwnerIds.insert(operandMutationOwnerIds.end(), ownerIds.begin(), ownerIds.end());
            operandMutationOwnerSets.push_back({offset, static_cast<uint32_t>(ownerIds.size())});
            ownerSet = operandOwnerSetByOperation.emplace(operationKey, setId).first;
        }
        if (operandMutations.size() >= std::numeric_limits<uint64_t>::max())
            throw std::length_error("too many public DCE operand rewrite records");
        const auto reasonId = internDecisionText(reason);
        operandMutations.push_back({static_cast<uint64_t>(operandMutations.size()) + 1, operation,
                                    beforeSlot, beforeValue, afterSlot, afterValue,
                                    ownerSet->second - 1, reasonId});
        if (!options.connectionEvidenceAtFinish || beforeSlot == noSlot || beforeValue == afterValue ||
            (reason != "array_update_group_pruning" && reason != "undemanded_operand_defined_zero")) return;
        const auto operands = graph.opOperands(operation);
        if (beforeSlot >= operands.size() || operands[beforeSlot] != beforeValue) return;
        if (preparedOperandOperation != operation) prepareOperandRewrites(operation, false);
        const auto& mutationOwners = operandMutationOwnerSets[operandMutations.back().ownerSet];
        const auto owners = std::span<const SemanticId>(operandMutationOwnerIds).subspan(
            mutationOwners.offset, mutationOwners.count);
        const auto key = std::tuple(beforeSlot, beforeValue.index, beforeValue.generation);
        auto witness = std::lower_bound(preparedOperandWitnesses.begin(), preparedOperandWitnesses.end(), key,
            [](const auto& item, const auto& use) {
                return std::tie(item.operand, item.value, item.valueGeneration) < use;
            });
        for (; witness != preparedOperandWitnesses.end() &&
               std::tie(witness->operand, witness->value, witness->valueGeneration) == key; ++witness) {
            if (std::binary_search(owners.begin(), owners.end(), witness->target)) {
                const auto path = std::span<const PrunedOperandPathStep>(preparedOperandPaths).subspan(
                    witness->pathOffset, witness->pathCount);
                const auto offset = appendPrunedOperandPath(pendingPrunedOperandPaths, path);
                pendingPrunedOperandBoundaries.push_back({witness->connection, operandMutations.back().id,
                    witness->source, witness->target, 0, witness->support, offset, witness->pathCount});
            }
        }
        if (!preparedOperandBatch) clearPreparedOperandRewrites();
    }
    void commit(bool finalDerived = false) {
        if (!active || done || publicationFailed) throw std::logic_error("public SemanticNode commit requires an active transaction");
        if (options.diagnosticOperationRemovalOnly) {
            active = false;
            pass.clear();
            reason.clear();
            return;
        }
        clearPreparedOperandRewrites();
        clearPreparedOperationRemovals();
        // Cache publication and native evidence are one commit. Any failure
        // must prevent a later finish() from publishing a success footer.
        publicationFailed = true;
        const bool progress = exchangeProgressEnabled();
        const auto report = [&](std::string_view stage) {
            if (progress) writeExchangeProgress(stage);
        };
        std::sort(pendingIds.begin(), pendingIds.end());
        std::vector<SemanticId> affected;
        affected.reserve(pendingIds.size());
        std::vector<PublicNode> before, after;
        const auto* tree = graph.semanticTree();
        for (const auto id : pendingIds) {
            const auto flags = nodeFlags[id];
            const auto* old = flags & nodeLive ? &cachedNodeAt(id) : nullptr;
            affected.push_back(id);
            const bool alive = tree->contains(id);
            if (!alive) if (const auto it = consumers.find(id); it != consumers.end())
                for (const auto& [target, count] : it->second) { (void)count; affected.push_back(target); }
            if (old && alive && !(flags & nodeForced) && old->id == id && old->path.empty() &&
                tree->node(id).parent == tree->root() && old->name == tree->name(id)) continue;
            auto current = alive ? std::optional<PublicNode>(publicNode(graph, id)) : std::nullopt;
            if (old && current && !(flags & nodeForced) && *old == *current) continue;
            if (old) before.push_back(*old);
            if (current) after.push_back(std::move(*current));
        }
        report("semantic-exchange:node-delta-done");
        std::sort(affected.begin(), affected.end());
        affected.erase(std::unique(affected.begin(), affected.end()), affected.end());
        std::vector<SemanticConnection> fresh;
        std::vector<FallbackRead> capturedFallbackReads;
        // Incoming buckets own these definitions for the entire diff. Keep
        // only references, then copy the records that retire.
        std::vector<const SemanticConnection*> previous;
        std::size_t previousCount = 0;
        for (const auto target : affected)
            if (const auto found = incoming.find(target); found != incoming.end()) previousCount += found->second.size();
        previous.reserve(previousCount);
        for (const auto target : affected) {
            if (const auto found = incoming.find(target); found != incoming.end())
                for (const auto& edge : found->second) previous.push_back(&edge);
        }
        report("semantic-exchange:previous-collected");
        // Sorted unique targets concatenate their sorted incoming buckets.
        assert(std::is_sorted(previous.begin(), previous.end(), [](const auto* left, const auto* right) {
            return *left < *right;
        }));
        std::vector<SemanticId> liveTargets;
        liveTargets.reserve(affected.size());
        for (const auto target : affected) if (tree->contains(target)) liveTargets.push_back(target);
        if (progress)
            writeExchangeProgress("semantic-exchange:connections-start; pending=" + std::to_string(pendingIds.size()) +
                                  "; affected=" + std::to_string(affected.size()) +
                                  "; live=" + std::to_string(liveTargets.size()));
        if (!liveTargets.empty()) {
            auto* fallbackReads = finalDerived ? nullptr : &capturedFallbackReads;
            auto snapshot = liveTargets.size() >= (1U << 20) ?
                parallelSemanticConnections(graph, liveTargets, previousCount, fallbackReads) :
                semanticConnectionsImpl(graph, liveTargets, connectionWorkspace, previousCount, true, fallbackReads);
            fresh = std::move(snapshot.connections);
        }
        if (progress)
            writeExchangeProgress("semantic-exchange:fresh-done; fallback-reads=" + std::to_string(capturedFallbackReads.size()));
        if (!finalDerived) prepareFallbackReplacement(affected, capturedFallbackReads);
        std::vector<SemanticId> savedRecomputedTargets;
        if (finalDerived && options.validateAtFinish) savedRecomputedTargets = affected;
        std::vector<SemanticConnection> erased, created;
        erased.reserve(previous.size());
        created.reserve(fresh.size());
        auto old = previous.begin();
        auto current = fresh.begin();
        while (old != previous.end() && current != fresh.end()) {
            if (**old < *current) erased.push_back(**old++);
            else if (*current < **old) {
                if (finalDerived) created.push_back(std::move(*current++));
                else created.push_back(*current++);
            }
            else { ++old; ++current; }
        }
        for (; old != previous.end(); ++old) erased.push_back(**old);
        if (finalDerived)
            created.insert(created.end(), std::make_move_iterator(current), std::make_move_iterator(fresh.end()));
        else created.insert(created.end(), current, fresh.end());

        // Only disappearing boundaries of targets with a newly exposed
        // dependency need a causal proof. Drop unrelated mutation facts now,
        // while retaining the exact native records captured before removal.
        auto retainedBoundary = retiredBoundaries.begin() + static_cast<std::ptrdiff_t>(retiredBoundaryCheckpoint);
        for (auto boundary = retainedBoundary; boundary != retiredBoundaries.end(); ++boundary) {
            const auto first = std::lower_bound(created.begin(), created.end(), boundary->target,
                [](const auto& edge, SemanticId target) { return edge.target < target; });
            const auto last = std::upper_bound(first, created.end(), boundary->target,
                [](SemanticId target, const auto& edge) { return target < edge.target; });
            if (std::any_of(first, last, [](const auto& edge) { return edge.kind == "dependency"; }))
                *retainedBoundary++ = std::move(*boundary);
        }
        retiredBoundaries.erase(retainedBoundary, retiredBoundaries.end());

        const auto captureRemovedBoundaries = [&](std::vector<PrunedOperandBoundary>& pendingFacts,
                                                  const std::vector<PrunedOperandPathStep>& pendingPaths,
                                                  std::span<const PrunedOperandBoundary> excludedFacts) {
            const auto boundaryKey = [](const auto& fact) {
                return std::tie(fact.connection, fact.source, fact.mutation, fact.support, fact.target);
            };
            const auto pendingPath = [&](const auto& fact) {
                return std::span<const PrunedOperandPathStep>(pendingPaths).subspan(fact.pathOffset, fact.pathCount);
            };
            std::sort(pendingFacts.begin(), pendingFacts.end(),
                [&](const auto& left, const auto& right) {
                    if (boundaryKey(left) != boundaryKey(right)) return boundaryKey(left) < boundaryKey(right);
                    const auto a = pendingPath(left), b = pendingPath(right);
                    return std::lexicographical_compare(a.begin(), a.end(), b.begin(), b.end());
                });
            pendingFacts.erase(
                std::unique(pendingFacts.begin(), pendingFacts.end(),
                    [&](const auto& left, const auto& right) {
                        const auto a = pendingPath(left), b = pendingPath(right);
                        return boundaryKey(left) == boundaryKey(right) && std::equal(a.begin(), a.end(), b.begin(), b.end());
                    }),
                pendingFacts.end());
            std::vector<PrunedOperandBoundary> prunedOperandBoundaries;
            std::vector<PrunedOperandPathStep> prunedOperandPaths;
            prunedOperandBoundaries.reserve(pendingFacts.size());
            const auto unchangedEndpoint = [&](SemanticId id) {
                if (!tree->contains(id)) return false;
                const auto previous = std::lower_bound(before.begin(), before.end(), id,
                    [](const auto& node, SemanticId endpoint) { return node.id < endpoint; });
                if (previous == before.end() || previous->id != id) return true;
                const auto replacement = std::lower_bound(after.begin(), after.end(), id,
                    [](const auto& node, SemanticId endpoint) { return node.id < endpoint; });
                return replacement != after.end() && replacement->id == id && *previous == *replacement;
            };
            for (auto first = pendingFacts.begin(); first != pendingFacts.end();) {
                const auto last = std::upper_bound(first, pendingFacts.end(), first->connection,
                    [](uint64_t connection, const auto& fact) { return connection < fact.connection; });
                const auto excluded = std::lower_bound(excludedFacts.begin(), excludedFacts.end(), first->connection,
                    [](const auto& fact, uint64_t connection) { return fact.connection < connection; });
                if (excluded != excludedFacts.end() && excluded->connection == first->connection) {
                    first = last;
                    continue;
                }
                const auto firstOld = std::lower_bound(erased.begin(), erased.end(), first->target,
                    [](const auto& edge, SemanticId target) { return edge.target < target; });
                const auto lastOld = std::upper_bound(firstOld, erased.end(), first->target,
                    [](SemanticId target, const auto& edge) { return target < edge.target; });
                const auto old = std::find_if(firstOld, lastOld, [&](const auto& edge) {
                    const auto cached = edges.find(&edge);
                    return cached != edges.end() && cached->second == first->connection;
                });
                const auto supported = [&](SemanticId source) {
                    const auto fact = std::lower_bound(first, last, source,
                        [](const auto& item, SemanticId node) { return item.source < node; });
                    return unchangedEndpoint(source) && fact != last && fact->source == source;
                };
                if (old != lastOld && old->kind == "dependency" && unchangedEndpoint(old->target) &&
                    (old->source ? supported(*old->source) :
                     (!old->candidates.empty() && std::all_of(old->candidates.begin(), old->candidates.end(), supported)))) {
                    const auto erasedIndex = static_cast<std::size_t>(old - erased.begin());
                    if (erasedIndex > std::numeric_limits<uint32_t>::max())
                        throw std::length_error("too many removed public connections for operand boundary evidence");
                    for (auto fact = first; fact != last; ++fact) {
                        auto captured = *fact;
                        captured.erasedIndex = static_cast<uint32_t>(erasedIndex);
                        captured.pathOffset = appendPrunedOperandPath(prunedOperandPaths, pendingPath(*fact));
                        prunedOperandBoundaries.push_back(captured);
                    }
                }
                first = last;
            }

            return std::pair(std::move(prunedOperandBoundaries), std::move(prunedOperandPaths));
        };
        auto [prunedOperandBoundaries, prunedOperandPaths] = captureRemovedBoundaries(
            pendingPrunedOperandBoundaries, pendingPrunedOperandPaths, {});
        auto [deadAnchorBoundaries, deadAnchorPaths] = captureRemovedBoundaries(
            pendingDeadAnchorBoundaries, pendingDeadAnchorPaths, prunedOperandBoundaries);
        std::vector<PreparedOperationPathRemoval> operationPathRemovals;
        std::sort(pendingOperationPathRemovals.begin(), pendingOperationPathRemovals.end(),
            [](const auto& left, const auto& right) {
                return std::tie(left.evidence.connectionId, left.evidence.connectionTarget,
                                left.evidence.supportingNode, left.operation.index, left.operation.generation) <
                       std::tie(right.evidence.connectionId, right.evidence.connectionTarget,
                                right.evidence.supportingNode, right.operation.index, right.operation.generation);
            });
        const auto unchangedEndpoint = [&](SemanticId id) {
            if (!tree->contains(id)) return false;
            const auto previousNode = std::lower_bound(before.begin(), before.end(), id,
                [](const auto& node, SemanticId endpoint) { return node.id < endpoint; });
            if (previousNode == before.end() || previousNode->id != id) return true;
            const auto replacement = std::lower_bound(after.begin(), after.end(), id,
                [](const auto& node, SemanticId endpoint) { return node.id < endpoint; });
            return replacement != after.end() && replacement->id == id && *previousNode == *replacement;
        };
        for (auto first = pendingOperationPathRemovals.begin(); first != pendingOperationPathRemovals.end();) {
            const auto last = std::upper_bound(first, pendingOperationPathRemovals.end(),
                std::tie(first->evidence.connectionId, first->evidence.connectionTarget),
                [](const auto& key, const auto& fact) {
                    return key < std::tie(fact.evidence.connectionId, fact.evidence.connectionTarget);
                });
            const auto connectionId = first->evidence.connectionId;
            const auto target = first->evidence.connectionTarget;
            const auto oldRangeBegin = std::lower_bound(erased.begin(), erased.end(), target,
                [](const auto& edge, SemanticId targetId) { return edge.target < targetId; });
            const auto oldRangeEnd = std::upper_bound(oldRangeBegin, erased.end(), target,
                [](SemanticId targetId, const auto& edge) { return targetId < edge.target; });
            const auto old = std::find_if(oldRangeBegin, oldRangeEnd, [&](const auto& edge) {
                const auto cached = edges.find(&edge);
                return cached != edges.end() && cached->second == connectionId;
            });
            const bool alreadyExplained = std::any_of(prunedOperandBoundaries.begin(), prunedOperandBoundaries.end(),
                    [&](const auto& fact) { return fact.connection == connectionId; }) ||
                std::any_of(deadAnchorBoundaries.begin(), deadAnchorBoundaries.end(),
                    [&](const auto& fact) { return fact.connection == connectionId; });
            if (old != oldRangeEnd && old->kind == "dependency" && !alreadyExplained &&
                unchangedEndpoint(old->target) &&
                (old->source ? unchangedEndpoint(*old->source) :
                 (!old->candidates.empty() && std::all_of(old->candidates.begin(), old->candidates.end(),
                     unchangedEndpoint)))) {
                bool completeSources = true;
                const auto containsSource = [&](SemanticId source) {
                    return std::any_of(first, last, [&](const auto& fact) {
                        return fact.evidence.supportingNode == source;
                    });
                };
                if (old->source) completeSources = containsSource(*old->source);
                else for (const auto source : old->candidates) completeSources &= containsSource(source);
                if (completeSources) {
                    const auto erasedIndex = static_cast<std::size_t>(old - erased.begin());
                    if (erasedIndex > std::numeric_limits<uint32_t>::max())
                        throw std::length_error("too many erased connections for operation-path evidence");
                    std::vector<SemanticId> sources = old->source ? std::vector<SemanticId>{*old->source} : old->candidates;
                    for (const auto source : sources) {
                        const auto fact = std::find_if(first, last, [&](const auto& item) {
                            return item.evidence.supportingNode == source;
                        });
                        if (fact != last) {
                            operationPathRemovals.push_back(std::move(*fact));
                            operationPathRemovals.back().erasedIndex = static_cast<uint32_t>(erasedIndex);
                        }
                    }
                }
            }
            first = last;
        }
        pendingOperationPathRemovals.clear();

        std::vector<SemanticId> deletedInEvent;
        deletedInEvent.reserve(before.size());
        for (const auto& node : before)
            if (!tree->contains(node.id)) deletedInEvent.push_back(node.id);
        std::sort(deletedInEvent.begin(), deletedInEvent.end());
        deletedInEvent.erase(std::unique(deletedInEvent.begin(), deletedInEvent.end()), deletedInEvent.end());
        struct CandidatePruneEvidence {
            std::size_t sourceIndex = 0;
            std::vector<SemanticId> deletedNodes;
        };
        std::vector<std::vector<CandidatePruneEvidence>> candidatePrunesByCreated(created.size());
        for (std::size_t sourceIndex = 0; sourceIndex < erased.size(); ++sourceIndex) {
            const auto& source = erased[sourceIndex];
            if (source.kind != "dependency" || source.source || source.candidates.empty()) continue;
            auto candidates = source.candidates;
            std::vector<SemanticId> deletedCandidates;
            std::erase_if(candidates, [&](SemanticId candidate) {
                if (!std::binary_search(deletedInEvent.begin(), deletedInEvent.end(), candidate)) return false;
                deletedCandidates.push_back(candidate);
                return true;
            });
            if (deletedCandidates.empty()) continue;
            // Candidate pruning can make an originally ambiguous boundary
            // unambiguous. Preserve the native transition as a resolved edge
            // when exactly one live candidate remains; constructing an
            // unresolved edge here would lose the connection's actual
            // resolution change and prevent replay from proving the edit.
            const bool resolves = candidates.size() == 1 && source.reason == "ambiguous-native-boundary";
            SemanticConnection projected{resolves ? std::optional<SemanticId>(candidates.front()) : std::nullopt,
                                         source.target, source.kind,
                                         resolves ? std::vector<SemanticId>{} : std::move(candidates),
                                         resolves ? std::string{} : source.reason};
            const auto found = std::lower_bound(created.begin(), created.end(), projected);
            if (found == created.end() || !(*found == projected)) continue;
            const auto createdIndex = static_cast<std::size_t>(found - created.begin());
            candidatePrunesByCreated[createdIndex].push_back({sourceIndex, std::move(deletedCandidates)});
        }
        std::vector<JournalEvent::CandidatePrune> candidatePrunes;
        for (std::size_t createdIndex = 0; createdIndex < candidatePrunesByCreated.size(); ++createdIndex) {
            auto& candidates = candidatePrunesByCreated[createdIndex];
            if (candidates.size() != 1) continue;
            candidatePrunes.push_back({candidates.front().sourceIndex, createdIndex,
                                       std::move(candidates.front().deletedNodes)});
        }
        if (progress)
            writeExchangeProgress("semantic-exchange:diff-done; erased=" + std::to_string(erased.size()) +
                                  "; created=" + std::to_string(created.size()) +
                                  "; before-nodes=" + std::to_string(before.size()) +
                                  "; after-nodes=" + std::to_string(after.size()));
        // A split member can be created and retired within one transaction.
        // Its intermediate ID has no row on either public side of the event.
        std::erase_if(lineages, [&](const auto& link) {
            return link.after < nodeFlags.size() && (nodeFlags[link.after] & nodeDirty) &&
                   !hasCachedNode(link.after) && !tree->contains(link.after);
        });
        if (!before.empty() || !after.empty() || !erased.empty() || !created.empty()) {
            if (!lineages.empty()) {
                std::vector<uint8_t> endpointSides(nodeFlags.size());
                for (const auto& node : before) endpointSides[node.id] |= 1;
                for (const auto& node : after) endpointSides[node.id] |= 2;
                for (const auto& link : lineages) {
                    if (link.before >= endpointSides.size() || link.after >= endpointSides.size() ||
                        !(endpointSides[link.before] & 1) || !(endpointSides[link.after] & 2))
                        throw std::logic_error("lineage endpoint absent from public replacement");
                }
            }
            JournalEvent staged;
            staged.sequence = sequence + 1;
            staged.beforeNodes = std::move(before);
            staged.afterNodes = std::move(after);
            staged.erasedConnections = std::move(erased);
            staged.createdConnections = std::move(created);
            staged.candidatePrunes = std::move(candidatePrunes);
            staged.prunedOperandBoundaries = std::move(prunedOperandBoundaries);
            staged.prunedOperandPaths = std::move(prunedOperandPaths);
            staged.deadAnchorBoundaries = std::move(deadAnchorBoundaries);
            staged.deadAnchorPaths = std::move(deadAnchorPaths);
            staged.operationPathRemovals = std::move(operationPathRemovals);
            staged.erasedConnectionIds.reserve(staged.erasedConnections.size());
            staged.createdConnectionIds.reserve(staged.createdConnections.size());
            // Grow the pointer table before publishing any cache changes.
            // Its owners remain fixed even if this vector itself relocates.
            nodes.resize(nodeFlags.size());
            // Reserve the journal slot before publishing the cache changes.
            if (journal.size() == journal.capacity())
                journal.reserve(journal.size() + std::max(journal.size(), std::size_t{1}));
            const auto finalEdgeCount = edges.size() - staged.erasedConnections.size() + staged.createdConnections.size();
            staged.pass = std::move(pass);
            staged.reason = std::move(reason);
            staged.lineages = std::move(lineages);
            // Publish the immutable owner before any cache key can point into
            // it. Keep that owner if a later allocation fails; the incomplete
            // session then refuses further transactions or a success footer.
            publicationFailed = true;
            auto& event = journal.emplace_back(std::move(staged));
            if (finalDerived) derivedIndexDirty = true;
            for (const auto& node : event.beforeNodes) {
                nodes[node.id] = nullptr;
                --cachedNodeCount;
                nodeFlags[node.id] &= static_cast<uint8_t>(~nodeLive);
            }
            report("semantic-exchange:cache-node-erases-done");
            for (const auto& edge : event.erasedConnections)
                event.erasedConnectionIds.push_back(eraseEdge(edge, !finalDerived));
            report("semantic-exchange:cache-edge-erases-done");
            if (finalEdgeCount > edges.size()) edges.reserve(finalEdgeCount);
            report("semantic-exchange:cache-edge-reserve-done");
            for (const auto& node : event.afterNodes) {
                nodes[node.id] = &node;
                ++cachedNodeCount;
                nodeFlags[node.id] |= nodeLive;
            }
            report("semantic-exchange:cache-node-writes-done");
            for (const auto& edge : event.createdConnections)
                event.createdConnectionIds.push_back(addEdge(edge, false, !finalDerived));
            report("semantic-exchange:cache-edge-creates-done");
            // Keep fresh definitions intact through the diff, then replace
            // whole target buckets. Per-edge vector erasure would be quadratic.
            if (!finalDerived) {
                for (const auto target : affected)
                    if (const auto found = incoming.find(target); found != incoming.end()) found->second.clear();
                for (auto& edge : fresh) incoming[edge.target].push_back(std::move(edge));
                report("semantic-exchange:cache-incoming-done");
            } else report("semantic-exchange:derived-indexes-deferred");
            // Capture immutable native records now; formatting belongs to finish().
            ++sequence;
        } else if (!lineages.empty()) throw std::logic_error("lineage has no public replacement event");
        if (finalDerived) {
            // A final commit needs public edges now, but fallback readers are
            // only needed if another transaction actually follows this pass.
            deferredFallbackTargets.emplace(std::move(affected));
            if (options.validateAtFinish) lastRecomputedTargets = std::move(savedRecomputedTargets);
        } else {
            publishFallbackReplacement(affected, capturedFallbackReads);
            if (options.validateAtFinish) lastRecomputedTargets = std::move(affected);
        }
        report("semantic-exchange:cache-done");
        operationRemovalUndo.clear();
        operationRemovalCheckpoint = 0;
        operandMutationCheckpoint = operandMutations.size();
        anchorRemovalCheckpoint = anchorRemovals.size();
        retiredBoundaryCheckpoint = retiredBoundaries.size();
        operandOwnerIdCheckpoint = operandMutationOwnerIds.size();
        operandOwnerSetCheckpoint = operandMutationOwnerSets.size();
        flushLiveness();
        if (livenessSpool.is_open()) {
            livenessSpool.flush();
            check(livenessSpool);
        }
        livenessProvenanceCheckpoint = livenessProvenanceCount;
        livenessBindingCheckpoint = livenessBindings.size();
        livenessResidualOwnerCheckpoint = livenessResidualOwners.size();
        std::error_code livenessSizeError;
        if (std::filesystem::exists(livenessSpoolPath, livenessSizeError))
            livenessSpoolCheckpoint = std::filesystem::file_size(livenessSpoolPath, livenessSizeError);
        else livenessSpoolCheckpoint = 0;
        if (livenessSizeError) throw std::filesystem::filesystem_error(
            "unable to commit SemanticNode liveness provenance", livenessSpoolPath, livenessSizeError);
        decisionCheckpoint = decisions.size();
        decisionBlockerCheckpoint = decisionBlockers.size();
        if (relocationSpool.is_open()) {
            relocationSpool.flush();
            check(relocationSpool);
            relocationSpoolCheckpoint = std::filesystem::file_size(relocationSpoolPath);
        }
        relocationCheckpoint = relocationCount;
        publicationFailed = false;
        abort();
    }
    void abort() noexcept {
        if (options.diagnosticOperationRemovalOnly) {
            active = false;
            pass.clear();
            reason.clear();
            return;
        }
        decisions.resize(decisionCheckpoint);
        decisionBlockers.resize(decisionBlockerCheckpoint);
        if (relocationCount > relocationCheckpoint || (relocationSpool.is_open() && !relocationSpool)) {
            if (relocationSpool.is_open()) relocationSpool.close();
            std::error_code ignored;
            if (relocationSpoolCheckpoint == 0) std::filesystem::remove(relocationSpoolPath, ignored);
            else std::filesystem::resize_file(relocationSpoolPath, relocationSpoolCheckpoint, ignored);
            relocationCount = relocationCheckpoint;
        }
        livenessBindings.resize(livenessBindingCheckpoint);
        livenessResidualOwners.resize(livenessResidualOwnerCheckpoint);
        if (livenessProvenanceCount > livenessProvenanceCheckpoint) {
            livenessBuffered = 0;
            if (livenessSpool.is_open()) livenessSpool.close();
            std::error_code ignored;
            if (livenessSpoolCheckpoint == 0) std::filesystem::remove(livenessSpoolPath, ignored);
            else std::filesystem::resize_file(livenessSpoolPath, livenessSpoolCheckpoint, ignored);
            livenessProvenanceCount = livenessProvenanceCheckpoint;
        }
        while (operationRemovalUndo.size() > operationRemovalCheckpoint) {
            const auto undo = operationRemovalUndo.back();
            operationRemovalUndo.pop_back();
            operationRemovals[undo.node] = undo.previous;
        }
        operandMutations.resize(operandMutationCheckpoint);
        pendingPrunedOperandBoundaries.clear();
        pendingPrunedOperandPaths.clear();
        clearPreparedOperandRewrites();
        anchorRemovals.resize(anchorRemovalCheckpoint);
        pendingDeadAnchorBoundaries.clear();
        pendingDeadAnchorPaths.clear();
        pendingOperationPathRemovals.clear();
        clearPreparedOperationRemovals();
        retiredBoundaries.resize(retiredBoundaryCheckpoint);
        operandMutationOwnerIds.resize(operandOwnerIdCheckpoint);
        operandMutationOwnerSets.resize(operandOwnerSetCheckpoint);
        operandOwnerSetByOperation.clear();
        for (const auto id : pendingIds) nodeFlags[id] &= nodeLive;
        for (const auto value : notifiedFallbackValues) fallbackHeads[value] &= fallbackEntryMask;
        notifiedFallbackValues.clear();
        pendingIds.clear(); lineages.clear(); lineageKeys.clear(); pass.clear(); reason.clear(); active = false;
    }
    std::string cachedCoverage() const {
        std::array<std::array<uint64_t, 2>, std::size(kinds)> counts{};
        for (const auto& [edge, id] : edges) {
            (void)id;
            const auto kind = std::find_if(std::begin(kinds), std::end(kinds), [&](const char* known) {
                return edge->kind == known;
            });
            if (kind != std::end(kinds)) ++counts[static_cast<std::size_t>(kind - std::begin(kinds))][!edge->resolved()];
        }
        std::string result = "{";
        for (std::size_t index = 0; index < counts.size(); ++index) {
            if (index) result += ',';
            const auto& count = counts[index];
            result += quote(kinds[index]) + ":{\"status\":" + quote(count[1] ? "partial" : "complete") +
                      ",\"resolved\":" + std::to_string(count[0]) + ",\"unresolved\":" + std::to_string(count[1]) + '}';
        }
        return result + '}';
    }
    std::string targetName(SemanticId target) const {
        const auto* tree = graph.semanticTree();
        if (tree->contains(target)) return std::string(tree->name(target));
        if (hasCachedNode(target)) return cachedNodeAt(target).name;
        return {};
    }
    bool targetRecomputed(SemanticId target) const {
        return std::binary_search(lastRecomputedTargets.begin(), lastRecomputedTargets.end(), target);
    }
    void writeVerificationDifferences(const SemanticConnectionSnapshot& actual) const {
        std::vector<const SemanticConnection*> expected;
        expected.reserve(edges.size());
        for (const auto& [edge, id] : edges) { (void)id; expected.push_back(edge); }
        std::sort(expected.begin(), expected.end(), [](const auto* left, const auto* right) { return *left < *right; });
        std::ofstream output(options.directory / "verification-differences.tsv");
        check(output);
        output << "side\ttarget_name\ttarget_recomputed\tsource_node_id\ttarget_node_id\tkind\tresolution\tcandidate_sources_json\treason\n";
        const auto write = [&](std::string_view side, const SemanticConnection& edge) {
            output << side << '\t' << tsv(targetName(edge.target)) << '\t' << targetRecomputed(edge.target) << '\t';
            if (edge.source) output << *edge.source; else output << "\\N";
            output << '\t' << edge.target << '\t' << tsv(edge.kind) << '\t'
                   << (edge.resolved() ? "resolved" : "unresolved") << '\t' << integers(edge.candidates) << '\t';
            if (edge.reason.empty()) output << "\\N"; else output << tsv(edge.reason);
            output << '\n';
            check(output);
        };
        auto recorded = expected.begin();
        auto current = actual.connections.begin();
        while (recorded != expected.end() && current != actual.connections.end()) {
            if (**recorded < *current) write("cached_only", **recorded++);
            else if (*current < **recorded) write("actual_only", *current++);
            else { ++recorded; ++current; }
        }
        while (recorded != expected.end()) write("cached_only", **recorded++);
        while (current != actual.connections.end()) write("actual_only", *current++);
        output.flush(); check(output);
        output.close(); check(output);
    }
    [[noreturn]] void verificationFailure(std::string message, const SemanticConnectionSnapshot& actual) const {
        try { writeVerificationDifferences(actual); }
        catch (const std::exception& error) { message += "; difference-dump-error=" + std::string(error.what()); }
        throw std::logic_error(std::move(message));
    }
    SemanticConnectionSnapshot verify(std::span<const ConnectionEvidenceRequest> evidenceRequests = {},
                                      std::vector<ConnectionEvidence>* connectionEvidence = nullptr) {
        if (active) throw std::logic_error("cannot checkpoint an active public SemanticNode transaction");
        const auto* tree = graph.semanticTree();
        if (tree->size() != cachedNodeCount) throw std::logic_error("public Node inventory changed without native event");
        for (const auto id : tree->nodeIds())
            if (!hasCachedNode(id) || cachedNodeAt(id) != publicNode(graph, id)) throw std::logic_error("public Node definition changed without native event");
        const auto actual = semanticConnectionsImpl(graph, {}, connectionWorkspace, 0, true, nullptr,
                                                     evidenceRequests, connectionEvidence);
        if (actual.connections.size() != edges.size())
            verificationFailure("public connections changed without native event; expected=" +
                                std::to_string(edges.size()) + "; actual=" + std::to_string(actual.connections.size()), actual);
        for (const auto& edge : actual.connections)
            if (!edges.contains(&edge))
                verificationFailure("public connection definition changed without native event; source=" +
                    (edge.source ? std::to_string(*edge.source) : std::string("unresolved")) +
                    "; target=" + std::to_string(edge.target) + "; kind=" + edge.kind +
                    "; candidates=" + std::to_string(edge.candidates.size()) + "; target-name=" + targetName(edge.target) +
                    "; target-recomputed=" + std::to_string(targetRecomputed(edge.target)) +
                    "; candidate-ids=" + integers(edge.candidates), actual);
        return actual;
    }
    void writeEvolution(std::string_view coverage, std::span<const ConnectionEvidence> connectionEvidence,
                        std::size_t connectionEvidenceRequests) {
        flushLiveness();
        if (livenessSpool.is_open()) {
            livenessSpool.flush();
            check(livenessSpool);
            livenessSpool.close();
        }
        std::ofstream output(spoolPath, std::ios::trunc);
        try {
            check(output);
            output << evolutionHeader;
            uint64_t ordinal = 0;
            row(output, 0, ordinal, "header", {}, {}, {}, {}, {}, headerJson());
            for (const auto& decision : decisions) {
                const std::string_view outcome = decision.outcome == 0 ? "retain" : decision.outcome == 1 ? "replace" : "delete";
                const bool hasDceDeletion = decision.ordinals & 4;
                const auto blockers = hasDceDeletion ? std::string("[]") :
                    decision.blockerCount == 1 ? '[' + std::to_string(decision.blockersData) + ']' :
                    integers(decisionBlockerSpan(decision));
                std::string detail = "{\"pass\":" + quote(decisionTexts[decision.pass]) +
                    ",\"outcome\":" + quote(outcome) + ",\"blocker_node_ids\":" + blockers;
                if (decision.ordinals & 1) detail += ",\"update_ordinal\":" + std::to_string(decision.update);
                if (decision.ordinals & 2) detail += ",\"axis\":" + std::to_string(decision.axis);
                if (hasDceDeletion) {
                    const auto anchorFacts = decision.blockersData;
                    const auto operationFacts = decision.update;
                    const auto flags = decision.blockerCount;
                    detail += ",\"dce_deletion\":{\"rule\":" + quote(decisionTexts[decision.reason]) +
                        ",\"anchor_count\":" + std::to_string(static_cast<uint32_t>(anchorFacts)) +
                        ",\"demanded_anchor_count\":" + std::to_string(static_cast<uint32_t>(anchorFacts >> 32)) +
                        ",\"owned_operation_count\":" + std::to_string(static_cast<uint32_t>(operationFacts)) +
                        ",\"live_owned_operation_count\":" + std::to_string(static_cast<uint32_t>(operationFacts >> 32));
                    detail += ",\"port_root\":" + std::string((flags & 4) ? "true" : "false") +
                        ",\"protected_boundary_root\":" + ((flags & 8) ? "true" : "false") +
                        ",\"state_family\":" + ((flags & 1) ? "true" : "false") +
                        ",\"memory_node\":" + ((flags & 2) ? "true" : "false") +
                        ",\"zero_width_boundary\":" + ((flags & 16) ? "true" : "false") + '}';
                }
                std::string reason = decisionTexts[decision.reason];
                if (decision.witness.anchorValue) reason += ";anchor_value=" + std::to_string(decision.witness.anchorValue);
                if (decision.witness.operation) reason += ";operation=" + std::to_string(decision.witness.operation);
                if (decision.witness.demandingOperation)
                    reason += ";demanded_by_operation=" + std::to_string(decision.witness.demandingOperation);
                row(output, 0, ordinal, "decision", {}, reason, "node", "before",
                    std::to_string(decision.node), detail + '}');
            }
            uint64_t operationRemovalDecisions = 0;
            const auto* tree = graph.semanticTree();
            for (SemanticId id = 1; id < operationRemovals.size(); ++id) {
                const auto& summary = operationRemovals[id];
                if (!summary.count || !tree->contains(id)) continue;
                constexpr char digits[] = "0123456789abcdef";
                std::string hash(16, '0');
                for (std::size_t index = 0; index < hash.size(); ++index)
                    hash[hash.size() - index - 1] = digits[(summary.hash >> (index * 4)) & 0xf];
                const auto reason = "owned_operations_removed;count=" + std::to_string(summary.count) +
                    ";hash=" + hash;
                const auto detail = "{\"pass\":" + quote(options.pass) +
                    ",\"outcome\":\"replace\",\"blocker_node_ids\":[],\"operation_removal_count\":" +
                    std::to_string(summary.count) + ",\"operation_ids_hash\":" + quote(hash) +
                    ",\"first_operation\":" + std::to_string(summary.first) +
                    ",\"last_operation\":" + std::to_string(summary.last) + '}';
                row(output, 0, ordinal, "decision", {}, reason, "node", "before", std::to_string(id), detail);
                ++operationRemovalDecisions;
            }
            constexpr auto noSlot = std::numeric_limits<uint32_t>::max();
            slang::flat_hash_map<OperandUseKey, uint64_t, OperandUseKeyHash> mutationByUse;
            mutationByUse.reserve(operandMutations.size());
            slang::flat_hash_map<OperandUseKey, uint64_t, OperandUseKeyHash> mutationByBoundaryUse;
            mutationByBoundaryUse.reserve(operandMutations.size());
            for (const auto& mutation : operandMutations) {
                const bool beforePresent = mutation.beforeSlot != noSlot;
                const bool afterPresent = mutation.afterSlot != noSlot;
                const auto action = !beforePresent ? "add" : !afterPresent ? "delete" : "replace";
                std::string detail = "{\"mutation_id\":" + std::to_string(mutation.id) +
                    ",\"pass\":" + quote(options.pass) +
                    ",\"operation_generation\":" + std::to_string(mutation.operation.generation) +
                    ",\"owner_node_ids\":" + integers(std::span<const SemanticId>(operandMutationOwnerIds).subspan(
                        operandMutationOwnerSets[mutation.ownerSet].offset,
                        operandMutationOwnerSets[mutation.ownerSet].count));
                if (beforePresent) {
                    detail += ",\"before_slot\":" + std::to_string(mutation.beforeSlot) +
                        ",\"before_value_id\":" + std::to_string(mutation.beforeValue.index) +
                        ",\"before_value_generation\":" + std::to_string(mutation.beforeValue.generation);
                }
                if (afterPresent) {
                    detail += ",\"after_slot\":" + std::to_string(mutation.afterSlot) +
                        ",\"after_value_id\":" + std::to_string(mutation.afterValue.index) +
                        ",\"after_value_generation\":" + std::to_string(mutation.afterValue.generation);
                    mutationByUse[{mutation.operation.index, mutation.operation.generation,
                                   mutation.afterSlot, mutation.afterValue.index,
                                   mutation.afterValue.generation}] = mutation.id;
                    mutationByBoundaryUse[{mutation.operation.index, mutation.operation.generation,
                                           mutation.afterSlot, mutation.afterValue.index,
                                           mutation.afterValue.generation}] = mutation.id;
                }
                detail += '}';
                row(output, 0, ordinal, "mutation", action, decisionTexts[mutation.reason], "operand",
                    "transition", std::to_string(mutation.operation.index), detail);
            }
            const auto finalUnchangedNode = [&](SemanticId id) {
                if (!tree->contains(id) || !hasCachedNode(id)) return false;
                const auto original = std::lower_bound(initialNodes.begin(), initialNodes.end(), id,
                    [](const auto& node, SemanticId endpoint) { return node.id < endpoint; });
                return original != initialNodes.end() && original->id == id && *original == cachedNodeAt(id);
            };
            std::vector<uint64_t> exportedAnchorRemovalIds(anchorRemovals.size());
            uint64_t anchorRemovalRecordCount = 0;
            for (std::size_t index = 0; index < anchorRemovals.size(); ++index) {
                const auto& removal = anchorRemovals[index];
                if (!finalUnchangedNode(removal.node)) continue;
                const auto id = ++anchorRemovalRecordCount;
                exportedAnchorRemovalIds[index] = id;
                const auto detail = "{\"anchor_removal_id\":" + std::to_string(id) +
                    ",\"pass\":" + quote(decisionTexts[removal.pass]) +
                    ",\"operation_id\":" + std::to_string(removal.operation.index) +
                    ",\"operation_generation\":" + std::to_string(removal.operation.generation) +
                    ",\"value_id\":" + std::to_string(removal.value.index) +
                    ",\"value_generation\":" + std::to_string(removal.value.generation) + '}';
                row(output, 0, ordinal, "mutation", "delete", "dead_anchor_definition", "anchor", "before",
                    std::to_string(removal.node), detail);
            }
            for (std::size_t index = 0; index < retiredBoundaries.size(); ++index) {
                const auto& boundary = retiredBoundaries[index];
                const auto id = index + 1;
                const auto detail = "{\"boundary_id\":" + std::to_string(id) +
                    ",\"source_node_id\":" + std::to_string(boundary.source) +
                    ",\"target_node_id\":" + std::to_string(boundary.target) +
                    ",\"value_id\":" + std::to_string(boundary.value.index) +
                    ",\"value_generation\":" + std::to_string(boundary.value.generation) +
                    ",\"operation_id\":" + std::to_string(boundary.user.index) +
                    ",\"operation_generation\":" + std::to_string(boundary.user.generation) +
                    ",\"operand_index\":" + (boundary.operand == noSlot ? std::string("null") :
                                               std::to_string(boundary.operand)) +
                    ",\"boundary_kind\":" + quote(decisionTexts[boundary.kind]) + '}';
                row(output, 0, ordinal, "mutation", "delete", "retired_node_boundary", "boundary", "before",
                    std::to_string(id), detail);
            }
            if (livenessProvenanceCount) {
                std::ifstream provenance(livenessSpoolPath, std::ios::binary);
                check(provenance);
                uint64_t expectedId = 1;
                LivenessRecord record;
                while (provenance.read(reinterpret_cast<char*>(&record), sizeof(record))) {
                    const auto [relation, detail] = encodeLiveness(record);
                    row(output, 0, ordinal, "provenance", {}, relation, "liveness", "before",
                        std::to_string(expectedId++), detail);
                }
                if (provenance.gcount() != 0 || !provenance.eof() ||
                    expectedId - 1 != livenessProvenanceCount)
                    throw std::logic_error("pending liveness provenance count mismatch");
            }
            std::size_t missingConnectionEvidence = 0;
            std::size_t connectionEvidenceConnections = 0;
            std::size_t connectionEvidenceMutationMatches = 0;
            uint64_t previousEvidenceConnection = 0;
            for (const auto& evidence : connectionEvidence) {
                if (evidence.connectionId != previousEvidenceConnection) {
                    ++connectionEvidenceConnections;
                    previousEvidenceConnection = evidence.connectionId;
                }
                if (evidence.kind == static_cast<uint8_t>(ConnectionCauseKind::missingBoundary))
                    ++missingConnectionEvidence;
                std::string detail = "{\"phase\":\"postpass-native-walk\",\"connection_id\":" +
                    std::to_string(evidence.connectionId) + ",\"witness_kind\":" +
                    quote(connectionEvidenceKind(evidence.kind));
                if (evidence.operation && evidence.value && evidence.operand != noSlot) {
                    const OperandUseKey key{evidence.operation, evidence.operationGeneration, evidence.operand,
                                            evidence.value, evidence.valueGeneration};
                    if (const auto found = mutationByUse.find(key); found != mutationByUse.end()) {
                        detail += ",\"mutation_id\":" + std::to_string(found->second) +
                            ",\"mutation_match\":\"exact_consumer_operand_value\"";
                        ++connectionEvidenceMutationMatches;
                    }
                }
                if (evidence.operation && evidence.value && evidence.referenceOperation &&
                    evidence.referenceOperand != noSlot && detail.find("\"mutation_id\":") == std::string::npos) {
                    const OperandUseKey key{evidence.referenceOperation, evidence.referenceOperationGeneration,
                                            evidence.referenceOperand, evidence.value, evidence.valueGeneration};
                    if (const auto found = mutationByBoundaryUse.find(key); found != mutationByBoundaryUse.end()) {
                        detail += ",\"mutation_id\":" + std::to_string(found->second) +
                            ",\"mutation_match\":\"exact_boundary_reference_value\"";
                        ++connectionEvidenceMutationMatches;
                    }
                }
                if (evidence.supportingNode) detail += ",\"supporting_node_id\":" + std::to_string(evidence.supportingNode);
                if (evidence.referenceTarget) detail += ",\"reference_target_node_id\":" + std::to_string(evidence.referenceTarget);
                if (evidence.value) {
                    detail += ",\"value_id\":" + std::to_string(evidence.value);
                    detail += ",\"value_generation\":" + std::to_string(evidence.valueGeneration);
                }
                if (evidence.operation) {
                    detail += ",\"operation_id\":" + std::to_string(evidence.operation);
                    detail += ",\"operation_generation\":" + std::to_string(evidence.operationGeneration);
                }
                if (evidence.referenceOperation) {
                    detail += ",\"reference_operation_id\":" + std::to_string(evidence.referenceOperation);
                    detail += ",\"reference_operation_generation\":" +
                        std::to_string(evidence.referenceOperationGeneration);
                }
                if (evidence.referenceOperand != std::numeric_limits<uint32_t>::max())
                    detail += ",\"reference_operand_index\":" + std::to_string(evidence.referenceOperand);
                if (evidence.valueDefinition) {
                    detail += ",\"value_definition_operation_id\":" + std::to_string(evidence.valueDefinition);
                    detail += ",\"value_definition_operation_generation\":" +
                        std::to_string(evidence.valueDefinitionGeneration);
                }
                if (evidence.operand != std::numeric_limits<uint32_t>::max())
                    detail += ",\"operand_index\":" + std::to_string(evidence.operand);
                if (!evidence.boundaryKind.empty()) detail += ",\"boundary_kind\":" + quote(evidence.boundaryKind);
                row(output, 0, ordinal, "evidence", {}, "postpass-native-witness", "connection", "after",
                    std::to_string(evidence.connectionId), detail + '}');
            }
            slang::flat_hash_map<SemanticId, std::vector<std::size_t>, std::hash<SemanticId>> retirementsByTarget;
            for (std::size_t index = 0; index < retiredBoundaries.size(); ++index)
                retirementsByTarget[retiredBoundaries[index].target].push_back(index);
            std::size_t boundaryTransitionCount = 0;
            std::size_t connectionRemovalEvidenceRecordCount = 0, connectionRemovalEvidenceConnectionCount = 0;
            std::size_t connectionAnchorRemovalEvidenceRecordCount = 0, connectionAnchorRemovalEvidenceConnectionCount = 0;
            std::size_t connectionOperationRemovalEvidenceRecordCount = 0;
            std::size_t connectionOperationRemovalEvidenceConnectionCount = 0;
            for (const auto& event : journal) {
                ordinal = 0;
                const bool hasBefore = !event.beforeNodes.empty() || !event.erasedConnections.empty();
                const bool hasAfter = !event.afterNodes.empty() || !event.createdConnections.empty();
                row(output, event.sequence, ordinal, "event",
                    !hasBefore ? "add" : !hasAfter ? "delete" : "replace", event.reason, {}, {}, {},
                    "{\"pass\":" + quote(event.pass) + '}');
                for (const auto& node : event.beforeNodes)
                    row(output, event.sequence, ordinal, "edit", {}, {}, "node", "before",
                        std::to_string(node.id), nodeJson(node));
                for (std::size_t index = 0; index < event.erasedConnections.size(); ++index) {
                    const auto id = event.erasedConnectionIds[index];
                    row(output, event.sequence, ordinal, "edit", {}, {}, "connection", "before",
                        std::to_string(id), connectionJson(id, event.erasedConnections[index]));
                }
                for (const auto& node : event.afterNodes)
                    row(output, event.sequence, ordinal, "edit", {}, {}, "node", "after",
                        std::to_string(node.id), nodeJson(node));
                for (std::size_t index = 0; index < event.createdConnections.size(); ++index) {
                    const auto id = event.createdConnectionIds[index];
                    row(output, event.sequence, ordinal, "edit", {}, {}, "connection", "after",
                        std::to_string(id), connectionJson(id, event.createdConnections[index]));
                }
                for (const auto& link : event.lineages)
                    row(output, event.sequence, ordinal, "lineage", {}, {}, "node", "before",
                        std::to_string(link.before), "{\"to_node_id\":" + std::to_string(link.after) +
                        ",\"relation\":\"" + (link.merge ? "merge" : "split") +
                        "\",\"coordinates\":" + integers(link.coordinates) + '}');
                for (auto first = event.prunedOperandBoundaries.begin(); first != event.prunedOperandBoundaries.end();) {
                    const auto last = std::upper_bound(first, event.prunedOperandBoundaries.end(), first->connection,
                        [](uint64_t connection, const auto& fact) { return connection < fact.connection; });
                    const auto& old = event.erasedConnections.at(first->erasedIndex);
                    const bool surviving = finalUnchangedNode(old.target) &&
                        (old.source ? finalUnchangedNode(*old.source) :
                         std::all_of(old.candidates.begin(), old.candidates.end(),
                                     finalUnchangedNode));
                    if (surviving && !edges.contains(&old)) {
                        for (auto fact = first; fact != last; ++fact) {
                            const auto& mutation = operandMutations.at(static_cast<std::size_t>(fact->mutation - 1));
                            const auto steps = std::span<const PrunedOperandPathStep>(event.prunedOperandPaths).subspan(
                                fact->pathOffset, fact->pathCount);
                            std::string path = "[";
                            for (const auto& step : steps) {
                                if (path.size() != 1) path += ',';
                                path += "{\"value_id\":" + std::to_string(step.value) +
                                    ",\"value_generation\":" + std::to_string(step.valueGeneration) +
                                    ",\"definition_operation_id\":" + std::to_string(step.definition) +
                                    ",\"definition_operation_generation\":" + std::to_string(step.definitionGeneration) +
                                    ",\"operand_index\":" + std::to_string(step.operand) +
                                    ",\"operand_value_id\":" + std::to_string(step.operandValue) +
                                    ",\"operand_value_generation\":" + std::to_string(step.operandValueGeneration) + '}';
                            }
                            path += ']';
                            const auto detail = "{\"cause\":\"pruned_operand_boundary\",\"connection_id\":" +
                                std::to_string(fact->connection) + ",\"mutation_id\":" + std::to_string(fact->mutation) +
                                ",\"source_node_id\":" + std::to_string(fact->source) +
                                ",\"target_node_id\":" + std::to_string(fact->target) +
                                ",\"value_id\":" + std::to_string(mutation.beforeValue.index) +
                                ",\"value_generation\":" + std::to_string(mutation.beforeValue.generation) +
                                ",\"operation_id\":" + std::to_string(mutation.operation.index) +
                                ",\"operation_generation\":" + std::to_string(mutation.operation.generation) +
                                ",\"operand_index\":" + std::to_string(mutation.beforeSlot) +
                                ",\"support_kind\":" + quote(connectionEvidenceKind(static_cast<uint8_t>(fact->support.kind))) +
                                ",\"boundary_kind\":" +
                                (fact->support.kind == static_cast<uint32_t>(ConnectionCauseKind::boundaryUse)
                                    ? quote(decisionTexts[fact->support.boundaryKind]) : std::string("null")) +
                                ",\"reference_target_node_id\":" + std::to_string(fact->support.referenceTarget) +
                                ",\"reference_operation_id\":" + std::to_string(fact->support.referenceOperation) +
                                ",\"reference_operation_generation\":" + std::to_string(fact->support.referenceOperationGeneration) +
                                ",\"reference_operand_index\":" +
                                (fact->support.referenceOperand == std::numeric_limits<uint32_t>::max()
                                    ? std::string("null") : std::to_string(fact->support.referenceOperand)) +
                                ",\"value_definition_operation_id\":" + std::to_string(fact->support.valueDefinition) +
                                ",\"value_definition_operation_generation\":" + std::to_string(fact->support.valueDefinitionGeneration) +
                                ",\"path\":" + path + '}';
                            row(output, event.sequence, ordinal, "evidence", {}, "pruned_operand_boundary",
                                "connection", "before", std::to_string(fact->connection), detail);
                            ++connectionRemovalEvidenceRecordCount;
                        }
                        ++connectionRemovalEvidenceConnectionCount;
                    }
                    first = last;
                }
                for (auto first = event.deadAnchorBoundaries.begin(); first != event.deadAnchorBoundaries.end();) {
                    const auto last = std::upper_bound(first, event.deadAnchorBoundaries.end(), first->connection,
                        [](uint64_t connection, const auto& fact) { return connection < fact.connection; });
                    const auto& old = event.erasedConnections.at(first->erasedIndex);
                    const bool surviving = finalUnchangedNode(old.target) &&
                        (old.source ? finalUnchangedNode(*old.source) :
                         std::all_of(old.candidates.begin(), old.candidates.end(),
                                     finalUnchangedNode));
                    const bool exported = std::all_of(first, last, [&](const auto& fact) {
                        return exportedAnchorRemovalIds.at(static_cast<std::size_t>(fact.mutation - 1)) != 0;
                    });
                    if (surviving && exported && !edges.contains(&old)) {
                        for (auto fact = first; fact != last; ++fact) {
                            const auto steps = std::span<const PrunedOperandPathStep>(event.deadAnchorPaths).subspan(
                                fact->pathOffset, fact->pathCount);
                            std::string path = "[";
                            for (const auto& step : steps) {
                                if (path.size() != 1) path += ',';
                                path += "{\"value_id\":" + std::to_string(step.value) +
                                    ",\"value_generation\":" + std::to_string(step.valueGeneration) +
                                    ",\"definition_operation_id\":" + std::to_string(step.definition) +
                                    ",\"definition_operation_generation\":" + std::to_string(step.definitionGeneration) +
                                    ",\"operand_index\":" + std::to_string(step.operand) +
                                    ",\"operand_value_id\":" + std::to_string(step.operandValue) +
                                    ",\"operand_value_generation\":" + std::to_string(step.operandValueGeneration) + '}';
                            }
                            path += ']';
                            const auto detail = "{\"cause\":\"dead_anchor_cone\",\"connection_id\":" +
                                std::to_string(fact->connection) + ",\"anchor_removal_id\":" +
                                std::to_string(exportedAnchorRemovalIds.at(static_cast<std::size_t>(fact->mutation - 1))) +
                                ",\"source_node_id\":" + std::to_string(fact->source) +
                                ",\"target_node_id\":" + std::to_string(fact->target) +
                                ",\"support_kind\":" + quote(connectionEvidenceKind(static_cast<uint8_t>(fact->support.kind))) +
                                ",\"boundary_kind\":" +
                                (fact->support.kind == static_cast<uint32_t>(ConnectionCauseKind::boundaryUse)
                                    ? quote(decisionTexts[fact->support.boundaryKind]) : std::string("null")) +
                                ",\"reference_target_node_id\":" + std::to_string(fact->support.referenceTarget) +
                                ",\"reference_operation_id\":" + std::to_string(fact->support.referenceOperation) +
                                ",\"reference_operation_generation\":" + std::to_string(fact->support.referenceOperationGeneration) +
                                ",\"reference_operand_index\":" +
                                (fact->support.referenceOperand == std::numeric_limits<uint32_t>::max()
                                    ? std::string("null") : std::to_string(fact->support.referenceOperand)) +
                                ",\"value_definition_operation_id\":" + std::to_string(fact->support.valueDefinition) +
                                ",\"value_definition_operation_generation\":" + std::to_string(fact->support.valueDefinitionGeneration) +
                                ",\"path\":" + path + '}';
                            row(output, event.sequence, ordinal, "evidence", {}, "dead_anchor_cone",
                                "connection", "before", std::to_string(fact->connection), detail);
                            ++connectionRemovalEvidenceRecordCount;
                            ++connectionAnchorRemovalEvidenceRecordCount;
                        }
                        ++connectionRemovalEvidenceConnectionCount;
                        ++connectionAnchorRemovalEvidenceConnectionCount;
                    }
                    first = last;
                }
                for (auto first = event.operationPathRemovals.begin(); first != event.operationPathRemovals.end();) {
                    const auto last = std::upper_bound(first, event.operationPathRemovals.end(),
                        std::tie(first->evidence.connectionId, first->evidence.connectionTarget),
                        [](const auto& key, const auto& fact) {
                            return key < std::tie(fact.evidence.connectionId, fact.evidence.connectionTarget);
                        });
                    const auto& old = event.erasedConnections.at(first->erasedIndex);
                    const bool surviving = finalUnchangedNode(old.target) &&
                        (old.source ? finalUnchangedNode(*old.source) :
                         (!old.candidates.empty() && std::all_of(old.candidates.begin(), old.candidates.end(),
                             finalUnchangedNode)));
                    if (surviving && !edges.contains(&old)) {
                        for (auto fact = first; fact != last; ++fact) {
                            const auto& evidence = fact->evidence;
                            std::string path = "[";
                            for (std::size_t index = 0; index + 1 < evidence.path.size(); ++index) {
                                if (index) path += ',';
                                const auto& position = evidence.path[index];
                                const auto& next = evidence.path[index + 1];
                                path += "{\"value_id\":" + std::to_string(position.value) +
                                    ",\"value_generation\":" + std::to_string(position.valueGeneration) +
                                    ",\"definition_operation_id\":" + std::to_string(next.user) +
                                    ",\"definition_operation_generation\":" + std::to_string(next.userGeneration) +
                                    ",\"operand_index\":" + std::to_string(next.operand) +
                                    ",\"operand_value_id\":" + std::to_string(next.value) +
                                    ",\"operand_value_generation\":" + std::to_string(next.valueGeneration) + '}';
                            }
                            path += ']';
                            const auto detail = "{\"cause\":\"removed_operation_path\",\"connection_id\":" +
                                std::to_string(evidence.connectionId) +
                                ",\"removed_operation_id\":" + std::to_string(fact->operation.index) +
                                ",\"removed_operation_generation\":" + std::to_string(fact->operation.generation) +
                                ",\"source_node_id\":" + std::to_string(evidence.supportingNode) +
                                ",\"target_node_id\":" + std::to_string(evidence.connectionTarget) +
                                ",\"value_id\":" + std::to_string(evidence.value) +
                                ",\"value_generation\":" + std::to_string(evidence.valueGeneration) +
                                ",\"operation_id\":" + std::to_string(evidence.operation) +
                                ",\"operation_generation\":" + std::to_string(evidence.operationGeneration) +
                                ",\"operand_index\":" + std::to_string(evidence.operand) +
                                ",\"support_kind\":" + quote(connectionEvidenceKind(evidence.kind)) +
                                ",\"boundary_kind\":" +
                                (evidence.kind == static_cast<uint8_t>(ConnectionCauseKind::boundaryUse)
                                    ? quote(evidence.boundaryKind) : std::string("null")) +
                                ",\"reference_target_node_id\":" + std::to_string(evidence.referenceTarget) +
                                ",\"reference_operation_id\":" + std::to_string(evidence.referenceOperation) +
                                ",\"reference_operation_generation\":" + std::to_string(evidence.referenceOperationGeneration) +
                                ",\"reference_operand_index\":" +
                                (evidence.referenceOperand == std::numeric_limits<uint32_t>::max()
                                    ? std::string("null") : std::to_string(evidence.referenceOperand)) +
                                ",\"value_definition_operation_id\":" + std::to_string(evidence.valueDefinition) +
                                ",\"value_definition_operation_generation\":" + std::to_string(evidence.valueDefinitionGeneration) +
                                ",\"root_value_id\":" + std::to_string(evidence.path.front().value) +
                                ",\"root_value_generation\":" + std::to_string(evidence.path.front().valueGeneration) +
                                ",\"root_user_operation_id\":" + std::to_string(evidence.path.front().user) +
                                ",\"root_user_operation_generation\":" +
                                    std::to_string(evidence.path.front().userGeneration) +
                                ",\"root_operand_index\":" +
                                    (evidence.path.front().operand == std::numeric_limits<uint32_t>::max()
                                        ? std::string("null") : std::to_string(evidence.path.front().operand)) +
                                ",\"path\":" + path + '}';
                            row(output, event.sequence, ordinal, "evidence", {}, "removed_operation_path",
                                "connection", "before", std::to_string(evidence.connectionId), detail);
                            ++connectionRemovalEvidenceRecordCount;
                            ++connectionOperationRemovalEvidenceRecordCount;
                        }
                        ++connectionRemovalEvidenceConnectionCount;
                        ++connectionOperationRemovalEvidenceConnectionCount;
                    }
                    first = last;
                }
                for (const auto& evidence : event.candidatePrunes) {
                    row(output, event.sequence, ordinal, "evidence", {}, "candidate_pruned_by_node_deletion",
                        "connection", "after", std::to_string(event.createdConnectionIds[evidence.createdIndex]),
                        "{\"phase\":\"pass-transition\",\"cause\":\"candidate_pruned_by_node_deletion\",\"event_sequence\":" +
                        std::to_string(event.sequence) + ",\"source_connection_id\":" +
                        std::to_string(event.erasedConnectionIds[evidence.sourceIndex]) +
                        ",\"deleted_node_ids\":" + integers(evidence.deletedNodes) + '}');
                }
                for (std::size_t createdIndex = 0; createdIndex < event.createdConnections.size(); ++createdIndex) {
                    const auto prune = std::lower_bound(event.candidatePrunes.begin(), event.candidatePrunes.end(), createdIndex,
                        [](const auto& evidence, std::size_t index) { return evidence.createdIndex < index; });
                    if (prune != event.candidatePrunes.end() && prune->createdIndex == createdIndex) continue;
                    const auto& created = event.createdConnections[createdIndex];
                    if (created.kind != "dependency") continue;
                    const auto targetRetirements = retirementsByTarget.find(created.target);
                    if (targetRetirements == retirementsByTarget.end()) continue;
                    const auto connectionId = event.createdConnectionIds[createdIndex];
                    const auto firstEvidence = std::lower_bound(connectionEvidence.begin(), connectionEvidence.end(), connectionId,
                        [](const auto& evidence, uint64_t id) { return evidence.connectionId < id; });
                    const auto lastEvidence = std::upper_bound(firstEvidence, connectionEvidence.end(), connectionId,
                        [](uint64_t id, const auto& evidence) { return id < evidence.connectionId; });
                    bool explained = false;
                    for (auto support = firstEvidence; support != lastEvidence && !explained; ++support) {
                        if (!support->supportingNode || support->kind == static_cast<uint8_t>(ConnectionCauseKind::missingBoundary))
                            continue;
                        for (const auto boundaryIndex : targetRetirements->second) {
                            const auto& boundary = retiredBoundaries[boundaryIndex];
                            if (boundary.event != event.sequence || graph.semanticTree()->contains(boundary.source)) continue;
                            const auto sourceNode = std::lower_bound(event.beforeNodes.begin(), event.beforeNodes.end(), boundary.source,
                                [](const auto& node, SemanticId source) { return node.id < source; });
                            if (sourceNode == event.beforeNodes.end() || sourceNode->id != boundary.source) continue;
                            const auto pathStart = std::find_if(support->path.begin(), support->path.end(), [&](const auto& pathValue) {
                                return pathValue.value == boundary.value.index && pathValue.valueGeneration == boundary.value.generation &&
                                    (!boundary.user || (pathValue.user == boundary.user.index &&
                                     pathValue.userGeneration == boundary.user.generation &&
                                     (boundary.operand == noSlot || pathValue.operand == boundary.operand)));
                            });
                            if (pathStart == support->path.end()) continue;
                            // Retiring an exact native use can expose different
                            // owners of the same value without traversing a def.
                            // A named or wildcard boundary cannot prove that use.
                            if (pathStart + 1 == support->path.end() &&
                                (!boundary.user || boundary.operand == noSlot)) continue;
                            const auto firstOld = std::lower_bound(event.erasedConnections.begin(), event.erasedConnections.end(), created.target,
                                [](const auto& edge, SemanticId target) { return edge.target < target; });
                            const auto lastOld = std::upper_bound(firstOld, event.erasedConnections.end(), created.target,
                                [](SemanticId target, const auto& edge) { return target < edge.target; });
                            const auto old = std::find_if(firstOld, lastOld, [&](const auto& edge) {
                                return edge.kind == "dependency" &&
                                    (edge.source == boundary.source || std::binary_search(edge.candidates.begin(), edge.candidates.end(), boundary.source));
                            });
                            if (old == lastOld) continue;
                            const auto oldIndex = static_cast<std::size_t>(old - event.erasedConnections.begin());
                            if (event.erasedConnectionIds[oldIndex] > beforeEdges) continue;
                            const auto finalValue = support->path.back();
                            const auto supported = [&](SemanticId source) {
                                return std::any_of(firstEvidence, lastEvidence, [&](const auto& witness) {
                                    return witness.connectionId == connectionId && witness.supportingNode == source &&
                                        witness.kind != static_cast<uint8_t>(ConnectionCauseKind::missingBoundary) &&
                                        witness.value == finalValue.value && witness.valueGeneration == finalValue.valueGeneration &&
                                        witness.operation == finalValue.user && witness.operationGeneration == finalValue.userGeneration &&
                                        witness.operand == finalValue.operand;
                                });
                            };
                            if (created.source ? !supported(*created.source) :
                                (created.candidates.empty() || !std::all_of(created.candidates.begin(), created.candidates.end(), supported))) continue;
                            std::string path = "[";
                            bool validPath = true;
                            for (auto position = pathStart; position + 1 != support->path.end(); ++position) {
                                const auto next = position + 1;
                                const ValueId value{position->value, position->valueGeneration, graph.id()};
                                const OperationId operation{next->user, next->userGeneration, graph.id()};
                                if (graph.valueDef(value) != operation || next->operand == noSlot ||
                                    next->operand >= graph.opOperands(operation).size() ||
                                    graph.opOperands(operation)[next->operand] != ValueId{next->value, next->valueGeneration, graph.id()}) {
                                    validPath = false; break;
                                }
                                if (position != pathStart) path += ',';
                                path += "{\"value_id\":" + std::to_string(position->value) +
                                    ",\"value_generation\":" + std::to_string(position->valueGeneration) +
                                    ",\"definition_operation_id\":" + std::to_string(next->user) +
                                    ",\"definition_operation_generation\":" + std::to_string(next->userGeneration) +
                                    ",\"operand_index\":" + std::to_string(next->operand) +
                                    ",\"operand_value_id\":" + std::to_string(next->value) +
                                    ",\"operand_value_generation\":" + std::to_string(next->valueGeneration) + '}';
                            }
                            if (!validPath) continue;
                            path += ']';
                            const auto detail = "{\"phase\":\"pass-transition\",\"cause\":\"dependency_exposed_by_boundary_retirement\",\"event_sequence\":" +
                                std::to_string(event.sequence) + ",\"source_connection_id\":" +
                                std::to_string(event.erasedConnectionIds[oldIndex]) +
                                ",\"boundary_id\":" + std::to_string(boundaryIndex + 1) +
                                ",\"supporting_node_id\":" + std::to_string(support->supportingNode) +
                                ",\"start_context\":{\"operation_id\":" + std::to_string(pathStart->user) +
                                ",\"operation_generation\":" + std::to_string(pathStart->userGeneration) +
                                ",\"operand_index\":" + (pathStart->operand == noSlot ? std::string("null") : std::to_string(pathStart->operand)) +
                                "},\"path\":" + path + '}';
                            row(output, event.sequence, ordinal, "evidence", {}, "dependency_exposed_by_boundary_retirement",
                                "connection", "after", std::to_string(connectionId), detail);
                            ++boundaryTransitionCount;
                            explained = true;
                            break;
                        }
                    }
                }
            }
            std::string footer = "{\"eventCount\":" + std::to_string(sequence) +
                ",\"decisionCount\":" + std::to_string(decisions.size() + operationRemovalDecisions) +
                ",\"mutationRecordCount\":" + std::to_string(operandMutations.size()) +
                ",\"beforeNodeCount\":" + std::to_string(beforeNodes) + ",\"beforeConnectionCount\":" + std::to_string(beforeEdges) +
                ",\"afterNodeCount\":" + std::to_string(cachedNodeCount) + ",\"afterConnectionCount\":" + std::to_string(edges.size()) +
                ",\"nodeInventoryComplete\":true,\"connectionCoverage\":" + std::string(coverage) +
                ",\"complete\":true,\"replayComplete\":true";
            if (options.connectionEvidenceAtFinish) {
                footer += ",\"connectionEvidenceRequestCount\":" + std::to_string(connectionEvidenceRequests) +
                    ",\"connectionEvidenceConnectionCount\":" + std::to_string(connectionEvidenceConnections) +
                    ",\"connectionEvidenceRecordCount\":" + std::to_string(connectionEvidence.size()) +
                    ",\"connectionEvidenceMutationMatchCount\":" + std::to_string(connectionEvidenceMutationMatches) +
                    ",\"connectionEvidenceMissingSupportCount\":" + std::to_string(missingConnectionEvidence);
            }
            if (livenessProvenanceCount)
                footer += ",\"livenessProvenanceCount\":" + std::to_string(livenessProvenanceCount);
            if (relocationCount)
                footer += ",\"relocationRecordCount\":" + std::to_string(relocationCount);
            std::size_t connectionTransitionEvidenceCount = 0;
            for (const auto& event : journal) connectionTransitionEvidenceCount += event.candidatePrunes.size();
            connectionTransitionEvidenceCount += boundaryTransitionCount;
            footer += ",\"connectionTransitionEvidenceCount\":" + std::to_string(connectionTransitionEvidenceCount);
            if (options.connectionEvidenceAtFinish)
                footer += ",\"boundaryRetirementRecordCount\":" + std::to_string(retiredBoundaries.size()) +
                    ",\"connectionRemovalEvidenceRecordCount\":" + std::to_string(connectionRemovalEvidenceRecordCount) +
                    ",\"connectionRemovalEvidenceConnectionCount\":" + std::to_string(connectionRemovalEvidenceConnectionCount) +
                    ",\"anchorRemovalRecordCount\":" + std::to_string(anchorRemovalRecordCount) +
                    ",\"connectionAnchorRemovalEvidenceRecordCount\":" + std::to_string(connectionAnchorRemovalEvidenceRecordCount) +
                    ",\"connectionAnchorRemovalEvidenceConnectionCount\":" + std::to_string(connectionAnchorRemovalEvidenceConnectionCount) +
                    ",\"connectionOperationRemovalEvidenceRecordCount\":" +
                        std::to_string(connectionOperationRemovalEvidenceRecordCount) +
                    ",\"connectionOperationRemovalEvidenceConnectionCount\":" +
                        std::to_string(connectionOperationRemovalEvidenceConnectionCount);
            row(output, sequence, ordinal, "footer", {}, {}, {}, {}, {}, footer + '}');
            output.flush(); check(output);
            output.close(); check(output);
            std::filesystem::rename(spoolPath, options.directory / "evolution.tsv");
            std::error_code ignored;
            std::filesystem::remove(livenessSpoolPath, ignored);
        } catch (...) {
            output.close();
            std::error_code ignored;
            std::filesystem::remove(spoolPath, ignored);
            throw;
        }
    }
    void finish(std::string_view stage) {
        if (done) throw std::logic_error("public SemanticNode exchange already finished");
        if (publicationFailed) throw std::logic_error("cannot finish an incomplete public SemanticNode cache publication");
        if (active) throw std::logic_error("cannot finish an active public SemanticNode transaction");
        std::vector<ConnectionEvidenceRequest> evidenceRequests;
        std::vector<ConnectionEvidence> connectionEvidence;
        if (options.connectionEvidenceAtFinish) {
            const auto* tree = graph.semanticTree();
            for (const auto& event : journal)
                for (std::size_t index = 0; index < event.createdConnections.size(); ++index) {
                    const auto& edge = event.createdConnections[index];
                    if (edge.kind != "dependency" || !tree->contains(edge.target)) continue;
                    if (edge.source && !tree->contains(*edge.source)) continue;
                    if (std::any_of(edge.candidates.begin(), edge.candidates.end(),
                                    [&](SemanticId candidate) { return !tree->contains(candidate); })) continue;
                    evidenceRequests.push_back({edge, event.createdConnectionIds[index]});
                }
            std::sort(evidenceRequests.begin(), evidenceRequests.end(), [](const auto& left, const auto& right) {
                return left.connection < right.connection;
            });
            if (std::adjacent_find(evidenceRequests.begin(), evidenceRequests.end(), [](const auto& left, const auto& right) {
                    return left.connection == right.connection;
                }) != evidenceRequests.end())
                throw std::logic_error("duplicate connection evidence request");
            connectionEvidence.reserve(evidenceRequests.size());
        }
        const auto coverage = options.validateAtFinish ?
            coverageJson(verify(evidenceRequests, options.connectionEvidenceAtFinish ? &connectionEvidence : nullptr)) :
            cachedCoverage();
        writeInventory("after.", edges, afterSnapshot, stage, coverage);
        if (relocationSpool.is_open()) {
            relocationSpool.close();
            check(relocationSpool);
        }
        if (relocationCount)
            std::filesystem::rename(relocationSpoolPath, options.directory / "relocations.tsv");
        try {
            writeEvolution(coverage, connectionEvidence, evidenceRequests.size());
        } catch (...) {
            if (relocationCount) {
                std::error_code error;
                std::filesystem::rename(options.directory / "relocations.tsv", relocationSpoolPath, error);
                if (error) publicationFailed = true;
            }
            throw;
        }
        graph.setSemanticExchangeObserver(nullptr); observing = false; done = true;
        nodes.clear();
        edges.clear();
        journal.clear();
        initialNodes.clear();
        initialConnections.clear();
        operationTargetVisits.clear();
        cachedNodeCount = 0;
        decisions.clear();
        decisionBlockers.clear();
        decisionTextIds.clear();
        decisionTexts.clear();
    }
};

SemanticNodeExchange::SemanticNodeExchange(Graph& graph, SemanticExchangeOptions options)
    : impl_(std::make_unique<Impl>(graph, std::move(options))) {
    graph.setSemanticExchangeObserver(this); impl_->observing = true;
}
SemanticNodeExchange::~SemanticNodeExchange() = default;
void SemanticNodeExchange::begin(std::string_view pass, std::string_view reason) {
    if (impl_->active || impl_->done || impl_->publicationFailed || reason.empty()) throw std::logic_error("invalid public SemanticNode transaction begin");
    if (impl_->options.diagnosticOperationRemovalOnly) {
        impl_->pass = pass;
        impl_->reason = reason;
        impl_->active = true;
        return;
    }
    try {
        impl_->ensureDerivedIndexes();
        impl_->flushLiveness();
        if (impl_->livenessSpool.is_open()) {
            impl_->livenessSpool.flush();
            check(impl_->livenessSpool);
        }
        impl_->livenessProvenanceCheckpoint = impl_->livenessProvenanceCount;
        impl_->livenessBindingCheckpoint = impl_->livenessBindings.size();
        impl_->livenessResidualOwnerCheckpoint = impl_->livenessResidualOwners.size();
        std::error_code livenessSizeError;
        if (std::filesystem::exists(impl_->livenessSpoolPath, livenessSizeError))
            impl_->livenessSpoolCheckpoint = std::filesystem::file_size(impl_->livenessSpoolPath, livenessSizeError);
        else impl_->livenessSpoolCheckpoint = 0;
        if (livenessSizeError) throw std::filesystem::filesystem_error(
            "unable to checkpoint SemanticNode liveness provenance", impl_->livenessSpoolPath, livenessSizeError);
        impl_->decisionCheckpoint = impl_->decisions.size();
        impl_->decisionBlockerCheckpoint = impl_->decisionBlockers.size();
        impl_->operationRemovalCheckpoint = impl_->operationRemovalUndo.size();
        impl_->operandMutationCheckpoint = impl_->operandMutations.size();
        impl_->anchorRemovalCheckpoint = impl_->anchorRemovals.size();
        impl_->retiredBoundaryCheckpoint = impl_->retiredBoundaries.size();
        impl_->operandOwnerIdCheckpoint = impl_->operandMutationOwnerIds.size();
        impl_->operandOwnerSetCheckpoint = impl_->operandMutationOwnerSets.size();
        if (++impl_->operationRemovalEpoch == 0) {
            std::fill(impl_->operationRemovalEpochs.begin(), impl_->operationRemovalEpochs.end(), 0);
            impl_->operationRemovalEpoch = 1;
        }
        impl_->decisionPass = impl_->internDecisionText(pass);
        impl_->pass = pass; impl_->reason = reason; impl_->active = true;
    } catch (...) {
        impl_->publicationFailed = true;
        throw;
    }
}

void SemanticNodeExchange::decision(SemanticId node, std::string_view outcome, std::string_view reason,
                                    std::span<const SemanticId> blockers, std::optional<uint64_t> update,
                                    std::optional<uint64_t> axis, SemanticDecisionWitness witness,
                                    std::optional<SemanticNodeDceDeletionEvidence> deletionEvidence) {
    if (impl_->options.diagnosticOperationRemovalOnly) return;
    if (!impl_->active || impl_->done || node >= impl_->initialNodeCapacity ||
        !impl_->hasCachedNode(node) || reason.empty() ||
        (outcome != "retain" && outcome != "replace" && outcome != "delete"))
        throw std::logic_error("invalid public SemanticNode pass decision");
    if (deletionEvidence && (outcome != "delete" || !blockers.empty() || update || axis ||
        witness.anchorValue || witness.operation || witness.demandingOperation ||
        deletionEvidence->demandedAnchorCount > deletionEvidence->anchorCount ||
        deletionEvidence->liveOwnedOperationCount > deletionEvidence->ownedOperationCount))
        throw std::logic_error("invalid structured DCE deletion evidence");
    for (const auto blocker : blockers)
        if (blocker >= impl_->initialNodeCapacity || !impl_->hasCachedNode(blocker))
            throw std::logic_error("decision blocker is not in the pass inventory");
    if (blockers.size() > std::numeric_limits<uint32_t>::max())
        throw std::length_error("too many public SemanticNode decision blockers");
    if (reason != impl_->lastDecisionReason) {
        impl_->lastDecisionReasonId = impl_->internDecisionText(reason);
        impl_->lastDecisionReason = impl_->decisionTexts[impl_->lastDecisionReasonId];
    }
    const auto blockerOffset = impl_->decisionBlockers.size();
    if (blockers.size() > 1) impl_->decisionBlockers.insert(impl_->decisionBlockers.end(), blockers.begin(), blockers.end());
    try {
        // A few extra rewrite decisions must not double a multi-million-row
        // buffer. Bound spare capacity while preserving every captured row.
        if (impl_->decisions.size() == impl_->decisions.capacity()) {
            const auto count = impl_->decisions.size();
            const auto available = impl_->decisions.max_size() - count;
            if (!available) throw std::length_error("too many public SemanticNode decisions");
            impl_->decisions.reserve(count + std::min(std::max(count / 32, std::size_t{1}), available));
        }
        Impl::Decision decision{node, impl_->decisionPass, impl_->lastDecisionReasonId, witness,
            blockers.size() == 1 ? blockers.front() : blockerOffset, update.value_or(0), axis.value_or(0),
            static_cast<uint32_t>(blockers.size()), static_cast<uint8_t>(outcome == "retain" ? 0 : outcome == "replace" ? 1 : 2),
            static_cast<uint8_t>((update ? 1 : 0) | (axis ? 2 : 0))};
        if (deletionEvidence) {
            const auto& evidence = *deletionEvidence;
            decision.blockersData = static_cast<uint64_t>(evidence.anchorCount) |
                (static_cast<uint64_t>(evidence.demandedAnchorCount) << 32);
            decision.update = static_cast<uint64_t>(evidence.ownedOperationCount) |
                (static_cast<uint64_t>(evidence.liveOwnedOperationCount) << 32);
            decision.axis = 0;
            decision.blockerCount = static_cast<uint32_t>((evidence.stateFamily ? 1 : 0) |
                (evidence.memoryNode ? 2 : 0) | (evidence.portRoot ? 4 : 0) |
                (evidence.protectedBoundaryRoot ? 8 : 0) | (evidence.zeroWidthBoundary ? 16 : 0));
            decision.ordinals |= 4;
        }
        impl_->decisions.push_back(decision);
    } catch (...) { impl_->decisionBlockers.resize(blockerOffset); throw; }
}
void SemanticNodeExchange::operationRemoved(OperationId operation, std::span<const SemanticId> owners) {
    impl_->operationRemoved(operation, owners);
}
void SemanticNodeExchange::operationRemovalPreparing(OperationId operation, std::span<const SemanticId> owners) {
    impl_->operationRemovalPreparing(operation, owners);
}
void SemanticNodeExchange::prepareOperationRemovals(std::span<const OperationId> operations,
                                                   std::span<const SemanticId> retiredNodes) {
    impl_->prepareOperationRemovals(operations, retiredNodes);
}
void SemanticNodeExchange::nodeBoundaryRetiring(const SemanticBoundaryUse& use) {
    impl_->nodeBoundaryRetiring(use);
}
void SemanticNodeExchange::nodeAnchorRetiring(SemanticId node, ValueId value) {
    impl_->nodeAnchorRetiring(node, value);
}
void SemanticNodeExchange::livenessRoot(const SemanticLivenessRoot& root) { if (!impl_->options.diagnosticOperationRemovalOnly) impl_->livenessRoot(root); }
void SemanticNodeExchange::livenessEdge(const SemanticLivenessEdge& edge) { if (!impl_->options.diagnosticOperationRemovalOnly) impl_->livenessEdge(edge); }
void SemanticNodeExchange::livenessStart(const SemanticLivenessStart& start) { if (!impl_->options.diagnosticOperationRemovalOnly) impl_->livenessStart(start); }
void SemanticNodeExchange::livenessResidual(const SemanticLivenessResidual& residual) { if (!impl_->options.diagnosticOperationRemovalOnly) impl_->livenessResidual(residual); }
void SemanticNodeExchange::livenessInputPort(const SemanticLivenessInputPort& port) { if (!impl_->options.diagnosticOperationRemovalOnly) impl_->livenessInputPort(port); }
void SemanticNodeExchange::livenessBoundary(const SemanticBoundaryUse& use) { if (!impl_->options.diagnosticOperationRemovalOnly) impl_->livenessBoundary(use); }
void SemanticNodeExchange::livenessBinding(const SemanticBinding& binding) { if (!impl_->options.diagnosticOperationRemovalOnly) impl_->livenessBinding(binding); }
void SemanticNodeExchange::prepareOperandRewrites(OperationId operation) { impl_->prepareOperandRewrites(operation); }
void SemanticNodeExchange::operandRewritten(OperationId operation, uint32_t beforeSlot, ValueId beforeValue, uint32_t afterSlot,
                                             ValueId afterValue, std::string_view reason) {
    impl_->operandRewritten(operation, beforeSlot, beforeValue, afterSlot, afterValue, reason);
}
void SemanticNodeExchange::touch(SemanticId id, bool forced) { impl_->touch(id, forced); }
void SemanticNodeExchange::valueDependenciesChanged(ValueId value) { impl_->valueDependenciesChanged(value); }
void SemanticNodeExchange::added(SemanticId id) {
    if (impl_->options.diagnosticOperationRemovalOnly) return;
    impl_->clearPreparedOperandRewrites();
    if (!impl_->active || impl_->done ||
        (id < impl_->nodeFlags.size() && (impl_->nodeFlags[id] & (Impl::nodeLive | Impl::nodeDirty))))
        throw std::logic_error("invalid public SemanticNode addition");
    if (id >= impl_->nodeFlags.size()) impl_->nodeFlags.resize(static_cast<std::size_t>(id) + 1);
    impl_->pendingIds.push_back(id);
    impl_->nodeFlags[id] |= Impl::nodeDirty;
}
void SemanticNodeExchange::commit() { impl_->commit(); }
void SemanticNodeExchange::commitFinal() { impl_->commit(true); }
void SemanticNodeExchange::abort() noexcept { impl_->abort(); }
void SemanticNodeExchange::boundary(std::string_view, std::string_view) {
    if (impl_->active || impl_->done)
        throw std::logic_error("public SemanticNode boundary requires a committed, active exchange");
}
void SemanticNodeExchange::lineage(SemanticId before, SemanticId after, std::span<const int64_t> coordinates) {
    if (impl_->options.diagnosticOperationRemovalOnly) return;
    if (!impl_->active) throw std::logic_error("lineage requires an active public SemanticNode transaction");
    impl_->touch(before, true);
    impl_->touch(after, true);
    std::vector<int64_t> coordinateCopy(coordinates.begin(), coordinates.end());
    if (!impl_->lineageKeys.emplace(before, after, coordinateCopy, false).second)
        throw std::logic_error("duplicate native public lineage");
    impl_->lineages.push_back({before, after, std::move(coordinateCopy)});
}
void SemanticNodeExchange::relocatedNode(const Graph& source, SemanticId before, SemanticId after,
                                        std::span<const std::string> instancePath, bool reusedPort) {
    if (impl_->options.diagnosticOperationRemovalOnly) return;
    if (!impl_->active || impl_->pass != "hier-flatten" || &source.owner() != &impl_->graph.owner() ||
        &source == &impl_->graph || !source.semanticTree() || !source.semanticTree()->contains(before) ||
        !impl_->graph.semanticTree() || !impl_->graph.semanticTree()->contains(after) || instancePath.empty())
        throw std::logic_error("invalid public SemanticNode hierarchy relocation");
    impl_->touch(after, false);
    auto& out = impl_->relocationSpool;
    if (!out.is_open()) {
        out.clear();
        out.open(impl_->relocationSpoolPath, std::ios::app);
        check(out);
        if (!impl_->relocationCount) {
            out << "#meta\t" << snapshotMetadata(impl_->graph, impl_->options.runId, impl_->options.sessionId,
                impl_->afterSnapshot, impl_->pass, "relocations") << '\n'
                << "source_graph_id\tsource_module\tsource_node_id\tinstance_path_json\ttarget_graph_id\t"
                   "target_module\ttarget_node_id\taction\n";
        }
    }
    out << source.id().index << '\t' << tsv(source.symbol()) << '\t' << before << '\t'
        << tsv(names(instancePath)) << '\t'
        << impl_->graph.id().index << '\t' << tsv(impl_->rootName) << '\t' << after << '\t'
        << (reusedPort ? "reuse-instance-port" : "copy") << '\n';
    check(out);
    ++impl_->relocationCount;
}
void SemanticNodeExchange::nodeMerged(SemanticId before, SemanticId after) {
    if (impl_->options.diagnosticOperationRemovalOnly || before == after) return;
    if (!impl_->active) throw std::logic_error("merge lineage requires an active public SemanticNode transaction");
    if (!impl_->lineageKeys.emplace(before, after, std::vector<int64_t>{}, true).second) return;
    impl_->touch(before, true);
    impl_->touch(after, true);
    impl_->lineages.push_back({before, after, {}, true});
}
void SemanticNodeExchange::finish(std::string_view stage) { impl_->finish(stage); }
bool SemanticNodeExchange::finished() const noexcept { return impl_->done; }
bool SemanticNodeExchange::diagnosticOperationRemovalOnly() const noexcept {
    return impl_->options.diagnosticOperationRemovalOnly;
}

namespace {
template<class Ref> void writeDetailRef(std::ostream& out, Ref ref) {
    if (!ref) { out << "null"; return; }
    out << "{\"index\":" << ref.index << ",\"generation\":" << ref.generation
        << ",\"graph\":{\"index\":" << ref.graph.index << ",\"generation\":" << ref.graph.generation << "}}";
}
template<class Range> void writeDetailRefs(std::ostream& out, const Range& refs) {
    out << '[';
    bool first = true;
    for (const auto ref : refs) {
        if (!first) out << ',';
        first = false;
        writeDetailRef(out, ref);
    }
    out << ']';
}
void writeDetailAttribute(std::ostream& out, AttrValueView value) {
    const auto number = [&](double entry) {
        if (!std::isfinite(entry)) throw std::runtime_error("non-finite attribute in SemanticNode details");
        out << std::setprecision(std::numeric_limits<double>::max_digits10) << entry;
    };
    const auto list = [&](std::string_view type, const auto& entries, auto write) {
        out << "{\"t\":" << quote(type) << ",\"vs\":[";
        bool first = true;
        for (const auto entry : entries) {
            if (!first) out << ',';
            first = false;
            write(entry);
        }
        out << "]}";
    };
    switch (value.kind()) {
    case AttrValueKind::Bool: out << "{\"t\":\"bool\",\"v\":" << (value.asBool() ? "true" : "false") << '}'; break;
    case AttrValueKind::Int: out << "{\"t\":\"int\",\"v\":" << value.asInt() << '}'; break;
    case AttrValueKind::Double: out << "{\"t\":\"double\",\"v\":"; number(value.asDouble()); out << '}'; break;
    case AttrValueKind::String: out << "{\"t\":\"string\",\"v\":" << quote(value.asString()) << '}'; break;
    case AttrValueKind::BoolList:
        list("bool[]", value.asBoolList(), [&](bool entry) { out << (entry ? "true" : "false"); }); break;
    case AttrValueKind::IntList:
        list("int[]", value.asIntList(), [&](int64_t entry) { out << entry; }); break;
    case AttrValueKind::DoubleList:
        list("double[]", value.asDoubleList(), number); break;
    case AttrValueKind::StringList:
        list("string[]", value.asStringList(), [&](std::string_view entry) { out << quote(entry); }); break;
    }
}
template<class Ref> bool detailRefLess(Ref left, Ref right) {
    return std::tie(left.graph.index, left.graph.generation, left.index, left.generation) <
           std::tie(right.graph.index, right.graph.generation, right.index, right.generation);
}

// This is a current-state reader. Its seed set is fixed before following actual
// users; peripheral operands/results are described without recursive expansion.
void writeSemanticNodeDetails(const Graph& graph, const std::filesystem::path& path,
                              std::span<const SemanticId> requestedIds, std::string_view run,
                              std::string_view session, std::string_view snapshot, std::string_view stage) {
    std::vector<SemanticId> requested(requestedIds.begin(), requestedIds.end());
    std::sort(requested.begin(), requested.end());
    requested.erase(std::unique(requested.begin(), requested.end()), requested.end());
    if (!requested.empty() && !requested.front()) throw std::invalid_argument("SemanticNode detail ID must be nonzero");
    const std::unordered_set<SemanticId> selected(requested.begin(), requested.end());
    std::unordered_set<ValueId, ValueIdHash> seeds, values;
    std::unordered_set<OperationId, OperationIdHash> operations;
    const auto addSeed = [&](ValueId value) { if (value) seeds.insert(value); };
    const auto addOperation = [&](OperationId operation, bool seedOperands) {
        if (!operation) return;
        operations.insert(operation);
        if (seedOperands) {
            for (const auto value : graph.opOperands(operation)) addSeed(value);
            for (const auto value : graph.opResults(operation)) addSeed(value);
        }
    };
    const auto* tree = graph.semanticTree();
    std::size_t existing = 0;
    for (const auto node : requested) if (tree->contains(node)) {
        ++existing;
        for (const auto value : graph.semanticNodeAnchors(node)) addSeed(value);
        for (const auto operation : graph.semanticNodeOperations(node)) addOperation(operation, true);
    }
    std::vector<std::size_t> bindings;
    const auto nativeBindings = graph.semanticBindings();
    for (std::size_t index = 0; index < nativeBindings.size(); ++index) {
        const auto& binding = nativeBindings[index];
        if (!selected.contains(binding.semantic)) continue;
        bindings.push_back(index);
        addSeed(binding.value);
        addOperation(binding.operation, true);
    }
    const auto nativeBoundaries = graph.semanticBoundaryUses();
    for (const auto& use : nativeBoundaries)
        if (use.source && use.target && (selected.contains(use.source) || selected.contains(use.target))) {
            addSeed(use.value);
            addOperation(use.user, false);
        }
    // Raw same-Value references include all actual owners' source contexts,
    // including selected-read/named records whose user is not a direct consumer.
    std::vector<std::size_t> boundaries;
    for (std::size_t index = 0; index < nativeBoundaries.size(); ++index) {
        const auto& use = nativeBoundaries[index];
        // Erased rows retain stale physical refs and are not active boundaries.
        // In particular, compact deliberately does not remap their value/user.
        if (!use.source || !use.target) continue;
        if (!selected.contains(use.source) && !selected.contains(use.target) && !seeds.contains(use.value)) continue;
        boundaries.push_back(index);
        addOperation(use.user, false);
    }
    for (const auto value : seeds) {
        values.insert(value);
        addOperation(graph.valueDef(value), false);
        for (const auto& user : graph.valueUsers(value)) addOperation(user.operation, false);
    }
    for (const auto operation : operations) {
        for (const auto value : graph.opOperands(operation)) if (value) values.insert(value);
        for (const auto value : graph.opResults(operation)) if (value) values.insert(value);
    }
    std::map<std::string, SemanticId> formalMap;
    std::vector<std::pair<std::string, SemanticId>> formalIdentities;
    const auto formalNames = graph.metadata("firrtl.semanticPortNames");
    const auto formalNodes = graph.metadata("firrtl.semanticPortNodes");
    const bool formalMapPresent = formalNames.has_value() || formalNodes.has_value();
    bool formalMapComplete = true;
    if (formalMapPresent) {
        const auto* names = formalNames ? std::get_if<std::vector<std::string>>(&*formalNames) : nullptr;
        const auto* nodes = formalNodes ? std::get_if<std::vector<int64_t>>(&*formalNodes) : nullptr;
        formalMapComplete = names && nodes && names->size() == nodes->size();
        if (formalMapComplete) for (std::size_t index = 0; index < names->size(); ++index) {
            const auto node = (*nodes)[index];
            if (node > 0 && static_cast<uint64_t>(node) <= std::numeric_limits<SemanticId>::max() &&
                selected.contains(static_cast<SemanticId>(node)))
                formalIdentities.emplace_back((*names)[index], static_cast<SemanticId>(node));
            if (node <= 0 || static_cast<uint64_t>(node) > std::numeric_limits<SemanticId>::max() ||
                !formalMap.emplace((*names)[index], static_cast<SemanticId>(node)).second)
                formalMapComplete = false;
        }
    }
    const auto selectedFormal = [&](std::string_view name) {
        const auto found = formalMap.find(std::string(name));
        return found != formalMap.end() && selected.contains(found->second);
    };
    struct DetailPort { std::string_view kind, name; ValueId value, output, enable; };
    std::vector<DetailPort> ports;
    for (const auto& port : graph.inputPorts())
        if (values.contains(port.value) || selectedFormal(port.name)) ports.push_back({"input", port.name, port.value, {}, {}});
    for (const auto& port : graph.outputPorts())
        if (values.contains(port.value) || selectedFormal(port.name)) ports.push_back({"output", port.name, port.value, {}, {}});
    for (const auto& port : graph.inoutPorts())
        if (values.contains(port.in) || values.contains(port.out) || values.contains(port.oe) || selectedFormal(port.name))
            ports.push_back({"inout", port.name, port.in, port.out, port.oe});
    for (const auto& port : ports)
        for (const auto value : {port.value, port.output, port.enable}) if (value) values.insert(value);

    std::vector<ValueId> orderedValues(values.begin(), values.end());
    std::vector<OperationId> orderedOperations(operations.begin(), operations.end());
    std::sort(orderedValues.begin(), orderedValues.end(), detailRefLess<ValueId>);
    std::sort(orderedOperations.begin(), orderedOperations.end(), detailRefLess<OperationId>);
    std::ofstream out(path);
    auto metadata = snapshotMetadata(graph, run, session, snapshot, stage, "node_details");
    // Reuse the inventory identity, with a distinct schema for raw native facts.
    const auto schema = metadata.find("semantic-node-exchange.v1");
    metadata.replace(schema, std::string_view("semantic-node-exchange.v1").size(), "semantic-node-details.v1");
    metadata.pop_back();
    out << "{\"record\":\"metadata\"," << metadata.substr(1)
        << ",\"graph_generation\":" << graph.id().generation
        << ",\"requested_node_ids\":" << integers(requested)
        << ",\"scope\":\"one-hop-physical-context\",\"semantic_bindings_scope\":\"requested-nodes\","
           "\"raw_boundaries_scope\":\"requested-endpoints-and-seed-values\","
           "\"raw_boundaries_active_only\":true,"
           "\"users_scope\":\"seed-values-only\",\"formal_map_present\":" << (formalMapPresent ? "true" : "false") << "}\n";
    for (const auto node : requested) {
        out << "{\"record\":\"node\",\"node_id\":" << node << ",\"exists\":" << (tree->contains(node) ? "true" : "false");
        if (tree->contains(node)) {
            const auto named = publicNode(graph, node);
            out << ",\"name_path_json\":" << names(named) << ",\"native_name\":" << quote(named.name) << ",\"anchors\":";
            writeDetailRefs(out, graph.semanticNodeAnchors(node));
            out << ",\"owned_operations\":";
            writeDetailRefs(out, graph.semanticNodeOperations(node));
        }
        out << "}\n";
    }
    for (const auto value : orderedValues) {
        out << "{\"record\":\"value\",\"value\":";
        writeDetailRef(out, value);
        out << ",\"symbol\":" << quote(graph.valueDisplayName(value)) << ",\"width\":" << graph.valueWidth(value)
            << ",\"signed\":" << (graph.valueSigned(value) ? "true" : "false")
            << ",\"type\":" << quote(toString(graph.valueType(value))) << ",\"domain\":" << quote(toString(graph.valueDomain(value)))
            << ",\"shape\":" << integers(graph.valueShape(value)) << ",\"semantic_node_ids\":" << integers(graph.valueSemanticIds(value))
            << ",\"input\":" << (graph.valueIsInput(value) ? "true" : "false")
            << ",\"output\":" << (graph.valueIsOutput(value) ? "true" : "false")
            << ",\"inout\":" << (graph.valueIsInout(value) ? "true" : "false") << ",\"def\":";
        writeDetailRef(out, graph.valueDef(value));
        out << ",\"users_included\":" << (seeds.contains(value) ? "true" : "false");
        if (seeds.contains(value)) {
            out << ",\"users\":[";
            bool first = true;
            for (const auto& user : graph.valueUsers(value)) {
                if (!first) out << ',';
                first = false;
                out << "{\"operation\":";
                writeDetailRef(out, user.operation);
                out << ",\"operand_index\":" << user.operandIndex << '}';
            }
            out << ']';
        }
        out << "}\n";
    }
    for (const auto operation : orderedOperations) {
        out << "{\"record\":\"operation\",\"operation\":";
        writeDetailRef(out, operation);
        out << ",\"kind\":" << quote(toString(graph.opKind(operation))) << ",\"symbol\":" << quote(graph.operationDisplayName(operation))
            << ",\"semantic_node_ids\":" << integers(graph.opSemanticIds(operation)) << ",\"operands\":";
        writeDetailRefs(out, graph.opOperands(operation));
        out << ",\"results\":";
        writeDetailRefs(out, graph.opResults(operation));
        out << ",\"attrs\":{";
        bool first = true;
        for (const auto& attr : graph.opAttrRange(operation)) {
            if (!first) out << ',';
            first = false;
            out << quote(attr.key()) << ':';
            writeDetailAttribute(out, attr.value());
        }
        out << "}}\n";
    }
    for (const auto index : bindings) {
        const auto& binding = nativeBindings[index];
        out << "{\"record\":\"binding\",\"ordinal\":" << index + 1 << ",\"node_id\":" << binding.semantic
            << ",\"role\":" << quote(toString(binding.role)) << ",\"value\":";
        writeDetailRef(out, binding.value);
        out << ",\"operation\":";
        writeDetailRef(out, binding.operation);
        out << ",\"projection\":" << integers(binding.projection) << ",\"shape\":" << integers(binding.shape)
            << ",\"shape_field_depths\":" << integers(binding.shapeFieldDepths) << ",\"source_width\":" << binding.sourceWidth
            << ",\"source_signed\":" << (binding.sourceSigned ? "true" : "false")
            << ",\"source_bit_offset\":" << binding.sourceBitOffset
            << ",\"source_bit_width\":" << binding.sourceBitWidth << "}\n";
    }
    for (const auto index : boundaries) {
        const auto& use = nativeBoundaries[index];
        out << "{\"record\":\"boundary\",\"ordinal\":" << index + 1 << ",\"source_node_id\":" << use.source
            << ",\"target_node_id\":" << use.target << ",\"value\":";
        writeDetailRef(out, use.value);
        out << ",\"user\":";
        writeDetailRef(out, use.user);
        out << ",\"operand_index\":" << use.operandIndex << ",\"kind\":" << quote(use.kind) << "}\n";
    }
    for (const auto& port : ports) {
        out << "{\"record\":\"formal_port\",\"kind\":" << quote(port.kind) << ",\"name\":" << quote(port.name) << ",\"value\":";
        writeDetailRef(out, port.value);
        if (port.kind == "inout") {
            out << ",\"output\":"; writeDetailRef(out, port.output);
            out << ",\"enable\":"; writeDetailRef(out, port.enable);
        }
        out << ",\"semantic_node_id\":";
        if (const auto found = formalMap.find(std::string(port.name)); found != formalMap.end()) out << found->second;
        else out << "null";
        out << "}\n";
    }
    for (const auto& [name, node] : formalIdentities)
        out << "{\"record\":\"formal_identity\",\"node_id\":" << node << ",\"name\":" << quote(name) << "}\n";
    out << "{\"record\":\"footer\",\"complete\":" << (formalMapComplete ? "true" : "false")
        << ",\"counts\":{\"requested_nodes\":" << requested.size() << ",\"existing_nodes\":" << existing
        << ",\"nodes\":" << requested.size() << ",\"values\":" << orderedValues.size() << ",\"operations\":" << orderedOperations.size()
        << ",\"bindings\":" << bindings.size() << ",\"boundaries\":" << boundaries.size() << ",\"formal_ports\":" << ports.size()
        << ",\"formal_identities\":" << formalIdentities.size()
        << "},\"completeness\":{\"requested_nodes\":true,\"semantic_bindings\":true,\"raw_boundaries\":true,"
           "\"seed_value_users\":true,\"formal_map\":" << (formalMapComplete ? "true" : "false") << "}}\n";
    out.flush();
    check(out);
}
} // namespace

SemanticRhsSource semanticRhsSource(const Graph& graph, SemanticId target, OperationId operation, ValueId value) {
    SemanticRhsSource source;
    SemanticRhsSource named;
    const bool assignment = graph.opKind(operation) == ::wolvrix::lib::dialect::grh::op::assign &&
        graph.opOperands(operation).size() == 1;
    for (const auto row : graph.semanticBoundaryUseIndicesForNode(target)) {
        const auto& use = graph.semanticBoundaryUses()[row];
        if (use.value != value || use.source == target) continue;
        if (use.user == operation && use.operandIndex == 0) {
            if (source.boundary && source.name != use.source) return {0, true};
            source = {use.source, true};
        } else if (assignment && !use.user && use.kind == "data" &&
                   use.operandIndex == std::numeric_limits<uint32_t>::max()) {
            // Earlier rewrites may leave the original name attached to the
            // value alone. Prefer it over other names sharing that value.
            if (!named.boundary) named = {use.source, true};
            else if (named.name != use.source) named.name = 0;
        }
    }
    if (source.boundary) return source;
    if (named.boundary) return named;
    for (const auto owner : graph.valueSemanticIds(value)) {
        if (owner == target) continue;
        if (source.boundary && source.name != owner) return {0, true};
        source = {owner, true};
    }
    return source;
}

namespace {
constexpr std::size_t rhsBatchSize = 8192;

template <typename Visit>
void visitSemanticRhsPredecessors(const Graph& graph, std::span<const SemanticId> selected, Visit visit) {
    ConnectionWorkspace workspace;
    for (std::size_t offset = 0; offset < selected.size(); offset += rhsBatchSize) {
        const auto targets = selected.subspan(offset, std::min(rhsBatchSize, selected.size() - offset));
        const auto snapshot = semanticConnectionsImpl(graph, targets, workspace, 0, false, nullptr, {}, nullptr,
                                                      false, nullptr, true);
        auto edge = snapshot.connections.begin();
        for (const auto id : targets) {
            SemanticId previous = 0;
            std::size_t predecessors = 0;
            for (; edge != snapshot.connections.end() && edge->target == id; ++edge) {
                if (edge->kind != "dependency" || !edge->source || *edge->source == previous) continue;
                previous = *edge->source;
                ++predecessors;
            }
            visit(id, previous, predecessors);
        }
    }
}

std::string rhsOperationClass(OperationKind kind) {
    switch (kind) {
    case ::wolvrix::lib::dialect::grh::op::mux:
    case ::wolvrix::lib::dialect::grh::op::add:
    case ::wolvrix::lib::dialect::grh::op::sub:
    case ::wolvrix::lib::dialect::grh::op::mul:
    case ::wolvrix::lib::dialect::grh::op::div:
    case ::wolvrix::lib::dialect::grh::op::mod:
    case ::wolvrix::lib::dialect::grh::op::lt:
    case ::wolvrix::lib::dialect::grh::op::le:
    case ::wolvrix::lib::dialect::grh::op::gt:
    case ::wolvrix::lib::dialect::grh::op::ge:
    case ::wolvrix::lib::dialect::grh::op::eq:
    case ::wolvrix::lib::dialect::grh::op::ne:
    case ::wolvrix::lib::dialect::grh::op::bitAnd:
    case ::wolvrix::lib::dialect::grh::op::bitOr:
    case ::wolvrix::lib::dialect::grh::op::bitXor:
    case ::wolvrix::lib::dialect::grh::op::bitNot:
    case ::wolvrix::lib::dialect::grh::op::concat:
    case ::wolvrix::lib::dialect::grh::op::reduceAnd:
    case ::wolvrix::lib::dialect::grh::op::reduceOr:
    case ::wolvrix::lib::dialect::grh::op::reduceXor:
    case ::wolvrix::lib::dialect::grh::op::sliceStatic:
    case ::wolvrix::lib::dialect::grh::op::constant:
        return std::string(toString(kind));
    case ::wolvrix::lib::dialect::grh::op::sliceArray:
        return "array_index";
    default:
        return "other:" + std::string(toString(kind));
    }
}

ValueId rhsAnchor(const Graph& graph, SemanticId node) {
    const auto anchors = graph.semanticTree()->anchors(node);
    if (anchors.size() != 1) return {};
    const auto anchor = *anchors.begin();
    return {anchor.index, anchor.generation, graph.id()};
}

struct RhsRoot {
    std::string rootClass;
    SemanticId source = 0;
    std::span<const ValueId> indices;
};

RhsRoot normalizeRhsRoot(const Graph& graph, SemanticId target, ValueId value) {
    slang::SmallVector<ValueId, 4> visited;
    bool signView = false;
    while (const auto definition = graph.valueDef(value)) {
        const auto kind = graph.opKind(definition);
        const auto operands = graph.opOperands(definition);
        if (kind == ::wolvrix::lib::dialect::grh::op::sliceArray && !operands.empty())
            return {signView ? "sign_view" : "array_index", semanticRhsSource(graph, target, definition, operands[0]).name,
                    operands.subspan(1)};
        if (kind != ::wolvrix::lib::dialect::grh::op::assign || operands.size() != 1)
            return {signView ? "sign_view" : rhsOperationClass(kind)};
        const auto input = operands[0];
        const auto source = semanticRhsSource(graph, target, definition, input);
        const bool identity = graph.sameValueType(value, input);
        if (!identity) {
            const auto from = graph.valueLogicalType(input);
            const auto to = graph.valueLogicalType(value);
            if (signView || from.kind != ValueType::Logic || to.kind != ValueType::Logic ||
                from.width != to.width || from.shape != to.shape || from.domain != to.domain ||
                from.isSigned == to.isSigned)
                return {signView ? "sign_view" : "other:grh.assign"};
            const auto narrowedSlice = graph.opAttrRange(definition).find(kNarrowedSliceReference);
            signView = !source.name || !narrowedSlice || !narrowedSlice->value().get<bool>().value_or(false);
        }
        if (source.boundary || graph.valueIsInput(input) || graph.valueIsOutput(input) || graph.valueIsInout(input))
            return {signView ? "sign_view" : "reference", source.name};
        if (!graph.semanticBindingsForValue(input).empty() ||
            std::find(visited.begin(), visited.end(), input) != visited.end())
            return {signView ? "sign_view" : "other:grh.assign"};
        visited.push_back(value);
        value = input;
    }
    if (signView) return {"sign_view"};
    return {visited.empty() ? "" : "other:grh.assign"};
}

void writeRhsRow(std::ostream& out, const Graph& graph, SemanticId id, std::size_t predecessors) {
    const auto& tree = *graph.semanticTree();
    const auto anchor = rhsAnchor(graph, id);
    const auto root = anchor ? graph.valueDef(anchor) : OperationId{};
    const auto normalized = anchor ? normalizeRhsRoot(graph, id, anchor) : RhsRoot{};
    out << tsv(tree.qualifiedName(id)) << '\t' << id << "\ttrue\t";
    if (root) out << toString(graph.opKind(root));
    else out << "\\N";
    out << '\t' << (normalized.rootClass.empty() ? "\\N" : normalized.rootClass);
    if (anchor) {
        const auto type = graph.valueLogicalType(anchor);
        out << '\t' << type.leafWidth() << '\t' << (type.isSigned ? "true" : "false")
            << '\t' << integers(type.shape);
    } else {
        out << "\t\\N\t\\N\t\\N";
    }
    out << '\t' << (normalized.source ? tsv(tree.qualifiedName(normalized.source)) : "\\N") << '\t';
    if (!anchor) {
        out << "\\N";
    } else {
        out << '[';
        for (std::size_t i = 0; i < normalized.indices.size(); ++i) {
            if (i) out << ',';
            if (const auto value = transform::detail::constantIndex(graph, normalized.indices[i])) out << *value;
            else out << "null";
        }
        out << ']';
    }
    out << '\t' << predecessors;
    if (!anchor) out << "\t\\N\t\\N\n";
    else out << '\t' << (root ? 1 : 0) << '\t'
             << (normalized.rootClass == "grh.constant" ? "true" : "false") << '\n';
}
} // namespace

std::vector<SemanticId> singleSemanticRhsPredecessors(const Graph& graph, std::span<const SemanticId> targets) {
    std::vector<SemanticId> sources;
    sources.reserve(targets.size());
    visitSemanticRhsPredecessors(graph, targets, [&](SemanticId, SemanticId source, std::size_t count) {
        sources.push_back(count == 1 ? source : 0);
    });
    return sources;
}

void writeSemanticRhsSignatures(const Graph& graph, const std::filesystem::path& directory,
                                std::string_view stage, const std::filesystem::path& namesPath) {
    const auto* tree = graph.semanticTree();
    if (!tree) throw std::invalid_argument("RHS signature export requires a SemanticTree");
    std::vector<SemanticId> selected;
    if (namesPath.empty()) {
        selected = tree->nodeIds();
    } else {
        std::unordered_set<std::string> names;
        std::ifstream input(namesPath);
        if (!input) throw std::runtime_error("Cannot open RHS name list");
        for (std::string name; std::getline(input, name);) names.insert(std::move(name));
        if (input.bad()) throw std::runtime_error("Cannot read RHS name list");
        std::vector<uint8_t> include(tree->nodeCapacity());
        for (std::size_t raw = 1; raw < tree->nodeCapacity(); ++raw) {
            const auto id = static_cast<SemanticId>(raw);
            if (!tree->contains(id) || !names.contains(tree->qualifiedName(id))) continue;
            include[id] = 1;
            if (const auto anchor = rhsAnchor(graph, id)) {
                if (const auto source = normalizeRhsRoot(graph, id, anchor).source) include[source] = 1;
            }
        }
        for (std::size_t id = 1; id < include.size(); ++id)
            if (include[id]) selected.push_back(static_cast<SemanticId>(id));
    }

    std::filesystem::create_directories(directory);
    std::ofstream out(directory / "rhs-root-signatures.tsv");
    check(out);
    const auto session = sessionIdentity();
    auto metadata = snapshotMetadata(graph, std::to_string(graph.owner().instanceId()), session,
                                     session + ":rhs:" + std::string(stage), stage, "rhs-root-signatures");
    metadata.replace(metadata.find("semantic-node-exchange.v1"), std::string_view("semantic-node-exchange.v1").size(),
                     "rhs-root-signature.v2");
    metadata.pop_back();
    out << "#meta\t" << metadata << ",\"scope\":"
        << quote(namesPath.empty() ? "all" : "selected-plus-direct-sources") << "}\n"
        << "name\tnode_id\texists\troot_op\troot_class\twidth\tsigned\tshape\tnamed_source\tconstant_indices"
           "\tpredecessor_count\tassignment_count\tconstant\n";
    visitSemanticRhsPredecessors(graph, selected, [&](SemanticId id, SemanticId, std::size_t count) {
        writeRhsRow(out, graph, id, count);
    });
    out << "#footer\t{\"complete\":true,\"rowCount\":" << selected.size() << "}\n";
    out.flush();
    check(out);
}

void writeSemanticNodeOrigins(const Graph& graph, const std::filesystem::path& path) {
    const auto* tree = graph.semanticTree();
    if (!tree) throw std::invalid_argument("Node origin export requires a SemanticTree");
    std::filesystem::create_directories(path.parent_path());
    std::ofstream out(path);
    check(out);
    out << "{\"record\":\"metadata\",\"graph\":" << quote(graph.symbol())
        << ",\"graph_id\":" << quote(std::to_string(graph.id().index))
        << ",\"run_id\":" << quote(std::to_string(graph.owner().instanceId()))
        << ",\"module\":" << quote(tree->pathName(tree->root()))
        << ",\"source_unit\":" << quote(tree->sourceUnit()) << "}\n";
    std::size_t count = 0, located = 0;
    for (const auto id : tree->nodeIds()) {
        out << "{\"record\":\"origin\",\"node_id\":" << id << ",\"entities\":[";
        bool first = true, hasLocation = false;
        const auto write = [&](std::string_view entity, uint32_t index, uint32_t generation,
                               std::string_view kind, const std::optional<SrcLoc>& loc) {
            if (!first) out << ',';
            first = false;
            out << "{\"entity\":" << quote(entity) << ",\"index\":" << index
                << ",\"generation\":" << generation << ",\"kind\":" << quote(kind);
            if (loc) {
                hasLocation |= !loc->file.empty() && loc->line != 0;
                out << ",\"file\":" << quote(loc->file) << ",\"line\":" << loc->line
                    << ",\"column\":" << loc->column << ",\"origin\":" << quote(loc->origin)
                    << ",\"pass\":" << quote(loc->pass) << ",\"note\":" << quote(loc->note);
            }
            out << '}';
        };
        for (const auto value : graph.semanticNodeAnchors(id))
            write("anchor", value.index, value.generation, toString(graph.valueType(value)), graph.valueSrcLoc(value));
        for (const auto op : graph.semanticNodeOperations(id))
            write("operation", op.index, op.generation, toString(graph.opKind(op)), graph.opSrcLoc(op));
        out << "]}\n";
        ++count;
        located += hasLocation;
    }
    out << "{\"record\":\"footer\",\"complete\":true,\"node_count\":" << count
        << ",\"located_nodes\":" << located << "}\n";
    out.flush();
    check(out);
}

void writeSemanticSnapshot(const Graph& graph, const std::filesystem::path& directory, std::string_view prefix,
                           std::string_view stage, std::span<const SemanticId> detailNodeIds,
                           bool emitSerializationIdMap, bool exportStateActions) {
    if (!graph.semanticTree()) throw std::invalid_argument("SemanticNode snapshot requires a SemanticTree");
    std::filesystem::create_directories(directory);
    std::ofstream nodes(directory / (std::string(prefix) + "nodes.tsv"));
    std::ofstream edges(directory / (std::string(prefix) + "connections.tsv"));
    const auto session = sessionIdentity();
    const auto run = std::to_string(graph.owner().instanceId());
    const auto snapshotId = session + ":snapshot:" + std::string(stage);
    nodes << "#meta\t" << snapshotMetadata(graph, run, session, snapshotId, stage, "nodes") << '\n' << nodeHeader;
    edges << "#meta\t" << snapshotMetadata(graph, run, session, snapshotId, stage, "connections") << '\n' << connectionHeader;
    for (const auto id : graph.semanticTree()->nodeIds()) writeNode(nodes, publicNode(graph, id));
    {
        uint64_t id = 0;
        const auto snapshot = semanticConnections(graph);
        for (const auto& edge : snapshot.connections) writeConnection(edges, ++id, edge);
        nodes << "#footer\t{\"complete\":true,\"rowCount\":" << graph.semanticTree()->size() << ",\"nodeInventoryComplete\":true}\n";
        edges << "#footer\t{\"complete\":true,\"rowCount\":" << snapshot.connections.size() << ",\"connectionCoverage\":" << coverageJson(snapshot) << "}\n";
    }
    nodes.flush(); edges.flush(); check(nodes); check(edges);
    {
        std::ofstream endpoints(directory / (std::string(prefix) + "node-endpoints.tsv"));
        endpoints << "#meta\t{\"schema\":\"grh.semantic-node-endpoints.v2\",\"engine\":\"grh\",\"run_id\":"
            << quote(run) << ",\"session_id\":" << quote(session) << ",\"snapshot_id\":" << quote(snapshotId)
            << ",\"stage\":" << quote(stage) << "}\n"
            << "node_id\trole\tvalue_id\tvalue_generation\toperation_id\toperation_generation\tnative_kind"
               "\twidth\tsigned\tshape_json\tlogic_domain\tsource_width\tsource_signed"
               "\tsource_shape_json\tsource_shape_field_depths_json\tprojection_json"
               "\tsource_bit_offset\tsource_bit_width\tevidence\n";
        std::vector<uint8_t> represented(graph.semanticTree()->nodeCapacity(), 0);
        std::size_t count = 0;
        const auto endpoint = [&](const SemanticBinding& binding, std::string_view evidence) {
            const auto operation = binding.operation ? binding.operation :
                binding.value ? graph.valueDef(binding.value) : OperationId{};
            const auto type = binding.value ? graph.valueLogicalType(binding.value) :
                LogicalType{ValueType::Logic, binding.sourceWidth, binding.sourceSigned, LogicDomain::FourState, binding.shape};
            endpoints << binding.semantic << '\t' << toString(binding.role) << '\t' << binding.value.index << '\t'
                << binding.value.generation << '\t' << operation.index << '\t' << operation.generation << '\t'
                << (operation ? toString(graph.opKind(operation)) : std::string_view("input")) << '\t'
                << (binding.value ? type.leafWidth() : binding.sourceWidth) << '\t' << type.isSigned << '\t'
                << integers(type.shape) << '\t' << (binding.value ? toString(type.domain) : std::string_view("none"))
                << '\t' << binding.sourceWidth << '\t' << binding.sourceSigned << '\t' << integers(binding.shape)
                << '\t' << integers(binding.shapeFieldDepths) << '\t' << integers(binding.projection)
                << '\t' << binding.sourceBitOffset << '\t' << binding.sourceBitWidth << '\t' << evidence << '\n';
            represented.at(binding.semantic) = 1;
            ++count;
        };
        for (const auto& binding : graph.semanticBindings()) endpoint(binding, "native-binding");
        for (const auto id : graph.semanticTree()->nodeIds()) {
            if (represented[id]) continue;
            const auto anchors = graph.semanticNodeAnchors(id);
            for (const auto value : anchors) {
                SemanticBinding binding;
                binding.semantic = id;
                binding.value = value;
                endpoint(binding, "anchor-candidate");
            }
            if (anchors.empty()) {
                SemanticBinding binding;
                binding.semantic = id;
                binding.sourceWidth = 0;
                const auto operations = graph.semanticNodeOperations(id);
                if (!operations.empty()) binding.operation = operations.front();
                endpoint(binding, "operation-only");
            }
        }
        endpoints << "#footer\t{\"complete\":true,\"rowCount\":" << count << "}\n";
        endpoints.flush(); check(endpoints);
    }
    {
        std::ofstream slices(directory / (std::string(prefix) + "bit-slices.tsv"));
        slices << "#meta\t{\"schema\":\"semantic-node-bit-slices.v1\",\"engine\":\"grh\",\"run_id\":"
            << quote(run) << ",\"session_id\":" << quote(session) << ",\"snapshot_id\":" << quote(snapshotId)
            << ",\"stage\":" << quote(stage) << "}\n"
            << "before_node_id\tafter_node_id\tlow\twidth\n";
        for (const auto& slice : graph.semanticNodeBitSlices())
            slices << slice.before << '\t' << slice.after << '\t' << slice.low << '\t' << slice.width << '\n';
        slices << "#footer\t{\"complete\":true,\"rowCount\":" << graph.semanticNodeBitSlices().size() << "}\n";
        slices.flush(); check(slices);
    }
    if (!detailNodeIds.empty())
        writeSemanticNodeDetails(graph, directory / (std::string(prefix) + "node-details.jsonl"), detailNodeIds,
                                 run, session, snapshotId, stage);
    if (emitSerializationIdMap) {
        std::ofstream mapping(directory / (std::string(prefix) + "serialization-id-map.tsv"));
        mapping << "#meta\t{\"schema\":\"grh.native-serialization-map.v1\",\"engine\":\"grh\",\"run_id\":"
            << quote(run) << ",\"session_id\":" << quote(session) << ",\"snapshot_id\":" << quote(snapshotId)
            << ",\"stage\":" << quote(stage) << ",\"graph_id\":" << quote(std::to_string(graph.id().index))
            << ",\"graph_symbol\":" << quote(graph.symbol())
            << ",\"graph_index\":" << graph.id().index << ",\"graph_generation\":" << graph.id().generation << "}\n"
               "kind\tserialized_id\tnative_index\tnative_generation\n";
        uint64_t count = 0;
        core::detail::forEachSerializedValue(graph, [&](uint32_t serialized, ValueId value) {
            mapping << "value\t" << serialized << '\t' << value.index << '\t' << value.generation << '\n';
            ++count;
        });
        core::detail::forEachSerializedOperation(graph, [&](uint32_t serialized, OperationId operation) {
            mapping << "operation\t" << serialized << '\t' << operation.index << '\t' << operation.generation << '\n';
            ++count;
        });
        mapping << "#footer\t{\"complete\":true,\"rowCount\":" << count << "}\n";
        mapping.flush(); check(mapping);
    }
    if (exportStateActions) {
        const auto* tree = graph.semanticTree();
        if (!tree) throw std::logic_error("State/action inventory requires a SemanticTree");
        std::ofstream out(directory / (std::string(prefix) + "state-actions.jsonl"));
        check(out);
        const auto stateSnapshotId = session + ":state-actions:" + std::string(stage);
        auto metadata = snapshotMetadata(graph, run, session, stateSnapshotId, stage, "state-actions");
        const auto schema = metadata.find("semantic-node-exchange.v1");
        if (schema != std::string::npos)
            metadata.replace(schema, std::string_view("semantic-node-exchange.v1").size(),
                             "semantic-state-actions.v1");
        out << "#meta	" << metadata << '\n';

        struct StateDecl {
            OperationId id;
            std::string symbol;
            std::string kind;
            std::vector<SemanticId> semanticIds;
        };
        std::vector<StateDecl> states;
        std::unordered_map<std::string, std::size_t> stateBySymbol;
        for (const auto operation : graph.operations()) {
            const auto kind = graph.opKind(operation);
            if (kind != ::wolvrix::lib::dialect::grh::op::registerDecl && kind != ::wolvrix::lib::dialect::grh::op::latch) continue;
            const auto native = graph.getOperation(operation);
            const auto ids = graph.opSemanticIds(operation);
            states.push_back({operation, std::string(native.symbolText()), std::string(toString(kind)),
                              std::vector<SemanticId>(ids.begin(), ids.end())});
            if (!states.back().symbol.empty()) {
                const auto [found, inserted] = stateBySymbol.try_emplace(states.back().symbol, states.size() - 1);
                if (!inserted) found->second = std::numeric_limits<std::size_t>::max();
            }
        }
        const auto writeSemanticNames = [&](std::span<const SemanticId> ids) {
            out << '[';
            bool first = true;
            for (const auto id : ids) {
                if (!tree->contains(id)) continue;
                const auto path = tree->path(id);
                if (!first) out << ',';
                first = false;
                out << "{\"node_id\":" << id << ",\"name\":" << quote(tree->qualifiedName(id))
                    << ",\"path_components\":" << names(std::span<const std::string>(path)) << '}';
            }
            out << ']';
        };
        const auto writeAttrs = [&](const auto& attrs) {
            out << '{';
            bool first = true;
            for (const auto& attr : attrs) {
                if (!first) out << ',';
                first = false;
                if constexpr (std::is_same_v<std::decay_t<decltype(attr)>, AttrRef>) {
                    out << quote(attr.key()) << ':';
                    writeDetailAttribute(out, attr.value());
                } else {
                    out << quote(attr.key) << ':';
                    const auto value = AttrValueView(&attr.value);
                    writeDetailAttribute(out, value);
                }
            }
            out << '}';
        };
        const auto writeSource = [&](const std::optional<SrcLoc>& location) {
            if (!location) { out << "null"; return; }
            out << "{\"file\":" << quote(location->file) << ",\"line\":" << location->line
                << ",\"column\":" << location->column << ",\"origin\":" << quote(location->origin)
                << ",\"pass\":" << quote(location->pass) << ",\"note\":" << quote(location->note) << '}';
        };
        for (const auto& state : states) {
            const auto native = graph.getOperation(state.id);
            const auto logicalType = ::wolvrix::lib::dialect::grh::stateLogicalType(graph, state.id);
            out << "{\"record\":\"state\",\"operation\":";
            writeDetailRef(out, state.id);
            out << ",\"kind\":" << quote(state.kind) << ",\"symbol\":" << quote(state.symbol)
                << ",\"width\":" << logicalType.leafWidth()
                << ",\"signed\":" << (logicalType.isSigned ? "true" : "false")
                << ",\"shape\":" << integers(logicalType.shape)
                << ",\"semantic_nodes\":";
            writeSemanticNames(state.semanticIds);
            out << ",\"attrs\":";
            writeAttrs(native.attrs());
            out << ",\"source\":";
            writeSource(native.srcLoc());
            out << "}\n";
        }
        std::size_t actionCount = 0;
        for (const auto operation : graph.operations()) {
            const auto kind = graph.opKind(operation);
            const bool read = ::wolvrix::lib::dialect::grh::isRegisterReadPortKind(kind) || kind == ::wolvrix::lib::dialect::grh::op::latchReadPort;
            const bool write = ::wolvrix::lib::dialect::grh::isRegisterWritePortKind(kind) || kind == ::wolvrix::lib::dialect::grh::op::latchWritePort;
            if (!read && !write) continue;
            const auto attrs = graph.opAttrRange(operation);
            const auto attrName = kind == ::wolvrix::lib::dialect::grh::op::latchReadPort || kind == ::wolvrix::lib::dialect::grh::op::latchWritePort
                ? "latchSymbol" : "regSymbol";
            const auto target = attrs.find(attrName);
            const std::string targetSymbol = target && target->value().kind() == AttrValueKind::String
                ? std::string(target->value().asString()) : std::string();
            const auto found = stateBySymbol.find(targetSymbol);
            const std::string_view resolution = targetSymbol.empty() ? "missing-target-symbol" :
                found == stateBySymbol.end() ? "target-not-live" :
                found->second == std::numeric_limits<std::size_t>::max() ? "ambiguous-target-symbol" : "resolved";
            const auto native = graph.getOperation(operation);
            out << "{\"record\":\"action\",\"operation\":";
            writeDetailRef(out, operation);
            out << ",\"kind\":" << quote(toString(native.kind()))
                << ",\"symbol\":" << quote(native.symbolText()) << ",\"semantic_nodes\":";
            writeSemanticNames(graph.opSemanticIds(operation));
            out << ",\"target_symbol\":" << quote(targetSymbol)
                << ",\"target_resolution\":" << quote(resolution) << ",\"operands\":";
            out << '[';
            bool firstOperand = true;
            for (const auto operand : native.operands()) {
                if (!firstOperand) out << ',';
                firstOperand = false;
                const auto type = graph.valueLogicalType(operand);
                out << "{\"ref\":";
                writeDetailRef(out, operand);
                out << ",\"width\":" << type.leafWidth() << ",\"signed\":"
                    << (type.isSigned ? "true" : "false") << ",\"shape\":" << integers(type.shape) << '}';
            }
            out << ']';
            out << ",\"results\":";
            out << '[';
            bool firstResult = true;
            for (const auto result : native.results()) {
                if (!firstResult) out << ',';
                firstResult = false;
                const auto type = graph.valueLogicalType(result);
                out << "{\"ref\":";
                writeDetailRef(out, result);
                out << ",\"width\":" << type.leafWidth() << ",\"signed\":"
                    << (type.isSigned ? "true" : "false") << ",\"shape\":" << integers(type.shape) << '}';
            }
            out << ']';
            out << ",\"attrs\":";
            writeAttrs(native.attrs());
            out << ",\"source\":";
            writeSource(native.srcLoc());
            out << "}\n";
            ++actionCount;
        }
        out << "{\"record\":\"footer\",\"complete\":true,\"states\":" << states.size()
            << ",\"actions\":" << actionCount << "}\n";
        out.flush();
        check(out);
    }
}

void writeSemanticStateActions(const Graph& graph, const std::filesystem::path& path,
                               std::string_view stage) {
    const auto* tree = graph.semanticTree();
    if (!tree) throw std::logic_error("State/action inventory requires a SemanticTree");
    if (path.has_parent_path()) std::filesystem::create_directories(path.parent_path());
    std::ofstream out(path);
    check(out);
    const auto session = sessionIdentity();
    const auto run = std::to_string(graph.owner().instanceId());
    auto metadata = snapshotMetadata(graph, run, session, session + ":state-actions:" + std::string(stage),
                                     stage, "state-actions");
    const auto schema = metadata.find("semantic-node-exchange.v1");
    if (schema != std::string::npos)
        metadata.replace(schema, std::string_view("semantic-node-exchange.v1").size(),
                         "semantic-state-actions.v1");
    out << "#meta\t" << metadata << '\n';

    struct StateDecl {
        OperationId id;
        std::string symbol;
        std::string kind;
        std::vector<SemanticId> semanticIds;
    };
    std::vector<StateDecl> states;
    std::unordered_map<std::string, std::size_t> stateBySymbol;
    for (const auto operation : graph.operations()) {
        const auto kind = graph.opKind(operation);
        if (kind != ::wolvrix::lib::dialect::grh::op::registerDecl && kind != ::wolvrix::lib::dialect::grh::op::latch) continue;
        const auto native = graph.getOperation(operation);
        const auto ids = graph.opSemanticIds(operation);
        states.push_back({operation, std::string(native.symbolText()), std::string(toString(kind)),
                          std::vector<SemanticId>(ids.begin(), ids.end())});
        if (!states.back().symbol.empty()) {
            const auto [found, inserted] = stateBySymbol.try_emplace(states.back().symbol, states.size() - 1);
            if (!inserted) found->second = std::numeric_limits<std::size_t>::max();
        }
    }
    const auto writeNames = [&](std::span<const SemanticId> ids) {
        out << '[';
        bool first = true;
        for (const auto id : ids) {
            if (!tree->contains(id)) continue;
            const auto components = tree->path(id);
            if (!first) out << ',';
            first = false;
            out << "{\"node_id\":" << id << ",\"name\":" << quote(tree->qualifiedName(id))
                << ",\"path_components\":" << names(std::span<const std::string>(components)) << '}';
        }
        out << ']';
    };
    const auto writeAttrs = [&](const auto& attrs) {
        out << '{';
        bool first = true;
        for (const auto& attr : attrs) {
            if (!first) out << ',';
            first = false;
            if constexpr (std::is_same_v<std::decay_t<decltype(attr)>, AttrRef>) {
                out << quote(attr.key()) << ':';
                writeDetailAttribute(out, attr.value());
            } else {
                out << quote(attr.key) << ':';
                writeDetailAttribute(out, AttrValueView(&attr.value));
            }
        }
        out << '}';
    };
    const auto writeSource = [&](const std::optional<SrcLoc>& location) {
        if (!location) { out << "null"; return; }
        out << "{\"file\":" << quote(location->file) << ",\"line\":" << location->line
            << ",\"column\":" << location->column << ",\"origin\":" << quote(location->origin)
            << ",\"pass\":" << quote(location->pass) << ",\"note\":" << quote(location->note) << '}';
    };
    for (const auto& state : states) {
        const auto native = graph.getOperation(state.id);
        const auto logicalType = ::wolvrix::lib::dialect::grh::stateLogicalType(graph, state.id);
        out << "{\"record\":\"state\",\"operation\":";
        writeDetailRef(out, state.id);
        out << ",\"kind\":" << quote(state.kind) << ",\"symbol\":" << quote(state.symbol)
            << ",\"width\":" << logicalType.leafWidth() << ",\"signed\":"
            << (logicalType.isSigned ? "true" : "false") << ",\"shape\":" << integers(logicalType.shape)
            << ",\"semantic_nodes\":";
        writeNames(state.semanticIds);
        out << ",\"attrs\":";
        writeAttrs(native.attrs());
        out << ",\"source\":";
        writeSource(native.srcLoc());
        out << "}\n";
    }
    std::size_t actionCount = 0;
    for (const auto operation : graph.operations()) {
        const auto kind = graph.opKind(operation);
        const bool read = ::wolvrix::lib::dialect::grh::isRegisterReadPortKind(kind) || kind == ::wolvrix::lib::dialect::grh::op::latchReadPort;
        const bool write = ::wolvrix::lib::dialect::grh::isRegisterWritePortKind(kind) || kind == ::wolvrix::lib::dialect::grh::op::latchWritePort;
        if (!read && !write) continue;
        const auto attrs = graph.opAttrRange(operation);
        const auto attrName = kind == ::wolvrix::lib::dialect::grh::op::latchReadPort || kind == ::wolvrix::lib::dialect::grh::op::latchWritePort
            ? "latchSymbol" : "regSymbol";
        const auto target = attrs.find(attrName);
        const std::string targetSymbol = target && target->value().kind() == AttrValueKind::String
            ? std::string(target->value().asString()) : std::string();
        const auto found = stateBySymbol.find(targetSymbol);
        const std::string_view resolution = targetSymbol.empty() ? "missing-target-symbol" :
            found == stateBySymbol.end() ? "target-not-live" :
            found->second == std::numeric_limits<std::size_t>::max() ? "ambiguous-target-symbol" : "resolved";
        const auto native = graph.getOperation(operation);
        out << "{\"record\":\"action\",\"operation\":";
        writeDetailRef(out, operation);
        out << ",\"kind\":" << quote(toString(native.kind())) << ",\"symbol\":" << quote(native.symbolText())
            << ",\"semantic_nodes\":";
        writeNames(graph.opSemanticIds(operation));
        out << ",\"target_symbol\":" << quote(targetSymbol) << ",\"target_resolution\":" << quote(resolution)
            << ",\"operands\":[";
        bool first = true;
        for (const auto operand : native.operands()) {
            if (!first) out << ',';
            first = false;
            const auto type = graph.valueLogicalType(operand);
            out << "{\"ref\":"; writeDetailRef(out, operand);
            out << ",\"width\":" << type.leafWidth() << ",\"signed\":"
                << (type.isSigned ? "true" : "false") << ",\"shape\":" << integers(type.shape) << '}';
        }
        out << "],\"results\":[";
        first = true;
        for (const auto result : native.results()) {
            if (!first) out << ',';
            first = false;
            const auto type = graph.valueLogicalType(result);
            out << "{\"ref\":"; writeDetailRef(out, result);
            out << ",\"width\":" << type.leafWidth() << ",\"signed\":"
                << (type.isSigned ? "true" : "false") << ",\"shape\":" << integers(type.shape) << '}';
        }
        out << "],\"attrs\":";
        writeAttrs(native.attrs());
        out << ",\"source\":";
        writeSource(native.srcLoc());
        out << "}\n";
        ++actionCount;
    }
    out << "{\"record\":\"footer\",\"complete\":true,\"states\":" << states.size()
        << ",\"actions\":" << actionCount << "}\n";
    out.flush();
    check(out);
}
} // namespace wolvrix::lib::transform
