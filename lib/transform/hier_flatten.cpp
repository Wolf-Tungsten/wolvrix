#include "core/generation_options.hpp"
#include "transform/hier_flatten.hpp"
#include "core/detail/allocator.hpp"
#include "core/detail/firrtl_provenance.hpp"
#include "core/detail/rewrite_provenance.hpp"
#include "dialect/grh/ops.hpp"
#include "dialect/grhsim/ops.hpp"
#include "input_validation.hpp"
#include "trace_names.hpp"

#include "core/detail/block_executor.hpp"
#include "core/wolvrix.hpp"
#include "core/transform.hpp"
#include "ingest/node_attributes.hpp"
#include "transform/node_evolution.hpp"
#include "slang/util/SmallVector.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace wolvrix::lib::transform
{

    namespace
    {
        using FlattenClock = std::chrono::steady_clock;

        struct FlattenMetrics
        {
            std::size_t sourceCalls = 0;
            std::size_t instanceCalls = 0;
            std::size_t valuesVisited = 0;
            std::size_t valuesCloned = 0;
            std::size_t operationsVisited = 0;
            std::size_t operationsCloned = 0;
            std::size_t instanceOperations = 0;
            std::size_t annotatedOperations = 0;
            std::size_t pendingAttributes = 0;
            std::size_t generateGroups = 0;
            std::size_t semanticNodesCopied = 0;
            std::size_t semanticNameBytesCopied = 0;
            std::size_t globalValueSlots = 0;
            std::size_t globalLiveValues = 0;
            std::size_t globalHoleSlots = 0;
            std::chrono::nanoseconds semanticCopy{};
            std::chrono::nanoseconds sourcePreparation{};
            std::chrono::nanoseconds capacity{};
            std::chrono::nanoseconds values{};
            std::chrono::nanoseconds symbols{};
            std::chrono::nanoseconds operations{};
            std::chrono::nanoseconds recursiveInstances{};
            std::chrono::nanoseconds groups{};
            std::chrono::nanoseconds total{};
        };

        // Every expanded source value has one node, including omitted ports.
        // Union is directed towards the first published target value; choosing
        // a rank representative would change legacy boundary value identities.
        struct GlobalPortUnionFind
        {
            static constexpr std::size_t invalid = std::numeric_limits<std::size_t>::max();
            struct Node
            {
                std::size_t parent = invalid;
                wolvrix::lib::core::ValueId target;
            };
            std::vector<Node> nodes;
            std::vector<std::size_t> targetNodes;

            std::size_t root(std::size_t node) const noexcept
            {
                while (nodes[node].parent != invalid) node = nodes[node].parent;
                return node;
            }

            void bind(std::size_t node, wolvrix::lib::core::ValueId target)
            {
                if (node >= nodes.size() || !target.valid())
                    throw std::invalid_argument("Flatten global port binding is outside its planned range");
                if (targetNodes.size() <= target.index)
                    targetNodes.resize(static_cast<std::size_t>(target.index) + 1, invalid);
                const auto prior = targetNodes[target.index];
                if (prior == invalid)
                {
                    nodes[node].target = target;
                    targetNodes[target.index] = node;
                    return;
                }
                const auto representative = root(prior);
                if (nodes[representative].target != target)
                    throw std::invalid_argument("Flatten global port target graph mismatch");
                const auto current = root(node);
                if (current != representative) nodes[current].parent = representative;
            }

            wolvrix::lib::core::ValueId get(std::size_t node) const noexcept
            {
                return node < nodes.size() ? nodes[root(node)].target : wolvrix::lib::core::ValueId{};
            }

            void compress()
            {
                for (std::size_t node = 0; node < nodes.size(); ++node)
                {
                    const auto representative = root(node);
                    if (node != representative) nodes[node].parent = representative;
                }
            }
        };

        // Values are allocated with monotonically increasing per-graph IDs.
        // Flattening looks up every operand/result in the current source graph;
        // hashing the full ValueId for each of those accesses dominates large
        // clones. Keep a dense index by ValueId::index instead. Holes are
        // represented by invalid IDs, so this remains safe for graphs that had
        // erased values in the original source columns.
        struct DenseValueMap
        {
            wolvrix::lib::core::GraphId graph;
            std::size_t sourceSlots = 0;
            std::vector<wolvrix::lib::core::ValueId> values;
            // Only port equivalences participate in this directed union-find.
            // Allocate its dense parent array lazily when two distinct source
            // ports actually share a target; ordinary values stay direct.
            std::vector<uint32_t> portParents;
            slang::flat_hash_map<uint32_t, uint32_t, std::hash<uint32_t>> portRepresentatives;
            GlobalPortUnionFind *globalPorts = nullptr;
            std::size_t globalBase = 0;
            std::size_t plannedInstance = GlobalPortUnionFind::invalid;

            DenseValueMap() = default;

            explicit DenseValueMap(const wolvrix::lib::core::Graph &source,
                                   GlobalPortUnionFind *ports = nullptr)
                : graph(source.id()), globalPorts(ports)
            {
                sourceSlots = 1;
                for (const auto value : source.values())
                {
                    sourceSlots = std::max(sourceSlots, static_cast<std::size_t>(value.index) + 1);
                }
                // The global plan already owns each slot's target mapping.
                // Keep only the source range bound instead of a second copy.
                if (!globalPorts) values.resize(sourceSlots);
            }

            bool contains(wolvrix::lib::core::ValueId source) const noexcept
            {
                return get(source).valid();
            }

            wolvrix::lib::core::ValueId get(wolvrix::lib::core::ValueId source) const noexcept
            {
                if (!source.valid() || source.graph != graph || source.generation != 0 ||
                    source.index >= sourceSlots)
                {
                    return wolvrix::lib::core::ValueId::invalid();
                }
                if (globalPorts) return globalPorts->get(globalBase + source.index);
                uint32_t index = source.index;
                while (index < portParents.size() && portParents[index]) index = portParents[index];
                return values[index];
            }

            void set(wolvrix::lib::core::ValueId source,
                     wolvrix::lib::core::ValueId target)
            {
                if (!source.valid())
                {
                    return;
                }
                if (source.graph != graph || source.generation != 0)
                {
                    throw std::invalid_argument("Flatten mapping requires a value from its source graph");
                }
                if (globalPorts)
                {
                    if (source.index >= sourceSlots)
                        throw std::invalid_argument("Flatten global value mapping is outside its source range");
                    globalPorts->bind(globalBase + source.index, target);
                    return;
                }
                if (source.index >= sourceSlots)
                {
                    values.resize(static_cast<std::size_t>(source.index) + 1);
                    sourceSlots = values.size();
                }
                values[source.index] = target;
            }

            std::size_t node(wolvrix::lib::core::ValueId source) const noexcept
            {
                return globalPorts && source.valid() && source.graph == graph &&
                    source.generation == 0 && source.index < sourceSlots ?
                    globalBase + source.index : GlobalPortUnionFind::invalid;
            }

            // Call only after the boundary's exact logical-type check/view.
            // The first legacy target remains the representative; no rank
            // heuristic may choose a different observable target ValueId.
            void bindEquivalentPort(wolvrix::lib::core::ValueId source,
                                    wolvrix::lib::core::ValueId target)
            {
                set(source, target);
                if (globalPorts) return;
                const auto [found, inserted] = portRepresentatives.try_emplace(target.index, source.index);
                if (inserted || found->second == source.index) return;
                if (values[found->second] != target)
                    throw std::invalid_argument("Flatten port equivalence requires one destination graph");
                if (portParents.size() < values.size()) portParents.resize(values.size());
                uint32_t root = found->second;
                while (portParents[root]) root = portParents[root];
                portParents[source.index] = root;
            }
        };

        struct PendingAttr
        {
            wolvrix::lib::core::OperationId op;
            std::string key;
            std::string oldValue;
            wolvrix::lib::core::SymbolId sourceSymbol;
            bool deferred = false;
        };

        // Each map belongs to one source graph and one expanded instance.
        using SymbolRenameMap = std::unordered_map<uint32_t, wolvrix::lib::core::SymbolId>;

        struct OperationRun
        {
            std::span<const wolvrix::lib::core::OperationId> operations;
            bool boundary = false;
        };

        // An instance interrupts its parent's operation allocation order.
        // Keep ordinary interiors as consecutive runs and execute each
        // instance/DPI boundary before allocating the following parent run.
        std::vector<OperationRun> planOperationRuns(const wolvrix::lib::core::Graph &source)
        {
            const auto operations = source.operations();
            std::vector<OperationRun> runs;
            std::size_t begin = 0;
            for (std::size_t index = 0; index < operations.size(); ++index)
            {
                const auto kind = source.opKind(operations[index]);
                if (kind != ::wolvrix::lib::dialect::grh::op::instance &&
                    kind != ::wolvrix::lib::dialect::grh::op::dpicImport)
                {
                    continue;
                }
                if (begin != index) runs.push_back({operations.subspan(begin, index - begin), false});
                runs.push_back({operations.subspan(index, 1), true});
                begin = index + 1;
            }
            if (begin != operations.size()) runs.push_back({operations.subspan(begin), false});
            return runs;
        }

        bool isOpSymbolReferenceAttr(std::string_view key)
        {
            return key == "regSymbol" || key == "latchSymbol" || key == "targetImportSymbol";
        }

        struct InstanceInfo
        {
            std::string moduleName;
            std::string instanceName;
            std::string tracePath;
            std::string hierPath;
            std::vector<wolvrix::lib::core::SemanticId> semantics;
            std::vector<std::string> semanticPortNames;
            std::vector<wolvrix::lib::core::SemanticId> semanticPortNodes;
            int64_t firrtlLine = 0;
            core::detail::FirrtlProvenance firrtlProvenance;
            std::vector<wolvrix::lib::core::ValueId> operands;
            std::vector<wolvrix::lib::core::ValueId> results;
            std::optional<std::vector<std::string>> inputPortNames;
            std::optional<std::vector<std::string>> outputPortNames;
            std::optional<std::vector<std::string>> inoutPortNames;
        };

        struct ExternalInstanceBindings
        {
            std::vector<std::string> paths;
            std::vector<std::string> modules;
            std::vector<std::string> implementations;
            std::vector<int64_t> lines;
            std::vector<int64_t> inputOffsets{0}, outputOffsets{0}, inoutOffsets{0};
            std::vector<std::string> inputs, outputs, inouts;
            std::vector<int64_t> semanticPorts;
        };

        struct GlobalInlinePlan
        {
            enum class EventKind { EnterValues, OpRun, Boundary, Exit };
            struct Event
            {
                EventKind kind;
                std::size_t instance;
                std::size_t run;
                wolvrix::lib::core::ValueId firstValue;
                wolvrix::lib::core::OperationId firstOperation;
                std::size_t count = 0;
                std::vector<wolvrix::lib::core::ValueId> boundaryValues;
                std::vector<wolvrix::lib::core::OperationId> boundaryOperations;
            };
            struct Instance
            {
                const wolvrix::lib::core::Graph *source;
                std::size_t nodeBase;
                std::vector<OperationRun> runs;
                std::string prefix;
                std::string hierScope;
                SymbolRenameMap opRename;
                std::string provenanceInstance;
                core::detail::FirrtlProvenance externalProvenance;
            };
            struct OperandBlock
            {
                const wolvrix::lib::core::Graph *source;
                std::span<const wolvrix::lib::core::OperationId> sourceOps;
                std::size_t instance;
                std::vector<wolvrix::lib::core::OperationId> operations;
                std::vector<uint32_t> offsets;
                std::vector<std::size_t> nodes;
                std::vector<wolvrix::lib::core::ValueId> relocated;
                bool consumed = false;
            };
            std::vector<Instance> instances;
            std::vector<Event> events;
            std::vector<OperandBlock> operands;
            std::unordered_map<const wolvrix::lib::core::Graph *, std::size_t> definitionUses;
            GlobalPortUnionFind ports;
            std::size_t liveValues = 0;
            std::size_t nextInstance = 0;
            std::size_t nextEvent = 0;
            std::size_t currentBoundary = GlobalPortUnionFind::invalid;
            bool enabled = false;
            bool metadataStarted = false;
            std::size_t committedOperandBlocks = 0;

            std::size_t consume(EventKind kind, std::size_t instance, std::size_t run = 0)
            {
                if (!enabled) return GlobalPortUnionFind::invalid;
                if (nextEvent == events.size() || events[nextEvent].kind != kind ||
                    events[nextEvent].instance != instance || events[nextEvent].run != run)
                    throw std::logic_error("Flatten global event order differs from legacy traversal");
                const auto event = nextEvent++;
                if (kind == EventKind::Boundary) currentBoundary = event;
                return event;
            }

            void boundaryValue(wolvrix::lib::core::ValueId value)
            {
                if (enabled) events[currentBoundary].boundaryValues.push_back(value);
            }

            void boundaryOperation(wolvrix::lib::core::OperationId op)
            {
                if (enabled) events[currentBoundary].boundaryOperations.push_back(op);
            }

            // Every operand is relocated once, after all directed port unions
            // and all target ranges (including boundary assigns) are fixed.
            void commitOperands(wolvrix::lib::core::Graph &target,
                                wolvrix::lib::core::detail::BlockExecutor *executor)
            {
                if (operands.empty()) return;
                ports.compress();
                for (auto &block : operands)
                {
                    if (block.consumed) continue;
                    block.relocated.resize(block.nodes.size());
                    auto *work = &block;
                    executor->submit([this, work] {
                        for (std::size_t i = 0; i < work->nodes.size(); ++i)
                        {
                            work->relocated[i] = ports.get(work->nodes[i]);
                            if (!work->relocated[i].valid())
                                throw std::logic_error("Flatten global operand has no target representative");
                        }
                    });
                }
                executor->wait();
                for (; committedOperandBlocks < operands.size(); ++committedOperandBlocks)
                {
                    const auto &block = operands[committedOperandBlocks];
                    if (block.consumed) continue;
                    target.setOperationBlockOperands(block.operations, block.offsets, block.relocated);
                }
                operands.clear();
            }
        };

        struct SourcePortView
        {
            std::vector<wolvrix::lib::core::Port> sortedInputs, sortedOutputs;
            std::vector<wolvrix::lib::core::InoutPort> sortedInouts;
            std::span<const wolvrix::lib::core::Port> inputs, outputs;
            std::span<const wolvrix::lib::core::InoutPort> inouts;

            template<typename Port>
            static std::span<const Port> ordered(std::span<const Port> ports, std::vector<Port>& storage)
            {
                const auto less = [](const auto& left, const auto& right) { return left.name < right.name; };
                if (std::is_sorted(ports.begin(), ports.end(), less)) return ports;
                storage.assign(ports.begin(), ports.end());
                std::sort(storage.begin(), storage.end(), less);
                return storage;
            }

            explicit SourcePortView(const wolvrix::lib::core::Graph& source)
                : inputs(ordered(source.inputPorts(), sortedInputs)),
                  outputs(ordered(source.outputPorts(), sortedOutputs)),
                  inouts(ordered(source.inoutPorts(), sortedInouts)) {}
        };
        using SourcePortViews = std::unordered_map<const wolvrix::lib::core::Graph*, SourcePortView>;

        constexpr std::string_view readAddressMetadata = "firrtl.semanticReadAddressNodes";
        using ReadAddressNames = std::unordered_map<wolvrix::lib::core::SemanticId, std::string>;

        ReadAddressNames readAddressNames(const wolvrix::lib::core::Graph& graph)
        {
            ReadAddressNames names;
            const auto metadata = graph.metadata(readAddressMetadata);
            const auto* tree = graph.semanticTree();
            if (!metadata || !tree) return names;
            const auto* endpoints = std::get_if<std::vector<int64_t>>(&*metadata);
            if (!endpoints || endpoints->size() % 3 != 0)
                throw std::invalid_argument("Invalid FIRRTL read address Node metadata");
            const auto liveNode = [&](int64_t id) -> wolvrix::lib::core::SemanticId
            {
                using wolvrix::lib::core::SemanticId;
                if (id <= 0 || static_cast<uint64_t>(id) > std::numeric_limits<SemanticId>::max())
                    throw std::invalid_argument("Invalid FIRRTL read address Node identity");
                const auto node = static_cast<SemanticId>(id);
                return tree->contains(node) ? node : 0;
            };
            for (std::size_t i = 0; i < endpoints->size(); i += 3)
            {
                const auto port = liveNode((*endpoints)[i]);
                const auto current = liveNode((*endpoints)[i + 1]);
                const auto next = liveNode((*endpoints)[i + 2]);
                if (!port) continue;
                const auto name = tree->qualifiedName(port) + ".$address";
                if (current) names.try_emplace(current, name);
                if (next) names.try_emplace(next, name + "$NEXT");
            }
            return names;
        }

        struct InlineState
        {
            wolvrix::lib::core::Design &design;
            FlattenMetrics &metrics;
            SourcePortViews sourcePorts;
            std::unordered_map<const wolvrix::lib::core::Graph*, ReadAddressNames> sourceReadAddressNames;
            std::span<const wolvrix::lib::core::Port> inputPorts(const wolvrix::lib::core::Graph& source) const
            {
                const auto found = sourcePorts.find(&source);
                return found == sourcePorts.end() ? source.inputPorts() : found->second.inputs;
            }
            std::span<const wolvrix::lib::core::Port> outputPorts(const wolvrix::lib::core::Graph& source) const
            {
                const auto found = sourcePorts.find(&source);
                return found == sourcePorts.end() ? source.outputPorts() : found->second.outputs;
            }
            std::span<const wolvrix::lib::core::InoutPort> inoutPorts(const wolvrix::lib::core::Graph& source) const
            {
                const auto found = sourcePorts.find(&source);
                return found == sourcePorts.end() ? source.inoutPorts() : found->second.inouts;
            }
            std::unordered_set<const wolvrix::lib::core::Graph *> stack;
            std::unordered_map<std::string, int> instanceCounts;
            std::unordered_map<wolvrix::lib::core::ValueId, std::string,
                               wolvrix::lib::core::ValueIdHash> renamedValues;
            std::unordered_map<wolvrix::lib::core::ValueId,
                               std::vector<std::pair<wolvrix::lib::core::LogicalType, wolvrix::lib::core::ValueId>>,
                               wolvrix::lib::core::ValueIdHash> inputTypeViews;
            std::unordered_map<const wolvrix::lib::core::Graph *,
                               std::unordered_set<uint32_t>> neededOpSymbols;
            std::unordered_map<const wolvrix::lib::core::Graph *,
                               slang::flat_hash_set<uint32_t, std::hash<uint32_t>>> hierScopeOps;
            // A source definition has identical provenance in every instance.
            // Contexts live only for this flatten operation and share imports
            // between cloned values and operations.
            wolvrix::lib::core::Graph::BlockScratch blockScratch;
            std::unordered_map<uint64_t, wolvrix::lib::core::Graph::SrcLocImportContext> srcLocImports;
            std::unordered_map<uint64_t, wolvrix::lib::core::Graph::BlockImportContext> blockImports;
            std::function<void(const wolvrix::lib::core::Graph &, std::string)> graphError;
            std::function<void(const wolvrix::lib::core::Graph &, const wolvrix::lib::core::Operation &,
                               std::string)> opError;
            HierFlattenOptions::SymProtectMode symProtect = HierFlattenOptions::SymProtectMode::All;
            std::vector<std::string> nodeInstancePath;
            std::vector<std::string> debugPatterns;
            std::vector<std::string> debugPorts;
            std::vector<std::string> debugInstances;
            std::string debugPrefix;
            std::string hierScopePrefix;
            bool waveform = false;
            core::detail::FirrtlProvenance externalProvenance;
            ExternalInstanceBindings externalInstances;
            struct PendingSemanticAnchor
            {
                std::vector<wolvrix::lib::core::SemanticId> nodes;
                wolvrix::lib::core::ValueId value;
                std::size_t valueNode = GlobalPortUnionFind::invalid;
            };
            std::vector<PendingSemanticAnchor> semanticAnchors;
            struct PendingSemanticBoundary
            {
                wolvrix::lib::core::SemanticBoundaryUse use;
                std::size_t valueNode = GlobalPortUnionFind::invalid;
            };
            std::vector<PendingSemanticBoundary> semanticBoundaries;
            std::unordered_multimap<wolvrix::lib::core::SemanticId, wolvrix::lib::core::ValueId> deferredAnchorValues;
            std::vector<wolvrix::lib::core::OperationId> semanticBridges;
            std::vector<std::pair<wolvrix::lib::core::OperationId, std::vector<int64_t>>> semanticPortAttributes;
            bool profile = false;
            std::size_t numThreads = 1;
            GlobalInlinePlan plan;
            // Join outstanding tasks before destroying their plan captures,
            // including allocation failures while submitting the next task.
            std::unique_ptr<wolvrix::lib::core::detail::BlockExecutor> executor;
            bool failed = false;
            bool changed = false;
        };

        std::optional<std::string> getAttrString(const wolvrix::lib::core::Operation &op,
                                                 std::string_view key)
        {
            auto attr = op.attr(key);
            if (!attr)
            {
                return std::nullopt;
            }
            if (auto value = std::get_if<std::string>(&*attr))
            {
                return *value;
            }
            return std::nullopt;
        }

        std::optional<std::vector<std::string>> getAttrStrings(const wolvrix::lib::core::Operation &op,
                                                                std::string_view key)
        {
            auto attr = op.attr(key);
            if (!attr)
            {
                return std::nullopt;
            }
            if (auto values = std::get_if<std::vector<std::string>>(&*attr))
            {
                return *values;
            }
            return std::nullopt;
        }

        std::optional<std::string_view> getAttrStringBorrowed(
            wolvrix::lib::core::AttrRange attrs, std::string_view key)
        {
            for (const auto &entry : attrs)
            {
                if (entry.key() == key)
                {
                    if (const auto value = entry.value().get<std::string>())
                    {
                        return *value;
                    }
                    return std::nullopt;
                }
            }
            return std::nullopt;
        }

        std::optional<wolvrix::lib::core::StringListView> getAttrStringsBorrowed(
            wolvrix::lib::core::AttrRange attrs, std::string_view key)
        {
            for (const auto &entry : attrs)
            {
                if (entry.key() == key)
                {
                    return entry.value().get<std::vector<std::string>>();
                }
            }
            return std::nullopt;
        }

        std::unordered_set<uint32_t> collectNeededOpSymbols(const wolvrix::lib::core::Graph &source)
        {
            std::unordered_set<uint32_t> symbols;
            for (const auto opId : source.operations())
            {
                if (!opId.valid())
                {
                    continue;
                }
                for (const auto &attr : source.opAttrRange(opId))
                {
                    if (!isOpSymbolReferenceAttr(attr.key()))
                    {
                        continue;
                    }
                    if (const auto name = attr.value().get<std::string>())
                    {
                        const auto symbol = source.lookupSymbol(*name);
                        if (symbol.valid())
                        {
                            symbols.insert(symbol.value);
                        }
                    }
                }
            }
            for (const auto &group : source.generateGroups())
            {
                for (const auto member : group.symbols)
                {
                    if (member.valid())
                    {
                        symbols.insert(member.value);
                    }
                }
            }
            return symbols;
        }

        bool hasNamedPortMaps(wolvrix::lib::core::AttrRange attrs,
                              const wolvrix::lib::core::Graph &source)
        {
            const auto named = [&](std::string_view key, const auto &ports) {
                const auto names = getAttrStringsBorrowed(attrs, key);
                if (!names)
                {
                    return ports.empty();
                }
                if (names->size() != ports.size())
                {
                    return false;
                }
                std::unordered_set<std::string_view> unique;
                unique.reserve(names->size());
                for (const auto &name : *names)
                {
                    unique.insert(name);
                }
                if (unique.size() != ports.size())
                {
                    return false;
                }
                return std::all_of(ports.begin(), ports.end(), [&](const auto &port) {
                    return unique.contains(port.name);
                });
            };
            return named("inputPortName", source.inputPorts()) &&
                   named("outputPortName", source.outputPorts()) &&
                   named("inoutPortName", source.inoutPorts());
        }

        SourcePortViews prepareSourcePorts(wolvrix::lib::core::Design &design,
                                          const wolvrix::lib::core::Graph &top)
        {
            struct References
            {
                bool inlineCandidate = false;
                bool named = true;
            };
            std::unordered_map<wolvrix::lib::core::Graph *, References> sources;
            for (const auto &entry : design.graphs())
            {
                const auto &graph = entry.second;
                if (!graph) continue;
                for (const auto opId : graph->operations())
                {
                    const auto kind = graph->opKind(opId);
                    if (kind != ::wolvrix::lib::dialect::grh::op::instance &&
                        kind != ::wolvrix::lib::dialect::grh::op::blackbox) continue;
                    const auto attrs = graph->opAttrRange(opId);
                    const auto moduleName = getAttrStringBorrowed(attrs, "moduleName");
                    auto *source = moduleName ? design.findGraph(*moduleName) : nullptr;
                    if (!source || source == &top) continue;
                    auto &references = sources[source];
                    references.inlineCandidate |= kind == ::wolvrix::lib::dialect::grh::op::instance;
                    references.named = references.named && hasNamedPortMaps(attrs, *source);
                }
            }
            // Keep the legacy canonical interface traversal for definitions
            // whose references all name their ports. Positional references
            // keep source order. The source columns and IDs remain untouched.
            SourcePortViews ports;
            ports.reserve(sources.size());
            for (const auto &[source, references] : sources)
            {
                if (references.inlineCandidate && references.named) ports.try_emplace(source, *source);
            }
            return ports;
        }

        struct FlattenCapacityEstimate
        {
            std::size_t values = 0;
            std::size_t operations = 0;
            std::size_t symbols = 0;
        };

        void addCapacity(std::size_t &dst, std::size_t value)
        {
            const auto limit = std::numeric_limits<std::size_t>::max();
            dst = value > limit - dst ? limit : dst + value;
        }

        FlattenCapacityEstimate estimateFlattenCapacity(
            wolvrix::lib::core::Design &design, const wolvrix::lib::core::Graph &graph,
            std::unordered_map<const wolvrix::lib::core::Graph *, FlattenCapacityEstimate> &memo,
            std::unordered_set<const wolvrix::lib::core::Graph *> &stack)
        {
            if (const auto found = memo.find(&graph); found != memo.end())
            {
                return found->second;
            }
            if (!stack.insert(&graph).second)
            {
                // Recursive designs are rejected by the actual inline path;
                // avoid recursing here while still reserving this graph's own
                // storage.
                return {graph.values().size(), graph.operations().size(),
                        graph.values().size() + graph.operations().size()};
            }
            FlattenCapacityEstimate estimate{graph.values().size(), 0, graph.values().size()};
            for (const auto opId : graph.operations())
            {
                const auto kind = graph.opKind(opId);
                if (kind != ::wolvrix::lib::dialect::grh::op::instance)
                {
                    addCapacity(estimate.operations, 1);
                    addCapacity(estimate.symbols, 1);
                    continue;
                }
                addCapacity(estimate.symbols, 1);
                const auto attrs = graph.opAttrRange(opId);
                const auto moduleName = getAttrStringBorrowed(attrs, "moduleName");
                auto *child = moduleName ? design.findGraph(*moduleName) : nullptr;
                if (!child)
                {
                    addCapacity(estimate.operations, 1);
                    continue;
                }
                const auto childEstimate = estimateFlattenCapacity(design, *child, memo, stack);
                addCapacity(estimate.values, childEstimate.values);
                addCapacity(estimate.operations, childEstimate.operations);
                addCapacity(estimate.symbols, childEstimate.symbols);
            }
            stack.erase(&graph);
            memo.emplace(&graph, estimate);
            return estimate;
        }

        bool attrsEqual(const wolvrix::lib::core::Operation &lhs,
                        const wolvrix::lib::core::Operation &rhs)
        {
            const auto lhsAttrs = lhs.attrs();
            const auto rhsAttrs = rhs.attrs();
            if (lhsAttrs.size() != rhsAttrs.size())
            {
                return false;
            }
            for (const auto &attr : lhsAttrs)
            {
                auto rhsAttr = rhs.attr(attr.key);
                if (!rhsAttr || *rhsAttr != attr.value)
                {
                    return false;
                }
            }
            return true;
        }

        // DPI import equivalence is a signature check: provenance attrs such
        // as originModules differ per defining module and must not block the
        // merge of duplicate import declarations.
        bool dpiAttrsEqual(const wolvrix::lib::core::Operation &lhs,
                           const wolvrix::lib::core::Operation &rhs)
        {
            auto attrCount = [](const wolvrix::lib::core::Operation &op)
            {
                std::size_t count = 0;
                for (const auto &attr : op.attrs())
                {
                    if (attr.key != core::detail::kOriginModulesKey &&
                        !core::detail::isFirrtlProvenanceKey(attr.key))
                    {
                        ++count;
                    }
                }
                return count;
            };
            if (attrCount(lhs) != attrCount(rhs))
            {
                return false;
            }
            for (const auto &attr : lhs.attrs())
            {
                if (attr.key == core::detail::kOriginModulesKey ||
                    core::detail::isFirrtlProvenanceKey(attr.key))
                {
                    continue;
                }
                auto rhsAttr = rhs.attr(attr.key);
                if (!rhsAttr || *rhsAttr != attr.value)
                {
                    return false;
                }
            }
            return true;
        }

        std::string normalizeComponent(std::string_view text)
        {
            std::string normalized = wolvrix::lib::core::Graph::normalizeComponent(text);
            if (normalized.empty())
            {
                normalized = "inst";
            }
            if (!normalized.empty() && normalized.front() >= '0' && normalized.front() <= '9')
            {
                normalized.insert(normalized.begin(), '_');
            }
            return normalized;
        }

        std::string makeHierName(std::string_view prefix, std::string_view base)
        {
            if (prefix.empty())
            {
                return std::string(base);
            }
            std::string out;
            out.reserve(prefix.size() + base.size() + 1);
            out.append(prefix);
            out.push_back('$');
            out.append(base);
            return out;
        }

        void recordTraceGroups(const core::Graph &graph, std::string_view prefix, InlineState &state)
        {
            if (graph.generateGroups().empty()) return;
            std::unordered_set<std::string_view> seen;
            for (const auto &group : graph.generateGroups())
            {
                for (const auto symbol : group.symbols)
                {
                    if (!symbol.valid()) continue;
                    const std::string_view name = graph.symbolText(symbol);
                    const auto separator = name.rfind('$');
                    if (separator == name.npos || !separator) continue;
                    const auto scope = name.substr(0, separator);
                    if (!seen.emplace(scope).second) continue;
                    auto path = makeHierName(state.debugPrefix, scope);
                    std::ranges::replace(path, '$', '.');
                    state.debugInstances.push_back(makeHierName(prefix, scope));
                    state.debugInstances.push_back(std::move(path));
                    state.debugInstances.emplace_back();
                }
            }
        }

        std::string uniqueInstanceComponent(InlineState &state,
                                             std::string_view parentPrefix,
                                             std::string base)
        {
            std::string key;
            key.reserve(parentPrefix.size() + base.size() + 1);
            key.append(parentPrefix);
            key.push_back('|');
            key.append(base);
            int &count = state.instanceCounts[key];
            count += 1;
            if (count == 1)
            {
                return base;
            }
            return base + "_" + std::to_string(count);
        }

        wolvrix::lib::core::SymbolId internUniqueSymbol(wolvrix::lib::core::Graph &graph, const std::string &base)
        {
            if (const auto symbol = graph.internSymbol(base); symbol.valid())
            {
                return symbol;
            }
            int suffix = 0;
            while (true)
            {
                const std::string candidate = base + "_" + std::to_string(++suffix);
                wolvrix::lib::core::SymbolId sym = graph.internSymbol(candidate);
                if (sym.valid())
                {
                    return sym;
                }
            }
        }

        bool addResultChecked(InlineState &state,
                              wolvrix::lib::core::Graph &target,
                              wolvrix::lib::core::OperationId op,
                              wolvrix::lib::core::ValueId value,
                              const wolvrix::lib::core::Graph &source,
                              wolvrix::lib::core::OperationId srcOp,
                              wolvrix::lib::core::ValueId srcValue,
                              std::string_view prefix)
        {
            if (!value.valid())
            {
                state.opError(source, source.getOperation(srcOp), "Flatten mapping produced invalid result value");
                return false;
            }
            auto describePort = [&](const wolvrix::lib::core::Graph &graph,
                                    wolvrix::lib::core::ValueId valueId) -> std::string {
                if (!valueId.valid())
                {
                    return std::string();
                }
                for (const auto &port : state.inputPorts(graph))
                {
                    if (port.value == valueId)
                    {
                        return "input:" + port.name;
                    }
                }
                for (const auto &port : state.outputPorts(graph))
                {
                    if (port.value == valueId)
                    {
                        return "output:" + port.name;
                    }
                }
                for (const auto &port : state.inoutPorts(graph))
                {
                    if (port.in == valueId)
                    {
                        return "inout.in:" + port.name;
                    }
                    if (port.out == valueId)
                    {
                        return "inout.out:" + port.name;
                    }
                    if (port.oe == valueId)
                    {
                        return "inout.oe:" + port.name;
                    }
                }
                return std::string();
            };
            const wolvrix::lib::core::OperationId definingOp = target.valueDef(value);
            if (definingOp.valid())
            {
                const wolvrix::lib::core::Value dstValue = target.getValue(value);
                const wolvrix::lib::core::Operation existing = target.getOperation(definingOp);
                std::string message = "Flatten result value already has defining op";
                message.append(" target_value=");
                message.append(target.valueDisplayName(dstValue.id()));
                message.append(" target_graph=");
                message.append(target.symbol());
                if (srcValue.valid())
                {
                    const wolvrix::lib::core::Value srcVal = source.getValue(srcValue);
                    message.append(" source_value=");
                    message.append(source.valueDisplayName(srcVal.id()));
                    const std::string portDesc = describePort(source, srcValue);
                    if (!portDesc.empty())
                    {
                        message.append(" source_port=");
                        message.append(portDesc);
                    }
                }
                if (!prefix.empty())
                {
                    message.append(" instance_path=");
                    message.append(prefix);
                }
                message.append(" existing_def=");
                message.append(target.operationDisplayName(existing.id()));
                message.append(" existing_kind=");
                message.append(std::string(wolvrix::lib::core::toString(existing.kind())));
                state.opError(source, source.getOperation(srcOp), std::move(message));
                return false;
            }
            target.addResult(op, value);
            return true;
        }

        bool inlineGraphContents(const wolvrix::lib::core::Graph &source,
                                 wolvrix::lib::core::Graph &target,
                                 const std::string &prefix,
                                 DenseValueMap valueMap,
                                 std::span<const wolvrix::lib::core::SemanticId> instanceSemantics,
                                 const std::unordered_map<wolvrix::lib::core::SemanticId,
                                                          wolvrix::lib::core::SemanticId>& portNodeMap,
                                 InlineState &state);

        wolvrix::lib::core::ValueId mapInputPortType(wolvrix::lib::core::Graph &target,
                                                     wolvrix::lib::core::ValueId childValue,
                                                     wolvrix::lib::core::ValueId targetValue,
                                                     const wolvrix::lib::core::Graph &childGraph,
                                                     InlineState &state)
        {
            const auto expected = childGraph.valueLogicalType(childValue);
            const auto actual = target.valueLogicalType(targetValue);
            if (actual == expected)
            {
                return targetValue;
            }
            if (actual.width != expected.width || actual.kind != expected.kind || actual.domain != expected.domain)
            {
                state.graphError(childGraph, "Flatten input port requires equal width and compatible kind/domain");
                state.failed = true;
                return {};
            }
            auto &views = state.inputTypeViews[targetValue];
            for (const auto &[viewType, view] : views)
            {
                if (expected == viewType)
                {
                    return view;
                }
            }
            const wolvrix::lib::core::ValueId view =
                target.createTemporaryValue(expected);
            state.plan.boundaryValue(view);
            const wolvrix::lib::core::OperationId assign =
                target.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::assign);
            state.plan.boundaryOperation(assign);
            target.reserveOpOperandCapacity(assign, 1);
            target.reserveOpResultCapacity(assign, 1);
            target.addOperand(assign, targetValue);
            target.addResult(assign, view);
            state.semanticBridges.push_back(assign);
            views.emplace_back(expected, view);
            state.changed = true;
            return view;
        }

        bool mapOutputPortType(wolvrix::lib::core::Graph &target,
                               const wolvrix::lib::core::Graph &child,
                               wolvrix::lib::core::ValueId childValue,
                               wolvrix::lib::core::ValueId targetValue,
                               DenseValueMap &portMap, InlineState &state)
        {
            const auto sourceType = child.valueLogicalType(childValue);
            const auto targetType = target.valueLogicalType(targetValue);
            if (sourceType.width != targetType.width || sourceType.kind != targetType.kind ||
                sourceType.domain != targetType.domain)
            {
                state.graphError(child, "Flatten output port requires equal width and compatible kind/domain");
                state.failed = true;
                return false;
            }
            auto found = portMap.get(childValue);
            if (!found.valid())
            {
                // A type bridge is a structural flattening temporary.  It has
                // no semantic reference attribute, so keep it out of the
                // SymbolTable until a textual downstream ABI explicitly
                // requests materialization.
                found = sourceType == targetType ? targetValue : target.createTemporaryValue(sourceType);
                if (sourceType != targetType) state.plan.boundaryValue(found);
                portMap.bindEquivalentPort(childValue, found);
            }
            if (found != targetValue)
            {
                if (target.valueDef(targetValue))
                {
                    state.graphError(child, "Flatten output alias already has a defining op");
                    state.failed = true;
                    return false;
                }
                const auto assign = target.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::assign);
                state.plan.boundaryOperation(assign);
                target.reserveOpOperandCapacity(assign, 1);
                target.reserveOpResultCapacity(assign, 1);
                target.addOperand(assign, found);
                target.addResult(assign, targetValue);
                state.semanticBridges.push_back(assign);
                target.setOpSrcLoc(assign, core::detail::makeTransformSrcLoc("hier-flatten", "output-view"));
                state.changed = true;
            }
            return true;
        }

        bool inlineInstanceInfo(const wolvrix::lib::core::Graph &sourceGraph,
                                const InstanceInfo &info,
                                const DenseValueMap &valueMap,
                                wolvrix::lib::core::Graph &target,
                                const std::string &prefix,
                                InlineState &state)
        {
            if (info.moduleName.empty())
            {
                state.graphError(sourceGraph, "Instance missing moduleName");
                return false;
            }
            wolvrix::lib::core::Graph *child = state.design.findGraph(info.moduleName);
            if (!child)
            {
                state.graphError(sourceGraph, "Instance module not found: " + info.moduleName);
                return false;
            }

            const std::size_t inputCount = info.inputPortNames
                                               ? info.inputPortNames->size()
                                               : child->inputPorts().size();
            const std::size_t outputCount = info.outputPortNames
                                                ? info.outputPortNames->size()
                                                : child->outputPorts().size();
            const std::size_t inoutCount = info.inoutPortNames
                                               ? info.inoutPortNames->size()
                                               : child->inoutPorts().size();

            if (child->inputPorts().size() != inputCount ||
                child->outputPorts().size() != outputCount ||
                child->inoutPorts().size() != inoutCount)
            {
                std::string message = "Instance port list does not match module ports";
                message.append(" module=");
                message.append(info.moduleName);
                if (!info.instanceName.empty())
                {
                    message.append(" instance=");
                    message.append(info.instanceName);
                }
                message.append(" child_in=");
                message.append(std::to_string(child->inputPorts().size()));
                message.append(" attr_in=");
                message.append(std::to_string(inputCount));
                message.append(" child_out=");
                message.append(std::to_string(child->outputPorts().size()));
                message.append(" attr_out=");
                message.append(std::to_string(outputCount));
                message.append(" child_inout=");
                message.append(std::to_string(child->inoutPorts().size()));
                message.append(" attr_inout=");
                message.append(std::to_string(inoutCount));
                state.graphError(sourceGraph, std::move(message));
                return false;
            }

            const std::size_t expectedOperands = inputCount + inoutCount;
            const std::size_t expectedResults = outputCount + inoutCount * 2;
            if (info.operands.size() != expectedOperands ||
                info.results.size() != expectedResults)
            {
                state.graphError(sourceGraph, "Instance operand/result count mismatch during flatten");
                return false;
            }

            std::string baseName = !info.instanceName.empty() ? info.instanceName : info.moduleName;
            const std::string normalizedBase = normalizeComponent(baseName);
            std::string component = normalizedBase;
            component = uniqueInstanceComponent(state, prefix, component);
            const std::string childPrefix = makeHierName(prefix, component);
            const std::string semanticComponent = baseName + component.substr(normalizedBase.size());
            const auto parentHierScopeLength = state.hierScopePrefix.size();
            if (parentHierScopeLength) state.hierScopePrefix.push_back('.');
            state.hierScopePrefix.append(!info.hierPath.empty() ? info.hierPath : semanticComponent);
            const auto parentLength = state.debugPrefix.size();
            if (state.waveform)
            {
                if (parentLength) state.debugPrefix += '.';
                state.debugPrefix += trace_names::decode(info.tracePath.empty() ? semanticComponent : info.tracePath);
                state.debugInstances.push_back(childPrefix);
                state.debugInstances.push_back(state.debugPrefix);
                auto module = child->metadata("ingest.link.sourceModule");
                if (!module) module = child->metadata("ingest.sourceModule");
                const auto* original = module ? std::get_if<std::string>(&*module) : nullptr;
                state.debugInstances.push_back(original ? *original : info.moduleName);
                recordTraceGroups(*child, childPrefix, state);
            }
            const auto bridgeStart = state.semanticBridges.size();

            auto mapValue = [&](wolvrix::lib::core::ValueId src) -> std::optional<wolvrix::lib::core::ValueId> {
                const auto mapped = valueMap.get(src);
                if (!mapped.valid())
                {
                    return std::nullopt;
                }
                return mapped;
            };

            // Declared child symbols are preserved in every symProtect mode by
            // inlineGraphContents; the mode only controls whether an undeclared
            // parent-side port value adopts the child hierarchical port name.
            const bool renamePorts =
                state.symProtect == HierFlattenOptions::SymProtectMode::All ||
                state.symProtect == HierFlattenOptions::SymProtectMode::Hierarchy;

            auto maybeRenameMappedValue = [&](wolvrix::lib::core::ValueId childValue,
                                              wolvrix::lib::core::ValueId targetValue,
                                              std::string_view baseName) {
                if (!renamePorts)
                {
                    return;
                }
                if (!childValue.valid() || !targetValue.valid())
                {
                    return;
                }
                std::string base;
                if (!baseName.empty())
                {
                    base = std::string(baseName);
                }
                else
                {
                    base = std::string(child->symbolText(child->valueSymbol(childValue)));
                }
                if (base.empty())
                {
                    return;
                }
                const auto targetSymbol = target.valueSymbol(targetValue);
                const auto targetName = target.symbolText(targetSymbol);
                if (target.isDeclaredSymbol(targetSymbol) &&
                    !targetName.starts_with("_val_"))
                {
                    return;
                }
                const std::string desiredName = makeHierName(childPrefix, base);
                if (desiredName.empty() || targetName == desiredName)
                {
                    return;
                }
                auto renamedIt = state.renamedValues.find(targetValue);
                if (renamedIt != state.renamedValues.end())
                {
                    if (renamedIt->second != desiredName)
                    {
                        state.graphError(sourceGraph,
                                         "Flatten port maps share value with different names: " +
                                             renamedIt->second + " vs " + desiredName);
                        state.failed = true;
                    }
                    return;
                }
                wolvrix::lib::core::SymbolId sym = internUniqueSymbol(target, desiredName);
                target.setValueSymbol(targetValue, sym);
                target.addDeclaredSymbol(sym);
                state.renamedValues.emplace(targetValue, std::string(target.symbolText(sym)));
                state.changed = true;
            };

            DenseValueMap childPortMap(*child, state.plan.enabled ? &state.plan.ports : nullptr);
            if (state.plan.enabled)
            {
                const auto instance = state.plan.nextInstance++;
                if (instance >= state.plan.instances.size() || state.plan.instances[instance].source != child)
                    throw std::logic_error("Flatten global instance order differs from legacy traversal");
                childPortMap.globalBase = state.plan.instances[instance].nodeBase;
                childPortMap.plannedInstance = instance;
            }

            const auto childInputs = state.inputPorts(*child);
            std::unordered_map<std::string_view, wolvrix::lib::core::ValueId> childInputByName;
            if (info.inputPortNames)
            {
                childInputByName.reserve(childInputs.size());
                for (const auto &port : childInputs)
                {
                    childInputByName.emplace(port.name, port.value);
                }
            }
            for (std::size_t i = 0; i < inputCount; ++i)
            {
                wolvrix::lib::core::ValueId childValue = wolvrix::lib::core::ValueId::invalid();
                std::string_view portName;
                if (info.inputPortNames)
                {
                    portName = (*info.inputPortNames)[i];
                    auto it = childInputByName.find(portName);
                    if (it == childInputByName.end())
                    {
                        state.graphError(sourceGraph, "Flatten missing input port: " + std::string(portName));
                        return false;
                    }
                    childValue = it->second;
                }
                else
                {
                    portName = childInputs[i].name;
                    childValue = childInputs[i].value;
                }
                auto targetValue = mapValue(info.operands[i]);
                if (!targetValue)
                {
                    state.graphError(sourceGraph, "Flatten missing mapping for instance input operand");
                    return false;
                }
                const auto mappedInput = mapInputPortType(target, childValue, *targetValue,
                                                            *child, state);
                if (!mappedInput) return false;
                maybeRenameMappedValue(childValue, *targetValue, portName);
                if (!childPortMap.contains(childValue))
                {
                    childPortMap.bindEquivalentPort(childValue, mappedInput);
                }
            }

            const auto childOutputs = state.outputPorts(*child);
            std::unordered_map<std::string_view, wolvrix::lib::core::ValueId> childOutputByName;
            if (info.outputPortNames)
            {
                childOutputByName.reserve(childOutputs.size());
                for (const auto &port : childOutputs)
                {
                    childOutputByName.emplace(port.name, port.value);
                }
            }
            for (std::size_t i = 0; i < outputCount; ++i)
            {
                wolvrix::lib::core::ValueId childValue = wolvrix::lib::core::ValueId::invalid();
                std::string_view portName;
                if (info.outputPortNames)
                {
                    portName = (*info.outputPortNames)[i];
                    auto it = childOutputByName.find(portName);
                    if (it == childOutputByName.end())
                    {
                        state.graphError(sourceGraph, "Flatten missing output port: " + std::string(portName));
                        return false;
                    }
                    childValue = it->second;
                }
                else
                {
                    portName = childOutputs[i].name;
                    childValue = childOutputs[i].value;
                }
                auto targetValue = mapValue(info.results[i]);
                if (!targetValue)
                {
                    state.graphError(sourceGraph, "Flatten missing mapping for instance output result");
                    return false;
                }
                maybeRenameMappedValue(childValue, *targetValue, portName);
                if (!mapOutputPortType(target, *child, childValue, *targetValue, childPortMap, state))
                    return false;
            }

            const auto childInouts = state.inoutPorts(*child);
            std::unordered_map<std::string_view, std::size_t> childInoutByName;
            if (info.inoutPortNames)
            {
                childInoutByName.reserve(childInouts.size());
                for (std::size_t i = 0; i < childInouts.size(); ++i)
                {
                    childInoutByName.emplace(childInouts[i].name, i);
                }
            }
            for (std::size_t i = 0; i < inoutCount; ++i)
            {
                std::size_t childIndex = i;
                if (info.inoutPortNames)
                {
                    const std::string_view portName = (*info.inoutPortNames)[i];
                    auto it = childInoutByName.find(portName);
                    if (it == childInoutByName.end())
                    {
                        state.graphError(sourceGraph, "Flatten missing inout port: " + std::string(portName));
                        return false;
                    }
                    childIndex = it->second;
                }
                const std::size_t inIndex = inputCount + i;
                const std::size_t outIndex = outputCount + i;
                const std::size_t oeIndex = outputCount + inoutCount + i;
                auto inValue = mapValue(info.operands[inIndex]);
                auto outValue = mapValue(info.results[outIndex]);
                auto oeValue = mapValue(info.results[oeIndex]);
                if (!outValue || !oeValue || !inValue)
                {
                    state.graphError(sourceGraph, "Flatten missing mapping for instance inout port");
                    return false;
                }
                const auto &childInout = childInouts[childIndex];
                const auto mappedInput = mapInputPortType(target, childInout.in, *inValue,
                                                            *child, state);
                if (!mappedInput) return false;
                maybeRenameMappedValue(childInout.out, *outValue, std::string_view());
                maybeRenameMappedValue(childInout.oe, *oeValue, std::string_view());
                maybeRenameMappedValue(childInout.in, *inValue, std::string_view());
                if (!mapOutputPortType(target, *child, childInout.out, *outValue, childPortMap, state) ||
                    !mapOutputPortType(target, *child, childInout.oe, *oeValue, childPortMap, state))
                    return false;
                if (!childPortMap.contains(childInout.in))
                {
                    childPortMap.bindEquivalentPort(childInout.in, mappedInput);
                }
            }
            if (state.failed)
            {
                return false;
            }

            // Preserve all requested child port aliases without renaming a shared
            // parent value or changing hierarchical state identifiers.
            if (!state.debugPatterns.empty())
            {
                auto recordPort = [&](const auto& port, const auto& name, char direction) {
                    auto encoded = state.debugPrefix + "." + std::string(name);
                    const auto path = trace_names::decode(encoded);
                    for (const auto& pattern : state.debugPatterns)
                    {
                        if (!trace_names::matches(pattern, path)) continue;
                        const auto mapped = childPortMap.get(port.value);
                        if (mapped)
                        {
                            state.debugPorts.push_back(std::move(encoded));
                            state.debugPorts.push_back(direction + std::to_string(mapped.index));
                        }
                        break;
                    }
                };
                for (const auto& port : childInputs) recordPort(port, port.name, 'i');
                for (const auto& port : childOutputs) {
                    recordPort(port, port.name, 'o');
                    if (port.name.starts_with("__xmr_r_") && child->isDeclaredSymbol(child->valueSymbol(port.value)))
                        recordPort(port, child->valueDisplayName(port.value), 'n');
                }
            }
            bool externalAdapter = false;
            if (const auto linkedKind = child->metadata("ingest.link.kind"))
                if (const auto kind = std::get_if<std::string>(&*linkedKind)) externalAdapter = *kind == "adapter";
            if (!info.semantics.empty() && info.firrtlLine > 0 && (!child->semanticTree() || externalAdapter))
            {
                // Record the actual FIRRTL/SV boundary. An unannotated SV
                // implementation does not become a FIRRTL port's computation;
                // an annotated ABI adapter still denotes that same boundary.
                auto& bindings = state.externalInstances;
                bindings.paths.push_back(childPrefix);
                std::string sourceModule = info.moduleName;
                if (const auto original = child->metadata("ingest.link.sourceModule"))
                    if (const auto name = std::get_if<std::string>(&*original)) sourceModule = *name;
                bindings.modules.push_back(std::move(sourceModule));
                std::string implementation = info.moduleName;
                if (const auto sourceModule = child->metadata("ingest.sourceModule"))
                    if (const auto name = std::get_if<std::string>(&*sourceModule)) implementation = *name;
                if (const auto linked = child->metadata("ingest.link.implementationModule"))
                    if (const auto name = std::get_if<std::string>(&*linked)) implementation = *name;
                bindings.implementations.push_back(std::move(implementation));
                bindings.lines.push_back(info.firrtlLine);
                for (const auto& port : state.inputPorts(*child))
                    bindings.inputs.push_back(makeHierName(childPrefix, port.name));
                for (const auto& port : state.outputPorts(*child))
                    bindings.outputs.push_back(makeHierName(childPrefix, port.name));
                for (const auto& port : state.inoutPorts(*child))
                    bindings.inouts.push_back(makeHierName(childPrefix, port.name));
                bindings.inputOffsets.push_back(static_cast<int64_t>(bindings.inputs.size()));
                bindings.outputOffsets.push_back(static_cast<int64_t>(bindings.outputs.size()));
                bindings.inoutOffsets.push_back(static_cast<int64_t>(bindings.inouts.size()));
                // These IDs are the relocated FIRRTL actual port Nodes.
                // ABI adapters and inlined SV implementations can erase the
                // physical instance while its named source boundary persists.
                bindings.semanticPorts.insert(bindings.semanticPorts.end(),
                    info.semanticPortNodes.begin(), info.semanticPortNodes.end());
            }
            std::unordered_map<wolvrix::lib::core::SemanticId, wolvrix::lib::core::SemanticId> portNodeMap;
            if (child->semanticTree() && !info.semanticPortNames.empty())
            {
                const auto formalNames = child->metadata("firrtl.semanticPortNames");
                const auto formalNodes = child->metadata("firrtl.semanticPortNodes");
                if (!formalNames || !formalNodes)
                    throw std::invalid_argument("Flatten semantic instance port map has no module declaration");
                const auto* names = std::get_if<std::vector<std::string>>(&*formalNames);
                const auto* nodes = std::get_if<std::vector<int64_t>>(&*formalNodes);
                if (!names || !nodes || names->size() != nodes->size() ||
                    info.semanticPortNames.size() != info.semanticPortNodes.size())
                    throw std::invalid_argument("Flatten semantic port map sizes differ");
                std::unordered_map<std::string_view, wolvrix::lib::core::SemanticId> formals;
                for (std::size_t i = 0; i < names->size(); ++i)
                {
                    if ((*nodes)[i] <= 0 || static_cast<uint64_t>((*nodes)[i]) >
                        std::numeric_limits<wolvrix::lib::core::SemanticId>::max() || !child->semanticTree() ||
                        !child->semanticTree()->contains(static_cast<wolvrix::lib::core::SemanticId>((*nodes)[i])) ||
                        !formals.emplace((*names)[i], static_cast<wolvrix::lib::core::SemanticId>((*nodes)[i])).second)
                        throw std::invalid_argument("Flatten semantic formal port map is invalid");
                }
                for (std::size_t i = 0; i < info.semanticPortNames.size(); ++i)
                {
                    const auto formal = formals.find(info.semanticPortNames[i]);
                    if (formal == formals.end() || !target.semanticTree() ||
                        !target.semanticTree()->contains(info.semanticPortNodes[i]) ||
                        !portNodeMap.emplace(formal->second, info.semanticPortNodes[i]).second)
                        throw std::invalid_argument("Flatten semantic actual port map is invalid");
                }
            }
            state.nodeInstancePath.push_back(semanticComponent);
            auto previousExternal = state.externalProvenance;
            if (core::detail::firrtlProvenanceEnabled() && !child->metadata("firrtl.sourceUnit") &&
                state.externalProvenance.sources.empty() && !info.firrtlProvenance.sources.empty()) {
                state.externalProvenance = info.firrtlProvenance;
                state.externalProvenance.synthetic = true;
                const auto instance = target.symbol() + "." + core::SemanticTree::qualifiedName(state.nodeInstancePath);
                for (auto& source : state.externalProvenance.sources) source.instance = instance;
                if (const auto module = child->metadata("ingest.link.sourceModule"))
                    if (const auto name = std::get_if<std::string>(&*module))
                        for (auto& source : state.externalProvenance.sources) source.module = *name;
            }
            for (std::size_t i = bridgeStart; i < state.semanticBridges.size(); ++i)
                core::detail::addFirrtlProvenance(target, state.semanticBridges[i],
                    state.externalProvenance.sources.empty() ? info.firrtlProvenance : state.externalProvenance, true);
            const bool success = inlineGraphContents(*child, target, childPrefix, std::move(childPortMap),
                                                    info.semantics, portNodeMap, state);
            state.externalProvenance = std::move(previousExternal);
            state.nodeInstancePath.pop_back();
            state.debugPrefix.resize(parentLength);
            state.hierScopePrefix.resize(parentHierScopeLength);
            return success;
        }

        InstanceInfo buildInstanceInfo(const wolvrix::lib::core::Operation &op)
        {
            InstanceInfo info;
            info.moduleName = getAttrString(op, "moduleName").value_or(std::string());
            info.instanceName = getAttrString(op, "instanceName").value_or(std::string());
            info.tracePath = getAttrString(op, "sv.tracePath").value_or(std::string());
            info.hierPath = getAttrString(op, "sv.hierPath").value_or(std::string());
            if (const auto line = op.attr("firrtl.line"))
                if (const auto value = std::get_if<int64_t>(&*line)) info.firrtlLine = *value;
            info.operands.assign(op.operands().begin(), op.operands().end());
            info.results.assign(op.results().begin(), op.results().end());
            info.inputPortNames = getAttrStrings(op, "inputPortName");
            info.outputPortNames = getAttrStrings(op, "outputPortName");
            info.inoutPortNames = getAttrStrings(op, "inoutPortName");
            info.semanticPortNames = getAttrStrings(op, "semanticPortNames").value_or(std::vector<std::string>{});
            if (const auto nodes = op.attr("semanticPortNodes"))
                if (const auto ids = std::get_if<std::vector<int64_t>>(&*nodes))
                    for (const auto id : *ids)
                    {
                        if (id <= 0 || static_cast<uint64_t>(id) > std::numeric_limits<uint32_t>::max())
                            throw std::invalid_argument("Flatten semantic actual port Node ID is invalid");
                        info.semanticPortNodes.push_back(static_cast<uint32_t>(id));
                    }
            return info;
        }

        InstanceInfo buildInstanceInfo(const wolvrix::lib::core::Graph &graph,
                                       wolvrix::lib::core::OperationId opId)
        {
            InstanceInfo info;
            const auto attrs = graph.opAttrRange(opId);
            if (core::detail::firrtlProvenanceEnabled())
                info.firrtlProvenance = core::detail::firrtlProvenance(graph, opId);
            info.moduleName = getAttrStringBorrowed(attrs, "moduleName").value_or(std::string_view());
            info.instanceName = getAttrStringBorrowed(attrs, "instanceName").value_or(std::string_view());
            info.tracePath = getAttrStringBorrowed(attrs, "sv.tracePath").value_or(std::string_view());
            info.hierPath = getAttrStringBorrowed(attrs, "sv.hierPath").value_or(std::string_view());
            for (const auto attr : attrs)
                if (attr.key() == "firrtl.line")
                    if (const auto value = attr.value().get<int64_t>()) info.firrtlLine = *value;
            const auto semantics = graph.opSemanticIds(opId);
            info.semantics.assign(semantics.begin(), semantics.end());
            if (const auto names = getAttrStringsBorrowed(attrs, "semanticPortNames"))
                info.semanticPortNames.assign(names->begin(), names->end());
            for (const auto attr : attrs)
                if (attr.key() == "semanticPortNodes")
                    if (const auto nodes = attr.value().get<std::vector<int64_t>>())
                        for (const auto id : *nodes)
                        {
                            if (id <= 0 || static_cast<uint64_t>(id) > std::numeric_limits<uint32_t>::max())
                                throw std::invalid_argument("Flatten semantic actual port Node ID is invalid");
                            info.semanticPortNodes.push_back(static_cast<uint32_t>(id));
                        }
            const auto operands = graph.opOperands(opId);
            const auto results = graph.opResults(opId);
            info.operands.assign(operands.begin(), operands.end());
            info.results.assign(results.begin(), results.end());
            if (const auto names = getAttrStringsBorrowed(attrs, "inputPortName"))
            {
                info.inputPortNames = std::vector<std::string>(names->begin(), names->end());
            }
            if (const auto names = getAttrStringsBorrowed(attrs, "outputPortName"))
            {
                info.outputPortNames = std::vector<std::string>(names->begin(), names->end());
            }
            if (const auto names = getAttrStringsBorrowed(attrs, "inoutPortName"))
            {
                info.inoutPortNames = std::vector<std::string>(names->begin(), names->end());
            }
            return info;
        }

        GlobalInlinePlan planGlobalInline(wolvrix::lib::core::Design &design,
                                         const wolvrix::lib::core::Graph &top,
                                         std::span<const wolvrix::lib::core::OperationId> topInstances)
        {
            GlobalInlinePlan plan;
            if (topInstances.empty()) return plan;
            const auto rowCount = [](const wolvrix::lib::core::Graph &source) {
                std::size_t count = 1;
                for (const auto value : source.values())
                    count = std::max(count, static_cast<std::size_t>(value.index) + 1);
                return count;
            };
            std::size_t nodes = rowCount(top);
            plan.liveValues = top.values().size();
            std::unordered_set<const wolvrix::lib::core::Graph *> stack{&top};
            std::unordered_set<const wolvrix::lib::core::Graph *> validated;
            std::function<bool(const wolvrix::lib::core::Graph &)> expand;
            expand = [&](const wolvrix::lib::core::Graph &source) {
                if (!stack.insert(&source).second) return false;
                const auto instance = plan.instances.size();
                const auto count = rowCount(source);
                if (validated.insert(&source).second)
                {
                    std::vector<uint8_t> live(count, 0);
                    for (const auto value : source.values()) live[value.index] = 1;
                    const auto validValue = [&](wolvrix::lib::core::ValueId value) {
                        return value.valid() && value.graph == source.id() && value.generation == 0 &&
                            value.index < live.size() && live[value.index];
                    };
                    for (const auto &port : source.inputPorts()) if (!validValue(port.value)) return false;
                    for (const auto &port : source.outputPorts()) if (!validValue(port.value)) return false;
                    for (const auto &port : source.inoutPorts())
                        if (!validValue(port.in) || !validValue(port.out) || !validValue(port.oe)) return false;
                    for (const auto op : source.operations())
                    {
                        for (const auto value : source.opOperands(op)) if (!validValue(value)) return false;
                        for (const auto value : source.opResults(op)) if (!validValue(value)) return false;
                        for (const auto attr : source.opAttrRange(op))
                        {
                            if (!isOpSymbolReferenceAttr(attr.key())) continue;
                            if (const auto text = attr.value().get<std::string>();
                                text && !source.findOperation(*text).valid()) return false;
                        }
                    }
                    if (!wolvrix::lib::ingest::node::scanAttributeErrors(source).empty()) return false;
                }
                if (count > std::numeric_limits<std::size_t>::max() - nodes)
                    throw std::length_error("Flatten global value range capacity");
                plan.instances.push_back({&source, nodes, planOperationRuns(source)});
                ++plan.definitionUses[&source];
                nodes += count;
                plan.liveValues += source.values().size();
                plan.events.push_back({GlobalInlinePlan::EventKind::EnterValues, instance, 0});
                // Copy the small run descriptors: recursive expansion grows
                // instances and must not invalidate the parent's iterator.
                const auto runs = plan.instances[instance].runs;
                for (std::size_t run = 0; run < runs.size(); ++run)
                {
                    const auto &entry = runs[run];
                    plan.events.push_back({entry.boundary ? GlobalInlinePlan::EventKind::Boundary :
                        GlobalInlinePlan::EventKind::OpRun, instance, run});
                    if (!entry.boundary || source.opKind(entry.operations.front()) !=
                        ::wolvrix::lib::dialect::grh::op::instance) continue;
                    const auto name = getAttrStringBorrowed(source.opAttrRange(entry.operations.front()), "moduleName");
                    const auto *child = name ? design.findGraph(*name) : nullptr;
                    if (!child || !expand(*child)) return false;
                }
                plan.events.push_back({GlobalInlinePlan::EventKind::Exit, instance, 0});
                stack.erase(&source);
                return true;
            };
            for (std::size_t index = 0; index < topInstances.size(); ++index)
            {
                const auto op = topInstances[index];
                plan.events.push_back({GlobalInlinePlan::EventKind::Boundary, GlobalPortUnionFind::invalid, index});
                const auto name = getAttrStringBorrowed(top.opAttrRange(op), "moduleName");
                const auto *child = name ? design.findGraph(*name) : nullptr;
                // Invalid structures retain the old mutation and first-error
                // route; planning itself must not publish diagnostics.
                if (!child || !expand(*child)) return {};
            }
            plan.ports.nodes.resize(nodes);
            plan.enabled = true;
            return plan;
        }

        // Propagate the inlined child graph's generate groups into the target:
        // members are remapped to the cloned/renamed symbols, the group scope
        // gains the instance path prefix (e.g. "gen_loop" -> "u_inst$gen_loop"),
        // and the bare declaration name is kept unchanged. Members whose symbols
        // were dropped during inlining (e.g. child port names superseded by the
        // parent-side declared name) are removed; groups left empty are skipped.
        bool propagateGenerateGroups(const wolvrix::lib::core::Graph &source,
                                     wolvrix::lib::core::Graph &target,
                                     const std::string &prefix,
                                     const SymbolRenameMap &valueRename,
                                     const SymbolRenameMap &opRename,
                                     InlineState &state)
        {
            auto lookupOrIntern = [&](std::string_view text) -> wolvrix::lib::core::SymbolId {
                wolvrix::lib::core::SymbolId sym = target.lookupSymbol(text);
                if (!sym.valid())
                {
                    sym = target.internSymbol(text);
                }
                return sym;
            };
            for (const auto &srcGroup : source.generateGroups())
            {
                const std::string_view srcScope = source.symbolText(srcGroup.scope);
                const std::string_view srcName = source.symbolText(srcGroup.name);
                if (srcScope.empty() || srcName.empty())
                {
                    continue;
                }
                std::vector<wolvrix::lib::core::SymbolId> newMembers;
                newMembers.reserve(srcGroup.symbols.size());
                for (const wolvrix::lib::core::SymbolId srcSym : srcGroup.symbols)
                {
                    if (!srcSym.valid())
                    {
                        continue;
                    }
                    if (source.symbolText(srcSym).empty())
                    {
                        continue;
                    }
                    wolvrix::lib::core::SymbolId dstSym;
                    if (auto it = valueRename.find(srcSym.value); it != valueRename.end())
                    {
                        dstSym = it->second;
                    }
                    else if (auto it = opRename.find(srcSym.value); it != opRename.end())
                    {
                        dstSym = it->second;
                    }
                    else
                    {
                        // Symbol was dropped while inlining (port mapping, etc.).
                        continue;
                    }
                    // Entries are created only from successfully interned
                    // target symbols, whose IDs survive later value renames.
                    newMembers.push_back(dstSym);
                }
                if (newMembers.empty())
                {
                    continue;
                }
                const std::string newScope = makeHierName(prefix, srcScope);
                const wolvrix::lib::core::SymbolId scopeSym = lookupOrIntern(newScope);
                const wolvrix::lib::core::SymbolId nameSym = lookupOrIntern(srcName);
                if (!scopeSym.valid() || !nameSym.valid())
                {
                    state.graphError(source,
                                     "Flatten generate group scope/name collision: " + newScope);
                    state.failed = true;
                    return false;
                }
                const std::size_t dstGroup = target.addGenerateGroup(scopeSym, nameSym);
                for (const wolvrix::lib::core::SymbolId sym : newMembers)
                {
                    target.addGenerateGroupSymbol(dstGroup, sym);
                }
            }
            return true;
        }

        bool inlineGraphContents(const wolvrix::lib::core::Graph &source,
                                 wolvrix::lib::core::Graph &target,
                                 const std::string &prefix,
                                 DenseValueMap valueMap,
                                 std::span<const wolvrix::lib::core::SemanticId> instanceSemantics,
                                 const std::unordered_map<wolvrix::lib::core::SemanticId,
                                                          wolvrix::lib::core::SemanticId>& portNodeMap,
                                 InlineState &state)
        {
            if (state.failed)
            {
                return false;
            }
            if (state.stack.find(&source) != state.stack.end())
            {
                state.graphError(source, "Recursive instance detected during hier-flatten");
                state.failed = true;
                return false;
            }
            state.stack.insert(&source);
            const auto provenanceInstance = core::detail::firrtlProvenanceEnabled()
                ? target.symbol() + "." + core::SemanticTree::qualifiedName(state.nodeInstancePath)
                : std::string{};
            std::vector<wolvrix::lib::core::SemanticId> semanticMap;
            if (source.semanticTree())
            {
                if (state.nodeInstancePath.empty())
                {
                    state.graphError(source, "Flatten instance path is empty during SemanticTree copy");
                    state.failed = true;
                    state.stack.erase(&source);
                    return false;
                }
                if (!target.semanticTree())
                {
                    const auto& context = *source.semanticTree();
                    target.getOrCreateSemanticTree(context.sourceUnit(), context.circuit(), target.symbol());
                }
                const auto semanticStarted = state.profile ? FlattenClock::now() : FlattenClock::time_point{};
                const auto nameBytesBefore = target.semanticTree()->nameBytes();
                const auto& sourceTree = *source.semanticTree();
                auto& targetTree = *target.semanticTree();
                auto* observer = target.semanticExchangeObserver();
                targetTree.flatten();
                auto [readNames, addedReadNames] = state.sourceReadAddressNames.try_emplace(&source);
                if (addedReadNames) readNames->second = readAddressNames(source);
                const auto& addresses = readNames->second;
                const auto instancePrefix = addresses.empty() ? std::string{} :
                    wolvrix::lib::core::SemanticTree::qualifiedName(state.nodeInstancePath) + '.';
                semanticMap.resize(sourceTree.nodeCapacity());
                const std::unordered_set<wolvrix::lib::core::SemanticId> placeholders(
                    instanceSemantics.begin(), instanceSemantics.end());
                std::unordered_set<uint32_t> portValues;
                for (const auto& port : state.inputPorts(source)) portValues.insert(port.value.index);
                for (const auto& port : state.outputPorts(source)) portValues.insert(port.value.index);
                for (const auto& port : state.inoutPorts(source))
                {
                    portValues.insert(port.in.index);
                    portValues.insert(port.out.index);
                    portValues.insert(port.oe.index);
                }
                for (const auto id : sourceTree.nodeIds())
                {
                    const auto address = addresses.find(id);
                    const auto name = address == addresses.end() ?
                        sourceTree.qualifiedName(id, state.nodeInstancePath) : instancePrefix + address->second;
                    const auto existing = targetTree.findNode(targetTree.root(), name);
                    if (!existing)
                    {
                        const auto copied = observer ? target.addSemanticNode({0, targetTree.root(), name, {}, {}}) :
                            targetTree.addNode(targetTree.root(), name);
                        semanticMap[id] = copied;
                        if (observer) observer->relocatedNode(source, id, copied, state.nodeInstancePath, false);
                        continue;
                    }
                    // Reuse only a known instance-port placeholder with an
                    // actual port relocation. Sharing an arbitrary value or
                    // display name does not merge distinct named endpoints.
                    if (!placeholders.contains(existing))
                        throw std::invalid_argument("Flatten semantic Node name collision: " + name);
                    const auto formal = portNodeMap.find(id);
                    if (!portNodeMap.empty() && (formal == portNodeMap.end() || formal->second != existing))
                        throw std::invalid_argument("Flatten semantic formal/actual Node correspondence differs: " + name);
                    if (sourceTree.anchors(id).empty() && targetTree.anchors(existing).empty() &&
                        formal != portNodeMap.end() && sourceTree.operations(id).empty())
                    {
                        semanticMap[id] = existing;
                        if (observer) observer->relocatedNode(source, id, existing, state.nodeInstancePath, true);
                        continue;
                    }
                    bool boundary = false;
                    const auto equivalentBoundary = [&](wolvrix::lib::core::ValueId left,
                                                        wolvrix::lib::core::ValueId right) {
                        if (left == right) return true;
                        for (const auto bridge : state.semanticBridges)
                        {
                            const auto inputs = target.opOperands(bridge);
                            const auto outputs = target.opResults(bridge);
                            if (inputs.size() == 1 && outputs.size() == 1 &&
                                ((inputs.front() == left && outputs.front() == right) ||
                                 (inputs.front() == right && outputs.front() == left))) return true;
                        }
                        return false;
                    };
                    for (const auto anchor : sourceTree.anchors(id))
                    {
                        if (!portValues.contains(anchor.index)) continue;
                        const wolvrix::lib::core::ValueId value{anchor.index, anchor.generation, source.id()};
                        const auto relocated = valueMap.get(value);
                        if (!relocated.valid()) continue;
                        for (const auto targetAnchor : targetTree.anchors(existing))
                        {
                            const wolvrix::lib::core::ValueId expected{
                                targetAnchor.index, targetAnchor.generation, target.id()};
                            boundary |= equivalentBoundary(relocated, expected);
                        }
                        const auto [first, last] = state.deferredAnchorValues.equal_range(existing);
                        for (auto prior = first; prior != last; ++prior)
                            boundary |= equivalentBoundary(relocated, prior->second);
                    }
                    if (!boundary)
                        throw std::invalid_argument("Flatten semantic placeholder has no port mapping: " + name);
                    semanticMap[id] = existing;
                    if (observer) observer->relocatedNode(source, id, existing, state.nodeInstancePath, true);
                }
                if (state.profile)
                {
                    state.metrics.semanticCopy += FlattenClock::now() - semanticStarted;
                    state.metrics.semanticNodesCopied += source.semanticTree()->size();
                    state.metrics.semanticNameBytesCopied += target.semanticTree()->nameBytes() - nameBytesBefore;
                }
            }
            const auto &hierScopeOps = [&]() -> const slang::flat_hash_set<uint32_t, std::hash<uint32_t>> & {
                auto [it, inserted] = state.hierScopeOps.try_emplace(&source);
                if (inserted)
                {
                    for (const auto opId : source.operations())
                    {
                        const auto kind = source.opKind(opId);
                        if ((kind == ::wolvrix::lib::dialect::grh::op::systemTask ||
                             kind == ::wolvrix::lib::dialect::grh::op::systemFunction) &&
                            ::wolvrix::lib::dialect::grh::operationMayUseHierScope(source, opId))
                        {
                            it->second.insert(opId.index);
                        }
                    }
                }
                return it->second;
            }();
            const auto plannedInstance = valueMap.plannedInstance;
            const auto enterEvent = state.plan.consume(GlobalInlinePlan::EventKind::EnterValues, plannedInstance);
            if (state.plan.enabled)
            {
                auto &instance = state.plan.instances[plannedInstance];
                instance.prefix = prefix;
                if (!hierScopeOps.empty()) instance.hierScope = state.hierScopePrefix;
                instance.provenanceInstance = provenanceInstance;
                if (!source.metadata("firrtl.sourceUnit")) instance.externalProvenance = state.externalProvenance;
            }
            ++state.metrics.sourceCalls;
            const auto sourceGraphId = source.id();
            const uint64_t sourceKey = (static_cast<uint64_t>(sourceGraphId.index) << 32) |
                sourceGraphId.generation;
            auto& srcLocImport = state.srcLocImports[sourceKey];
            auto& blockImport = state.blockImports[sourceKey];
            target.prepareBlockImport(source, blockImport, srcLocImport);

            const auto remapSemantics = [&](std::span<const wolvrix::lib::core::SemanticId> sourceIds,
                                            slang::SmallVector<wolvrix::lib::core::SemanticId, 4>& targetIds) {
                targetIds.clear();
                for (const auto sourceId : sourceIds)
                {
                    if (sourceId >= semanticMap.size() || !semanticMap[sourceId])
                        throw std::invalid_argument("Flatten encountered an invalid source SemanticId");
                    const auto targetId = semanticMap[sourceId];
                    if (!target.semanticTree()->contains(targetId))
                        throw std::invalid_argument("Flatten SemanticId relocation left the copied tree");
                    targetIds.push_back(targetId);
                }
            };
            slang::SmallVector<wolvrix::lib::core::SemanticId, 4> mappedSemantics;
            std::unordered_map<uint32_t, wolvrix::lib::core::OperationId> boundaryUsers;
            for (const auto& use : source.semanticBoundaryUses())
                if (use.source && use.target && use.user) boundaryUsers.try_emplace(use.user.index);
            const auto relocateSemanticPortAttributes = [&](wolvrix::lib::core::OperationId sourceOp,
                                                            wolvrix::lib::core::OperationId targetOp) {
                if (!source.semanticTree() || source.opKind(sourceOp) != ::wolvrix::lib::dialect::grh::op::blackbox)
                    return;
                for (const auto attr : source.opAttrRange(sourceOp))
                {
                    if (attr.key() != "semanticPortNodes") continue;
                    const auto sourceNodes = attr.value().get<std::vector<int64_t>>();
                    if (!sourceNodes) throw std::invalid_argument("Flatten semantic blackbox ports are not Node IDs");
                    std::vector<int64_t> mapped;
                    mapped.reserve(sourceNodes->size());
                    for (const auto id : *sourceNodes)
                    {
                        if (id <= 0 || static_cast<uint64_t>(id) >= semanticMap.size() || !semanticMap[id])
                            throw std::invalid_argument("Flatten semantic blackbox port has no Node relocation");
                        mapped.push_back(semanticMap[id]);
                    }
                    state.semanticPortAttributes.emplace_back(targetOp, std::move(mapped));
                }
            };
            const auto copyOperationSemantics = [&](wolvrix::lib::core::OperationId sourceOp,
                                                    wolvrix::lib::core::OperationId targetOp) {
                if (const auto found = boundaryUsers.find(sourceOp.index); found != boundaryUsers.end())
                    found->second = targetOp;
                relocateSemanticPortAttributes(sourceOp, targetOp);
                const auto sourceIds = source.opSemanticIds(sourceOp);
                if (sourceIds.empty()) return;
                ++state.metrics.annotatedOperations;
                remapSemantics(sourceIds, mappedSemantics);
                target.setOpSemanticIds(targetOp,
                    std::span<const wolvrix::lib::core::SemanticId>(mappedSemantics.data(), mappedSemantics.size()));
            };

            std::unordered_set<uint32_t> declaredSet;
            declaredSet.reserve(source.declaredSymbols().size());
            for (const auto sym : source.declaredSymbols())
            {
                if (sym.valid())
                {
                    declaredSet.insert(sym.value);
                }
            }
            auto isDeclared = [&](wolvrix::lib::core::SymbolId sym) -> bool {
                return sym.valid() && declaredSet.find(sym.value) != declaredSet.end();
            };
            // Declared symbols are always preserved under their hierarchical
            // name and re-registered as declared, independent of
            // HierFlattenOptions::symProtect (the mode now only gates
            // parent-side port renaming, see renamePorts).
            auto shouldProtectValue = [&](wolvrix::lib::core::SymbolId symbol) -> bool {
                return isDeclared(symbol);
            };
            auto shouldProtectOp = [&](wolvrix::lib::core::SymbolId symbol) -> bool {
                return isDeclared(symbol);
            };

            // The caller no longer needs its completed port map. Reuse its
            // dense storage rather than rescanning the source and allocating,
            // clearing, then seeding a second vector for every instance.
            if (valueMap.graph != source.id())
            {
                throw std::invalid_argument("Flatten port mapping source graph mismatch");
            }
            auto requireMappedPort = [&](wolvrix::lib::core::ValueId valueId, std::string_view role) -> bool {
                if (!valueMap.contains(valueId))
                {
                    state.graphError(source, "Flatten missing mapping for port value (" + std::string(role) + ")");
                    return false;
                }
                return true;
            };
            for (const auto &port : state.inputPorts(source))
            {
                if (!requireMappedPort(port.value, "input"))
                {
                    state.failed = true;
                    state.stack.erase(&source);
                    return false;
                }
            }
            for (const auto &port : state.outputPorts(source))
            {
                if (!requireMappedPort(port.value, "output"))
                {
                    state.failed = true;
                    state.stack.erase(&source);
                    return false;
                }
            }
            for (const auto &port : state.inoutPorts(source))
            {
                if (!requireMappedPort(port.in, "inout.in") ||
                    !requireMappedPort(port.out, "inout.out") ||
                    !requireMappedPort(port.oe, "inout.oe"))
                {
                    state.failed = true;
                    state.stack.erase(&source);
                    return false;
                }
            }

            // Only generate-group propagation consumes value names. Most
            // FIRRTL definitions have no groups, so avoid retaining a second
            // pair of long strings for every cloned intermediate value.
            const bool trackValueRename = !source.generateGroups().empty();
            SymbolRenameMap valueRename;
            const auto valuesStarted = state.profile ? FlattenClock::now() : FlattenClock::time_point{};
            state.metrics.valuesVisited += source.values().size();
            std::vector<wolvrix::lib::core::ValueId> sourceValues;
            std::vector<wolvrix::lib::core::ValueId> semanticPorts;
            std::vector<wolvrix::lib::core::SymbolId> valueSymbols;
            sourceValues.reserve(source.values().size());
            valueSymbols.reserve(source.values().size());
            for (const auto valueId : source.values())
            {
                if (!valueId.valid())
                {
                    continue;
                }
                if (valueMap.contains(valueId))
                {
                    semanticPorts.push_back(valueId);
                    continue;
                }
                const wolvrix::lib::core::SymbolId sourceSym = source.valueSymbol(valueId);
                const std::string_view sourceName = source.symbolText(sourceSym);
                wolvrix::lib::core::SymbolId newSym = wolvrix::lib::core::SymbolId::invalid();
                if (shouldProtectValue(sourceSym))
                {
                    if (!sourceName.empty())
                    {
                        const std::string hierName = makeHierName(prefix, sourceName);
                        newSym = internUniqueSymbol(target, hierName);
                        target.addDeclaredSymbol(newSym);
                    }
                }
                // Unprotected values are implementation temporaries.  Keep
                // their source identity only in the dense relocation map;
                // names are materialized at a downstream boundary if needed.
                sourceValues.push_back(valueId);
                valueSymbols.push_back(newSym);
                if (trackValueRename && !sourceName.empty())
                {
                    valueRename.emplace(sourceSym.value, newSym);
                }
            }
            std::vector<wolvrix::lib::core::ValueId> newValues(sourceValues.size());
            const bool retainColumns = state.plan.enabled && state.plan.definitionUses.at(&source) == 1;
            target.appendValueBlock(source, sourceValues, valueSymbols, newValues, srcLocImport,
                state.plan.enabled ? 1 : state.numThreads, retainColumns, &state.blockScratch);
            target.remapValueBlockSemantics(source, sourceValues, newValues, semanticMap);
            if (state.plan.enabled)
            {
                auto &event = state.plan.events[enterEvent];
                event.count = newValues.size();
                if (!newValues.empty()) event.firstValue = newValues.front();
            }
            for (std::size_t index = 0; index < sourceValues.size(); ++index)
                valueMap.set(sourceValues[index], newValues[index]);
            for (const auto sourceValue : semanticPorts)
            {
                const auto sourceIds = source.valueSemanticIds(sourceValue);
                if (sourceIds.empty()) continue;
                remapSemantics(sourceIds, mappedSemantics);
                const auto valueNode = valueMap.node(sourceValue);
                const auto value = valueMap.get(sourceValue);
                if (valueNode == GlobalPortUnionFind::invalid && !value.valid())
                    throw std::logic_error("Flatten semantic anchor has no value relocation");
                state.semanticAnchors.push_back({
                    {mappedSemantics.begin(), mappedSemantics.end()}, value, valueNode});
                for (const auto id : mappedSemantics) state.deferredAnchorValues.emplace(id, value);
            }
            state.metrics.valuesCloned += sourceValues.size();
            state.changed |= !sourceValues.empty();
            if (state.profile)
            {
                state.metrics.values += FlattenClock::now() - valuesStarted;
            }

            // The name map serves only string-valued symbol references and
            // generate groups. Discover that set before cloning so forward
            // references still enter pendingAttrs and resolve exactly as before.
            // Use source SymbolIds for the filter; unbound/unknown names remain
            // unresolved and retain the existing pending-reference diagnostic.
            const auto symbolsStarted = state.profile ? FlattenClock::now() : FlattenClock::time_point{};
            const auto &neededOpSymbols = [&]() -> const std::unordered_set<uint32_t> & {
                // Definitions stay unchanged until this pass commits. Cache
                // reference discovery once per definition; the state is fresh
                // on every run, including when retained sources were edited.
                auto [it, inserted] = state.neededOpSymbols.try_emplace(&source);
                if (inserted)
                {
                    it->second = collectNeededOpSymbols(source);
                }
                return it->second;
            }();
            if (state.profile)
            {
                state.metrics.symbols += FlattenClock::now() - symbolsStarted;
            }

            SymbolRenameMap opRename;
            opRename.reserve(neededOpSymbols.size());
            std::vector<PendingAttr> pendingAttrs;

            auto rewriteAttr = [&](wolvrix::lib::core::OperationId newOp,
                                   std::string_view key,
                                   wolvrix::lib::core::AttrValueView value) {
                if (const auto strValue = value.get<std::string>();
                    strValue && isOpSymbolReferenceAttr(key))
                {
                    const auto sourceSymbol = source.lookupSymbol(*strValue);
                    auto it = opRename.find(sourceSymbol.value);
                    if (it != opRename.end())
                    {
                        target.setAttr(newOp, key, std::string(target.symbolText(it->second)));
                        return;
                    }
                    pendingAttrs.push_back(PendingAttr{newOp, std::string(key), std::string(*strValue), sourceSymbol});
                }
                target.setAttrView(newOp, key, value);
            };

            const auto planOperationSymbol = [&](wolvrix::lib::core::OperationId opId) {
                const auto sourceSym = source.operationSymbol(opId);
                const auto sourceName = source.symbolText(sourceSym);
                const auto kind = source.opKind(opId);
                const bool stateOrExternal =
                    kind == ::wolvrix::lib::dialect::grh::op::registerDecl ||
                    kind == ::wolvrix::lib::dialect::grh::op::latch ||
                    kind == ::wolvrix::lib::dialect::grh::op::systemTask ||
                    kind == ::wolvrix::lib::dialect::grh::op::systemFunction ||
                    kind == ::wolvrix::lib::dialect::grh::op::blackbox ||
                    neededOpSymbols.contains(sourceSym.value);
                auto symbol = wolvrix::lib::core::SymbolId::invalid();
                if ((shouldProtectOp(sourceSym) || stateOrExternal) && !sourceName.empty())
                {
                    symbol = internUniqueSymbol(target, makeHierName(prefix, sourceName));
                    if (shouldProtectOp(sourceSym)) target.addDeclaredSymbol(symbol);
                }
                return symbol;
            };

            const auto operationsStarted = state.profile ? FlattenClock::now() : FlattenClock::time_point{};
            state.metrics.operationsVisited += source.operations().size();
            const auto fallbackRuns = state.plan.enabled ? std::vector<OperationRun>{} : planOperationRuns(source);
            const auto &runs = state.plan.enabled ? state.plan.instances[plannedInstance].runs : fallbackRuns;
            for (std::size_t plannedRun = 0; plannedRun < runs.size(); ++plannedRun)
            {
                if (state.failed) break;
                const auto &run = runs[plannedRun];
                const auto runEvent = state.plan.consume(run.boundary ? GlobalInlinePlan::EventKind::Boundary :
                    GlobalInlinePlan::EventKind::OpRun, plannedInstance, plannedRun);
                std::vector<wolvrix::lib::core::OperationId> runOutput;
                std::vector<wolvrix::lib::core::SymbolId> runSymbols;
                std::vector<uint32_t> operandOffsets{0}, resultOffsets{0};
                std::vector<wolvrix::lib::core::ValueId> operands, results;
                std::vector<std::size_t> operandNodes;
                bool bulk = !run.boundary;
                slang::flat_hash_set<uint32_t, std::hash<uint32_t>> definitions;
                if (bulk)
                {
                    // Validate the whole ordinary interior before committing
                    // it. Invalid inputs retain the old operation-at-a-time
                    // route and its exact first-error diagnostic.
                    for (const auto sourceOp : run.operations)
                    {
                        for (const auto value : source.opOperands(sourceOp))
                        {
                            if (state.plan.enabled)
                            {
                                const auto node = valueMap.node(value);
                                bulk &= node != GlobalPortUnionFind::invalid;
                                operandNodes.push_back(node);
                            }
                            else
                            {
                                const auto mapped = valueMap.get(value);
                                bulk &= mapped.valid();
                                operands.push_back(mapped);
                            }
                        }
                        operandOffsets.push_back(static_cast<uint32_t>(state.plan.enabled ? operandNodes.size() : operands.size()));
                        for (const auto value : source.opResults(sourceOp))
                        {
                            const auto mapped = valueMap.get(value);
                            if (!mapped.valid() || target.valueDef(mapped).valid() ||
                                !definitions.insert(mapped.index).second)
                                bulk = false;
                            results.push_back(mapped);
                        }
                        resultOffsets.push_back(static_cast<uint32_t>(results.size()));
                    }
                }
                if (bulk)
                {
                    runSymbols.reserve(run.operations.size());
                    for (const auto sourceOp : run.operations) runSymbols.push_back(planOperationSymbol(sourceOp));
                    runOutput.resize(run.operations.size());
                    target.appendOperationBlock(source, run.operations, runSymbols, runOutput, srcLocImport,
                        state.plan.enabled ? 1 : state.numThreads, retainColumns, &state.blockScratch);
                    if (source.semanticTree())
                    {
                        state.metrics.annotatedOperations += target.remapOperationBlockSemantics(
                            source, run.operations, runOutput, semanticMap);
                        for (std::size_t i = 0; i < run.operations.size(); ++i)
                            relocateSemanticPortAttributes(run.operations[i], runOutput[i]);
                    }
                    if (state.plan.enabled)
                    {
                        auto &event = state.plan.events[runEvent];
                        event.count = runOutput.size();
                        if (!runOutput.empty()) event.firstOperation = runOutput.front();
                        target.setOperationBlockResults(runOutput, resultOffsets, results);
                        state.plan.operands.push_back({&source, run.operations, plannedInstance, runOutput,
                            std::move(operandOffsets), std::move(operandNodes)});
                    }
                    else
                    {
                        target.setOperationBlockEdges(runOutput, operandOffsets, operands, resultOffsets, results);
                    }
                    if (!state.plan.enabled)
                        target.appendOperationBlockAttributes(source, run.operations, runOutput, blockImport);
                }
                for (std::size_t runIndex = 0; runIndex < run.operations.size(); ++runIndex)
                {
                    const auto opId = run.operations[runIndex];
                    if (!opId.valid())
                    {
                        continue;
                    }
                    const wolvrix::lib::core::OperationKind kind = source.opKind(opId);
                    if (kind == ::wolvrix::lib::dialect::grh::op::instance)
                    {
                        ++state.metrics.instanceCalls;
                        ++state.metrics.instanceOperations;
                        InstanceInfo info = buildInstanceInfo(source, opId);
                        for (auto& semantic : info.semantics)
                        {
                            if (semantic >= semanticMap.size() || !semanticMap[semantic])
                                throw std::invalid_argument("Flatten encountered an invalid instance SemanticId");
                            semantic = semanticMap[semantic];
                        }
                        for (auto& semantic : info.semanticPortNodes)
                        {
                            if (semantic >= semanticMap.size() || !semanticMap[semantic])
                                throw std::invalid_argument("Flatten semantic actual port has no Node relocation");
                            semantic = semanticMap[semantic];
                        }
                        if (state.profile)
                        {
                            const auto started = FlattenClock::now();
                            if (!inlineInstanceInfo(source, info, valueMap, target, prefix, state))
                            {
                                state.failed = true;
                                break;
                            }
                            state.metrics.recursiveInstances += FlattenClock::now() - started;
                        }
                        else if (!inlineInstanceInfo(source, info, valueMap, target, prefix, state))
                        {
                            state.failed = true;
                            break;
                        }
                        state.changed = true;
                        continue;
                    }

                    if (kind == ::wolvrix::lib::dialect::grh::op::dpicImport)
                    {
                        const wolvrix::lib::core::Operation op = source.getOperation(opId);
                        const std::string opName = std::string(op.symbolText());
                        if (opName.empty())
                        {
                            state.opError(source, op, "grh.dpicImport missing symbol");
                            state.failed = true;
                            break;
                        }
                        const wolvrix::lib::core::OperationId existing = target.findOperation(opName);
                        if (existing.valid())
                        {
                            const wolvrix::lib::core::Operation existingOp = target.getOperation(existing);
                            if (existingOp.kind() != ::wolvrix::lib::dialect::grh::op::dpicImport)
                            {
                                state.opError(source, op,
                                              "grh.dpicImport symbol conflicts with existing operation");
                                state.failed = true;
                                break;
                            }
                            if (!dpiAttrsEqual(op, existingOp))
                            {
                                state.opError(source, op,
                                              "grh.dpicImport attributes conflict for symbol " + opName);
                                state.failed = true;
                                break;
                            }
                            const auto previous = target.opSemanticIds(existing);
                            std::vector<wolvrix::lib::core::SemanticId> merged(previous.begin(), previous.end());
                            remapSemantics(source.opSemanticIds(opId), mappedSemantics);
                            merged.insert(merged.end(), mappedSemantics.begin(), mappedSemantics.end());
                            if (!merged.empty()) target.setOpSemanticIds(existing, merged);
                            if (!provenanceInstance.empty())
                                core::detail::mergeFirrtlProvenance(target, existing, source, opId,
                                                                   provenanceInstance);
                            if (!state.externalProvenance.sources.empty())
                                core::detail::addFirrtlProvenance(target, existing, state.externalProvenance, true);
                            if (const auto found = boundaryUsers.find(opId.index); found != boundaryUsers.end())
                                found->second = existing;
                            if (neededOpSymbols.contains(op.symbol().value))
                            {
                                opRename.emplace(op.symbol().value, existingOp.symbol());
                            }
                            continue;
                        }
                        if (target.findValue(opName).valid())
                        {
                            state.opError(source, op,
                                          "grh.dpicImport symbol conflicts with existing value");
                            state.failed = true;
                            break;
                        }
                        wolvrix::lib::core::SymbolId sym = target.internSymbol(opName);
                        if (!sym.valid())
                        {
                            state.opError(source, op,
                                          "grh.dpicImport symbol collision during flatten");
                            state.failed = true;
                            break;
                        }
                        wolvrix::lib::core::OperationId newOp =
                            target.createOperation(::wolvrix::lib::dialect::grh::op::dpicImport, sym);
                        state.plan.boundaryOperation(newOp);
                        ++state.metrics.operationsCloned;
                        copyOperationSemantics(opId, newOp);
                        target.reserveOpAttrCapacity(newOp, op.attrs().size());
                        target.copyOpSrcLoc(newOp, source, opId, srcLocImport);
                        if (!provenanceInstance.empty())
                            core::detail::setFirrtlInstance(target, newOp, source.symbol(), provenanceInstance);
                        if (!state.externalProvenance.sources.empty())
                            core::detail::addFirrtlProvenance(target, newOp, state.externalProvenance, true);
                        for (const auto &attr : op.attrs())
                        {
                            if (wolvrix::lib::ingest::node::isAttribute(attr.key) ||
                                attr.key == core::detail::kOriginModulesKey) continue;
                            target.setAttr(newOp, attr.key, attr.value);
                        }
                        if (neededOpSymbols.contains(op.symbol().value))
                        {
                            opRename.emplace(op.symbol().value, sym);
                        }
                        state.changed = true;
                        continue;
                    }

                    const wolvrix::lib::core::SymbolId sourceSym = source.operationSymbol(opId);
                    const std::string_view sourceName = source.symbolText(sourceSym);
                    const auto newSym = bulk ? runSymbols[runIndex] : planOperationSymbol(opId);

                    if (neededOpSymbols.contains(sourceSym.value) && !sourceName.empty())
                    {
                        const std::string_view newOpName = target.symbolText(newSym);
                        if (!newOpName.empty())
                        {
                            opRename.emplace(sourceSym.value, newSym);
                        }
                    }

                    wolvrix::lib::core::OperationId newOp = bulk ? runOutput[runIndex] :
                        (newSym.valid() ? target.createOperation(kind, newSym) :
                                          target.createTemporaryOperation(kind));
                    if (const auto found = boundaryUsers.find(opId.index); found != boundaryUsers.end())
                        found->second = newOp;
                    ++state.metrics.operationsCloned;
                    if (!bulk) copyOperationSemantics(opId, newOp);
                    const auto sourceAttrs = source.opAttrRange(opId);
                    if (bulk && state.plan.enabled)
                    {
                        // Metadata payload records are filled as one global
                        // batch after every event has published its ID range.
                        // Resolve references at InstanceExit to retain the
                        // original diagnostic boundary and symbol precedence.
                        for (const auto attr : sourceAttrs)
                        {
                            if (!isOpSymbolReferenceAttr(attr.key())) continue;
                            if (const auto text = attr.value().get<std::string>())
                                pendingAttrs.push_back({newOp, std::string(attr.key()), std::string(*text),
                                    source.lookupSymbol(*text), true});
                        }
                        state.changed = true;
                        continue;
                    }
                    if (!bulk)
                    {
                        target.reserveOpOperandCapacity(newOp, source.opOperands(opId).size());
                        target.reserveOpResultCapacity(newOp, source.opResults(opId).size());
                    }
                    target.reserveOpAttrCapacity(newOp, sourceAttrs.size());
                    if (!bulk) target.copyOpSrcLoc(newOp, source, opId, srcLocImport);

                    for (const auto &attr : sourceAttrs)
                    {
                        if (wolvrix::lib::ingest::node::isAttribute(attr.key()) ||
                            attr.key() == core::detail::kOriginModulesKey)
                        {
                            if (bulk) target.eraseAttr(newOp, attr.key());
                            continue;
                        }
                        if (!bulk || isOpSymbolReferenceAttr(attr.key()))
                            rewriteAttr(newOp, attr.key(), attr.value());
                    }
                    if (!state.hierScopePrefix.empty() && hierScopeOps.contains(opId.index))
                    {
                        const auto existing = getAttrStringBorrowed(sourceAttrs, dialect::grh::kHierScope);
                        target.setAttr(newOp, dialect::grh::kHierScope,
                                       dialect::grh::composeHierScope(state.hierScopePrefix,
                                                                      existing.value_or(std::string_view{})));
                    }
                    if (!provenanceInstance.empty()) {
                        core::detail::setFirrtlInstance(target, newOp, source.symbol(), provenanceInstance);
                        if (sourceAttrs.find(core::detail::firrtlProvenanceKey))
                            core::detail::relocateFirrtlInstance(target, newOp, source.symbol(), provenanceInstance);
                        if (!state.externalProvenance.sources.empty() && !source.metadata("firrtl.sourceUnit"))
                            core::detail::addFirrtlProvenance(target, newOp, state.externalProvenance, true);
                    }

                    if (!bulk)
                    {
                        for (const auto operand : source.opOperands(opId))
                        {
                            const auto mapped = valueMap.get(operand);
                            if (!mapped.valid())
                            {
                                state.opError(source, source.getOperation(opId), "Flatten missing operand mapping");
                                state.failed = true;
                                break;
                            }
                            target.addOperand(newOp, mapped);
                        }
                        if (state.failed)
                        {
                            break;
                        }
                        for (const auto result : source.opResults(opId))
                        {
                            const auto mapped = valueMap.get(result);
                            if (!mapped.valid())
                            {
                                state.opError(source, source.getOperation(opId), "Flatten missing result mapping");
                                state.failed = true;
                                break;
                            }
                            if (!addResultChecked(state, target, newOp, mapped, source, opId, result, prefix))
                            {
                                state.failed = true;
                                break;
                            }
                        }
                        if (state.failed)
                        {
                            break;
                        }
                    }
                    state.changed = true;
                }
            }
            if (state.profile)
            {
                state.metrics.operations += FlattenClock::now() - operationsStarted;
            }
            state.metrics.pendingAttributes += pendingAttrs.size();

            if (!state.failed && !pendingAttrs.empty())
            {
                for (const auto &pending : pendingAttrs)
                {
                    auto it = opRename.find(pending.sourceSymbol.value);
                    if (it == opRename.end())
                    {
                        state.graphError(source, "Flatten unresolved symbol reference: " + pending.oldValue);
                        state.failed = true;
                        break;
                    }
                    if (!pending.deferred)
                        target.setAttr(pending.op, pending.key, std::string(target.symbolText(it->second)));
                }
            }

            if (!state.failed && !source.generateGroups().empty())
            {
                ++state.metrics.generateGroups;
                if (state.profile)
                {
                    const auto started = FlattenClock::now();
                    propagateGenerateGroups(source, target, prefix, valueRename, opRename, state);
                    state.metrics.groups += FlattenClock::now() - started;
                }
                else
                {
                    propagateGenerateGroups(source, target, prefix, valueRename, opRename, state);
                }
            }
            if (state.plan.enabled) state.plan.instances[plannedInstance].opRename = std::move(opRename);

            if (!state.failed) for (auto use : source.semanticBoundaryUses())
            {
                if (!use.source || !use.target) continue;
                if (use.source >= semanticMap.size() || use.target >= semanticMap.size() ||
                    !semanticMap[use.source] || !semanticMap[use.target])
                    throw std::logic_error("Flatten semantic boundary has no Node relocation");
                use.source = semanticMap[use.source];
                use.target = semanticMap[use.target];
                auto valueNode = GlobalPortUnionFind::invalid;
                if (use.value)
                {
                    valueNode = valueMap.node(use.value);
                    use.value = valueMap.get(use.value);
                }
                if (use.user)
                {
                    const auto found = boundaryUsers.find(use.user.index);
                    use.user = found == boundaryUsers.end() ? wolvrix::lib::core::OperationId{} : found->second;
                    if (!use.user) use.operandIndex = std::numeric_limits<uint32_t>::max();
                }
                state.semanticBoundaries.push_back({std::move(use), valueNode});
            }

            state.stack.erase(&source);
            if (!state.failed) state.plan.consume(GlobalInlinePlan::EventKind::Exit, plannedInstance);
            return !state.failed;
        }

        void commitGlobalMetadata(InlineState &state, wolvrix::lib::core::Graph &target)
        {
            if (state.plan.operands.empty() || state.plan.metadataStarted) return;
            state.plan.metadataStarted = true;
            std::vector<wolvrix::lib::core::Graph::OperationBlockImport> imports;
            imports.reserve(state.plan.operands.size());
            for (const auto &block : state.plan.operands)
            {
                const auto id = block.source->id();
                const uint64_t key = (static_cast<uint64_t>(id.index) << 32) | id.generation;
                imports.push_back({block.source, block.sourceOps, block.operations, &state.blockImports.at(key)});
            }
            target.appendOperationBlocksAttributes(imports, *state.executor);
            // Pool allocation/publication has joined. Symbol references now
            // observe the final symbol map and result positions.
            for (const auto &block : state.plan.operands)
            {
                auto &instance = state.plan.instances[block.instance];
                const auto scopeIt = state.hierScopeOps.find(block.source);
                const auto *scopeOps =
                    (scopeIt == state.hierScopeOps.end() || scopeIt->second.empty()) ? nullptr : &scopeIt->second;
                const bool applyScope = scopeOps && !instance.hierScope.empty();
                for (std::size_t i = 0; i < block.operations.size(); ++i)
                {
                    const auto sourceOp = block.sourceOps[i];
                    const auto targetOp = block.operations[i];
                    if (applyScope && scopeOps->contains(sourceOp.index))
                    {
                        const auto existing = getAttrStringBorrowed(block.source->opAttrRange(sourceOp),
                                                                    dialect::grh::kHierScope);
                        target.setAttr(targetOp, dialect::grh::kHierScope,
                                       dialect::grh::composeHierScope(instance.hierScope,
                                                                      existing.value_or(std::string_view{})));
                    }
                    if (!instance.provenanceInstance.empty()) {
                        core::detail::setFirrtlInstance(target, targetOp, block.source->symbol(),
                                                       instance.provenanceInstance);
                        if (block.source->opAttrRange(sourceOp).find(core::detail::firrtlProvenanceKey))
                            core::detail::relocateFirrtlInstance(target, targetOp, block.source->symbol(),
                                                                instance.provenanceInstance);
                        if (!instance.externalProvenance.sources.empty())
                            core::detail::addFirrtlProvenance(target, targetOp, instance.externalProvenance, true);
                    }
                    for (const auto attr : block.source->opAttrRange(sourceOp))
                    {
                        if (wolvrix::lib::ingest::node::isAttribute(attr.key()) ||
                            attr.key() == core::detail::kOriginModulesKey)
                        {
                            target.eraseAttr(targetOp, attr.key());
                            continue;
                        }
                        if (!isOpSymbolReferenceAttr(attr.key())) continue;
                        if (const auto text = attr.value().get<std::string>())
                        {
                            const auto sourceSymbol = block.source->lookupSymbol(*text);
                            const auto found = instance.opRename.find(sourceSymbol.value);
                            if (found != instance.opRename.end())
                                target.setAttr(targetOp, attr.key(), std::string(target.symbolText(found->second)));
                        }
                    }
                }
            }
        }

        void commitSemanticAnchors(InlineState& state, wolvrix::lib::core::Graph& target)
        {
            for (auto& [operation, nodes] : state.semanticPortAttributes)
                target.setAttr(operation, "semanticPortNodes", std::move(nodes));
            state.semanticPortAttributes.clear();
            if (state.plan.enabled) state.plan.ports.compress();
            for (auto& pending : state.semanticAnchors)
            {
                if (pending.valueNode != GlobalPortUnionFind::invalid)
                    pending.value = state.plan.ports.get(pending.valueNode);
                if (!pending.value.valid())
                    throw std::logic_error("Flatten semantic anchor representative is missing");
            }
            // A top clock may anchor thousands of independent instance Nodes.
            // Publish their union once, rather than copying a growing reverse
            // list at every instance boundary.
            auto& anchors = state.semanticAnchors;
            std::sort(anchors.begin(), anchors.end(), [](const auto& left, const auto& right) {
                return left.value.index < right.value.index;
            });
            for (std::size_t begin = 0; begin < anchors.size();)
            {
                std::size_t end = begin + 1;
                while (end < anchors.size() && anchors[end].value == anchors[begin].value) ++end;
                const auto value = anchors[begin].value;
                const auto existing = target.valueSemanticIds(value);
                std::vector<wolvrix::lib::core::SemanticId> merged(existing.begin(), existing.end());
                for (std::size_t row = begin; row < end; ++row)
                    merged.insert(merged.end(), anchors[row].nodes.begin(), anchors[row].nodes.end());
                std::sort(merged.begin(), merged.end());
                merged.erase(std::unique(merged.begin(), merged.end()), merged.end());
                target.setValueSemanticIds(value, merged);
                begin = end;
            }
            state.semanticAnchors.clear();
            state.deferredAnchorValues.clear();
            for (const auto operation : state.semanticBridges)
            {
                std::vector<wolvrix::lib::core::SemanticId> members;
                const auto collect = [&](auto values) {
                    for (const auto value : values)
                        for (const auto id : target.valueSemanticIds(value))
                            if (std::find(members.begin(), members.end(), id) == members.end())
                                members.push_back(id);
                };
                collect(target.opResults(operation));
                if (members.empty()) collect(target.opOperands(operation));
                if (!members.empty()) target.setOpSemanticIds(operation, members);
            }
            state.semanticBridges.clear();
            target.reserveSemanticBoundaryUses(target.semanticBoundaryUses().size() + state.semanticBoundaries.size());
            for (auto& pending : state.semanticBoundaries)
            {
                if (pending.valueNode != GlobalPortUnionFind::invalid)
                    pending.use.value = state.plan.ports.get(pending.valueNode);
                target.addSemanticBoundaryUse(std::move(pending.use));
            }
            state.semanticBoundaries.clear();
        }

        void consumeSingleUseTopology(InlineState &state, wolvrix::lib::core::Graph &target)
        {
            if (!state.plan.enabled || state.failed) return;
            std::unordered_set<const wolvrix::lib::core::Graph *> retained;
            for (const auto op : target.operations())
            {
                if (target.opKind(op) != ::wolvrix::lib::dialect::grh::op::blackbox) continue;
                const auto module = getAttrStringBorrowed(target.opAttrRange(op), "moduleName");
                if (const auto *source = module ? state.design.findGraph(*module) : nullptr)
                    retained.insert(source);
            }
            struct Consumption
            {
                wolvrix::lib::core::Graph *source;
                std::vector<wolvrix::lib::core::Graph::TopologyBlock> topology;
                std::vector<wolvrix::lib::core::ValueId> values;
                std::vector<std::size_t> blocks;
            };
            std::vector<Consumption> jobs;
            std::unordered_map<const wolvrix::lib::core::Graph *, std::size_t> bySource;
            // Prepare every source-derived span and mapping before consuming
            // any graph. After this loop, only the target and saved integers
            // are consulted.
            for (std::size_t index = 0; index < state.plan.operands.size(); ++index)
            {
                const auto &block = state.plan.operands[index];
                if (state.plan.definitionUses.at(block.source) != 1 || retained.contains(block.source)) continue;
                const auto [found, inserted] = bySource.try_emplace(block.source, jobs.size());
                if (inserted)
                {
                    const auto &instance = state.plan.instances[block.instance];
                    auto *source = state.design.findGraph(block.source->symbol());
                    if (!source || source == &target)
                        throw std::logic_error("Flatten consuming topology requires an owned child graph");
                    Consumption job{source, {}, {}, {}};
                    std::size_t count = 1;
                    for (const auto value : source->values())
                        count = std::max(count, static_cast<std::size_t>(value.index) + 1);
                    job.values.resize(count);
                    for (const auto value : source->values())
                        job.values[value.index] = state.plan.ports.get(instance.nodeBase + value.index);
                    jobs.push_back(std::move(job));
                }
                auto &job = jobs[found->second];
                job.topology.push_back({block.sourceOps, block.operations});
                job.blocks.push_back(index);
            }
            for (auto &job : jobs)
            {
                target.consumeBlockTopology(*job.source, job.topology, job.values);
                // The API deleted job.source. Do not dereference any source
                // pointer/span saved in completed plan or import contexts.
                for (const auto block : job.blocks) state.plan.operands[block].consumed = true;
            }
        }

        void publishExternalInstanceBindings(InlineState& state, wolvrix::lib::core::Graph& target)
        {
            auto& bindings = state.externalInstances;
            if (bindings.paths.empty()) return;
            const auto publish = [&](std::string_view key, auto& values) {
                using Values = std::decay_t<decltype(values)>;
                if (const auto previous = target.metadata(key))
                {
                    if (const auto old = std::get_if<Values>(&*previous))
                    {
                        Values joined = *old;
                        joined.insert(joined.end(), values.begin(), values.end());
                        target.setMetadata(key, std::move(joined));
                        return;
                    }
                    throw std::invalid_argument("Flatten external-instance metadata has an invalid type");
                }
                target.setMetadata(key, std::move(values));
            };
            const auto publishOffsets = [&](std::string_view key, std::vector<int64_t>& values) {
                if (const auto previous = target.metadata(key))
                {
                    if (const auto old = std::get_if<std::vector<int64_t>>(&*previous); old && !old->empty())
                    {
                        std::vector<int64_t> joined = *old;
                        for (std::size_t i = 1; i < values.size(); ++i) joined.push_back(old->back() + values[i]);
                        target.setMetadata(key, std::move(joined));
                        return;
                    }
                    throw std::invalid_argument("Flatten external-instance offsets have an invalid type");
                }
                target.setMetadata(key, std::move(values));
            };
            publish("firrtl.externalInstancePaths", bindings.paths);
            publish("firrtl.externalInstanceModules", bindings.modules);
            publish("firrtl.externalInstanceImplementations", bindings.implementations);
            publish("firrtl.externalInstanceLines", bindings.lines);
            publishOffsets("firrtl.externalInstanceInputOffsets", bindings.inputOffsets);
            publishOffsets("firrtl.externalInstanceOutputOffsets", bindings.outputOffsets);
            publishOffsets("firrtl.externalInstanceInoutOffsets", bindings.inoutOffsets);
            publish("firrtl.externalInstanceInputPorts", bindings.inputs);
            publish("firrtl.externalInstanceOutputPorts", bindings.outputs);
            publish("firrtl.externalInstanceInoutPorts", bindings.inouts);
            if (!bindings.semanticPorts.empty())
                publish("firrtl.externalInstanceSemanticPortNodes", bindings.semanticPorts);
        }

        bool hasXmrOps(const wolvrix::lib::core::Graph &graph)
        {
            for (const auto opId : graph.operations())
            {
                if (!opId.valid())
                {
                    continue;
                }
                const wolvrix::lib::core::OperationKind kind = graph.opKind(opId);
                if (kind == ::wolvrix::lib::dialect::grh::op::xmrRead ||
                    kind == ::wolvrix::lib::dialect::grh::op::xmrWrite)
                {
                    return true;
                }
            }
            return false;
        }

    } // namespace

    static std::string validateFlattenInput(const core::Graph& graph)
    {
        if (auto problem = detail::rtlGraphProblem(graph); !problem.empty()) return problem;
        for (auto id : graph.operations()) {
            if (dialect::grhsim::isWordOperation(graph.opKind(id))) {
                if (auto problem = core::verifyOpDefinition(graph, id); !problem.empty()) return problem;
            } else if (auto problem = detail::rtlOperationProblem(graph, id); !problem.empty()) return problem;
        }
        return std::string{};
    }

    HierFlattenPass::HierFlattenPass()
        : core::Pass("hier-flatten", "hier-flatten", "Flatten module hierarchy into a single graph", validateFlattenInput),
          options_({})
    {
    }

    HierFlattenPass::HierFlattenPass(HierFlattenOptions options)
        : core::Pass("hier-flatten", "hier-flatten", "Flatten module hierarchy into a single graph", validateFlattenInput),
          options_(options)
    {
    }

    core::PassResult HierFlattenPass::run()
    {
        core::PassResult result;
        const bool profile = core::GenerationScope::current() ? core::generationFlag("flatten-profile") : [] {
            const auto* value = std::getenv("WOLVRIX_HIER_FLATTEN_PROFILE");
            return value && std::string_view(value) == "1";
        }();
        const auto passStarted = profile ? FlattenClock::now() : FlattenClock::time_point{};
        FlattenMetrics metrics;
        const auto emitProfile = [&]() {
            if (!profile)
            {
                return;
            }
            metrics.total = FlattenClock::now() - passStarted;
            const auto millis = [](std::chrono::nanoseconds value) {
                return std::chrono::duration_cast<std::chrono::milliseconds>(value).count();
            };
            info("profile source-calls=" + std::to_string(metrics.sourceCalls) +
                 " instance-calls=" + std::to_string(metrics.instanceCalls) +
                 " values-visited=" + std::to_string(metrics.valuesVisited) +
                 " values-cloned=" + std::to_string(metrics.valuesCloned) +
                 " ops-visited=" + std::to_string(metrics.operationsVisited) +
                 " ops-cloned=" + std::to_string(metrics.operationsCloned) +
                 " instance-ops=" + std::to_string(metrics.instanceOperations) +
                 " annotated-ops=" + std::to_string(metrics.annotatedOperations) +
                 " pending-attrs=" + std::to_string(metrics.pendingAttributes) +
                 " generate-groups=" + std::to_string(metrics.generateGroups) +
                 " semantic-nodes-copied=" + std::to_string(metrics.semanticNodesCopied) +
                 " semantic-name-bytes-copied=" + std::to_string(metrics.semanticNameBytesCopied) +
                 " global-value-slots=" + std::to_string(metrics.globalValueSlots) +
                 " global-live-values=" + std::to_string(metrics.globalLiveValues) +
                 " global-hole-slots=" + std::to_string(metrics.globalHoleSlots) +
                 " semantic-copy-ms=" + std::to_string(millis(metrics.semanticCopy)) +
                 " source-preparation-ms=" + std::to_string(millis(metrics.sourcePreparation)) +
                 " capacity-ms=" + std::to_string(millis(metrics.capacity)) +
                 " values-ms=" + std::to_string(millis(metrics.values)) +
                 " symbols-ms=" + std::to_string(millis(metrics.symbols)) +
                 " op-loop-ms=" + std::to_string(millis(metrics.operations)) +
                 " recursive-ms=" + std::to_string(millis(metrics.recursiveInstances)) +
                 " groups-ms=" + std::to_string(millis(metrics.groups)) +
                 " total-ms=" + std::to_string(millis(metrics.total)));
        };
        const std::size_t graphCount = design().graphs().size();
        logDebug("begin graphs=" + std::to_string(graphCount));

        for (const auto &entry : design().graphs())
        {
            if (!entry.second)
            {
                continue;
            }
            if (hasXmrOps(*entry.second))
            {
                error(*entry.second, "hier-flatten requires xmr-resolve before flatten");
                result.failed = true;
                return result;
            }
        }

        wolvrix::lib::core::Graph *top = nullptr;
        const auto &tops = design().topGraphs();
        if (tops.size() == 1)
        {
            top = design().findGraph(tops.front());
        }
        else if (tops.empty() && design().graphs().size() == 1)
        {
            top = design().graphs().begin()->second.get();
        }
        else
        {
            error("hier-flatten requires exactly one top module");
            result.failed = true;
            return result;
        }
        if (!top)
        {
            error("hier-flatten failed to resolve top module");
            result.failed = true;
            return result;
        }

        std::size_t sourceOperations = 0;
        for (const auto& [name, graph] : design().graphs())
            if (graph) sourceOperations += graph->operations().size();
        core::detail::collectAfterLargePhase(sourceOperations);
        const bool maintainsSemantics = std::any_of(design().graphs().begin(), design().graphs().end(),
            [](const auto& entry) { return entry.second && entry.second->semanticTree(); });
        const auto* initialTree = top->semanticTree();
        const bool editsSemantics = maintainsSemantics &&
            ((initialTree && (!initialTree->namesFlattened() || !initialTree->isFlat() ||
                              top->metadata(readAddressMetadata).has_value())) ||
             std::any_of(top->operations().begin(), top->operations().end(), [&](const auto operation) {
                 return top->opKind(operation) == ::wolvrix::lib::dialect::grh::op::instance;
             }));
        // Keep only the original root graph as the rollback image, before any
        // expansion or path edits. Source definitions stay alive until commit.
        auto checkpoint = top->checkpointMutation(editsSemantics);
        SemanticNodeEvolution trace(*top, {}, id(), {}, true);
        auto* observer = top->semanticExchangeObserver();
        if (observer) trace.begin("relocate-hierarchy-nodes");

        const std::size_t numThreads = options_.numThreads ? options_.numThreads :
            std::max<std::size_t>(1, std::min<std::size_t>(10, std::thread::hardware_concurrency()));
        InlineState state{design(), metrics};
        const auto preparationStarted = profile ? FlattenClock::now() : FlattenClock::time_point{};
        state.sourcePorts = prepareSourcePorts(design(), *top);
        if (profile)
        {
            metrics.sourcePreparation = FlattenClock::now() - preparationStarted;
        }
        info("source import canonical-interfaces=" + std::to_string(state.sourcePorts.size()));
        state.profile = profile;
        state.numThreads = numThreads;
        state.symProtect = options_.symProtect;
        state.waveform = core::generationFlag("waveform") || core::generationOption("nets");
        if (state.waveform) recordTraceGroups(*top, {}, state);
        if (const auto* patterns = core::generationOption("nets"))
        {
            std::istringstream stream(patterns);
            for (std::string pattern; std::getline(stream, pattern);)
                state.debugPatterns.push_back(trace_names::decode(pattern));
        }
        state.graphError = [this](const wolvrix::lib::core::Graph &graph, std::string message) {
            error(graph, std::move(message));
        };
        state.opError = [this](const wolvrix::lib::core::Graph &graph,
                               const wolvrix::lib::core::Operation &op,
                               std::string message) {
            error(graph, op, std::move(message));
        };

        // Invariant: top-graph symbols are never renamed; they are the root of
        // every hierarchical path. Only symbols cloned from inlined child
        // graphs receive the `inst$...$` prefix (and only child graphs'
        // generate groups gain the scope prefix).
        const std::string topName = top->symbol();
        if (auto* tree = top->semanticTree())
        {
            state.changed |= !tree->namesFlattened() || !tree->isFlat();
            // Bulk topology and port relocation can change the dependencies
            // of any existing root Node, including Nodes with names unchanged.
            if (observer && editsSemantics)
                for (const auto id : tree->nodeIds()) observer->touch(id, false);
            tree->flatten();
            for (const auto id : tree->nodeIds())
                if (tree->findNode(tree->root(), tree->name(id)) != id)
                    throw std::invalid_argument("Flatten encountered duplicate top semantic Node names");
            for (const auto& [id, name] : readAddressNames(*top))
            {
                top->renameSemanticNode(id, name);
                state.changed = true;
            }
            top->eraseMetadata(readAddressMetadata);
        }

        // Prefixing happens only while inlining a grh.instance op, and the op is
        // erased as it is inlined; re-running the pass on an already flattened
        // graph finds no instances and is a no-op, so already-prefixed symbols
        // never gain a second prefix.
        std::vector<wolvrix::lib::core::OperationId> instanceOps;
        for (const auto opId : top->operations())
        {
            if (!opId.valid())
            {
                continue;
            }
            if (top->opKind(opId) == ::wolvrix::lib::dialect::grh::op::instance)
            {
                instanceOps.push_back(opId);
            }
        }

        if (options_.useGlobalPlan) state.plan = planGlobalInline(design(), *top, instanceOps);
        if (state.plan.enabled)
        {
            state.executor = std::make_unique<wolvrix::lib::core::detail::BlockExecutor>(state.numThreads);
            metrics.globalValueSlots = state.plan.ports.nodes.size();
            metrics.globalLiveValues = state.plan.liveValues;
            metrics.globalHoleSlots = metrics.globalValueSlots - metrics.globalLiveValues -
                state.plan.instances.size() - 1;
        }
        DenseValueMap identity(*top, state.plan.enabled ? &state.plan.ports : nullptr);
        for (const auto value : top->values()) identity.set(value, value);

        // Flattening appends every reachable child value/operation to the top
        // builder. Reserve the recursively expanded shape once so the large
        // vectors do not repeatedly reallocate while each instance is cloned.
        // The estimate is read-only and uses the same moduleName edges as the
        // inline path; a recursive edge is left to the existing diagnostic.
        std::unordered_map<const wolvrix::lib::core::Graph *, FlattenCapacityEstimate> capacityMemo;
        std::unordered_set<const wolvrix::lib::core::Graph *> capacityStack;
        FlattenCapacityEstimate capacity;
        if (profile)
        {
            const auto started = FlattenClock::now();
            capacity = estimateFlattenCapacity(design(), *top, capacityMemo, capacityStack);
            metrics.capacity = FlattenClock::now() - started;
        }
        else
        {
            capacity = estimateFlattenCapacity(design(), *top, capacityMemo, capacityStack);
        }
        // Import and the first rewrite append helper rows to the flattened
        // graph. Leave slack to avoid growing every column on the first append.
        const auto withSlack = [](std::size_t count) {
            return count + std::min<std::size_t>(count / 32, 1u << 20);
        };
        top->reserveValueCapacity(withSlack(capacity.values));
        top->reserveOperationCapacity(withSlack(capacity.operations));
        top->reserveSymbolCapacity(capacity.symbols);
        // Locations are interned once per definition, even for repeated instances.
        std::size_t locations = 0;
        for (const auto& entry : capacityMemo)
            addCapacity(locations, entry.first->srcLocCount());
        top->reserveSrcLocCapacity(locations);
        state.srcLocImports.reserve(capacityMemo.size());
        state.blockImports.reserve(capacityMemo.size());
        logDebug("reserved flatten values=" + std::to_string(capacity.values) +
                 " operations=" + std::to_string(capacity.operations) +
                 " symbols=" + std::to_string(capacity.symbols));

        try
        {
            for (std::size_t instance = 0; instance < instanceOps.size(); ++instance)
            {
                const auto opId = instanceOps[instance];
                if (state.failed)
                {
                    break;
                }
                state.plan.consume(GlobalInlinePlan::EventKind::Boundary, GlobalPortUnionFind::invalid, instance);
                const InstanceInfo info = buildInstanceInfo(*top, opId);
                top->eraseOpUnchecked(opId);
                state.changed = true;
                ++metrics.instanceCalls;
                ++metrics.instanceOperations;
                if (profile)
                {
                    const auto started = FlattenClock::now();
                    if (!inlineInstanceInfo(*top, info, identity, *top, std::string(), state))
                    {
                        state.failed = true;
                        break;
                    }
                    metrics.recursiveInstances += FlattenClock::now() - started;
                }
                else if (!inlineInstanceInfo(*top, info, identity, *top, std::string(), state))
                {
                    state.failed = true;
                    break;
                }
            }
            if (state.plan.enabled && !state.failed &&
                (state.plan.nextEvent != state.plan.events.size() ||
                 state.plan.nextInstance != state.plan.instances.size()))
                throw std::logic_error("Flatten global event plan was not fully consumed");
            commitGlobalMetadata(state, *top);
            commitSemanticAnchors(state, *top);
            if (!state.debugPorts.empty())
                top->setMetadata("grhsim.debugPorts", std::move(state.debugPorts));
            if (!state.debugInstances.empty())
                top->setMetadata("grhsim.debugInstances", std::move(state.debugInstances));
            // Moving source topology destroys its graph. The semantic path
            // retains sources until validation and the root transaction commit.
            if (!maintainsSemantics && !options_.preserveFlattenedModules)
                consumeSingleUseTopology(state, *top);
            state.plan.commitOperands(*top, state.executor.get());
        }
        catch (...)
        {
            if (!maintainsSemantics)
            {
                commitGlobalMetadata(state, *top);
                state.plan.commitOperands(*top, state.executor.get());
                top->rebuildUseLists();
            }
            throw;
        }
        top->rebuildUseLists();
        if (core::detail::firrtlProvenanceEnabled())
            for (const auto bridge : state.semanticBridges)
                if (core::detail::firrtlProvenance(*top, bridge).sources.empty())
                    core::detail::markFirrtlSynthetic(*top, bridge, top->opOperands(bridge));

        if (!state.failed && top->semanticTree())
        {
            if (!top->semanticTree()->isFlat())
                throw std::logic_error("Flatten left internal semantic paths");
            const auto semanticErrors = top->validateSemanticTree();
            for (const auto& message : semanticErrors) error(*top, message);
            state.failed |= !semanticErrors.empty();
        }

        if (state.failed)
        {
            result.failed = true;
            emitProfile();
            return result;
        }

        publishExternalInstanceBindings(state, *top);

        std::vector<std::string> toDelete;
        if (!options_.preserveFlattenedModules)
        {
            std::unordered_set<std::string> keepModules;
            for (const auto opId : top->operations())
            {
                if (top->opKind(opId) != ::wolvrix::lib::dialect::grh::op::blackbox)
                {
                    continue;
                }
                const wolvrix::lib::core::Operation op = top->getOperation(opId);
                const auto attr = op.attr("moduleName");
                if (!attr)
                {
                    continue;
                }
                if (const auto value = std::get_if<std::string>(&*attr))
                {
                    if (!value->empty())
                    {
                        keepModules.insert(*value);
                    }
                }
            }
            toDelete.reserve(design().graphs().size());
            for (const auto &entry : design().graphs())
            {
                if (!entry.second)
                {
                    continue;
                }
                if (entry.first != topName && keepModules.find(entry.first) == keepModules.end())
                {
                    if (entry.second->semanticExchangeObserver())
                        throw std::logic_error("finish the source module exchange before flattening: " + entry.first);
                    toDelete.push_back(entry.first);
                }
            }
        }

        trace.finish();
        checkpoint.commit();
        for (const auto& name : toDelete) design().deleteGraph(name);
        result.changed = state.changed;
        emitProfile();
        return result;
    }

} // namespace wolvrix::lib::transform
