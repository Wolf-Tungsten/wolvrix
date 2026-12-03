#include "transform/split_nodes.hpp"
#include "dialect/grh/ops.hpp"
#include "transform/node_evolution.hpp"

#include "constant_index.hpp"
#include "dialect/grh/comb_array_update.hpp"
#include "core/op_definition.hpp"
#include "dialect/grh/builders.hpp"
#include "rewrite.hpp"

#include "slang/numeric/SVInt.h"
#include "slang/util/FlatMap.h"
#include "slang/util/SmallVector.h"

#include <algorithm>
#include <bit>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <iostream>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <span>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace wolvrix::lib::transform {
namespace {

using namespace core;

void verifyWhole(Graph& graph)
{
    detail::verifyBaseOperations(graph, "split-nodes");
    if (const auto errors = graph.validateSemanticTree(); !errors.empty()) {
        std::ostringstream details;
        details << errors.front();
        std::size_t mismatches = 0;
        for (const auto& edge : graph.semanticBoundaryUses()) {
            if (!edge.source || !edge.target || !edge.user ||
                edge.operandIndex == std::numeric_limits<uint32_t>::max()) continue;
            const auto operands = graph.opOperands(edge.user);
            if (edge.operandIndex < operands.size() && operands[edge.operandIndex] == edge.value) continue;
            if (++mismatches > 32) continue;
            const auto node = [&](SemanticId id) {
                details << id;
                if (graph.semanticTree()->contains(id)) details << '(' << graph.semanticTree()->name(id) << ')';
            };
            const auto value = [&](ValueId id) {
                details << id.index;
                if (id) {
                    const auto producer = graph.valueDef(id);
                    if (producer) details << "/op" << producer.index << ':' << toString(graph.opKind(producer));
                }
            };
            details << "\nboundary source=";
            node(edge.source);
            details << " target=";
            node(edge.target);
            details << " user=" << edge.user.index << ':' << toString(graph.opKind(edge.user))
                    << " slot=" << edge.operandIndex << " recorded=";
            value(edge.value);
            details << " actual=";
            if (edge.operandIndex < operands.size()) value(operands[edge.operandIndex]);
            else details << "<missing>";
        }
        if (mismatches) details << "\nboundary operand mismatch total=" << mismatches;
        throw std::invalid_argument(details.str());
    }
    if (const auto errors = graph.validateSemanticBindings(); !errors.empty())
        throw std::invalid_argument(errors.front());
}

struct Range {
    int64_t low = 0;
    int64_t high = 0; // exclusive
};

bool operator==(const Range& left, const Range& right) noexcept
{
    return left.low == right.low && left.high == right.high;
}

bool validRange(const Graph& graph, ValueId value, int64_t low, int64_t width)
{
    return low >= 0 && width > 0 && low <= graph.valueWidth(value) &&
        width <= graph.valueWidth(value) - low;
}

std::optional<Range> staticSlice(const Graph& graph, OperationId op, ValueId source)
{
    if (graph.opKind(op) != ::wolvrix::lib::dialect::grh::op::sliceStatic || graph.opOperands(op).size() != 1 ||
        graph.opOperands(op)[0] != source || graph.opResults(op).size() != 1)
        return std::nullopt;
    const auto start = readAttribute<int64_t>(graph, op, "sliceStart");
    const auto end = readAttribute<int64_t>(graph, op, "sliceEnd");
    if (!start || !end || *end < *start || !validRange(graph, source, *start, *end - *start + 1))
        return std::nullopt;
    const auto result = graph.opResults(op)[0];
    if (*end - *start + 1 != graph.valueWidth(result)) return std::nullopt;
    return Range{*start, *end + 1};
}

bool scalarUnsignedLogic(const Graph& graph, ValueId value)
{
    const auto type = graph.valueLogicalType(value);
    return type.kind == ValueType::Logic && type.shape.empty() && !type.isSigned && type.width > 0;
}

slang::SVInt readLogicBits(std::string_view literal, int32_t width)
{
    if (literal == "x" || literal == "'x") return slang::SVInt::createFillX(width, false);
    if (literal == "z" || literal == "'z") return slang::SVInt::createFillZ(width, false);
    if (literal == "'1") return ~slang::SVInt(width, 0, false);
    if (literal == "'0") return slang::SVInt(width, 0, false);
    return slang::SVInt::fromString(literal).resize(width);
}

bool splitEligibleKind(OperationKind kind)
{
    switch (kind) {
    case ::wolvrix::lib::dialect::grh::op::assign:
    case ::wolvrix::lib::dialect::grh::op::bitAnd:
    case ::wolvrix::lib::dialect::grh::op::bitOr:
    case ::wolvrix::lib::dialect::grh::op::bitXor:
    case ::wolvrix::lib::dialect::grh::op::bitXnor:
    case ::wolvrix::lib::dialect::grh::op::bitNot:
    case ::wolvrix::lib::dialect::grh::op::mux:
    case ::wolvrix::lib::dialect::grh::op::concat:
    case ::wolvrix::lib::dialect::grh::op::sliceStatic:
    case ::wolvrix::lib::dialect::grh::op::combArrayUpdate:
    case ::wolvrix::lib::dialect::grh::op::add:
    case ::wolvrix::lib::dialect::grh::op::sub:
    case ::wolvrix::lib::dialect::grh::op::mul:
    case ::wolvrix::lib::dialect::grh::op::div:
    case ::wolvrix::lib::dialect::grh::op::mod:
    case ::wolvrix::lib::dialect::grh::op::shl:
    case ::wolvrix::lib::dialect::grh::op::lShr:
    case ::wolvrix::lib::dialect::grh::op::aShr:
    case ::wolvrix::lib::dialect::grh::op::replicate:
    case ::wolvrix::lib::dialect::grh::op::sliceDynamic:
    case ::wolvrix::lib::dialect::grh::op::sliceArray:
    case ::wolvrix::lib::dialect::grh::op::constant:
        return true;
    default:
        return false;
    }
}

bool copyableAttribute(std::string_view key)
{
    // These attributes describe the original expression's provenance and are
    // safe on a structural clone.  Slice bounds are recreated by the caller.
    return key != "sliceStart" && key != "sliceEnd";
}

class Splitter {
public:
    explicit Splitter(Graph& graph, bool twoState = false) : graph_(graph), twoState_(twoState) {}

    bool run()
    {
        std::vector<OperationId> originalOps(graph_.operations().begin(), graph_.operations().end());
        originalCandidates_.insert(originalOps.begin(), originalOps.end());
        snapshotCandidateSources(originalOps);
        if (profileWork_) std::cerr << "split-nodes-work phase=expressions\n";
        bool changed = splitExpressions(originalOps);
        changed = retryAliasSources() || changed;
        if (profileWork_) std::cerr << "split-nodes-work phase=registers\n";
        changed = splitRegisters() || changed;
        // Replacing a whole-state writer can expose previously blocked static
        // demands. Revisit only original producers whose whole users vanished;
        // generated helpers never enter this finite worklist.
        changed = splitExpressions(stateRetries_) || changed;
        changed = retryAliasSources() || changed;
        if (profileWork_) std::cerr << "split-nodes-work phase=finish\n";
        finishSemanticSplits();
        return changed;
    }

    std::size_t rewrites() const noexcept { return rewrites_; }
    std::size_t producerComponentVisits() const noexcept { return producerComponentVisits_; }
    std::size_t selectionUserVisits() const noexcept { return selectionUserVisits_; }
    std::size_t referenceConsumerVisits() const noexcept { return referenceConsumerVisits_; }
    std::size_t directConcatReferences() const noexcept { return directConcatReferences_; }
    std::size_t focusedBoundaryVisits() const noexcept { return focusedBoundaryVisits_; }
    std::size_t directComponentVisits() const noexcept { return directComponentVisits_; }
    std::size_t focusedDependencyVisits() const noexcept { return focusedDependencyVisits_; }
    std::size_t producerComponentCacheHits() const noexcept { return producerComponentCacheHits_; }

private:
    struct SliceUse {
        OperationId op;
        Range range;
    };

    void snapshotSources(SemanticId parent)
    {
        if (nativeIncoming_.contains(parent)) return;
        auto& rows = nativeIncoming_[parent];
        // Only this target's original incoming references are needed. Own the
        // rows before any rewrite; Graph appends, redirects and tombstones its
        // boundary storage during this pass.
        const auto indices = graph_.semanticBoundaryUseIndicesForNode(parent);
        const auto boundaries = graph_.semanticBoundaryUses();
        rows.reserve(indices.size());
        for (const auto index : indices) {
            const auto& edge = boundaries[index];
            if (edge.source && edge.target == parent) rows.push_back(edge);
        }
    }

    void snapshotValueSources(ValueId value)
    {
        for (const auto owner : graph_.valueSemanticIds(value)) snapshotSources(owner);
    }

    void snapshotCandidateSources(std::span<const OperationId> operations)
    {
        if (!graph_.semanticTree()) return;
        for (const auto operation : operations) {
            const auto kind = graph_.opKind(operation);
            const auto operands = graph_.opOperands(operation);
            if (kind == ::wolvrix::lib::dialect::grh::op::registerDecl || kind == ::wolvrix::lib::dialect::grh::op::registerReadPort ||
                kind == ::wolvrix::lib::dialect::grh::op::registerWritePort || kind == ::wolvrix::lib::dialect::grh::op::registerWriteMaskPort) {
                // Structural cuts can reach every current/next member, even
                // when it has no direct static read before state splitting.
                for (const auto owner : graph_.opSemanticIds(operation)) snapshotSources(owner);
                for (const auto value : graph_.opResults(operation)) snapshotValueSources(value);
                if (operands.size() >= 2 && (kind == ::wolvrix::lib::dialect::grh::op::registerWritePort ||
                                             kind == ::wolvrix::lib::dialect::grh::op::registerWriteMaskPort)) {
                    snapshotValueSources(operands[1]);
                    if (kind == ::wolvrix::lib::dialect::grh::op::registerWriteMaskPort && operands.size() >= 3)
                        snapshotValueSources(operands[2]);
                }
            }
            if (graph_.opResults(operation).size() != 1 || !splitEligibleKind(kind)) continue;
            const auto result = graph_.opResults(operation).front();
            if (graph_.valueWidth(result) <= 0 || graph_.valueIsOutput(result) || graph_.valueIsInout(result) ||
                (!scalarUnsignedLogic(graph_, result) && kind != ::wolvrix::lib::dialect::grh::op::combArrayUpdate)) continue;
            for (const auto use : graph_.valueUsers(result))
                if (projectionRange(use.operation, result)) { snapshotValueSources(result); break; }
        }
    }

    struct Reference {
        ValueId value;
        Range range;
    };

    enum class ElementKind { Source, Constant, Space };
    struct Element {
        ElementKind kind = ElementKind::Space;
        int64_t width = 0;
        ValueId source;
        int64_t low = 0;
        std::vector<Reference> references;
        bool distinctMember = false;
    };
    using Component = slang::SmallVector<Element, 2>; // high element first

    class FocusedDependencies {
    public:
        void clear()
        {
            for (const auto word : touched_) words_[word] = 0;
            touched_.clear();
            overflow_.clear();
        }

        bool insert(ValueId value)
        {
            const auto word = value.index / 64;
            if (word >= wordLimit) return overflow_.insert(value).second;
            if (word >= words_.size()) words_.resize(word + 1);
            auto& bits = words_[word];
            const auto mask = uint64_t{1} << (value.index % 64);
            if (bits & mask) return false;
            if (!bits) touched_.push_back(word);
            bits |= mask;
            return true;
        }

        bool contains(ValueId value) const
        {
            const auto word = value.index / 64;
            if (word >= wordLimit) return overflow_.contains(value);
            return word < words_.size() && (words_[word] & (uint64_t{1} << (value.index % 64)));
        }

    private:
        // A closure contains live values from one graph and is reset before
        // the next consumer. The dense prefix has a bounded footprint.
        static constexpr uint32_t wordLimit = 1u << 19;
        std::vector<uint64_t> words_;
        std::vector<uint32_t> touched_;
        slang::flat_hash_set<ValueId, ValueIdHash> overflow_;
    };

    struct ProducerKey {
        ValueId value;
        bool expand;
        bool operator==(const ProducerKey&) const = default;
    };
    struct ProducerHash {
        std::size_t operator()(const ProducerKey& key) const noexcept {
            return ValueIdHash{}(key.value) * 2 + key.expand;
        }
    };
    struct TargetDependencies {
        SemanticId low = std::numeric_limits<SemanticId>::max();
        SemanticId high = 0;
        void add(SemanticId owner) {
            low = std::min(low, owner);
            high = std::max(high, owner);
        }
        void merge(TargetDependencies other) {
            if (other.high) { add(other.low); add(other.high); }
        }
        bool independent(SemanticId target) const { return !target || target < low || target > high; }
    };
    struct ProducerEntry {
        Component parts;
        TargetDependencies targets;
    };

    struct ReferenceKey : ProducerKey {
        OperationId user;
        uint32_t slot;
        bool operator==(const ReferenceKey&) const = default;
    };
    struct ReferenceHash {
        std::size_t operator()(const ReferenceKey& key) const noexcept {
            return ProducerHash{}(key) * 1315423911u + OperationIdHash{}(key.user) * 17 + key.slot;
        }
    };

    template <typename Key, typename Hash>
    struct ComponentTraversal {
        slang::flat_hash_map<Key, ProducerEntry, Hash> completed;
        slang::flat_hash_set<Key, Hash> active;
        slang::SmallVector<std::pair<Key, bool>, 16> pending;

        void reset()
        {
            // Clear small tables in place. An unusually large expression
            // must not make every later traversal clear the same huge table.
            if (completed.bucket_count() > 4096) completed = decltype(completed){};
            else completed.clear();
            if (active.bucket_count() > 4096) active = decltype(active){};
            else active.clear();
            if (pending.capacity() > 4096) pending = decltype(pending){};
        }
    };

    void clearProducerComponents()
    {
        producerComponents_.clear();
        producerCacheRevision_ = graph_.owner().revision();
    }

    static bool fullyValid(const Component& component)
    {
        return std::all_of(component.begin(), component.end(), [](const auto& element) {
            return element.kind != ElementKind::Space;
        });
    }

    static bool constantComponent(std::span<const Element> component)
    {
        return component.size() == 1 && component.front().kind == ElementKind::Constant;
    }

    static void appendComponent(Component& target, std::span<const Element> source)
    {
        for (const auto& element : source) {
            if (!element.width) continue;
            if (!target.empty()) {
                auto& previous = target.back();
                const bool adjacent = previous.kind == ElementKind::Source && element.kind == ElementKind::Source &&
                    !previous.distinctMember && !element.distinctMember && previous.source == element.source &&
                    previous.low == element.low + element.width;
                if (adjacent || (previous.kind == ElementKind::Constant && element.kind == ElementKind::Constant)) {
                    previous.width += element.width;
                    previous.low = element.low;
                    if (adjacent && (!previous.references.empty() || !element.references.empty()))
                        previous.references = {{previous.source, {previous.low, previous.low + previous.width}}};
                    continue;
                }
            }
            target.push_back(element);
        }
    }

    static bool referenceLess(const Reference& left, const Reference& right)
    {
        return std::tie(left.value.index, left.value.generation, left.range.low, left.range.high) <
            std::tie(right.value.index, right.value.generation, right.range.low, right.range.high);
    }

    static void uniqueReferences(std::vector<Reference>& references)
    {
        std::sort(references.begin(), references.end(), referenceLess);
        references.erase(std::unique(references.begin(), references.end(), [](const auto& left, const auto& right) {
            return left.value == right.value && left.range == right.range;
        }), references.end());
    }

    static Component spaceComponent(int64_t width)
    {
        return {{ElementKind::Space, width}};
    }

    template <typename Operands>
    static Component spaceComponent(int64_t width, const Operands& operands)
    {
        Element element{ElementKind::Space, width};
        for (const auto& operand : operands) for (const auto& part : operand) {
            if (part.kind == ElementKind::Source && part.references.empty())
                element.references.push_back({part.source, {part.low, part.low + part.width}});
            else element.references.insert(element.references.end(), part.references.begin(), part.references.end());
        }
        uniqueReferences(element.references);
        Component result;
        result.push_back(std::move(element));
        return result;
    }

    static Component projectComponent(std::span<const Element> source, int64_t low, int64_t width)
    {
        Component result;
        int64_t offset = 0;
        for (auto item = source.rbegin(); item != source.rend(); ++item) {
            const auto begin = std::max(low, offset), end = std::min(low + width, offset + item->width);
            if (begin < end) {
                auto projected = *item;
                projected.width = end - begin;
                if (projected.kind == ElementKind::Source) projected.low += begin - offset;
                // A SPACE's references describe the complete computation;
                // slicing its result does not narrow those source reads.
                result.push_back(std::move(projected));
            }
            offset += item->width;
        }
        std::reverse(result.begin(), result.end());
        return result;
    }

    bool ownsOperation(SemanticId owner, OperationId operation) const
    {
        if (!owner || !graph_.semanticTree()) return false;
        const auto owners = graph_.opSemanticIds(operation);
        return std::find(owners.begin(), owners.end(), owner) != owners.end();
    }

    using ProjectedSources = std::unordered_map<OperationId, SemanticId, OperationIdHash>;

    // Infer either GSIM's producer elements or its direct reference elements.
    // The explicit stack bounds native stack usage on long forward/Assign DAGs.
    template <bool direct>
    Component component(ValueId root, SemanticId target, SemanticId focusOwner = 0,
                        ValueId focusValue = {}, bool forceRoot = false, OperationId rootUser = {},
                        uint32_t rootSlot = std::numeric_limits<uint32_t>::max(),
                        const FocusedDependencies* focusedDependencies = nullptr,
                        const ProjectedSources* projectedSources = nullptr,
                        const std::unordered_set<ValueId, ValueIdHash>* registerReadSources = nullptr)
    {
        using Key = std::conditional_t<direct, ReferenceKey, ProducerKey>;
        const auto keyFor = [&](ValueId value, bool expand, OperationId user = {},
                                uint32_t slot = std::numeric_limits<uint32_t>::max()) {
            // Producer inference is independent of the use site. Direct
            // reference inference still needs each actual boundary slot.
            if constexpr (direct) return Key{{value, expand}, user, slot};
            else return Key{value, expand};
        };
        const auto source = [&](ValueId value) -> Component {
            const auto width = graph_.valueWidth(value);
            if constexpr (direct) {
                return {{ElementKind::Source, width, value, 0, {{value, {0, width}}}}};
            } else {
                return {{ElementKind::Source, width, value}};
            }
        };
        const auto boundary = [&](ValueId value) {
            if (!graph_.semanticTree()) return true;
            const auto owners = graph_.valueSemanticIds(value);
            return std::any_of(owners.begin(), owners.end(), [&](SemanticId owner) { return owner != target; });
        };
        const auto producer = graph_.valueDef(root);
        const auto start = keyFor(root, forceRoot || (!focusOwner || root != focusValue) &&
            (!graph_.semanticTree() || !producer || !boundary(root) || ownsOperation(target, producer)), rootUser, rootSlot);
        // Component inference does not mutate the graph. Borrow the smaller
        // live index instead of copying every incoming row for each source.
        std::span<const std::size_t> incoming;
        if (direct && focusOwner && target && focusValue) {
            const auto values = graph_.semanticBoundaryUseIndicesForValue(focusValue);
            const auto targets = graph_.semanticBoundaryUseIndicesForNode(target);
            incoming = values.size() < targets.size() ? values : targets;
        }
        if (!direct && (producerCacheRevision_ != graph_.owner().revision() || producerComponents_.size() > 262144))
            clearProducerComponents();
        auto& traversal = [&]() -> auto& {
            if constexpr (direct) return referenceTraversal_;
            else return producerTraversal_;
        }();
        auto& [completed, active, pending] = traversal;
        const auto save = [&](Key key, Component parts, TargetDependencies targets = {}) {
            if (!direct && !key.expand) {
                const auto owners = graph_.valueSemanticIds(key.value);
                if (owners.size() == 1) targets.add(owners.front());
            }
            completed.emplace(key, ProducerEntry{std::move(parts), targets});
        };
        bool cycle = false;
        pending.emplace_back(start, false);
        while (!pending.empty()) {
            const auto [key, ready] = pending.back();
            pending.pop_back();
            if (completed.contains(key)) continue;
            if (!direct) {
                const auto found = producerComponents_.find({key.value, key.expand});
                if (found != producerComponents_.end() && found->second.targets.independent(target)) {
                    completed.emplace(key, found->second);
                    ++producerComponentCacheHits_;
                    continue;
                }
            }
            if (!direct && !ready) ++producerComponentVisits_;
            if (direct && !ready) ++directComponentVisits_;
            // A state read can be a temporary owned by its consumer. In a
            // register's reference analysis, its read result is still a source.
            // Let consumers derive its reference range from the projected bits.
            if (registerReadSources && registerReadSources->contains(key.value)) {
                save(key, Component{{ElementKind::Source, graph_.valueWidth(key.value), key.value}});
                continue;
            }
            if (profileWork_ && !ready && ((producerComponentVisits_ + directComponentVisits_) & 1048575) == 0)
                std::cerr << "split-nodes-work direct=" << direct << " target=" << target
                          << " name=" << (target ? graph_.semanticTree()->name(target) : std::string_view{})
                          << " root=" << root.index << " focus=" << focusValue.index
                          << " producer-visits=" << producerComponentVisits_ << " direct-visits=" << directComponentVisits_
                          << " dependency-visits=" << focusedDependencyVisits_ << '\n';
            const auto width = graph_.valueWidth(key.value);
            // The caller only collects focusValue's references. A subtree
            // outside its physical use closure contributes width but no such
            // references, including through Concat/SliceStatic projections.
            if (direct && focusOwner && focusValue && focusedDependencies &&
                !focusedDependencies->contains(key.value)) {
                save(key, Component{{ElementKind::Constant, width}});
                continue;
            }
            const auto operation = graph_.valueDef(key.value);
            if (!key.expand) {
                if constexpr (direct) if (focusOwner && key.value == focusValue) {
                    bool known = false, selected = false;
                    for (const auto row : incoming) {
                        ++focusedBoundaryVisits_;
                        const auto& edge = graph_.semanticBoundaryUses()[row];
                        if (edge.source && edge.target == target && edge.source != target && edge.value == key.value &&
                            (!edge.user || (edge.user == key.user && edge.operandIndex == key.slot))) {
                            known = true;
                            selected = selected || edge.source == focusOwner;
                        }
                    }
                    if (!known) {
                        const auto owners = graph_.valueSemanticIds(key.value);
                        selected = owners.size() == 1 && owners.front() == focusOwner;
                        if (projectedSources && key.slot == 0)
                            if (const auto found = projectedSources->find(key.user); found != projectedSources->end())
                                selected = found->second == focusOwner;
                    }
                    save(key, selected ? source(key.value) : Component{{ElementKind::Constant, width}});
                    continue;
                }
                if (boundary(key.value) && direct) { save(key, source(key.value)); continue; }
                if (!direct && operation && boundary(key.value)) {
                    const auto kind = graph_.opKind(operation);
                    // These expanded producers always contain SPACE. At a
                    // Node boundary the wrapper would discard that expansion
                    // and return this whole source, regardless of its inputs.
                    // Register reads can expose stateCuts_, so keep their path.
                    if (kind != ::wolvrix::lib::dialect::grh::op::constant && kind != ::wolvrix::lib::dialect::grh::op::assign &&
                        kind != ::wolvrix::lib::dialect::grh::op::concat && kind != ::wolvrix::lib::dialect::grh::op::sliceStatic &&
                        kind != ::wolvrix::lib::dialect::grh::op::registerReadPort) {
                        save(key, source(key.value));
                        continue;
                    }
                }
                auto expanded = key;
                expanded.expand = true;
                if (!ready) {
                    pending.emplace_back(key, true);
                    pending.emplace_back(expanded, false);
                    continue;
                }
                const auto found = completed.find(expanded);
                auto result = found == completed.end() ? spaceComponent(width) : found->second.parts;
                if (boundary(key.value) && !fullyValid(result)) result = source(key.value);
                save(key, std::move(result), found == completed.end() ? TargetDependencies{} : found->second.targets);
                continue;
            }
            if (!operation || graph_.opKind(operation) == ::wolvrix::lib::dialect::grh::op::registerReadPort) {
                if (operation && !direct) {
                    const auto symbol = readAttribute<std::string>(graph_, operation, "regSymbol");
                    if (symbol) if (const auto found = stateCuts_.find(*symbol); found != stateCuts_.end()) {
                        Component parts;
                        if (found->second.size() > 2) {
                            for (std::size_t index = found->second.size(); index-- > 1;)
                                parts.push_back({ElementKind::Source, found->second[index] - found->second[index - 1],
                                    key.value, found->second[index - 1], {}, true});
                            save(key, std::move(parts));
                            continue;
                        }
                    }
                }
                save(key, operation ? spaceComponent(width) : source(key.value));
                continue;
            }
            const auto kind = graph_.opKind(operation);
            if (!direct && kind != ::wolvrix::lib::dialect::grh::op::constant && kind != ::wolvrix::lib::dialect::grh::op::assign &&
                kind != ::wolvrix::lib::dialect::grh::op::concat && kind != ::wolvrix::lib::dialect::grh::op::sliceStatic && kind != ::wolvrix::lib::dialect::grh::op::bitNot &&
                kind != ::wolvrix::lib::dialect::grh::op::bitAnd && kind != ::wolvrix::lib::dialect::grh::op::bitOr && kind != ::wolvrix::lib::dialect::grh::op::bitXor &&
                kind != ::wolvrix::lib::dialect::grh::op::bitXnor && kind != ::wolvrix::lib::dialect::grh::op::mux) {
                // These producers are unconditionally one SPACE with no
                // references. Their operand components cannot affect it.
                save(key, spaceComponent(width));
                continue;
            }
            const auto operands = graph_.opOperands(operation);
            if (!ready) {
                if (!active.insert(key).second) { cycle = true; save(key, spaceComponent(width)); continue; }
                pending.emplace_back(key, true);
                for (std::size_t slot = 0; slot < operands.size(); ++slot)
                    pending.push_back({keyFor(operands[slot], false, operation, static_cast<uint32_t>(slot)), false});
                continue;
            }
            active.erase(key);
            slang::SmallVector<std::span<const Element>, 4> inputs;
            std::vector<Component> fallbackInputs;
            TargetDependencies targets;
            for (std::size_t slot = 0; slot < operands.size(); ++slot) {
                const auto found = completed.find(keyFor(operands[slot], false, operation, static_cast<uint32_t>(slot)));
                if (found == completed.end()) {
                    if (fallbackInputs.empty()) fallbackInputs.reserve(operands.size());
                    inputs.push_back(fallbackInputs.emplace_back(source(operands[slot])));
                } else {
                    inputs.push_back(found->second.parts);
                    if constexpr (!direct) targets.merge(found->second.targets);
                }
            }
            Component result;
            if (kind == ::wolvrix::lib::dialect::grh::op::constant) result = {{ElementKind::Constant, width}};
            else if (kind == ::wolvrix::lib::dialect::grh::op::assign && inputs.size() == 1 &&
                     graph_.valueWidth(operands[0]) == width) result.append_range(inputs.front());
            else if (kind == ::wolvrix::lib::dialect::grh::op::concat) {
                for (const auto input : inputs) appendComponent(result, input);
            } else if (kind == ::wolvrix::lib::dialect::grh::op::sliceStatic && inputs.size() == 1) {
                if (const auto range = staticSlice(graph_, operation, operands.front()))
                    result = projectComponent(inputs.front(), range->low, range->high - range->low);
            } else if (kind == ::wolvrix::lib::dialect::grh::op::bitNot && inputs.size() == 1) {
                result.append_range(inputs.front());
                if (!direct) for (auto& part : result) { part.kind = ElementKind::Space; part.source = {}; }
            } else if ((kind == ::wolvrix::lib::dialect::grh::op::bitAnd || kind == ::wolvrix::lib::dialect::grh::op::bitOr || kind == ::wolvrix::lib::dialect::grh::op::bitXor ||
                        kind == ::wolvrix::lib::dialect::grh::op::bitXnor || kind == ::wolvrix::lib::dialect::grh::op::mux) && inputs.size() >= 2) {
                const auto first = kind == ::wolvrix::lib::dialect::grh::op::mux ? std::size_t(1) : std::size_t(0);
                auto& left = inputs[first];
                auto& right = inputs[first + 1];
                if constexpr (direct) result = spaceComponent(width, std::span(inputs).subspan(first, 2));
                else {
                    bool same = left.size() == right.size();
                    for (std::size_t index = 0; same && index < left.size(); ++index)
                        same = left[index].width == right[index].width;
                    if (constantComponent(left)) result.append_range(right);
                    else if (constantComponent(right) || same) result.append_range(left);
                    else result = spaceComponent(width);
                    for (auto& part : result) { part.kind = ElementKind::Space; part.source = {}; }
                }
            }
            if (result.empty()) {
                if constexpr (direct) result = spaceComponent(width, inputs);
                else result = spaceComponent(width);
            }
            save(key, std::move(result), targets);
        }
        if constexpr (!direct) if (!cycle)
            for (const auto& [key, entry] : completed)
                if (entry.targets.independent(target)) producerComponents_.try_emplace(key, entry);
        auto result = std::move(completed.at(start).parts);
        traversal.reset();
        return result;
    }

    std::vector<Range> referenceRanges(std::span<const ValueId> sources, SemanticId selectedOwner = 0,
                                     const std::set<SemanticId>* selectedConsumers = nullptr,
                                     const ProjectedSources* projectedSources = nullptr,
                                     bool fromRegisterReads = false)
    {
        std::vector<Range> ranges;
        std::set<SemanticId> consumers;
        std::unordered_set<OperationId, OperationIdHash> physicalConsumers;
        std::unordered_set<ValueId, ValueIdHash> sourceSet(sources.begin(), sources.end());
        std::set<SemanticId> sourceOwners;
        if (selectedConsumers) consumers = *selectedConsumers;
        else for (const auto source : sources) {
            const auto producer = graph_.valueDef(source);
            for (const auto owner : graph_.valueSemanticIds(source))
                if (!producer || ownsOperation(owner, producer)) sourceOwners.insert(owner);
            for (const auto& edge : graph_.semanticBoundaryUsesForValue(source))
                if (edge.source && edge.target && (!selectedOwner || edge.source == selectedOwner)) consumers.insert(edge.target);
            for (const auto use : graph_.valueUsers(source)) {
                if (!graph_.semanticTree()) {
                    // Anonymous direct Concat components are whole operand
                    // sources. Preserve each real slot without replaying the
                    // other operands for every source candidate.
                    if (sources.size() == 1 && graph_.opKind(use.operation) == ::wolvrix::lib::dialect::grh::op::concat &&
                        graph_.opResults(use.operation).size() == 1) {
                        ranges.push_back({0, graph_.valueWidth(source)});
                        ++directConcatReferences_;
                    } else physicalConsumers.insert(use.operation);
                } else for (const auto owner : graph_.opSemanticIds(use.operation)) consumers.insert(owner);
            }
        }
        const auto collect = [&](const Component& parts) {
            for (const auto& part : parts) {
                if (part.kind == ElementKind::Source) {
                    if (sourceSet.contains(part.source)) ranges.push_back({part.low, part.low + part.width});
                } else {
                    std::vector<Range> grouped;
                    for (const auto& reference : part.references)
                        if (sourceSet.contains(reference.value)) grouped.push_back(reference.range);
                    std::sort(grouped.begin(), grouped.end(), [](auto left, auto right) {
                        return std::tie(left.low, left.high) < std::tie(right.low, right.high);
                    });
                    grouped.erase(std::unique(grouped.begin(), grouped.end()), grouped.end());
                    ranges.insert(ranges.end(), grouped.begin(), grouped.end());
                }
            }
        };
        for (const auto consumer : consumers) {
            if (selectedOwner ? consumer == selectedOwner : sourceOwners.contains(consumer)) continue;
            ++referenceConsumerVisits_;
            const auto anchors = graph_.semanticNodeAnchors(consumer);
            // This closure is shared by this consumer's roots only while the
            // graph is read-only. Value ownership, not operation membership,
            // defines the same boundary leaves as component().
            const bool focused = selectedOwner && sources.size() == 1;
            if (focused) {
                focusedDependencies_.clear();
                focusedDependencies_.insert(sources.front());
                dependencyPending_.push_back(sources.front());
                while (!dependencyPending_.empty()) {
                    const auto value = dependencyPending_.back();
                    dependencyPending_.pop_back();
                    for (const auto use : graph_.valueUsers(value)) {
                        ++focusedDependencyVisits_;
                        if (graph_.opKind(use.operation) == ::wolvrix::lib::dialect::grh::op::registerReadPort) continue;
                        for (const auto result : graph_.opResults(use.operation)) {
                            if (!focusedDependencies_.insert(result)) continue;
                            const auto owners = graph_.valueSemanticIds(result);
                            if (std::none_of(owners.begin(), owners.end(),
                                [&](SemanticId owner) { return owner != consumer; })) dependencyPending_.push_back(result);
                        }
                    }
                }
            }
            const auto infer = [&](ValueId root, OperationId user = {}, uint32_t slot = std::numeric_limits<uint32_t>::max()) {
                return component<true>(root, consumer, selectedOwner, sources.size() == 1 ? sources.front() : ValueId{},
                    false, user, slot, focused ? &focusedDependencies_ : nullptr, projectedSources,
                    fromRegisterReads ? &sourceSet : nullptr);
            };
            if (!anchors.empty()) for (const auto anchor : anchors) collect(infer(anchor));
            else {
                std::vector<Component> effects;
                for (const auto operation : graph_.semanticNodeOperations(consumer)) {
                    const auto operands = graph_.opOperands(operation);
                    if (::wolvrix::lib::dialect::grh::isRegisterWritePortKind(graph_.opKind(operation))) {
                        if (operands.size() >= 2) effects.push_back(infer(operands[1], operation, 1));
                    } else if (const auto effect = operationEffect(graph_, operation);
                               effect != OpEffect::Pure && effect != OpEffect::Declaration && effect != OpEffect::ReadState)
                        for (std::size_t slot = 0; slot < operands.size(); ++slot)
                            effects.push_back(infer(operands[slot], operation, static_cast<uint32_t>(slot)));
                }
                // Common resultless effects are logical consumers too. Their
                // actual child references share the effect Node's SPACE set.
                if (effects.size() == 1) collect(effects.front());
                else if (!effects.empty()) collect(spaceComponent(1, effects));
            }
        }
        for (const auto operation : physicalConsumers) {
            ++referenceConsumerVisits_;
            const auto results = graph_.opResults(operation);
            if (results.size() == 1) collect(component<true>(results.front(), 0));
            else if (::wolvrix::lib::dialect::grh::isRegisterWritePortKind(graph_.opKind(operation)) && graph_.opOperands(operation).size() >= 2)
                collect(component<true>(graph_.opOperands(operation)[1], 0));
        }
        return ranges;
    }

    static std::vector<Range> greedyPlan(int64_t width, std::span<const Range> references,
                                         const Component& update)
    {
        struct Counts { int64_t boundary = 0, crossingDelta = 0; };
        std::map<int64_t, Counts> events;
        const auto add = [&](Range range) {
            if (range.low < 0 || range.high > width || range.low >= range.high) return;
            ++events[range.low].boundary;
            ++events[range.high].boundary;
            ++events[range.low].crossingDelta;
            --events[range.high].crossingDelta;
        };
        for (const auto range : references) add(range);
        int64_t high = width;
        for (const auto& element : update) { add({high - element.width, high}); high -= element.width; }
        int64_t last = 0, crossing = 0;
        std::vector<int64_t> cuts{0};
        for (const auto& [cut, count] : events) {
            // At boundary b (GSIM cut b-1), ranges ending at b do not
            // cross; ranges starting at b enter only after this decision.
            const auto ending = (count.boundary - count.crossingDelta) / 2;
            const auto atCut = crossing - ending;
            if (cut > 0 && cut < width) {
                const auto interval = cut - last;
                const auto delta = interval >= 128 ? 0 : interval >= 64 ? 2 : interval >= 32 ? 4 :
                                   interval >= 16 ? 8 : 16;
                if (count.boundary >= atCut + delta) { cuts.push_back(cut); last = cut; }
            }
            crossing += count.crossingDelta;
        }
        cuts.push_back(width);
        std::vector<Range> result;
        for (std::size_t index = 1; index < cuts.size(); ++index) result.push_back({cuts[index - 1], cuts[index]});
        return result;
    }

    SemanticId projectedUseSource(OperationId slice, const std::unordered_set<SemanticId>& owners,
                                  std::unordered_map<SemanticId, std::set<SemanticId>>& referenceConsumers)
    {
        const auto projected = graph_.opResults(slice).front();
        if (!graph_.valueSemanticIds(projected).empty() || graph_.valueIsInput(projected) ||
            graph_.valueIsOutput(projected) || graph_.valueIsInout(projected)) return 0;
        const auto users = graph_.valueUsers(projected);
        if (users.empty()) return 0;
        const auto sliceOwners = graph_.opSemanticIds(slice);
        const auto edges = graph_.semanticBoundaryUsesForValue(projected);
        if (edges.size() < users.size()) return 0;

        SemanticId source = 0;
        std::vector<std::pair<OperationId, uint32_t>> covered;
        covered.reserve(users.size());
        for (const auto& edge : edges) {
            if (edge.kind != "data" || !edge.user || !owners.contains(edge.source) ||
                (source && source != edge.source) ||
                std::ranges::find(sliceOwners, edge.target) == sliceOwners.end()) return 0;
            source = edge.source;
            const std::pair use{edge.user, edge.operandIndex};
            if (std::ranges::find(covered, use) == covered.end()) covered.push_back(use);
        }
        if (covered.size() != users.size() || !graph_.semanticBindingsForValue(projected).empty()) return 0;
        if (!std::ranges::all_of(users, [&](const auto use) {
            return std::ranges::find(covered, std::pair{use.operation, use.operandIndex}) != covered.end();
        })) return 0;
        for (const auto& edge : edges) referenceConsumers[source].insert(edge.target);
        return source;
    }

    std::optional<SliceUse> forwardedSlice(OperationId first, ValueId source, bool throughProjection = false) const
    {
        auto operation = first;
        auto value = source;
        int64_t offset = 0;
        while (true) {
            const auto range = staticSlice(graph_, operation, value);
            const bool initialProjection = range && throughProjection && operation == first;
            if (range && !initialProjection)
                return SliceUse{operation, {offset + range->low, offset + range->high}};
            if (!initialProjection && graph_.opKind(operation) != ::wolvrix::lib::dialect::grh::op::assign) return std::nullopt;
            const auto results = graph_.opResults(operation);
            const auto operands = graph_.opOperands(operation);
            if (results.size() != 1 || operands.size() != 1 || operands.front() != value) return std::nullopt;
            const auto result = results.front();
            const auto users = graph_.valueUsers(result);
            if ((!initialProjection && !graph_.sameValueType(value, result)) || users.size() != 1 ||
                !graph_.valueSemanticIds(result).empty() || graph_.valueIsInput(result) ||
                graph_.valueIsOutput(result) || graph_.valueIsInout(result) ||
                !graph_.semanticBindingsForValue(result).empty()) return std::nullopt;
            if (initialProjection) offset = range->low;
            operation = users.front().operation;
            value = result;
        }
    }

    bool splitExpressions(std::span<const OperationId> candidates, bool retryAliases = false)
    {
        bool changed = false;
        for (const auto op : candidates) {
            if (!op || graph_.opResults(op).size() != 1 || !splitEligibleKind(graph_.opKind(op))) continue;
            const auto result = graph_.opResults(op)[0];
            // No proper nonempty bit interval exists inside a one-bit value.
            // Shared one-bit constants can have millions of users/owners;
            // do not build source witnesses for an impossible split.
            if (graph_.valueWidth(result) <= 1) continue;
            if (!scalarUnsignedLogic(graph_, result) && graph_.opKind(op) != ::wolvrix::lib::dialect::grh::op::combArrayUpdate) continue;
            // A port binding is an observable whole-value use even though it
            // is not represented in the operation use-list.
            if (graph_.valueIsOutput(result) || graph_.valueIsInout(result)) continue;
            if (graph_.semanticTree() && graph_.valueSemanticIds(result).empty()) continue;
            if ((!graph_.semanticTree() && splitCandidates_.contains(op)) || graph_.valueUsers(result).empty()) continue;
            const bool array = graph_.opKind(op) == ::wolvrix::lib::dialect::grh::op::combArrayUpdate;
            if (!array && std::any_of(graph_.valueUsers(result).begin(), graph_.valueUsers(result).end(), [&](auto use) {
                const auto results = graph_.opResults(use.operation);
                return std::any_of(results.begin(), results.end(), [&](auto value) {
                    return !graph_.valueLogicalType(value).shape.empty();
                });
            })) continue;
            const std::vector<SemanticId> owners(graph_.valueSemanticIds(result).begin(), graph_.valueSemanticIds(result).end());
            const std::vector<ValueUser> allUsers(graph_.valueUsers(result).begin(), graph_.valueUsers(result).end());
            const std::unordered_set<SemanticId> ownerSet(owners.begin(), owners.end());
            std::unordered_map<SemanticId, std::set<SemanticId>> forwardSources;
            std::unordered_map<SemanticId, std::set<SemanticId>> referenceConsumers;
            for (const auto& edge : graph_.semanticBoundaryUsesForValue(result)) {
                if (!ownerSet.contains(edge.source)) continue;
                if (!edge.user) forwardSources[edge.target].insert(edge.source);
                if (edge.target) referenceConsumers[edge.source].insert(edge.target);
            }
            const auto witness = [&](ValueUser use) {
                std::set<SemanticId> selected;
                for (const auto& edge : graph_.semanticBoundaryUsesForOperation(use.operation))
                    if (edge.value == result && edge.operandIndex == use.operandIndex &&
                        ownerSet.contains(edge.source)) selected.insert(edge.source);
                for (const auto target : graph_.opSemanticIds(use.operation))
                    if (const auto found = forwardSources.find(target); found != forwardSources.end())
                        selected.insert(found->second.begin(), found->second.end());
                if (selected.empty() && owners.size() == 1) selected.insert(owners.front());
                return selected;
            };
            // Resolve the same native slot once, before any plan rewrites it.
            // Scanning every value boundary for each user and each alias is
            // quadratic in fanout and repeats identical provenance work.
            std::unordered_map<SemanticId, std::vector<ValueUser>> selectedUsers;
            ProjectedSources projectedSources;
            std::unordered_set<SemanticId> ambiguousOwners;
            bool unresolved = false;
            for (const auto use : allUsers) {
                ++selectionUserVisits_;
                const auto sources = witness(use);
                if (sources.empty()) {
                    // UsedBits can attach the semantic edge to the narrowed value
                    // consumed after a slice, leaving the slice's input slot bare.
                    const auto source = owners.size() > 1 && staticSlice(graph_, use.operation, result) ?
                        projectedUseSource(use.operation, ownerSet, referenceConsumers) : 0;
                    if (!source) unresolved = true;
                    else {
                        selectedUsers[source].push_back(use);
                        projectedSources.emplace(use.operation, source);
                    }
                } else if (sources.size() > 1) ambiguousOwners.insert(sources.begin(), sources.end());
                else selectedUsers[*sources.begin()].push_back(use);
            }
            struct Plan { SemanticId owner; std::vector<Range> ranges; std::vector<ValueUser> users; };
            std::vector<Plan> plans;
            const auto targets = owners.empty() ? std::vector<SemanticId>{0} : owners;
            for (const auto target : targets) {
                if (splitChildIds_.contains(target)) continue;
                if (target && processedOwners_.contains(target)) continue;
                const auto request = retryAliases ? aliasSourceRanges_.find(target) : aliasSourceRanges_.end();
                if (retryAliases && (request == aliasSourceRanges_.end() || request->second.empty())) continue;
                if (target && std::any_of(graph_.semanticTree()->operations(target).begin(),
                    graph_.semanticTree()->operations(target).end(), [&](const auto member) {
                        return ::wolvrix::lib::dialect::grh::isRegisterWritePortKind(graph_.opKind({member.index, member.generation, graph_.id()}));
                    })) continue;
                std::vector<ValueUser> selected;
                if (!target) selected = allUsers;
                else {
                    // A missing witness rejects every named plan; multiple
                    // candidates reject only their original candidate owners.
                    // A retry has exact witnesses for its projected alias
                    // children. Other co-anchors can retain the original
                    // value and its unresolved consumers.
                    if ((unresolved && (!retryAliases || owners.size() == 1)) ||
                        ambiguousOwners.contains(target)) continue;
                    if (const auto found = selectedUsers.find(target); found != selectedUsers.end())
                        selected = found->second;
                }
                // With multiple source owners, component() cannot attribute
                // a reference without that consumer's native source row.
                // Other physical users therefore contribute no ranges. Keep
                // the singleton fallback and anonymous graph path unchanged.
                const auto* consumers = owners.size() > 1 ? &referenceConsumers[target] : nullptr;
                auto ranges = retryAliases ? request->second : array ? demandedRanges(result, selected) :
                    greedyPlan(graph_.valueWidth(result), referenceRanges(std::span<const ValueId>(&result, 1),
                        target, consumers, projectedSources.empty() ? nullptr : &projectedSources),
                        component<false>(result, target, 0, {}, true));
                plans.push_back({target, std::move(ranges), std::move(selected)});
            }
            for (const auto& plan : plans) {
                const auto& ranges = plan.ranges;
                if (ranges.empty() || (ranges.size() == 1 && ranges.front().low == 0 &&
                                       ranges.front().high == graph_.valueWidth(result))) continue;
                clearProducerComponents();
                std::vector<SliceUse> users;
                std::unordered_set<OperationId, OperationIdHash> projectionUsers;
                struct ForwardedUse { SliceUse slice; SemanticBoundaryUse edge; };
                std::vector<ForwardedUse> forwarded;
                const bool singleAnchor = plan.owner && !semanticSplits_.contains(plan.owner) &&
                    graph_.semanticTree()->anchors(plan.owner).size() == 1;
                for (const auto use : plan.users) {
                    const auto range = projectionRange(use.operation, result);
                    if (range) {
                        users.push_back({use.operation, *range});
                        projectionUsers.insert(use.operation);
                    }
                    if (!singleAnchor || use.operandIndex != 0 ||
                        (range && std::ranges::find(ranges, *range) != ranges.end())) continue;
                    const auto slice = forwardedSlice(use.operation, result, range.has_value());
                    if (!slice || std::ranges::find(ranges, slice->range) == ranges.end()) continue;
                    const auto owners = graph_.opSemanticIds(slice->op);
                    for (const auto& edge : graph_.semanticBoundaryUsesForOperation(use.operation)) {
                        if (edge.kind != "data" || edge.source != plan.owner || edge.target == plan.owner ||
                            edge.value != result ||
                            edge.operandIndex != 0 || std::ranges::find(owners, edge.target) == owners.end()) continue;
                        forwarded.push_back({*slice, edge});
                    }
                }
                snapshotValueSources(result);
                projectionRoot_ = result;
                projectionContext_ = op;
                std::vector<std::pair<Range, ValueId>> pieces;
                for (const auto range : ranges) {
                    const auto part = sliceValue(result, range.low, range.high - range.low);
                    if (part) pieces.emplace_back(range,
                        isolateForwardEndpoint(part, rootForward(result, range), plan.owner));
                }
                if (pieces.size() != ranges.size()) continue;
                splitCandidates_.insert(op);
                if (plan.owner) processedOwners_.insert(plan.owner);
                for (const auto& [user, range] : users) {
                    const auto replacement = assemble(pieces, range, graph_.valueLogicalType(graph_.opResults(user)[0]), plan.owner);
                    if (!replacement) continue;
                    if (rewriteSliceUser(user, replacement, plan.owner, range)) {
                        if (projectedSources.contains(user)) rewrittenProjectedUses_.insert(user);
                        changed = true;
                        ++rewrites_;
                    }
                }
                for (const auto& [slice, edge] : forwarded) {
                    const auto part = std::ranges::find(pieces, slice.range, &std::pair<Range, ValueId>::first)->second;
                    if (rewriteSliceUser(slice.op, part, plan.owner, slice.range)) {
                        recordOperandOrigin(slice.op, 0, operandOrigin(edge.user, 0));
                        projectionUsers.insert(edge.user);
                        changed = true;
                        ++rewrites_;
                    }
                }
                ValueId whole;
                for (const auto use : plan.users) {
                    if (projectionRange(use.operation, result)) continue;
                    // Projection users above have become Assign operations,
                    // so recognize those original users before whole rebuild.
                    if (projectionUsers.contains(use.operation)) continue;
                    if (!whole) whole = assemble(pieces, {0, graph_.valueWidth(result)}, graph_.valueLogicalType(result), plan.owner);
                    if (!whole) throw std::invalid_argument("split-nodes cannot reconstruct a whole scalar user");
                    for (const auto owner : graph_.opSemanticIds(use.operation)) {
                        snapshotSources(owner);
                        claimOperation(graph_.valueDef(whole), owner);
                    }
                    recordOperandOrigin(use.operation, use.operandIndex, operandOrigin(use.operation, use.operandIndex));
                    graph_.replaceOperand(use.operation, use.operandIndex, whole);
                    if (plan.owner)
                        reconstructionSources_[use.operation][use.operandIndex] = {plan.owner, {0, graph_.valueWidth(result)}};
                    changed = true;
                    ++rewrites_;
                }
                if (plan.owner || graph_.valueUsers(result).empty()) splitSemanticValue(result, pieces, plan.owner);
                if (!forwarded.empty()) {
                    const auto& children = semanticSplits_.at(plan.owner).children;
                    for (const auto& [slice, edge] : forwarded) {
                        if (!projectionUsers.contains(edge.user)) continue;
                        const auto child = std::ranges::find(children, slice.range, &Child::range);
                        addBoundary({child->id, edge.target, child->value, slice.op, 0, edge.kind},
                                    "split-forwarded-projection");
                    }
                }
            }
        }
        return changed;
    }

    bool retryAliasSources()
    {
        bool changed = false;
        while (!aliasSourceRetries_.empty()) {
            std::vector<OperationId> candidates;
            candidates.swap(aliasSourceRetries_);
            queuedAliasSources_.clear();
            changed = splitExpressions(candidates, true) || changed;
        }
        return changed;
    }
    struct Origin {
        OperationId operation;
        uint32_t slot = std::numeric_limits<uint32_t>::max();
        ValueId value;
    };

    struct ReconstructionSource {
        SemanticId parent = 0;
        Range range;
    };

    struct SliceKey {
        ValueId value;
        int64_t low = 0;
        int64_t width = 0;
        OperationId context;
        OperationId user;
        uint32_t slot = std::numeric_limits<uint32_t>::max();

        friend bool operator==(const SliceKey&, const SliceKey&) = default;
    };

    struct SliceKeyHash {
        std::size_t operator()(const SliceKey& key) const noexcept {
            std::size_t seed = ValueIdHash{}(key.value);
            seed = seed * 1315423911u + static_cast<std::size_t>(key.low);
            seed = seed * 1315423911u + static_cast<std::size_t>(key.width);
            seed = seed * 1315423911u + OperationIdHash{}(key.context);
            seed = seed * 1315423911u + OperationIdHash{}(key.user);
            seed = seed * 1315423911u + key.slot;
            return seed;
        }
    };

    struct Projection {
        ValueId value;
        std::optional<Origin> forward;
    };

    Origin operandOrigin(OperationId operation, std::size_t slot) const
    {
        if (const auto found = operandOrigins_.find(operation); found != operandOrigins_.end())
            if (const auto original = found->second.find(static_cast<uint32_t>(slot)); original != found->second.end())
                return original->second;
        return {operation, static_cast<uint32_t>(slot), graph_.opOperands(operation)[slot]};
    }

    void recordOperandOrigin(OperationId operation, std::size_t slot, Origin origin)
    {
        if (origin.operation) operandOrigins_[operation][static_cast<uint32_t>(slot)] = origin;
    }

    void addBoundary(SemanticBoundaryUse use, std::string_view phase)
    {
        try {
            graph_.addSemanticBoundaryUse(use);
        } catch (const std::invalid_argument& error) {
            const auto describe = [&](SemanticId id) {
                const bool live = graph_.semanticTree() && graph_.semanticTree()->contains(id);
                std::string name = live ? std::string(graph_.semanticTree()->name(id)) : "<unknown>";
                if (!live) if (const auto split = semanticSplits_.find(id); split != semanticSplits_.end())
                    name = split->second.name;
                return std::to_string(id) + " live=" + (live ? "true" : "false") + " name=" + name;
            };
            throw std::invalid_argument(std::string(error.what()) + " phase=" + std::string(phase) +
                " source={" + describe(use.source) + "} target={" + describe(use.target) +
                "} kind=" + use.kind + " value=" + std::to_string(use.value.index) +
                " user=" + std::to_string(use.user.index) + " slot=" + std::to_string(use.operandIndex));
        }
    }

    bool appendNativeEdges(Origin origin, SemanticId parent, SemanticId owner, ValueId value,
                           OperationId user = {}, uint32_t slot = std::numeric_limits<uint32_t>::max())
    {
        // A projected operand still belongs to the implementation cone. A
        // rewritten original slot may instead hold its full reconstruction;
        // exact recorded slot transport, rather than alias membership, proves
        // that replacement still has the same native source endpoint.
        bool completeEndpoint = origin.value == value;
        if (!completeEndpoint && origin.operation && graph_.sameValueType(origin.value, value) &&
            !retiredWriters_.contains(origin.operation)) {
            const auto operation = operandOrigins_.find(origin.operation);
            if (operation != operandOrigins_.end()) {
                const auto original = operation->second.find(origin.slot);
                if (original != operation->second.end() && original->second.value == origin.value) {
                    const auto operands = graph_.opOperands(origin.operation);
                    completeEndpoint = origin.slot < operands.size() && operands[origin.slot] == value;
                }
            }
        }
        const auto found = nativeIncoming_.find(parent);
        if (found == nativeIncoming_.end()) return false;
        bool boundary = false;
        // FIRRTL also publishes explicit forward references before a physical
        // consumer slot exists. The original target and exact value still
        // identify the source; value membership never supplies extra aliases.
        for (const auto& edge : found->second)
            if (edge.source != parent && edge.value == origin.value &&
                (!edge.user || (edge.user == origin.operation && edge.operandIndex == origin.slot))) {
                if (completeEndpoint) {
                    boundary = true;
                    if (edge.source == owner) continue;
                    // Keep the live row under Graph's operand transport. A
                    // later producer or state retry can rewrite this user.
                    addBoundary({edge.source, owner, value, user, slot, edge.kind}, "native-forward");
                } else if (const auto split = semanticSplits_.find(edge.source); split != semanticSplits_.end()) {
                    // A narrowed reconstruction no longer denotes the whole
                    // original source. Its native witness selects the parent;
                    // the recorded child values select actual source slots.
                    for (const auto& child : split->second.children) {
                        std::vector<std::pair<OperationId, uint32_t>> uses;
                        std::unordered_set<OperationId, OperationIdHash> seen;
                        findChildUses(value, child, user, slot, uses, seen, owner);
                        boundary = boundary || !uses.empty();
                        for (const auto& [operation, operand] : uses)
                            if (child.id != owner)
                                addBoundary({child.id, owner, child.value, operation, operand, edge.kind}, "native-child");
                    }
                }
            }
        return boundary;
    }

    bool nativeSourceAt(Origin origin) const
    {
        for (const auto owner : graph_.opSemanticIds(origin.operation))
            if (const auto found = nativeIncoming_.find(owner); found != nativeIncoming_.end())
                for (const auto& edge : found->second)
                    if (edge.source != owner && edge.value == origin.value &&
                        (!edge.user || (edge.user == origin.operation && edge.operandIndex == origin.slot))) return true;
        return false;
    }

    ValueId sliceOperand(OperationId operation, std::size_t slot, int64_t low, int64_t width)
    {
        return sliceValue(graph_.opOperands(operation)[slot], low, width, operandOrigin(operation, slot));
    }

    std::optional<uint64_t> constantInteger(ValueId value) const
    {
        return detail::constantIndexImpl(graph_, value, true, twoState_);
    }

    std::optional<Range> projectionRange(OperationId operation, ValueId source) const
    {
        if (const auto range = staticSlice(graph_, operation, source)) return range;
        if (graph_.opKind(operation) != ::wolvrix::lib::dialect::grh::op::sliceArray || graph_.opResults(operation).size() != 1)
            return std::nullopt;
        const auto operands = graph_.opOperands(operation);
        const auto type = graph_.valueLogicalType(source);
        if (operands.size() < 2 || operands.front() != source || operands.size() - 1 > type.shape.size())
            return std::nullopt;
        int64_t offset = 0, width = type.width;
        for (std::size_t axis = 0; axis + 1 < operands.size(); ++axis) {
            const auto index = constantInteger(operands[axis + 1]);
            if (!index || *index >= static_cast<uint64_t>(type.shape[axis])) return std::nullopt;
            width /= type.shape[axis];
            offset += static_cast<int64_t>(*index) * width;
        }
        return Range{offset, offset + width};
    }

    ValueId pure(OperationKind kind, const LogicalType& type, std::span<const ValueId> operands)
    {
        const auto operation = graph_.createOperation(kind);
        const auto result = graph_.createValue(type);
        for (const auto operand : operands) graph_.addOperand(operation, operand);
        graph_.addResult(operation, result);
        generated_.insert(operation);
        return result;
    }

    ValueId constant(int32_t width, uint64_t number, LogicDomain domain)
    {
        const auto result = pure(::wolvrix::lib::dialect::grh::op::constant,
            {ValueType::Logic, width, false, domain, {}}, {});
        graph_.setAttr(graph_.valueDef(result), "constValue",
            slang::SVInt(width, number, false).toString(slang::LiteralBase::Hex, true, width));
        return result;
    }

    ValueId assemble(const std::vector<std::pair<Range, ValueId>>& pieces, Range range,
                     LogicalType type, SemanticId parent = 0)
    {
        std::vector<ValueId> operands;
        std::vector<Range> sources;
        int64_t cursor = range.low;
        // Callers append nonoverlapping pieces in ascending source order.
        const auto first = std::lower_bound(pieces.begin(), pieces.end(), range.low,
            [](const auto& piece, int64_t low) { return piece.first.high <= low; });
        for (auto current = first; current != pieces.end() && current->first.low < range.high; ++current) {
            const auto& [piece, value] = *current;
            if (piece.low > cursor) return {};
            const auto low = std::max(piece.low, range.low), high = std::min(piece.high, range.high);
            const bool wholePiece = low == piece.low && high == piece.high;
            const auto operand = wholePiece ? value : makeSliceView(value, low - piece.low, high - low);
            if (parent && !wholePiece) reconstructionSources_[graph_.valueDef(operand)][0] = {parent, piece};
            operands.push_back(operand);
            if (parent) sources.push_back({low, high});
            cursor = high;
        }
        if (cursor != range.high || operands.empty()) return {};
        std::reverse(operands.begin(), operands.end());
        if (operands.size() == 1 && graph_.valueLogicalType(operands.front()) == type) return operands.front();
        const auto result = pure(operands.size() == 1 ? ::wolvrix::lib::dialect::grh::op::assign : ::wolvrix::lib::dialect::grh::op::concat, type, operands);
        if (parent) for (std::size_t slot = 0; slot < operands.size(); ++slot)
            reconstructionSources_[graph_.valueDef(result)][static_cast<uint32_t>(slot)] =
                {parent, sources[sources.size() - slot - 1]};
        return result;
    }

    ValueId projectArrayUpdate(ValueId value, int64_t low, int64_t width)
    {
        const auto operation = graph_.valueDef(value);
        const auto type = graph_.valueLogicalType(value);
        const auto leafWidth = type.leafWidth();
        // Borrowed view spans must not survive any arena mutation.
        const ::wolvrix::lib::dialect::grh::CombArrayUpdateView view(graph_, operation);
        struct Update { ValueId enable, data; std::vector<ValueId> indices; std::size_t firstSlot; };
        std::vector<Update> updates;
        std::size_t nextSlot = 1;
        for (const auto entry : view) {
            updates.push_back({entry.enable, entry.data, {entry.indices.begin(), entry.indices.end()}, nextSlot});
            nextSlot += entry.indices.size() + 2;
        }
        std::vector<std::pair<Range, ValueId>> leaves;
        std::vector<std::optional<Origin>> leafForwards;
        for (int64_t begin = low; begin < low + width;) {
            const auto leaf = begin / leafWidth;
            const auto local = begin % leafWidth;
            const auto count = std::min<int64_t>(low + width - begin, leafWidth - local);
            auto result = sliceOperand(operation, 0, begin, count);
            auto resultForward = lastForward_;
            std::vector<int64_t> coordinates(type.shape.size());
            auto remainder = leaf;
            for (std::size_t axis = type.shape.size(); axis-- > 0;) {
                coordinates[axis] = remainder % type.shape[axis];
                remainder /= type.shape[axis];
            }
            for (const auto& update : updates) {
                if (constantInteger(update.enable) == 0) continue;
                auto match = update.enable;
                std::optional<Origin> matchOrigin = operandOrigin(operation, update.firstSlot);
                int64_t suffixLeaves = type.width / leafWidth;
                bool impossible = false;
                for (std::size_t axis = 0; axis < update.indices.size(); ++axis) {
                    suffixLeaves /= type.shape[axis];
                    const auto index = update.indices[axis];
                    if (const auto known = constantInteger(index)) {
                        if (*known != static_cast<uint64_t>(coordinates[axis])) { impossible = true; break; }
                        continue;
                    }
                    const auto indexWidth = graph_.valueWidth(index);
                    const auto coordinateWidth = std::max<int32_t>(1, std::bit_width(static_cast<uint64_t>(coordinates[axis])));
                    const auto comparisonWidth = std::max(indexWidth, coordinateWidth);
                    auto extended = index;
                    if (indexWidth != comparisonWidth) {
                        const auto high = constant(comparisonWidth - indexWidth, 0, graph_.valueDomain(index));
                        const std::array extensionOperands{high, index};
                        extended = pure(::wolvrix::lib::dialect::grh::op::concat,
                            {ValueType::Logic, comparisonWidth, false, graph_.valueDomain(index), {}},
                            extensionOperands);
                        recordOperandOrigin(graph_.valueDef(extended), 1,
                            operandOrigin(operation, update.firstSlot + 1 + axis));
                    }
                    const auto coordinate = constant(comparisonWidth, coordinates[axis], graph_.valueDomain(index));
                    const std::array equalOperands{extended, coordinate};
                    const auto equal = pure(::wolvrix::lib::dialect::grh::op::eq,
                        {ValueType::Logic, 1, false, type.domain, {}}, equalOperands);
                    if (extended == index) recordOperandOrigin(graph_.valueDef(equal), 0,
                        operandOrigin(operation, update.firstSlot + 1 + axis));
                    const std::array matchOperands{match, equal};
                    match = pure(::wolvrix::lib::dialect::grh::op::bitAnd,
                        {ValueType::Logic, 1, false, type.domain, {}}, matchOperands);
                    if (matchOrigin) recordOperandOrigin(graph_.valueDef(match), 0, *matchOrigin);
                    matchOrigin.reset();
                }
                if (impossible) continue;
                const auto payload = sliceOperand(operation, update.firstSlot + update.indices.size() + 1,
                    (leaf % suffixLeaves) * leafWidth + local, count);
                const auto payloadForward = lastForward_;
                if (constantInteger(match) == 1) { result = payload; resultForward = payloadForward; }
                else {
                    const std::array operands{match, payload, result};
                    result = pure(::wolvrix::lib::dialect::grh::op::mux,
                        {ValueType::Logic, static_cast<int32_t>(count), false, type.domain, {}}, operands);
                    const auto mux = graph_.valueDef(result);
                    if (matchOrigin) recordOperandOrigin(mux, 0, *matchOrigin);
                    if (payloadForward) recordOperandOrigin(mux, 1, *payloadForward);
                    if (resultForward) recordOperandOrigin(mux, 2, *resultForward);
                    resultForward.reset();
                }
            }
            leaves.emplace_back(Range{begin, begin + count}, result);
            leafForwards.push_back(resultForward);
            begin += count;
        }
        const auto result = assemble(leaves, {low, low + width},
            {ValueType::Logic, static_cast<int32_t>(width), false, type.domain, {}});
        lastForward_ = leaves.size() == 1 && result == leaves.front().second ? leafForwards.front() : std::nullopt;
        if (!lastForward_) if (const auto producer = graph_.valueDef(result); producer && generated_.contains(producer))
            for (std::size_t slot = 0; slot < leaves.size(); ++slot)
                if (leafForwards[leaves.size() - slot - 1])
                    recordOperandOrigin(producer, slot, *leafForwards[leaves.size() - slot - 1]);
        return result;
    }

    ValueId projectKnownShift(OperationId operation, ValueId source, int64_t low, int64_t width, uint64_t shift,
                              bool left, LogicDomain domain)
    {
        const int64_t sourceWidth = graph_.valueWidth(source);
        if (shift >= static_cast<uint64_t>(sourceWidth + low + width))
            return constant(static_cast<int32_t>(width), 0, domain);
        const int64_t displacement = static_cast<int64_t>(shift);
        const int64_t begin = std::max<int64_t>(low, left ? displacement : 0);
        const int64_t end = std::min<int64_t>(low + width, left ? sourceWidth + displacement : sourceWidth - displacement);
        if (begin >= end) return constant(static_cast<int32_t>(width), 0, domain);
        std::vector<std::pair<Range, ValueId>> pieces;
        if (low < begin) pieces.emplace_back(Range{low, begin}, constant(begin - low, 0, domain));
        pieces.emplace_back(Range{begin, end}, sliceOperand(operation, 0,
            left ? begin - displacement : begin + displacement, end - begin));
        const auto sourceForward = lastForward_;
        if (end < low + width) pieces.emplace_back(Range{end, low + width}, constant(low + width - end, 0, domain));
        const auto result = assemble(pieces, {low, low + width},
            {ValueType::Logic, static_cast<int32_t>(width), false, domain, {}});
        lastForward_ = pieces.size() == 1 && result == pieces.front().second ? sourceForward : std::nullopt;
        if (!lastForward_ && sourceForward)
            recordOperandOrigin(graph_.valueDef(result), end < low + width ? 1 : 0, *sourceForward);
        return result;
    }

    struct Child {
        Range range;
        SemanticId id = 0;
        ValueId value;
        SemanticId parent = 0;
    };

    struct NodeSplit {
        SemanticId parent = 0;
        std::string name;
        ValueId source;
        std::vector<SemanticBinding> bindings;
        std::vector<Child> children;
    };

    std::string childName(SemanticId parent, Range range)
    {
        const auto& tree = *graph_.semanticTree();
        const auto path = tree.node(parent).parent;
        auto name = std::string(tree.name(parent)) + "$" + std::to_string(range.high - 1) + "_" +
                    std::to_string(range.low);
        while (tree.findNode(path, name) || reservedNames_.contains({path, name})) name += "_0";
        reservedNames_.emplace(path, name);
        return name;
    }

    std::optional<Origin> rootForward(ValueId source, Range range) const
    {
        const SliceKey key{source, range.low, range.high - range.low, projectionContext_, {},
                           std::numeric_limits<uint32_t>::max()};
        const auto found = rootForwards_.find(key);
        return found == rootForwards_.end() ? std::nullopt : found->second;
    }

    void claimOperation(OperationId operation, SemanticId owner)
    {
        pendingOpMembers_[operation].push_back(owner);
    }

    void publishOperationMembers()
    {
        for (auto& [operation, owners] : pendingOpMembers_) {
            owners.erase(std::remove_if(owners.begin(), owners.end(), [&](SemanticId owner) {
                return !graph_.semanticTree()->contains(owner);
            }), owners.end());
            // The graph merges each batch once and preserves first-seen order.
            graph_.addOpSemanticIds(operation, owners);
        }
        pendingOpMembers_.clear();
    }

    void claimCone(ValueId value, SemanticId owner, SemanticId parent, std::optional<Origin> forward = std::nullopt,
                   OperationId user = {}, uint32_t slot = std::numeric_limits<uint32_t>::max())
    {
        if (forward && appendNativeEdges(*forward, parent, owner, value, user, slot)) return;
        std::vector<ValueId> pending{value};
        std::unordered_set<OperationId, OperationIdHash> seen;
        while (!pending.empty()) {
            const auto current = pending.back();
            pending.pop_back();
            const auto operation = graph_.valueDef(current);
            if (!operation || !seen.insert(operation).second) continue;
            if (!generated_.contains(operation)) {
                if (operationEffect(graph_, operation) != OpEffect::Pure) continue;
                // A shared literal can have millions of owners. Inspect this
                // parent's local members rather than that global owner list.
                const auto members = graph_.semanticTree()->operations(parent);
                if (std::none_of(members.begin(), members.end(), [&](const auto member) {
                    return member.index == operation.index && member.generation == operation.generation;
                })) continue;
            }
            claimOperation(operation, owner);
            const auto operands = graph_.opOperands(operation);
            if (const auto source = indexedReadSources_.find(operation); source != indexedReadSources_.end()) {
                addBoundary({source->second, owner, operands.front(), operation, 0, "data"}, "indexed-read");
                continue;
            }
            for (std::size_t slot = 0; slot < operands.size(); ++slot) {
                const auto operand = operands[slot];
                const auto origin = operandOrigin(operation, slot);
                if (!appendNativeEdges(origin, parent, owner, operand, operation, static_cast<uint32_t>(slot)))
                    pending.push_back(operand);
            }
        }
    }

    ValueId namedIndexedRegisterRead(ValueId value, OperationId read, SemanticId parent)
    {
        const auto incoming = nativeIncoming_.find(parent);
        if (incoming == nativeIncoming_.end()) return {};
        SemanticId source = 0;
        for (const auto& edge : incoming->second) {
            if (edge.user != read || edge.value != value || edge.kind != "data" ||
                edge.operandIndex != std::numeric_limits<uint32_t>::max() || edge.source == parent) continue;
            if (source && source != edge.source) return {};
            source = edge.source;
        }
        if (!source || !graph_.semanticTree()->contains(source)) return {};
        const auto anchors = graph_.semanticNodeAnchors(source);
        if (anchors.size() != 1) return {};
        const auto base = anchors.front();
        const auto baseRead = graph_.valueDef(base);
        if (!baseRead || graph_.opKind(baseRead) != ::wolvrix::lib::dialect::grh::op::registerReadPort) return {};
        const auto symbol = readAttribute<std::string>(graph_, read, "regSymbol");
        if (!symbol || readAttribute<std::string>(graph_, baseRead, "regSymbol") != symbol) return {};

        auto type = graph_.valueLogicalType(base);
        const auto indices = graph_.opOperands(read);
        if (indices.empty() || indices.size() != type.shape.size()) return {};
        for (std::size_t axis = 0; axis < indices.size(); ++axis) {
            const auto coordinate = detail::constantIndex(graph_, indices[axis]);
            if (!coordinate || *coordinate >= static_cast<uint64_t>(type.shape[axis])) return {};
        }
        type.width = type.leafWidth();
        type.shape.clear();
        if (type != graph_.valueLogicalType(value)) return {};
        // The original read boundary identifies this occurrence of the
        // register. Expose its static index on the split child.
        slang::SmallVector<ValueId, 4> operands{base};
        operands.append(indices.begin(), indices.end());
        const auto indexed = pure(::wolvrix::lib::dialect::grh::op::sliceArray, type, operands);
        indexedReadSources_.emplace(graph_.valueDef(indexed), source);
        return indexed;
    }

    ValueId isolateForwardEndpoint(ValueId value, std::optional<Origin> forward, SemanticId parent)
    {
        if (!graph_.semanticTree()) return value;
        const auto producer = graph_.valueDef(value);
        if (forward && producer && graph_.opKind(producer) == ::wolvrix::lib::dialect::grh::op::registerReadArrayPort)
            if (const auto indexed = namedIndexedRegisterRead(value, producer, parent)) return indexed;
        // Even a one-bit producer may have a separately named RHS. Give the
        // child a forwarding slot so that alias analysis can retire its name.
        bool isolate = producer && graph_.valueWidth(value) == 1 && forward &&
            forward->value == value && nativeSourceAt(*forward);
        if (!isolate && producer && originalCandidates_.contains(producer) && !generated_.contains(producer) &&
            graph_.valueWidth(value) > 1 && scalarUnsignedLogic(graph_, value)) {
            auto [entry, added] = forwardedEndpointIsolation_.try_emplace(value, false);
            if (added) {
                const bool stateRead = graph_.opKind(producer) == ::wolvrix::lib::dialect::grh::op::registerReadPort;
                entry->second = stateRead || (splitEligibleKind(graph_.opKind(producer)) &&
                    !graph_.valueIsOutput(value) && !graph_.valueIsInout(value) &&
                    std::none_of(graph_.valueUsers(value).begin(), graph_.valueUsers(value).end(), [&](auto use) {
                        const auto results = graph_.opResults(use.operation);
                        return std::any_of(results.begin(), results.end(), [&](auto result) {
                            return !graph_.valueShape(result).empty();
                        });
                    }));
            }
            // New scalar forwarding slots do not change port/shape eligibility.
            // Shared endpoints must not rescan their growing use list per child.
            isolate = entry->second;
        }
        if (isolate) {
            // A whole projection can borrow an original producer endpoint.
            // Give its new logical child a real forwarding slot before that
            // producer is independently split or rewritten as state members.
            const auto wrapper = pure(::wolvrix::lib::dialect::grh::op::assign, graph_.valueLogicalType(value), std::array{value});
            if (forward) recordOperandOrigin(graph_.valueDef(wrapper), 0, *forward);
            return wrapper;
        }
        return value;
    }

    Child addChild(NodeSplit& split, Range range, ValueId value, bool anchor = true)
    {
        const auto parentPath = graph_.semanticTree()->node(split.parent).parent;
        const auto name = childName(split.parent, range);
        const auto child = graph_.addSemanticNode({0, parentPath, name, {},
                                                  anchor ? std::vector<ValueId>{value} : std::vector<ValueId>{}});
        splitChildIds_.insert(child);
        graph_.recordSemanticNodeBitSlice(split.parent, child, range.low, range.high - range.low);
        if (anchor) claimCone(value, child, split.parent, rootForward(split.source, range));
        split.children.push_back({range, child, value, split.parent});
        return split.children.back();
    }

    NodeSplit& prepareNode(SemanticId parent, ValueId source)
    {
        if (splitChildIds_.contains(parent))
            throw std::invalid_argument("split-nodes cannot re-plan a child introduced by this pass: " +
                std::to_string(parent));
        auto [entry, added] = semanticSplits_.try_emplace(parent);
        if (added) {
            entry->second.parent = parent;
            entry->second.name = graph_.semanticTree()->name(parent);
            entry->second.source = source;
            entry->second.bindings = graph_.semanticBindingsForNode(parent);
        }
        return entry->second;
    }

    void splitSemanticValue(ValueId source, const std::vector<std::pair<Range, ValueId>>& pieces, SemanticId selected = 0)
    {
        if (!graph_.semanticTree()) return;
        const std::vector<SemanticId> owners(graph_.valueSemanticIds(source).begin(), graph_.valueSemanticIds(source).end());
        for (const auto owner : owners) {
            if (selected && owner != selected) continue;
            if (semanticSplits_.contains(owner)) continue;
            const auto anchors = graph_.semanticNodeAnchors(owner);
            if (std::any_of(anchors.begin(), anchors.end(), [&](ValueId anchor) { return anchor != source; })) {
                // This is an internal projection of a still-existing Node,
                // rather than replacement of its complete source endpoint.
                for (const auto& [range, value] : pieces)
                    claimCone(value, owner, owner, rootForward(source, range));
                continue;
            }
            auto& split = prepareNode(owner, source);
            for (const auto& [range, value] : pieces) addChild(split, range, value);

            queueAliasSource(split);
        }
    }

    void queueAliasSource(const NodeSplit& split)
    {
        const auto assignment = graph_.valueDef(split.source);
        if (split.children.size() < 2 || graph_.opKind(assignment) != ::wolvrix::lib::dialect::grh::op::assign ||
            !scalarUnsignedLogic(graph_, split.source)) return;
        const auto args = graph_.opOperands(assignment);
        if (args.size() != 1 || !graph_.sameValueType(split.source, args.front())) return;
        auto input = args.front();
        Range sourceRange{0, graph_.valueWidth(input)};
        if (graph_.valueSemanticIds(input).empty() && !graph_.valueIsInput(input) &&
            !graph_.valueIsOutput(input) && !graph_.valueIsInout(input) &&
            graph_.semanticBindingsForValue(input).empty()) {
            const auto projection = graph_.valueDef(input);
            const auto projectionOperands = graph_.opOperands(projection);
            if (graph_.opKind(projection) != ::wolvrix::lib::dialect::grh::op::sliceStatic || projectionOperands.size() != 1) return;
            const auto base = projectionOperands.front();
            const auto range = staticSlice(graph_, projection, base);
            if (!range || range->high != graph_.valueWidth(base) || !scalarUnsignedLogic(graph_, base)) return;
            input = base;
            sourceRange = *range;
        }
        const auto producer = graph_.valueDef(input);
        const auto owners = graph_.valueSemanticIds(input);
        if (!producer || !originalCandidates_.contains(producer) || !splitEligibleKind(graph_.opKind(producer)) ||
            owners.empty()) return;
        std::vector<Range> ranges;
        ranges.reserve(split.children.size());
        SemanticId owner = 0;
        int64_t low = sourceRange.low;
        for (const auto& child : split.children) {
            const auto projection = graph_.valueDef(child.value);
            const auto range = staticSlice(graph_, projection, input);
            if (!range || range->low != low || range->low != sourceRange.low + child.range.low ||
                range->high != sourceRange.low + child.range.high) return;
            const auto edges = graph_.semanticBoundaryUsesForOperation(projection);
            SemanticId source = 0;
            for (const auto& edge : edges) {
                if (edge.target != child.id || edge.value != input ||
                    edge.operandIndex != 0 || edge.kind != "data") continue;
                if (source && source != edge.source) return;
                source = edge.source;
            }
            if (!source || (owner && owner != source)) return;
            owner = source;
            low = range->high;
            ranges.push_back(*range);
        }
        if (low != sourceRange.high || std::ranges::find(owners, owner) == owners.end() ||
            processedOwners_.contains(owner)) return;
        const auto anchors = graph_.semanticNodeAnchors(owner);
        if (anchors.size() != 1 || anchors.front() != input) return;
        // The source prefix outside this view need not become its own child.
        ranges.front().low = 0;
        // Reuse producer boundaries to connect matching alias children. A
        // downstream alias can have enough users to split without making the
        // same cut profitable in a whole-value upstream computation.
        const auto parts = component<false>(input, owner, 0, {}, true);
        auto requested = ranges.rbegin();
        auto boundary = graph_.valueWidth(input);
        for (const auto& part : parts) {
            boundary -= part.width;
            if (boundary == requested->low) ++requested;
            if (requested == ranges.rend() || boundary < requested->low) break;
        }
        if (requested != ranges.rend()) {
            if (sourceRange.low != 0 || owners.size() != 1 || graph_.valueIsOutput(input) ||
                graph_.valueIsInout(input)) return;
            auto projection = producer;
            if (graph_.opKind(producer) == ::wolvrix::lib::dialect::grh::op::assign) {
                const auto operands = graph_.opOperands(producer);
                if (operands.size() != 1 || !graph_.sameValueType(input, operands.front()) ||
                    !graph_.valueSemanticIds(operands.front()).empty()) return;
                projection = graph_.valueDef(operands.front());
            }
            if (!projection) return;
            const auto operands = graph_.opOperands(projection);
            if (operands.size() != 1) return;
            if (!staticSlice(graph_, projection, operands.front())) {
                // An earlier source split may have replaced this slice with
                // an assignment to a reconstructed range of its original input.
                const auto reconstructed = reconstructionSources_.find(projection);
                if (reconstructed == reconstructionSources_.end()) return;
                const auto slot = reconstructed->second.find(0);
                const auto original = operandOrigin(projection, 0);
                if (slot == reconstructed->second.end() ||
                    graph_.valueWidth(original.value) <= graph_.valueWidth(input) ||
                    slot->second.range.high - slot->second.range.low != graph_.valueWidth(input)) return;
            }
            const auto users = graph_.valueUsers(input);
            // A split alias replaces its full-width source reference with
            // narrower references. Count those references for a static slice
            // whose original assignment is its only remaining whole user.
            if (users.size() != split.children.size() + 1 ||
                std::ranges::none_of(users, [&](const auto use) { return use.operation == assignment; }) ||
                greedyPlan(graph_.valueWidth(input), ranges, parts) != ranges) return;
        }
        auto [request, inserted] = aliasSourceRanges_.try_emplace(owner, std::move(ranges));
        if (!inserted && request->second != ranges) request->second.clear();
        if (queuedAliasSources_.insert(producer).second) aliasSourceRetries_.push_back(producer);
    }

    SemanticBinding childBinding(const SemanticBinding& source, const NodeSplit& split, const Child& child)
    {
        auto binding = source;
        binding.semantic = child.id;
        const bool projectedValue = source.role == SemanticBindingRole::Value ||
            source.role == SemanticBindingRole::RegisterCurrent || source.role == SemanticBindingRole::RegisterNext;
        if (source.value && projectedValue) binding.value = child.value;
        if (binding.operation == graph_.valueDef(split.source)) binding.operation = graph_.valueDef(child.value);
        if (const auto members = stateDeclarationMembers_.find(binding.operation); members != stateDeclarationMembers_.end())
            binding.operation = members->second.at(child.range.low);
        if (!source.value || !projectedValue) return binding;
        const auto type = graph_.valueLogicalType(split.source);
        const auto leafWidth = type.leafWidth();
        int64_t local = child.range.low;
        if (!type.shape.empty()) {
            auto element = child.range.low / leafWidth;
            local %= leafWidth;
            if (binding.projection.empty()) binding.projection.assign(binding.shape.size(), -1);
            for (std::size_t axis = binding.shape.size(); axis-- > 0;)
                if (binding.projection[axis] < 0) {
                    binding.projection[axis] = element % binding.shape[axis];
                    element /= binding.shape[axis];
                }
        }
        const int64_t offset = int64_t(binding.sourceBitOffset) + local;
        const int64_t width = child.range.high - child.range.low;
        if (offset < 0 || offset > std::numeric_limits<int32_t>::max() || width <= 0 ||
            width > std::numeric_limits<int32_t>::max() || offset > binding.sourceWidth ||
            width > int64_t(binding.sourceWidth) - offset)
            throw std::invalid_argument("split-nodes source bit projection exceeds its original leaf");
        binding.sourceBitOffset = static_cast<int32_t>(offset);
        binding.sourceBitWidth = static_cast<int32_t>(width);
        return binding;
    }

    void findChildUses(ValueId value, const Child& child, OperationId user, uint32_t slot,
                       std::vector<std::pair<OperationId, uint32_t>>& uses,
                       std::unordered_set<OperationId, OperationIdHash>& seen, SemanticId target)
    {
        if (const auto operation = reconstructionSources_.find(user); operation != reconstructionSources_.end())
            if (const auto selected = operation->second.find(slot); selected != operation->second.end())
                if (selected->second.parent != child.parent || selected->second.range.high <= child.range.low ||
                    selected->second.range.low >= child.range.high) return;
        if (value == child.value) { uses.emplace_back(user, slot); return; }
        for (const auto owner : graph_.valueSemanticIds(value))
            if (splitChildIds_.contains(owner)) return;
        const auto producer = graph_.valueDef(value);
        if (!producer) return;
        if (rewrittenProjectedUses_.contains(producer)) {
            // The witnessed edge still names the old slice result. Its
            // rewritten input slot identifies the split source.
            if (seen.insert(producer).second)
                findChildUses(graph_.opOperands(producer).front(), child, producer, 0, uses, seen, target);
            return;
        }
        if (!generated_.contains(producer) || !seen.insert(producer).second) return;
        const auto before = uses.size();
        const auto operands = graph_.opOperands(producer);
        for (std::size_t index = 0; index < operands.size(); ++index)
            findChildUses(operands[index], child, producer, static_cast<uint32_t>(index), uses, seen, target);
        if (uses.size() != before) claimOperation(producer, target);
    }

    void finishSemanticSplits()
    {
        if (semanticSplits_.empty()) {
            publishOperationMembers();
            return;
        }
        // Snapshot only after the final rewrite. Earlier copies would retain
        // stale values when Graph transports the live user operand evidence.
        std::vector<SemanticBoundaryUse> edges;
        for (const auto& use : graph_.semanticBoundaryUses())
            if (semanticSplits_.contains(use.source) || semanticSplits_.contains(use.target)) edges.push_back(use);
        edges.insert(edges.end(), retiredWriterStateUpdates_.begin(), retiredWriterStateUpdates_.end());
        std::vector<SemanticBinding> bindings;
        for (const auto& [parent, split] : semanticSplits_)
            for (const auto& binding : split.bindings)
                for (const auto& child : split.children) {
                    auto projected = childBinding(binding, split, child);
                    if (const auto found = stateReadMembers_.find(binding.operation); found != stateReadMembers_.end()) {
                        projected.operation = found->second.at(child.range.low);
                        if (binding.value) projected.value = graph_.opResults(projected.operation).front();
                    }
                    if (const auto found = stateWriterMembers_.find(binding.operation); found != stateWriterMembers_.end()) {
                        const auto member = found->second.find(child.range.low);
                        if (member == found->second.end()) continue;
                        projected.operation = member->second;
                        const auto operands = graph_.opOperands(projected.operation);
                        if (binding.role == SemanticBindingRole::RegisterNext) projected.value = operands[1];
                    }
                    bindings.push_back(std::move(projected));
                }
        std::vector<SemanticId> parents;
        parents.reserve(semanticSplits_.size());
        for (const auto& [parent, split] : semanticSplits_) parents.push_back(parent);
        graph_.replaceSemanticNodes(parents, {});
        publishOperationMembers();
        for (auto& binding : bindings) graph_.addSemanticBinding(std::move(binding));
        for (const auto& edge : edges) {
            if (!edge.source || !edge.target) continue;
            const auto source = semanticSplits_.find(edge.source), target = semanticSplits_.find(edge.target);
            if (edge.kind == "state_update" && !edge.value &&
                edge.operandIndex == std::numeric_limits<uint32_t>::max() &&
                source != semanticSplits_.end() && target != semanticSplits_.end()) {
                for (const auto& before : source->second.children)
                    for (const auto& after : target->second.children)
                        if (before.range == after.range) {
                            auto writer = edge.user;
                            if (const auto members = stateWriterMembers_.find(writer); members != stateWriterMembers_.end())
                                writer = members->second.at(before.range.low);
                            addBoundary({before.id, after.id, {}, writer,
                                std::numeric_limits<uint32_t>::max(), edge.kind}, "finish-state-update");
                        }
                continue;
            }
            // New child implementation cones recorded their real incoming slots.
            if (target != semanticSplits_.end()) continue;
            if (!graph_.semanticTree()->contains(edge.target)) continue;
            if (source == semanticSplits_.end()) {
                if (graph_.semanticTree()->contains(edge.source)) addBoundary(edge, "finish-unsplit-source");
                continue;
            }
            std::vector<std::pair<OperationId, uint32_t>> roots;
            if (edge.user && edge.operandIndex != std::numeric_limits<uint32_t>::max()) {
                if (edge.operandIndex < graph_.opOperands(edge.user).size())
                    roots.emplace_back(edge.user, edge.operandIndex);
            } else if (!edge.user && edge.value) {
                // A native forward row identifies its original target/value.
                // Follow only slots that recorded that exact old endpoint
                // during rewriting, never equal-valued child alias owners.
                for (const auto operation : graph_.semanticNodeOperations(edge.target)) {
                    const auto origins = operandOrigins_.find(operation);
                    if (origins == operandOrigins_.end()) continue;
                    const auto operands = graph_.opOperands(operation);
                    for (const auto& [slot, origin] : origins->second)
                        if (origin.value == edge.value && slot < operands.size()) roots.emplace_back(operation, slot);
                }
            }
            for (const auto& child : source->second.children) {
                std::vector<std::pair<OperationId, uint32_t>> uses;
                std::unordered_set<OperationId, OperationIdHash> seen;
                for (const auto& [operation, slot] : roots)
                    findChildUses(graph_.opOperands(operation)[slot], child, operation, slot, uses, seen, edge.target);
                for (const auto& [operation, slot] : uses)
                    addBoundary({child.id, edge.target, child.value, operation, slot, edge.kind}, "finish-child-source");
            }
        }
        publishOperationMembers();
    }

    struct RegisterFamily {
        OperationId declaration;
        std::string symbol;
        LogicalType type;
        std::vector<OperationId> reads, writes;
        std::set<int64_t> cuts;
    };

    std::string memberSymbol(std::string_view parent, Range range)
    {
        auto name = std::string(parent) + "$" + std::to_string(range.high - 1) + "_" + std::to_string(range.low);
        while (graph_.findOperation(name) || graph_.findValue(name) || physicalNames_.contains(name)) name += "_0";
        physicalNames_.insert(name);
        return name;
    }

    void copyAttrs(OperationId source, OperationId target)
    {
        std::vector<std::pair<std::string, AttributeValue>> attributes;
        for (const auto attr : graph_.opAttrRange(source))
            attributes.emplace_back(std::string(attr.key()), attr.value().toOwned());
        for (const auto& [name, value] : attributes) graph_.setAttr(target, name, value);
        if (const auto location = graph_.opSrcLoc(source)) graph_.setOpSrcLoc(target, *location);
    }

    void rewriteRegisterProjectionUsers(OperationId projection, ValueId member, SemanticId source)
    {
        const auto result = graph_.opResults(projection).front();
        if (!graph_.sameValueType(result, member) || !graph_.valueSemanticIds(result).empty() ||
            !graph_.semanticBindingsForValue(result).empty() || graph_.valueIsOutput(result) ||
            graph_.valueIsInout(result)) return;

        const Range whole{0, graph_.valueWidth(result)};
        const std::vector<ValueUser> uses(graph_.valueUsers(result).begin(), graph_.valueUsers(result).end());
        for (const auto& use : uses) {
            const auto operation = use.operation;
            if (staticSlice(graph_, operation, result) != whole) continue;
            const auto owners = graph_.opSemanticIds(operation);
            if (owners.empty()) continue;
            const auto boundaries = graph_.semanticBoundaryUsesForOperation(operation);
            if (std::ranges::any_of(boundaries, [&](const auto& edge) {
                return edge.operandIndex == 0 && edge.value == result && edge.source != source;
            })) continue;
            if (!rewriteSliceUser(operation, member)) continue;
            // A width-preserving slice of an unnamed projection still reads
            // the exact register member. Its result keeps the consumer's name.
            for (const auto owner : owners)
                if (owner != source)
                    addBoundary({source, owner, member, operation, 0, "data"}, "split-register-projection");
            ++rewrites_;
        }
    }

    bool splitRegisters()
    {
        const bool singleClock = graph_.metadata("grhsim.model") == AttributeValue(std::string("single-clock"));
        std::map<std::string, RegisterFamily> families;
        const std::vector<OperationId> operations(graph_.operations().begin(), graph_.operations().end());
        for (const auto operation : operations) if (graph_.opKind(operation) == ::wolvrix::lib::dialect::grh::op::registerDecl) {
            const auto type = ::wolvrix::lib::dialect::grh::stateLogicalType(graph_, operation);
            if (type.kind != ValueType::Logic || type.isSigned || !type.shape.empty() || type.width <= 1) continue;
            const auto init = ::wolvrix::lib::dialect::grh::stateInitSpec(graph_, operation);
            // Only a family that can actually materialize members may expose
            // their distinct component identities to downstream planning.
            if (init.size() != 1 || init.front().kind != ::wolvrix::lib::dialect::grh::InitKind::Constant) continue;
            const auto name = std::string(graph_.symbolText(graph_.operationSymbol(operation)));
            families.emplace(name, RegisterFamily{operation, name, type, {}, {}, {0, type.width}});
        }
        for (const auto operation : operations) {
            const auto symbol = readAttribute<std::string>(graph_, operation, "regSymbol");
            if (!symbol) continue;
            const auto found = families.find(*symbol);
            if (found == families.end()) continue;
            auto& family = found->second;
            const auto kind = graph_.opKind(operation);
            if (kind == ::wolvrix::lib::dialect::grh::op::registerReadPort) family.reads.push_back(operation);
            else if (kind == ::wolvrix::lib::dialect::grh::op::registerWritePort || kind == ::wolvrix::lib::dialect::grh::op::registerWriteMaskPort)
                family.writes.push_back(operation);
            else families.erase(found);
        }
        bool changed = false;
        clearProducerComponents();
        for (auto& [name, family] : families) {
            stateCuts_[name] = {family.cuts.begin(), family.cuts.end()};
        }
        std::unordered_map<std::string, std::vector<std::string>> dependents;
        for (const auto& [name, family] : families) {
            std::vector<ValueId> pending;
            for (const auto writer : family.writes) if (graph_.opOperands(writer).size() >= 2)
                pending.push_back(graph_.opOperands(writer)[1]);
            std::unordered_set<ValueId, ValueIdHash> seen;
            std::unordered_set<std::string> sources;
            while (!pending.empty()) {
                const auto value = pending.back(); pending.pop_back();
                if (!seen.insert(value).second) continue;
                const auto producer = graph_.valueDef(value);
                if (!producer) continue;
                const auto kind = graph_.opKind(producer);
                if (kind == ::wolvrix::lib::dialect::grh::op::registerReadPort) {
                    const auto symbol = readAttribute<std::string>(graph_, producer, "regSymbol");
                    if (symbol) sources.insert(*symbol);
                } else if (kind == ::wolvrix::lib::dialect::grh::op::concat || kind == ::wolvrix::lib::dialect::grh::op::assign || kind == ::wolvrix::lib::dialect::grh::op::bitNot ||
                           kind == ::wolvrix::lib::dialect::grh::op::bitAnd || kind == ::wolvrix::lib::dialect::grh::op::bitOr || kind == ::wolvrix::lib::dialect::grh::op::bitXor ||
                           kind == ::wolvrix::lib::dialect::grh::op::bitXnor || kind == ::wolvrix::lib::dialect::grh::op::sliceStatic || kind == ::wolvrix::lib::dialect::grh::op::mux) {
                    const auto operands = graph_.opOperands(producer);
                    const auto begin = kind == ::wolvrix::lib::dialect::grh::op::mux ? std::min<std::size_t>(1, operands.size()) : 0;
                    pending.insert(pending.end(), operands.begin() + begin, operands.end());
                }
            }
            for (const auto& source : sources) dependents[source].push_back(name);
        }
        std::deque<std::string> pending;
        std::unordered_set<std::string> queued;
        for (const auto& [name, family] : families) { pending.push_back(name); queued.insert(name); }
        while (!pending.empty()) {
            const auto name = pending.front(); pending.pop_front(); queued.erase(name);
            auto& family = families.at(name);
            // GSIM never re-splits a newly created member. A rejected original
            // family can be reconsidered when a producer family gains cuts.
            if (family.cuts.size() > 2) continue;
            std::vector<ValueId> reads;
            for (const auto read : family.reads)
                reads.insert(reads.end(), graph_.opResults(read).begin(), graph_.opResults(read).end());
            auto update = spaceComponent(family.type.width);
            OperationId writer;
            if (family.writes.size() == 1) {
                writer = family.writes.front();
            } else {
                // GSIM infers update segments from the NEXT assignment tree.
                // The separately lowered synchronous reset has its own tree.
                for (const auto candidate : family.writes) {
                    if (readAttribute<std::string>(graph_, candidate, "firrtl.resetWriter") == "sync") continue;
                    if (writer) {
                        writer = {};
                        break;
                    }
                    writer = candidate;
                }
            }
            if (writer && graph_.opKind(writer) == ::wolvrix::lib::dialect::grh::op::registerWritePort) {
                const auto operands = graph_.opOperands(writer);
                const auto owners = graph_.opSemanticIds(writer);
                if (operands.size() >= 2)
                    update = component<false>(operands[1], owners.empty() ? SemanticId{} : owners.front());
            }
            const auto references = referenceRanges(reads, 0, nullptr, nullptr, /*fromRegisterReads=*/true);
            const auto ranges = greedyPlan(family.type.width, references, update);
            if (ranges.size() > 1) {
                family.cuts.clear();
                family.cuts.insert(0);
                for (const auto range : ranges) family.cuts.insert(range.high);
                stateCuts_[name] = {family.cuts.begin(), family.cuts.end()};
                clearProducerComponents();
                for (const auto& target : dependents[name]) if (queued.insert(target).second) pending.push_back(target);
            }
        }
        for (auto& [name, family] : families) {
            if (family.cuts.size() <= 2 || family.reads.empty()) continue;
            const auto init = ::wolvrix::lib::dialect::grh::stateInitSpec(graph_, family.declaration);
            // Random initialization has a stream identity. Independent member
            // generators do not preserve the original deterministic stream.
            if (init.size() != 1 || init.front().kind != ::wolvrix::lib::dialect::grh::InitKind::Constant) continue;
            auto initial = readLogicBits(init.front().value, family.type.width);
            if (twoState_ || family.type.domain == LogicDomain::TwoState) initial.flattenUnknowns();
            std::vector<Range> ranges;
            for (auto first = family.cuts.begin(), last = std::next(first); last != family.cuts.end(); ++first, ++last)
                if (*first >= 0 && *last <= family.type.width && *first < *last) ranges.push_back({*first, *last});
            std::vector<OperationId> declarations;
            std::vector<std::string> symbols;
            const auto declared = graph_.isDeclaredSymbol(graph_.operationSymbol(family.declaration));
            const auto declarationOwners = graph_.opSemanticIds(family.declaration);
            const std::vector<SemanticId> storageOwners(declarationOwners.begin(), declarationOwners.end());
            const auto storageOwner = storageOwners.size() == 1 ? storageOwners.front() : SemanticId{};
            auto currentOwners = storageOwners;
            for (const auto read : family.reads) for (const auto value : graph_.opResults(read))
                for (const auto owner : graph_.valueSemanticIds(value))
                    if (!splitChildIds_.contains(owner) &&
                        std::find(currentOwners.begin(), currentOwners.end(), owner) == currentOwners.end()) currentOwners.push_back(owner);
            currentOwners.erase(std::remove_if(currentOwners.begin(), currentOwners.end(), [&](SemanticId owner) {
                return splitChildIds_.contains(owner);
            }), currentOwners.end());
            for (const auto range : ranges) {
                const auto symbol = memberSymbol(family.symbol, range);
                const auto member = graph_.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl, graph_.internSymbol(symbol));
                copyAttrs(family.declaration, member);
                auto type = family.type;
                type.width = static_cast<int32_t>(range.high - range.low);
                ::wolvrix::lib::dialect::grh::setStateLogicalType(graph_, member, type);
                const auto bits = initial.slice(range.high - 1, range.low);
                ::wolvrix::lib::dialect::grh::setStateInitSpec(graph_, member, {{::wolvrix::lib::dialect::grh::InitKind::Constant,
                    bits.toString(slang::LiteralBase::Binary, true, type.width)}});
                if (declared) graph_.addDeclaredSymbol(graph_.operationSymbol(member));
                declarations.push_back(member);
                symbols.push_back(symbol);
                stateDeclarationMembers_[family.declaration][range.low] = member;
            }
            for (const auto read : family.reads) {
                const auto value = graph_.opResults(read).front();
                std::vector<std::pair<Range, ValueId>> pieces;
                for (std::size_t index = 0; index < ranges.size(); ++index) {
                    auto type = family.type;
                    type.width = static_cast<int32_t>(ranges[index].high - ranges[index].low);
                    const auto memberValue = pure(::wolvrix::lib::dialect::grh::op::registerReadPort, type, {});
                    const auto memberRead = graph_.valueDef(memberValue);
                    graph_.setAttr(memberRead, "regSymbol", symbols[index]);
                    stateReadMembers_[read][ranges[index].low] = memberRead;
                    pieces.emplace_back(ranges[index], memberValue);
                    for (const auto owner : currentOwners) {
                        auto& split = prepareNode(owner, value);
                        auto child = std::find_if(split.children.begin(), split.children.end(), [&](const Child& item) {
                            return item.range == ranges[index];
                        });
                        SemanticId childId;
                        if (child == split.children.end()) {
                            childId = addChild(split, ranges[index], memberValue).id;
                        } else {
                            childId = child->id;
                            graph_.addValueSemanticIds(memberValue, std::span<const SemanticId>(&childId, 1));
                            claimOperation(memberRead, childId);
                        }
                        // Read aliases own the projected read. Storage identity follows the declaration.
                        if (std::ranges::find(storageOwners, owner) != storageOwners.end())
                            claimOperation(declarations[index], childId);
                    }
                }
                const std::vector<ValueUser> uses(graph_.valueUsers(value).begin(), graph_.valueUsers(value).end());
                const auto readBoundaries = storageOwner ? graph_.semanticBoundaryUsesForOperation(read) :
                                                           std::vector<SemanticBoundaryUse>{};
                for (const auto& use : uses) if (const auto range = staticSlice(graph_, use.operation, value)) {
                    const auto replacement = assemble(pieces, *range, graph_.valueLogicalType(graph_.opResults(use.operation).front()));
                    if (!replacement || !rewriteSliceUser(use.operation, replacement) || !storageOwner) continue;
                    const auto& split = semanticSplits_.at(storageOwner);
                    const auto child = std::ranges::find(split.children, *range, &Child::range);
                    if (child == split.children.end()) continue;
                    // The lowering records a register dependency on the read
                    // result. Transfer it to the exact projected operand.
                    const auto owners = graph_.opSemanticIds(use.operation);
                    for (const auto& edge : readBoundaries)
                        if (edge.source == storageOwner && edge.value == value && edge.kind == "data" &&
                            edge.operandIndex == std::numeric_limits<uint32_t>::max() &&
                            std::ranges::find(owners, edge.target) != owners.end())
                            addBoundary({child->id, edge.target, replacement, use.operation, 0, edge.kind},
                                        "split-register-read");
                    rewriteRegisterProjectionUsers(use.operation, replacement, child->id);
                }
                std::vector<ValueId> operands;
                for (auto part = pieces.rbegin(); part != pieces.rend(); ++part) operands.push_back(part->second);
                graph_.setOpKind(read, ::wolvrix::lib::dialect::grh::op::concat);
                graph_.eraseAttr(read, "regSymbol");
                for (const auto operand : operands) graph_.addOperand(read, operand);
                generated_.insert(read);
            }
            for (const auto writer : family.writes) {
                const auto argsView = graph_.opOperands(writer);
                const std::vector<ValueId> arguments(argsView.begin(), argsView.end());
                std::vector<SemanticId> owners(graph_.opSemanticIds(writer).begin(), graph_.opSemanticIds(writer).end());
                owners.erase(std::remove_if(owners.begin(), owners.end(), [&](SemanticId owner) {
                    return splitChildIds_.contains(owner);
                }), owners.end());
                projectionRoot_ = arguments[1];
                projectionContext_ = writer;
                for (const auto owner : owners) prepareNode(owner, arguments[1]);
                for (std::size_t index = 0; index < ranges.size(); ++index) {
                    const auto range = ranges[index];
                    auto operands = arguments;
                    operands[1] = sliceValue(arguments[1], range.low, range.high - range.low, operandOrigin(writer, 1));
                    if (graph_.opKind(writer) == ::wolvrix::lib::dialect::grh::op::registerWriteMaskPort)
                        operands[2] = sliceOperand(writer, 2, range.low, range.high - range.low);
                    const auto member = graph_.createOperation(graph_.opKind(writer));
                    for (const auto operand : operands) graph_.addOperand(member, operand);
                    copyAttrs(writer, member);
                    graph_.setAttr(member, "regSymbol", symbols[index]);
                    stateWriterMembers_[writer][range.low] = member;
                    for (const auto owner : owners) {
                        auto& split = semanticSplits_.at(owner);
                        auto child = std::find_if(split.children.begin(), split.children.end(), [&](const Child& item) { return item.range == range; });
                        // A single-clock write owns the effect and its input
                        // references. The shared RHS has a combinational owner.
                        const auto childId = child == split.children.end()
                            ? addChild(split, range, operands[1], !singleClock).id : child->id;
                        claimOperation(member, childId);
                        for (std::size_t slot = 0; slot < operands.size(); ++slot) {
                            if (operands[slot] == arguments[slot])
                                claimCone(operands[slot], childId, owner, operandOrigin(writer, slot),
                                    member, static_cast<uint32_t>(slot));
                            else if (singleClock && slot == 1)
                                claimCone(operands[slot], childId, owner, rootForward(split.source, range), member, 1);
                            else claimCone(operands[slot], childId, owner);
                        }
                    }
                }
                for (std::size_t slot = 1; slot <= 2 && slot < arguments.size(); ++slot) {
                    if (slot == 2 && graph_.opKind(writer) != ::wolvrix::lib::dialect::grh::op::registerWriteMaskPort) break;
                    const auto producer = graph_.valueDef(arguments[slot]);
                    if (producer && originalCandidates_.contains(producer) && retrySet_.insert(producer).second)
                        stateRetries_.push_back(producer);
                }
                // Erasing an operation retires even its structural rows.
                // Preserve only paired state identity, never old operands.
                for (const auto& edge : graph_.semanticBoundaryUsesForOperation(writer))
                    if (edge.kind == "state_update" && !edge.value &&
                        edge.operandIndex == std::numeric_limits<uint32_t>::max())
                        retiredWriterStateUpdates_.push_back(edge);
                retiredWriters_.insert(writer);
                graph_.eraseOpUnchecked(writer);
            }
            if (declared) graph_.removeDeclaredSymbol(graph_.operationSymbol(family.declaration));
            graph_.eraseOpUnchecked(family.declaration);
            changed = true;
        }
        return changed;
    }

    std::vector<Range> demandedRanges(ValueId value, std::span<const ValueUser> users) const
    {
        std::vector<Range> demanded;
        std::set<int64_t> cuts;
        for (const auto user : users) {
            const auto range = projectionRange(user.operation, value);
            if (!range) return {};
            demanded.push_back(*range);
            cuts.insert(range->low);
            cuts.insert(range->high);
        }
        const auto type = graph_.valueLogicalType(value);
        if (!type.shape.empty()) {
            const auto leaf = type.leafWidth();
            for (const auto range : demanded)
                for (auto boundary = (range.low / leaf + 1) * leaf; boundary < range.high; boundary += leaf)
                    cuts.insert(boundary);
        }
        std::vector<Range> ranges;
        if (cuts.empty()) return ranges;
        for (auto current = cuts.begin(), next = std::next(current); next != cuts.end(); ++current, ++next)
            if (std::any_of(demanded.begin(), demanded.end(), [&](Range range) {
                return range.low <= *current && range.high >= *next;
            })) ranges.push_back({*current, *next});
        return ranges;
    }

    std::vector<SliceUse> sliceUsers(ValueId value) const
    {
        std::vector<SliceUse> users;
        for (const auto user : graph_.valueUsers(value)) {
            const auto range = projectionRange(user.operation, value);
            if (range) users.push_back({user.operation, *range});
        }
        return users;
    }

    ValueId makeSliceView(ValueId source, int64_t low, int64_t width, std::optional<Origin> origin = std::nullopt)
    {
        if (low == 0 && width == graph_.valueWidth(source)) return source;
        const auto sourceType = graph_.valueLogicalType(source);
        auto type = sourceType;
        type.width = static_cast<int32_t>(width);
        // A bit-range view is a scalar even when its source is an array or a
        // signed value reached through an equal-width assignment.
        type.shape.clear();
        type.isSigned = false;
        const auto op = graph_.createOperation(::wolvrix::lib::dialect::grh::op::sliceStatic);
        const auto result = graph_.createValue(type);
        graph_.addOperand(op, source);
        if (origin) recordOperandOrigin(op, 0, *origin);
        graph_.addResult(op, result);
        graph_.setAttr(op, "sliceStart", low);
        graph_.setAttr(op, "sliceEnd", low + width - 1);
        generated_.insert(op);
        if (const auto loc = graph_.valueSrcLoc(source)) {
            graph_.setOpSrcLoc(op, *loc);
            graph_.setValueSrcLoc(result, *loc);
        }
        return result;
    }

    ValueId cloneOperation(OperationId source, std::span<const ValueId> operands, const LogicalType& type,
                           std::span<const uint32_t> sourceSlots = {})
    {
        std::vector<std::pair<std::string, AttributeValue>> attributes;
        for (const auto attr : graph_.opAttrRange(source))
            if (copyableAttribute(attr.key()))
                attributes.emplace_back(std::string(attr.key()), attr.value().toOwned());
        const auto op = graph_.createOperation(graph_.opKind(source));
        const auto result = graph_.createValue(type);
        for (const auto operand : operands) graph_.addOperand(op, operand);
        for (std::size_t slot = 0; slot < operands.size(); ++slot)
            recordOperandOrigin(op, slot, operandOrigin(source, sourceSlots.empty() ? slot : sourceSlots[slot]));
        graph_.addResult(op, result);
        for (const auto& [key, value] : attributes) graph_.setAttr(op, key, value);
        generated_.insert(op);
        if (const auto loc = graph_.opSrcLoc(source)) {
            graph_.setOpSrcLoc(op, *loc);
            graph_.setValueSrcLoc(result, *loc);
        }
        return result;
    }

    ValueId sliceValue(ValueId value, int64_t low, int64_t width)
    {
        return sliceValue(value, low, width, {});
    }

    ValueId projectReconstruction(ValueId value, int64_t low, int64_t width, Origin origin)
    {
        if (!origin.operation || retiredWriters_.contains(origin.operation) || !scalarUnsignedLogic(graph_, value)) return {};
        const auto operation = reconstructionSources_.find(origin.operation);
        if (operation == reconstructionSources_.end()) return {};
        const auto selected = operation->second.find(origin.slot);
        if (selected == operation->second.end()) return {};
        const auto operands = graph_.opOperands(origin.operation);
        if (origin.slot >= operands.size() || operands[origin.slot] != value ||
            selected->second.range.high - selected->second.range.low != graph_.valueWidth(value)) return {};
        const auto parent = selected->second.parent;
        const auto split = semanticSplits_.find(parent);
        if (split == semanticSplits_.end() || split->second.source != origin.value) return {};
        bool nativeSource = false;
        for (const auto owner : graph_.opSemanticIds(origin.operation))
            if (const auto found = nativeIncoming_.find(owner); found != nativeIncoming_.end())
                for (const auto& edge : found->second)
                    if (edge.source == parent && edge.value == origin.value &&
                        (!edge.user || (edge.user == origin.operation && edge.operandIndex == origin.slot)))
                        nativeSource = true;
        if (!nativeSource) return {};

        const Range requested{selected->second.range.low + low, selected->second.range.low + low + width};
        std::vector<std::pair<Range, ValueId>> pieces;
        for (const auto& child : split->second.children) {
            const auto begin = std::max(requested.low, child.range.low), end = std::min(requested.high, child.range.high);
            if (begin >= end) continue;
            auto part = makeSliceView(child.value, begin - child.range.low, end - begin, origin);
            if (part == child.value) {
                const std::array inputs{child.value};
                part = pure(::wolvrix::lib::dialect::grh::op::assign, graph_.valueLogicalType(child.value), inputs);
                recordOperandOrigin(graph_.valueDef(part), 0, origin);
            }
            // A real operand slot carries the selected occurrence even when
            // distinct children share one physical value, as in cat(h,h).
            reconstructionSources_[graph_.valueDef(part)][0] = {parent, child.range};
            pieces.emplace_back(Range{begin, end}, part);
        }
        auto type = graph_.valueLogicalType(value);
        type.width = static_cast<int32_t>(width);
        return assemble(pieces, requested, type, parent);
    }

    ValueId sliceValue(ValueId value, int64_t low, int64_t width, Origin origin)
    {
        lastForward_.reset();
        if (!validRange(graph_, value, low, width)) return {};
        const SliceKey key{value, low, width, projectionContext_, origin.operation, origin.slot};
        const auto finish = [&](ValueId result, std::optional<Origin> forward) {
            lastForward_ = forward;
            cache_.insert_or_assign(key, Projection{result, forward});
            if (value == projectionRoot_ && (!origin.operation ||
                (origin.operation == projectionContext_ && origin.slot == 1)))
                rootForwards_.insert_or_assign(
                    SliceKey{value, low, width, projectionContext_, {}, std::numeric_limits<uint32_t>::max()}, forward);
            return result;
        };
        if (low == 0 && width == graph_.valueWidth(value))
            return finish(value, origin.operation ? std::optional(origin) : std::nullopt);
        if (active_.size() >= 256)
            return finish(makeSliceView(value, low, width, origin.operation ? std::optional(origin) : std::nullopt), {});
        if (const auto it = cache_.find(key); it != cache_.end()) {
            lastForward_ = it->second.forward;
            return it->second.value;
        }
        if (!active_.insert(key).second) return {};

        const auto producer = graph_.valueDef(value);
        ValueId result;
        std::optional<Origin> forward;
        // Preserve the actual native source endpoint. Recursing into a
        // different named Node loses which alias its original slot selected.
        const bool namedBoundary = origin.operation &&
            (!graph_.valueSemanticIds(value).empty() || !graph_.valueSemanticIds(origin.value).empty()) &&
            (value != projectionRoot_ || nativeSourceAt(origin));
        if (namedBoundary) {
            result = projectReconstruction(value, low, width, origin);
            if (!result) result = makeSliceView(value, low, width, origin);
        } else if (producer && graph_.opKind(producer) == ::wolvrix::lib::dialect::grh::op::combArrayUpdate) {
            result = projectArrayUpdate(value, low, width);
            forward = lastForward_;
        } else if (!producer || !splitEligibleKind(graph_.opKind(producer)) || graph_.opResults(producer).size() != 1 ||
            !scalarUnsignedLogic(graph_, value)) {
            result = makeSliceView(value, low, width);
        } else {
            const auto kind = graph_.opKind(producer);
            // Recursive slicing appends operands to the same shared arena.
            // Keep source IDs stable across those mutations.
            slang::SmallVector<ValueId, 4> args;
            const auto sourceArgs = graph_.opOperands(producer);
            args.append(sourceArgs.begin(), sourceArgs.end());
            std::vector<ValueId> operands;
            bool supported = true;
            if (kind == ::wolvrix::lib::dialect::grh::op::sliceStatic) {
                const auto sourceRange = staticSlice(graph_, producer, args.empty() ? ValueId{} : args[0]);
                if (!sourceRange || !validRange(graph_, args[0], sourceRange->low + low, width)) supported = false;
                else { result = sliceOperand(producer, 0, sourceRange->low + low, width); forward = lastForward_; }
            } else if (kind == ::wolvrix::lib::dialect::grh::op::assign) {
                if (args.size() != 1) supported = false;
                else { result = sliceOperand(producer, 0, low, width); forward = lastForward_; }
            } else if (kind == ::wolvrix::lib::dialect::grh::op::concat) {
                int64_t offset = 0;
                struct Piece { ValueId value; Range range; uint32_t slot; };
                std::vector<Piece> pieces;
                std::vector<uint32_t> sourceSlots;
                for (std::size_t i = args.size(); i-- > 0;) {
                    const auto argWidth = graph_.valueWidth(args[i]);
                    const auto begin = std::max<int64_t>(low, offset);
                    const auto end = std::min<int64_t>(low + width, offset + argWidth);
                    if (begin < end) pieces.push_back({args[i], {begin - offset, end - offset}, static_cast<uint32_t>(i)});
                    offset += argWidth;
                }
                std::reverse(pieces.begin(), pieces.end());
                for (const auto& [arg, range, slot] : pieces) {
                    const auto part = sliceOperand(producer, slot, range.low, range.high - range.low);
                    if (!part) { supported = false; break; }
                    operands.push_back(part);
                    sourceSlots.push_back(slot);
                    forward = lastForward_;
                }
                if (supported && operands.size() == 1) result = operands.front();
                else if (supported && !operands.empty()) {
                    auto type = graph_.valueLogicalType(value);
                    type.width = static_cast<int32_t>(width);
                    result = cloneOperation(producer, operands, type, sourceSlots);
                    forward.reset();
                } else supported = false;
            } else if (kind == ::wolvrix::lib::dialect::grh::op::mux) {
                if (args.size() != 3 || !scalarUnsignedLogic(graph_, args[0])) supported = false;
                else {
                    operands.push_back(args[0]);
                    for (std::size_t i = 1; i < args.size(); ++i) {
                        const auto part = sliceOperand(producer, i, low, width);
                        if (!part) { supported = false; break; }
                        operands.push_back(part);
                    }
                    if (supported) {
                        auto type = graph_.valueLogicalType(value);
                        type.width = static_cast<int32_t>(width);
                        result = cloneOperation(producer, operands, type);
                    }
                }
            } else if (kind == ::wolvrix::lib::dialect::grh::op::constant) {
                const auto literal = readAttribute<std::string>(graph_, producer, "constValue");
                if (!literal) supported = false;
                else {
                    auto type = graph_.valueLogicalType(value);
                    type.width = static_cast<int32_t>(width);
                    result = cloneOperation(producer, {}, type);
                    auto bits = readLogicBits(*literal, graph_.valueWidth(value));
                    if (twoState_ || type.domain == LogicDomain::TwoState) bits.flattenUnknowns();
                    bits = bits.slice(low + width - 1, low);
                    graph_.setAttr(graph_.valueDef(result), "constValue",
                        bits.toString(slang::LiteralBase::Binary, true, width));
                }
            } else if (kind == ::wolvrix::lib::dialect::grh::op::replicate && args.size() == 1) {
                std::vector<std::pair<Range, ValueId>> pieces;
                std::vector<std::optional<Origin>> forwards;
                const int64_t unit = graph_.valueWidth(args.front());
                for (int64_t begin = low; begin < low + width;) {
                    const auto count = std::min<int64_t>(low + width - begin, unit - begin % unit);
                    pieces.emplace_back(Range{begin, begin + count}, sliceOperand(producer, 0, begin % unit, count));
                    forwards.push_back(lastForward_);
                    begin += count;
                }
                auto type = graph_.valueLogicalType(value);
                type.width = static_cast<int32_t>(width);
                result = assemble(pieces, {low, low + width}, type);
                if (pieces.size() == 1 && result == pieces.front().second) forward = forwards.front();
                else for (std::size_t slot = 0; slot < pieces.size(); ++slot)
                    if (forwards[pieces.size() - slot - 1])
                        recordOperandOrigin(graph_.valueDef(result), slot, *forwards[pieces.size() - slot - 1]);
            } else if ((kind == ::wolvrix::lib::dialect::grh::op::shl || kind == ::wolvrix::lib::dialect::grh::op::lShr || kind == ::wolvrix::lib::dialect::grh::op::aShr ||
                        kind == ::wolvrix::lib::dialect::grh::op::sliceDynamic) && args.size() == 2 && constantInteger(args[1]) &&
                       (kind == ::wolvrix::lib::dialect::grh::op::sliceDynamic || graph_.valueWidth(args[0]) == graph_.valueWidth(value)) &&
                       (kind != ::wolvrix::lib::dialect::grh::op::aShr || !graph_.valueSigned(args[0]))) {
                result = projectKnownShift(producer, args[0], low, width, *constantInteger(args[1]), kind == ::wolvrix::lib::dialect::grh::op::shl,
                    graph_.valueDomain(value));
                forward = lastForward_;
            } else if (kind != ::wolvrix::lib::dialect::grh::op::bitAnd && kind != ::wolvrix::lib::dialect::grh::op::bitOr && kind != ::wolvrix::lib::dialect::grh::op::bitXor &&
                       kind != ::wolvrix::lib::dialect::grh::op::bitXnor && kind != ::wolvrix::lib::dialect::grh::op::bitNot) {
                // Arithmetic carry, division, variable shifts, and indexed
                // reads cannot be projected operand by operand. Retain their
                // complete expression semantics and select its result. A
                // two-state modular prefix is sufficient for add/sub/mul.
                auto type = graph_.valueLogicalType(value);
                const auto prefix = low + width;
                const bool narrowPrefix = (kind == ::wolvrix::lib::dialect::grh::op::add || kind == ::wolvrix::lib::dialect::grh::op::sub || kind == ::wolvrix::lib::dialect::grh::op::mul) &&
                    (twoState_ || (type.domain == LogicDomain::TwoState &&
                     std::all_of(args.begin(), args.end(), [&](auto argument) {
                         return graph_.valueDomain(argument) == LogicDomain::TwoState;
                     })));
                for (std::size_t slot = 0; slot < args.size(); ++slot) {
                    const auto argument = args[slot];
                    const auto part = narrowPrefix && graph_.valueWidth(argument) > prefix ? sliceOperand(producer, slot, 0, prefix) : argument;
                    if (!part) { supported = false; break; }
                    operands.push_back(part);
                }
                if (narrowPrefix) type.width = static_cast<int32_t>(prefix);
                if (supported) result = makeSliceView(cloneOperation(producer, operands, type), low, width);
            } else {
                for (std::size_t slot = 0; slot < args.size(); ++slot) {
                    const auto part = sliceOperand(producer, slot, low, width);
                    if (!part) { supported = false; break; }
                    operands.push_back(part);
                }
                if (supported) {
                    auto type = graph_.valueLogicalType(value);
                    type.width = static_cast<int32_t>(width);
                    result = cloneOperation(producer, operands, type);
                }
            }
            if (!supported || !result) { result = makeSliceView(value, low, width); forward.reset(); }
        }
        active_.erase(key);
        return finish(result, forward);
    }

    bool rewriteSliceUser(OperationId user, ValueId replacement, SemanticId parent = 0, Range range = {})
    {
        if (!user || (graph_.opKind(user) != ::wolvrix::lib::dialect::grh::op::sliceStatic && graph_.opKind(user) != ::wolvrix::lib::dialect::grh::op::sliceArray) ||
            graph_.opOperands(user).empty() ||
            graph_.opResults(user).size() != 1) return false;
        const auto oldResult = graph_.opResults(user)[0];
        if (graph_.valueWidth(replacement) != graph_.valueWidth(oldResult)) return false;
        recordOperandOrigin(user, 0, operandOrigin(user, 0));
        graph_.replaceOperand(user, 0, replacement);
        if (parent) reconstructionSources_[user][0] = {parent, range};
        while (graph_.opOperands(user).size() > 1) graph_.eraseOperand(user, graph_.opOperands(user).size() - 1);
        graph_.setOpKind(user, ::wolvrix::lib::dialect::grh::op::assign);
        graph_.eraseAttr(user, "sliceStart");
        graph_.eraseAttr(user, "sliceEnd");
        return true;
    }

    Graph& graph_;
    bool twoState_;
    std::unordered_map<SliceKey, Projection, SliceKeyHash> cache_;
    std::unordered_map<SliceKey, std::optional<Origin>, SliceKeyHash> rootForwards_;
    ValueId projectionRoot_;
    OperationId projectionContext_;
    std::optional<Origin> lastForward_;
    std::unordered_map<SemanticId, std::vector<SemanticBoundaryUse>> nativeIncoming_;
    std::unordered_map<OperationId, SemanticId, OperationIdHash> indexedReadSources_;
    std::unordered_map<OperationId, std::map<uint32_t, Origin>, OperationIdHash> operandOrigins_;
    std::unordered_map<OperationId, std::map<uint32_t, ReconstructionSource>, OperationIdHash> reconstructionSources_;
    std::unordered_set<OperationId, OperationIdHash> rewrittenProjectedUses_;
    std::unordered_set<OperationId, OperationIdHash> originalCandidates_;
    std::unordered_set<OperationId, OperationIdHash> splitCandidates_;
    std::unordered_set<SemanticId> processedOwners_;
    std::unordered_set<SemanticId> splitChildIds_;
    std::unordered_map<SemanticId, std::vector<Range>> aliasSourceRanges_;
    std::unordered_set<OperationId, OperationIdHash> queuedAliasSources_;
    std::vector<OperationId> aliasSourceRetries_;
    std::unordered_set<OperationId, OperationIdHash> retrySet_;
    std::vector<OperationId> stateRetries_;
    std::unordered_set<SliceKey, SliceKeyHash> active_;
    std::unordered_set<OperationId, OperationIdHash> generated_;
    std::set<std::pair<SemanticPathId, std::string>> reservedNames_;
    std::unordered_set<std::string> physicalNames_;
    std::unordered_map<SemanticId, NodeSplit> semanticSplits_;
    std::unordered_map<OperationId, std::vector<SemanticId>, OperationIdHash> pendingOpMembers_;
    std::unordered_map<ValueId, bool, ValueIdHash> forwardedEndpointIsolation_;
    std::unordered_map<OperationId, std::map<int64_t, OperationId>, OperationIdHash> stateWriterMembers_;
    std::unordered_set<OperationId, OperationIdHash> retiredWriters_;
    std::unordered_map<OperationId, std::map<int64_t, OperationId>, OperationIdHash> stateDeclarationMembers_;
    std::unordered_map<OperationId, std::map<int64_t, OperationId>, OperationIdHash> stateReadMembers_;
    std::vector<SemanticBoundaryUse> retiredWriterStateUpdates_;
    std::unordered_map<std::string, std::vector<int64_t>> stateCuts_;
    std::size_t rewrites_ = 0;
    std::size_t producerComponentVisits_ = 0;
    std::size_t selectionUserVisits_ = 0;
    std::size_t referenceConsumerVisits_ = 0;
    std::size_t directConcatReferences_ = 0;
    std::size_t focusedBoundaryVisits_ = 0;
    std::size_t directComponentVisits_ = 0;
    std::size_t focusedDependencyVisits_ = 0;
    FocusedDependencies focusedDependencies_;
    std::vector<ValueId> dependencyPending_;
    ComponentTraversal<ProducerKey, ProducerHash> producerTraversal_;
    ComponentTraversal<ReferenceKey, ReferenceHash> referenceTraversal_;
    std::unordered_map<ProducerKey, ProducerEntry, ProducerHash> producerComponents_;
    uint64_t producerCacheRevision_ = 0;
    std::size_t producerComponentCacheHits_ = 0;
    bool profileWork_ = std::getenv("WOLVRIX_SPLIT_NODES_PROFILE") != nullptr;
};

} // namespace

SplitNodesPass::SplitNodesPass(SplitNodesOptions options)
    : core::Pass("split-nodes", "split-nodes", "Split independent static bit ranges in GRH expressions", nullptr, false),
      options_(std::move(options))
{}


core::PassResult SplitNodesPass::run()
{
    core::PassResult result;
    try {
        Graph& graph = [&]() -> Graph& {
            if (options_.top.empty()) {
                if (design().topGraphs().size() != 1)
                    throw std::invalid_argument("Select exactly one top graph with -top");
                return *design().findGraph(design().topGraphs()[0]);
            }
            auto* selected = design().findGraph(options_.top);
            if (!selected) throw std::invalid_argument("Top graph does not exist: " + options_.top);
            return *selected;
        }();
        verifyWhole(graph);
        std::unique_ptr<SemanticNodeEvolution> evolution;
        if (graph.semanticExchangeObserver()) {
            evolution = std::make_unique<SemanticNodeEvolution>(graph, std::string{}, id(), std::string{}, true);
            evolution->begin("split-static-bit-ranges-and-state-families");
        }
        const auto before = graph.operations().size();
        Splitter splitter(graph, options_.twoState);
        const bool changed = splitter.run();
        result.changed = changed;
        verifyWhole(graph);
        if (evolution) {
            evolution->commit();
            evolution->finish();
        }
        const auto summary = "split-slices=" + std::to_string(splitter.rewrites()) +
            " operations=" + std::to_string(before) + "->" + std::to_string(graph.operations().size()) +
            " producer-component-visits=" + std::to_string(splitter.producerComponentVisits()) +
            " selection-user-visits=" + std::to_string(splitter.selectionUserVisits()) +
            " reference-consumer-visits=" + std::to_string(splitter.referenceConsumerVisits()) +
            " direct-concat-references=" + std::to_string(splitter.directConcatReferences()) +
            " focused-boundary-visits=" + std::to_string(splitter.focusedBoundaryVisits()) +
            " direct-component-visits=" + std::to_string(splitter.directComponentVisits()) +
            " focused-dependency-visits=" + std::to_string(splitter.focusedDependencyVisits()) +
            " producer-component-cache-hits=" + std::to_string(splitter.producerComponentCacheHits());
        info(summary);
        logInfo(summary);
    } catch (const std::exception& error) {
        this->error(error.what());
        result.failed = true;
    }
    return result;
}

} // namespace wolvrix::lib::transform
