#include "core/semantic_exchange.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdlib>
#include <exception>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>
#include <numeric>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace wolvrix::lib::grh {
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
std::string names(const PublicNode& node) {
    std::string result = "[";
    if (node.path.empty()) return result + quote(node.name) + ']';
    for (std::size_t i = 0; i < node.path.size(); ++i) {
        if (i) result += ',';
        result += quote(node.path[i]);
    }
    return result + ']';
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

SemanticConnectionSnapshot semanticConnectionsImpl(const Graph& graph, std::span<const SemanticId> targets,
                                                    ConnectionWorkspace& workspace, std::size_t reserveHint = 0,
                                                    bool reportProgress = true,
                                                    std::vector<FallbackRead>* fallbackReads = nullptr) {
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
    struct ValueWork { ValueId value; OperationId user; uint32_t operand; bool root; };
    std::vector<ValueWork> valueWork;
    std::vector<OperationId> operationWork;
    // Index chains survive growth of the shared connection vector.
    slang::flat_hash_map<std::size_t, std::size_t, std::hash<std::size_t>> emissionHeads;
    std::vector<std::size_t> emissionLinks;
    constexpr auto noEmission = std::numeric_limits<std::size_t>::max();

    const auto process = [&](SemanticId target) {
        if (!tree->contains(target)) return;
        ++processedTargets;
        if (progress && (processedTargets & ((1U << 20) - 1)) == 0)
            writeExchangeProgress("semantic-connections:progress; targets=" + std::to_string(processedTargets) +
                                  "; raw=" + std::to_string(rawEmits));
        const auto firstEmission = edges.size();
        const auto firstRawEmission = rawEmits;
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
        const auto reportEmits = [&] {
            if (progress && (rawEmits & ((1U << 20) - 1)) == 0)
                writeExchangeProgress("semantic-connections:emits; target=" + std::to_string(target) +
                                      "; targets=" + std::to_string(processedTargets) +
                                      "; raw=" + std::to_string(rawEmits) +
                                      "; unique=" + std::to_string(edges.size()) +
                                      "; target-raw=" + std::to_string(rawEmits - firstRawEmission) +
                                      "; target-unique=" + std::to_string(emissionLinks.size()));
        };
        const auto emit = [&](std::vector<SemanticId> candidates, std::string kind, std::string reason = {}) {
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
            if (graph.opResults(operation).empty()) operationWork.push_back(operation);
        }
        while (!valueWork.empty() || !operationWork.empty()) {
            if (valueWork.empty()) {
                const auto operation = operationWork.back();
                operationWork.pop_back();
                if (!workspace.markOperation(operation.index, epoch)) continue;
                const auto kind = graph.opKind(operation);
                if (kind == OperationKind::kInstance || kind == OperationKind::kBlackbox) {
                    // There is no public blackbox object/port identity to guess here.
                    emit({}, "external_binding", "external-port-boundary-not-recorded");
                    continue;
                }
                const auto operands = graph.opOperands(operation);
                for (std::size_t i = operands.size(); i-- > 0;)
                    valueWork.push_back({operands[i], operation, static_cast<uint32_t>(i), false});
                continue;
            }
            const auto work = valueWork.back();
            valueWork.pop_back();
            const auto value = work.value;
            const auto user = work.user;
            const auto operand = work.operand;
            const bool root = work.root;
            workspace.markValue(value.index, epoch);
            std::vector<SemanticId> exact, selected, named;
            std::string kind = "dependency";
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
                if (ref.source == target && root) continue;
                if (selectedRead && ref.user != user) selected.push_back(ref.source);
                else if (ref.user) exact.push_back(ref.source);
                else named.push_back(ref.source);
                kind = publicKind(ref.kind);
            }
            const bool producerBoundary = exact.empty() && !selected.empty();
            auto evidence = !exact.empty() ? std::move(exact) : !selected.empty() ? std::move(selected) : std::move(named);
            if (!evidence.empty()) {
                emit(std::move(evidence), kind);
                // A native state read names its storage through regSymbol;
                // its actual index/guard operands still belong to this use.
                if (producerBoundary) operationWork.push_back(graph.valueDef(value));
                continue;
            }
            if (!root) {
                // Without native use evidence, fallback depends only on this
                // value and target. Keep root and contextual-reference visits.
                if (!hasValueReferences && !workspace.markFallbackValue(value.index, epoch)) continue;
                if (fallbackReads && (!hasValueReferences || workspace.markFallbackRead(value.index, epoch)))
                    fallbackReads->push_back({value.index, target});
                std::vector<SemanticId> owners;
                for (const auto id : graph.valueSemanticIds(value))
                    if (id != target && tree->contains(id)) owners.push_back(id);
                if (!owners.empty()) { emit(std::move(owners), "dependency"); continue; }
            }
            const auto def = graph.valueDef(value);
            if (def) operationWork.push_back(def);
            else if (!root) emit({}, "dependency", graph.valueIsInput(value) ?
                                 "missing-native-input-boundary" : "unowned-undriven-value");
        }
        for (const auto referenceIndex : referenceIndexes) {
            const auto& ref = allReferences[referenceIndex];
            const auto kind = publicKind(ref.kind);
            if (kind != "dependency" && kind != "unknown" && (!ref.value || kind == "state_update") && tree->contains(ref.source)) {
                emit({ref.source}, kind);
            } else if (ref.user && !workspace.operationVisited(ref.user.index, epoch)) {
                // Stale unreachable provenance is not an active connection.
                continue;
            } else if (ref.value && !workspace.valueReached(ref.value.index, epoch)) {
                continue;
            } else if (kind == "unknown") emit({ref.source}, kind, "unsupported-native-boundary-kind");
        }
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
        std::string pass, outcome, reason;
        std::vector<SemanticId> blockers;
        std::optional<uint64_t> update, axis;
    };
    struct Lineage { SemanticId before, after; std::vector<int64_t> coordinates; };
    using LineageKey = std::tuple<SemanticId, SemanticId, std::vector<int64_t>>;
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
            return seed;
        }
    };
    struct JournalEvent {
        uint64_t sequence = 0;
        std::string pass, reason;
        std::vector<PublicNode> beforeNodes, afterNodes;
        std::vector<SemanticConnection> erasedConnections, createdConnections;
        std::vector<uint64_t> erasedConnectionIds, createdConnectionIds;
        std::vector<Lineage> lineages;
    };
    static_assert(std::is_nothrow_move_constructible_v<JournalEvent>);
    Graph& graph;
    SemanticExchangeOptions options;
    std::filesystem::path spoolPath;
    // Both caches borrow immutable records from the initial inventory or a
    // journal event. The initial owner buffers never grow after construction.
    std::vector<PublicNode> initialNodes;
    std::vector<const PublicNode*> nodes;
    std::size_t cachedNodeCount = 0;
    // Cache keys point into this preimage or immutable journal event buffers.
    // Vector moves transfer those buffers without relocating their elements.
    std::vector<SemanticConnection> initialConnections;
    ConnectionMap edges;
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
    std::vector<SemanticId> pendingIds;
    std::vector<SemanticId> lastRecomputedTargets;
    std::vector<Lineage> lineages;
    slang::flat_hash_set<LineageKey, LineageKeyHash> lineageKeys;
    std::vector<JournalEvent> journal;
    std::vector<Decision> decisions;
    std::size_t decisionCheckpoint = 0, initialNodeCapacity = 0;
    uint64_t sequence = 0, nextConnection = 1, beforeNodes = 0, beforeEdges = 0;
    bool active = false, done = false, observing = false, derivedIndexDirty = false, publicationFailed = false;
    std::string pass, reason;
    std::string beforeSnapshot, afterSnapshot, rootName;

    Impl(Graph& source, SemanticExchangeOptions settings) : graph(source), options(std::move(settings)) {
        if (!graph.semanticTree()) throw std::invalid_argument("SemanticNode exchange requires a SemanticTree");
        if (options.directory.empty()) throw std::invalid_argument("SemanticNode exchange directory is empty");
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
        spoolPath = options.directory / ".evolution.pending";
        std::filesystem::remove(spoolPath);
        journal.reserve(8);
        nodeFlags.resize(graph.semanticTree()->nodeCapacity());
        initialNodeCapacity = nodeFlags.size();
        const auto initialTargets = graph.semanticTree()->nodeIds();
        initialNodes.reserve(initialTargets.size());
        nodes.resize(initialNodeCapacity);
        for (const auto id : initialTargets) {
            initialNodes.push_back(publicNode(graph, id));
            nodes[id] = &initialNodes.back();
            ++cachedNodeCount;
            nodeFlags[id] = nodeLive;
        }
        std::vector<FallbackRead> fallbackReads;
        auto snapshot = semanticConnectionsImpl(graph, {}, connectionWorkspace, 0, true, &fallbackReads);
        const auto coverage = coverageJson(snapshot);
        prepareFallbackReplacement(initialTargets, fallbackReads);
        publishFallbackReplacement(initialTargets, fallbackReads);
        if (exchangeProgressEnabled())
            writeExchangeProgress("semantic-exchange:fallback-index-ready; reads=" + std::to_string(fallbackReads.size()));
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
        writeInventory("before.", edges, beforeSnapshot, options.initialStage, coverage);
    }
    bool hasCachedNode(SemanticId id) const noexcept { return id < nodes.size() && nodes[id]; }
    const PublicNode& cachedNodeAt(SemanticId id) const {
        if (!hasCachedNode(id)) throw std::out_of_range("public SemanticNode is absent from cache");
        return *nodes[id];
    }
    std::string headerJson() const {
        return "{\"schema\":\"semantic-node-exchange.v1\",\"engine\":\"grh\",\"run_id\":" +
            quote(options.runId) + ",\"graph_id\":" + quote(std::to_string(graph.id().index)) +
            ",\"exchange_session_id\":" + quote(options.sessionId) + ",\"root_name\":" + quote(rootName) +
            ",\"pass\":" + quote(options.pass) + ",\"mode\":\"trace\",\"before_snapshot_id\":" + quote(beforeSnapshot) +
            ",\"after_snapshot_id\":" + quote(afterSnapshot) + ",\"input_sha256\":" +
            (options.inputSha256.empty() ? "null" : quote(options.inputSha256)) + '}';
    }
    ~Impl() {
        if (observing) graph.setSemanticExchangeObserver(nullptr);
        nodes.clear();
        edges.clear();
        journal.clear();
        initialNodes.clear();
        initialConnections.clear();
        std::error_code ignored;
        std::filesystem::remove(spoolPath, ignored);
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
    void valueDependenciesChanged(ValueId value) {
        if (!active || done) throw std::logic_error("public SemanticNode dependency change requires an active transaction");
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
        if (!active || done) throw std::logic_error("public SemanticNode change requires an active transaction");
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
    void commit(bool finalDerived = false) {
        if (!active || done || publicationFailed) throw std::logic_error("public SemanticNode commit requires an active transaction");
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
        if (progress)
            writeExchangeProgress("semantic-exchange:diff-done; erased=" + std::to_string(erased.size()) +
                                  "; created=" + std::to_string(created.size()) +
                                  "; before-nodes=" + std::to_string(before.size()) +
                                  "; after-nodes=" + std::to_string(after.size()));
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
            publicationFailed = false;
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
        decisionCheckpoint = decisions.size();
        abort();
    }
    void abort() noexcept {
        decisions.resize(decisionCheckpoint);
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
    SemanticConnectionSnapshot verify() {
        if (active) throw std::logic_error("cannot checkpoint an active public SemanticNode transaction");
        const auto* tree = graph.semanticTree();
        if (tree->size() != cachedNodeCount) throw std::logic_error("public Node inventory changed without native event");
        for (const auto id : tree->nodeIds())
            if (!hasCachedNode(id) || cachedNodeAt(id) != publicNode(graph, id)) throw std::logic_error("public Node definition changed without native event");
        const auto actual = semanticConnectionsImpl(graph, {}, connectionWorkspace);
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
    void writeEvolution(std::string_view coverage) {
        std::ofstream output(spoolPath, std::ios::trunc);
        try {
            check(output);
            output << evolutionHeader;
            uint64_t ordinal = 0;
            row(output, 0, ordinal, "header", {}, {}, {}, {}, {}, headerJson());
            for (const auto& decision : decisions) {
                std::string detail = "{\"pass\":" + quote(decision.pass) +
                    ",\"outcome\":" + quote(decision.outcome) +
                    ",\"blocker_node_ids\":" + integers(decision.blockers);
                if (decision.update) detail += ",\"update_ordinal\":" + std::to_string(*decision.update);
                if (decision.axis) detail += ",\"axis\":" + std::to_string(*decision.axis);
                row(output, 0, ordinal, "decision", {}, decision.reason, "node", "before",
                    std::to_string(decision.node), detail + '}');
            }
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
                        ",\"relation\":\"split\",\"coordinates\":" + integers(link.coordinates) + '}');
            }
            row(output, sequence, ordinal, "footer", {}, {}, {}, {}, {},
                "{\"eventCount\":" + std::to_string(sequence) +
                ",\"decisionCount\":" + std::to_string(decisions.size()) +
                ",\"beforeNodeCount\":" + std::to_string(beforeNodes) + ",\"beforeConnectionCount\":" + std::to_string(beforeEdges) +
                ",\"afterNodeCount\":" + std::to_string(cachedNodeCount) + ",\"afterConnectionCount\":" + std::to_string(edges.size()) +
                ",\"nodeInventoryComplete\":true,\"connectionCoverage\":" + std::string(coverage) +
                ",\"complete\":true,\"replayComplete\":true}");
            output.flush(); check(output);
            output.close(); check(output);
            std::filesystem::rename(spoolPath, options.directory / "evolution.tsv");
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
        const auto coverage = options.validateAtFinish ? coverageJson(verify()) : cachedCoverage();
        writeInventory("after.", edges, afterSnapshot, stage, coverage);
        writeEvolution(coverage);
        graph.setSemanticExchangeObserver(nullptr); observing = false; done = true;
        nodes.clear();
        edges.clear();
        journal.clear();
        initialNodes.clear();
        initialConnections.clear();
        cachedNodeCount = 0;
        decisions.clear();
    }
};

SemanticNodeExchange::SemanticNodeExchange(Graph& graph, SemanticExchangeOptions options)
    : impl_(std::make_unique<Impl>(graph, std::move(options))) {
    graph.setSemanticExchangeObserver(this); impl_->observing = true;
}
SemanticNodeExchange::~SemanticNodeExchange() = default;
void SemanticNodeExchange::begin(std::string_view pass, std::string_view reason) {
    if (impl_->active || impl_->done || impl_->publicationFailed || reason.empty()) throw std::logic_error("invalid public SemanticNode transaction begin");
    try {
        impl_->ensureDerivedIndexes();
        impl_->decisionCheckpoint = impl_->decisions.size();
        impl_->pass = pass; impl_->reason = reason; impl_->active = true;
    } catch (...) {
        impl_->publicationFailed = true;
        throw;
    }
}

void SemanticNodeExchange::decision(SemanticId node, std::string_view outcome, std::string_view reason,
                                    std::span<const SemanticId> blockers, std::optional<uint64_t> update,
                                    std::optional<uint64_t> axis) {
    if (!impl_->active || impl_->done || node >= impl_->initialNodeCapacity ||
        !impl_->hasCachedNode(node) || reason.empty() ||
        (outcome != "retain" && outcome != "replace"))
        throw std::logic_error("invalid public SemanticNode pass decision");
    for (const auto blocker : blockers)
        if (blocker >= impl_->initialNodeCapacity || !impl_->hasCachedNode(blocker))
            throw std::logic_error("decision blocker is not in the pass inventory");
    impl_->decisions.push_back({node, impl_->pass, std::string(outcome), std::string(reason),
                               {blockers.begin(), blockers.end()}, update, axis});
}
void SemanticNodeExchange::touch(SemanticId id, bool forced) { impl_->touch(id, forced); }
void SemanticNodeExchange::valueDependenciesChanged(ValueId value) { impl_->valueDependenciesChanged(value); }
void SemanticNodeExchange::added(SemanticId id) {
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
    if (!impl_->active) throw std::logic_error("lineage requires an active public SemanticNode transaction");
    impl_->touch(before, true);
    impl_->touch(after, true);
    std::vector<int64_t> coordinateCopy(coordinates.begin(), coordinates.end());
    if (!impl_->lineageKeys.emplace(before, after, coordinateCopy).second)
        throw std::logic_error("duplicate native public lineage");
    impl_->lineages.push_back({before, after, std::move(coordinateCopy)});
}
void SemanticNodeExchange::finish(std::string_view stage) { impl_->finish(stage); }
bool SemanticNodeExchange::finished() const noexcept { return impl_->done; }

void writeSemanticSnapshot(const Graph& graph, const std::filesystem::path& directory, std::string_view prefix, std::string_view stage) {
    if (!graph.semanticTree()) throw std::invalid_argument("SemanticNode snapshot requires a SemanticTree");
    std::filesystem::create_directories(directory);
    std::ofstream nodes(directory / (std::string(prefix) + "nodes.tsv"));
    std::ofstream edges(directory / (std::string(prefix) + "connections.tsv"));
    const auto session = sessionIdentity();
    const auto run = std::to_string(graph.owner().instanceId());
    const auto snapshotId = session + ":snapshot";
    nodes << "#meta\t" << snapshotMetadata(graph, run, session, snapshotId, stage, "nodes") << '\n' << nodeHeader;
    edges << "#meta\t" << snapshotMetadata(graph, run, session, snapshotId, stage, "connections") << '\n' << connectionHeader;
    for (const auto id : graph.semanticTree()->nodeIds()) writeNode(nodes, publicNode(graph, id));
    uint64_t id = 0;
    const auto snapshot = semanticConnections(graph);
    for (const auto& edge : snapshot.connections) writeConnection(edges, ++id, edge);
    nodes << "#footer\t{\"complete\":true,\"rowCount\":" << graph.semanticTree()->size() << ",\"nodeInventoryComplete\":true}\n";
    edges << "#footer\t{\"complete\":true,\"rowCount\":" << snapshot.connections.size() << ",\"connectionCoverage\":" << coverageJson(snapshot) << "}\n";
    nodes.flush(); edges.flush(); check(nodes); check(edges);
}
} // namespace wolvrix::lib::grh
