#include "transform/split_static_array.hpp"
#include "core/attributes.hpp"
#include "core/detail/rewrite_provenance.hpp"
#include "dialect/grh/ops.hpp"
#include "input_validation.hpp"

#include "core/wolvrix.hpp"
#include "dialect/grh/comb_array_update.hpp"
#include "core/op_definition.hpp"
#include "dialect/grh/builders.hpp"
#include "transform/node_evolution.hpp"
#include "ingest/node_attributes.hpp"
#include "common_expr_order.hpp"
#include "constant_index.hpp"
#include "slang/numeric/SVInt.h"
#include "slang/util/FlatMap.h"
#include "slang/util/SmallVector.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstdlib>
#include <cstdint>
#include <initializer_list>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace wolvrix::lib::transform
{

    namespace
    {
        using wolvrix::lib::core::Graph;
        using wolvrix::lib::core::LogicalType;
        using wolvrix::lib::core::OperationId;
        using wolvrix::lib::core::OperationKind;
        using wolvrix::lib::core::SemanticId;
        using wolvrix::lib::core::SymbolId;
        using wolvrix::lib::core::ValueId;
        using wolvrix::lib::core::ValueIdHash;
        using wolvrix::lib::core::ValueType;

        void writeSplitProgress(const std::string &stage)
        {
            const char *path = std::getenv("WOLVRIX_SPLIT_STATIC_ARRAY_PROGRESS_MARKER");
            if (!path || !*path) return;
            std::ofstream output(path, std::ios::app);
            output << std::to_string(std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count())
                   << ' ' << stage << '\n';
        }

        struct SliceGeometry
        {
            int64_t offset = 0;
            int64_t width = 0;
        };

        struct StaticCombArrayUpdate {
            ValueId enable, data;
            SliceGeometry region;
        };

        struct DynamicUpdateEvidence { uint64_t update, axis; };

        std::optional<DynamicUpdateEvidence> dynamicCombArrayUpdate(const Graph& graph, OperationId operation)
        {
            const ::wolvrix::lib::dialect::grh::CombArrayUpdateView updates(graph, operation);
            const auto shape = graph.valueShape(updates.base());
            uint64_t ordinal = 0;
            std::optional<DynamicUpdateEvidence> evidence;
            for (const auto entry : updates) {
                const auto enable = detail::boundedConstantIndex(graph, entry.enable);
                if (entry.indices.empty() && enable == 1) evidence.reset();
                if (enable != 0) {
                    std::optional<uint64_t> dynamic;
                    bool outside = false;
                    for (std::size_t axis = 0; axis < entry.indices.size(); ++axis) {
                        const auto index = detail::boundedConstantIndex(graph, entry.indices[axis]);
                        if (!index && !dynamic) dynamic = axis;
                        if (index && *index >= static_cast<uint64_t>(shape[axis])) outside = true;
                    }
                    if (dynamic && !outside && !evidence) evidence = DynamicUpdateEvidence{ordinal, *dynamic};
                }
                ++ordinal;
            }
            return evidence;
        }

        std::optional<std::vector<StaticCombArrayUpdate>> staticCombArrayUpdates(const Graph& graph, OperationId operation)
        {
            const ::wolvrix::lib::dialect::grh::CombArrayUpdateView updates(graph, operation);
            const auto shape = graph.valueShape(updates.base());
            std::vector<StaticCombArrayUpdate> result;
            result.reserve(updates.size());
            bool anyDynamic = false;
            for (const auto update : updates) {
                const auto enable = detail::boundedConstantIndex(graph, update.enable);
                if (enable == 0) continue;
                if (update.indices.empty() && enable == 1) {
                    result.clear();
                    anyDynamic = false;
                }
                bool dynamic = false, outside = false;
                int64_t offset = 0, width = graph.valueWidth(updates.base());
                for (std::size_t axis = 0; axis < update.indices.size(); ++axis) {
                    width /= shape[axis];
                    const auto index = detail::boundedConstantIndex(graph, update.indices[axis]);
                    if (!index) dynamic = true;
                    else if (*index >= static_cast<uint64_t>(shape[axis])) outside = true;
                    else offset += static_cast<int64_t>(*index) * width;
                }
                if (outside) continue;
                if (dynamic) { anyDynamic = true; continue; }
                result.push_back({update.enable, update.data, {offset, width}});
            }
            if (anyDynamic) return std::nullopt;
            return result;
        }

        // Follow only inputs that can still contribute after ordered overwrites.
        // In particular a definite whole write kills even a cyclic old base.
        void appendLiveUpdateInputs(const Graph& graph, OperationId operation,
                                    std::span<const StaticCombArrayUpdate> updates, std::vector<ValueId>& pending)
        {
            const auto base = ::wolvrix::lib::dialect::grh::CombArrayUpdateView(graph, operation).base();
            std::vector<SliceGeometry> uncovered{{0, graph.valueWidth(base)}};
            for (auto iterator = updates.rbegin(); iterator != updates.rend() && !uncovered.empty(); ++iterator) {
                const auto& update = *iterator;
                const auto low = update.region.offset, high = low + update.region.width;
                bool live = false;
                for (const auto& region : uncovered)
                    live = live || (region.offset < high && low < region.offset + region.width);
                if (!live) continue;
                pending.push_back(update.data);
                if (detail::constantIndex(graph, update.enable) != 1) continue;
                std::vector<SliceGeometry> remainder;
                for (const auto& region : uncovered) {
                    const auto end = region.offset + region.width;
                    if (end <= low || region.offset >= high) remainder.push_back(region);
                    else {
                        if (region.offset < low) remainder.push_back({region.offset, low - region.offset});
                        if (end > high) remainder.push_back({high, end - high});
                    }
                }
                uncovered = std::move(remainder);
            }
            if (!uncovered.empty()) pending.push_back(base);
        }

        GraphEvolutionTrace::Geometry selectionTraceGeometry(const Graph &graph, ValueId base,
                                                             const SliceGeometry &selection)
        {
            const auto shape = graph.valueShape(base);
            return {"packed-selection", GraphEvolutionTrace::ref(base),
                    std::vector<int64_t>(shape.begin(), shape.end()), {}, selection.offset, selection.width};
        }

        struct SelectionKey
        {
            ValueId base;
            int64_t offset = 0;
            int64_t width = 0;
            LogicalType type;

            bool operator==(const SelectionKey &) const = default;
        };

        struct SelectionKeyHash
        {
            std::size_t operator()(const SelectionKey &key) const noexcept
            {
                std::size_t seed = ValueIdHash{}(key.base);
                const auto mix = [&seed](std::size_t value) {
                    seed ^= value + 0x9e3779b97f4a7c15ULL + (seed << 6) + (seed >> 2);
                };
                mix(static_cast<std::size_t>(key.offset));
                mix(static_cast<std::size_t>(key.width));
                mix(static_cast<std::size_t>(key.type.kind));
                mix(static_cast<std::size_t>(key.type.width));
                mix(static_cast<std::size_t>(key.type.isSigned));
                mix(static_cast<std::size_t>(key.type.domain));
                for (const int64_t dim : key.type.shape)
                {
                    mix(static_cast<std::size_t>(dim));
                }
                return seed;
            }
        };

        // A named array object is replaced by sibling scalar objects.  Physical
        // aggregate views may remain until DCE and are shared implementation.
        class SemanticArrayNodes
        {
        public:
            SemanticArrayNodes(Graph &graph, SemanticNodeEvolution *trace)
                : graph_(graph), trace_(trace),
                  initialNodeCapacity_(graph.semanticTree() ? graph.semanticTree()->nodeCapacity() : 0)
            {
                writeSplitProgress("semantic-node-index:scan-start");
                std::vector<uint8_t> boundaryParents(graph_.semanticTree() ? graph_.semanticTree()->nodeCapacity() : 0);
                const auto markParent = [&](SemanticId id) {
                    if (id < boundaryParents.size()) boundaryParents[id] = 1;
                };
                std::size_t maxOperation = 0;
                for (const auto operation : graph_.operations()) {
                    maxOperation = std::max(maxOperation, static_cast<std::size_t>(operation.index));
                    if (boundaryParents.empty()) continue;
                    const auto kind = graph_.opKind(operation);
                    const bool read = ::wolvrix::lib::dialect::grh::isRegisterReadPortKind(kind);
                    if (kind == ::wolvrix::lib::dialect::grh::op::registerDecl || read || ::wolvrix::lib::dialect::grh::isRegisterWritePortKind(kind))
                        for (const auto id : graph_.opSemanticIds(operation)) markParent(id);
                    if (read) for (const auto value : graph_.opResults(operation))
                        for (const auto id : graph_.valueSemanticIds(value)) markParent(id);
                }
                std::size_t maxValue = 0;
                for (const auto value : graph_.values()) maxValue = std::max(maxValue, static_cast<std::size_t>(value.index));
                claimSeen_.assign(maxOperation + 1, 0);
                migrationOperationSeen_.assign(maxOperation + 1, 0);
                migrationValueSeen_.assign(maxValue + 1, 0);
                if (const auto *tree = graph_.semanticTree()) {
                    const auto capacity = tree->nodeCapacity();
                    for (std::size_t index = 1; index < tree->nodeCapacity(); ++index) {
                        const auto id = static_cast<SemanticId>(index);
                        if (!tree->contains(id)) continue;
                        for (const auto anchor : tree->anchors(id)) {
                            const ValueId value{anchor.index, anchor.generation, graph_.id()};
                            if (!graph_.valueShape(value).empty()) {
                                markParent(id);
                                if (arrayValues_.try_emplace(id, value).second)
                                    arrayNodeIds_.push_back(id);
                                arrayOwners_[value].push_back(id);
                            }
                        }
                        if ((index & ((1U << 20) - 1)) == 0)
                            writeSplitProgress("semantic-node-index:scanned=" + std::to_string(index) +
                                               "/" + std::to_string(capacity));
                    }
                }
                writeSplitProgress("semantic-node-index:boundary-uses-start; arrays=" +
                                   std::to_string(arrayNodeIds_.size()));
                std::size_t boundaryIndex = 0;
                for (const auto &use : graph_.semanticBoundaryUses()) if (use.source && use.target) {
                    // Only array anchors and state owners can become parents.
                    if (use.target < boundaryParents.size() && boundaryParents[use.target])
                        incoming_[use.target].push_back(use);
                    if (use.source < boundaryParents.size() && boundaryParents[use.source])
                        outgoing_[use.source].push_back(use);
                    if ((++boundaryIndex & ((1U << 20) - 1)) == 0)
                        writeSplitProgress("semantic-node-index:boundary-uses=" + std::to_string(boundaryIndex));
                }
                for (const auto &binding : graph_.semanticBindings())
                    if (arrayValues_.contains(binding.semantic)) boundNodes_.insert(binding.semantic);
                writeSplitProgress("semantic-node-index:ready; arrays=" + std::to_string(arrayNodeIds_.size()) +
                                   "; boundary-uses=" + std::to_string(boundaryIndex));
            }

            const std::vector<SemanticId> &arrayNodeIds() const { return arrayNodeIds_; }
            bool originalNode(SemanticId id) const {
                return id && id < initialNodeCapacity_ && graph_.semanticTree() &&
                    graph_.semanticTree()->contains(id);
            }
            bool split(SemanticId id) const { return members_.contains(id); }
            ValueId arrayValue(SemanticId id) const {
                const auto found = arrayValues_.find(id);
                return found == arrayValues_.end() ? ValueId{} : found->second;
            }
            bool hasRetainedArrayOwner(ValueId value) const {
                for (const auto id : arrayOwners(value))
                    if (!split(id) && graph_.semanticTree()->contains(id)) return true;
                return false;
            }
            std::span<const SemanticId> arrayOwners(ValueId value) const {
                const auto found = arrayOwners_.find(value);
                return found == arrayOwners_.end() ? std::span<const SemanticId>{} : found->second;
            }
            std::size_t replacementCount() const { return members_.size(); }
            std::size_t residualCount() const {
                std::size_t count = 0;
                if (const auto *tree = graph_.semanticTree())
                    for (const auto &[parent, children] : members_) count += tree->contains(parent);
                return count;
            }
            std::size_t memberCount() const {
                std::size_t count = 0;
                for (const auto &[parent, children] : members_) count += children.size();
                return count;
            }
            void begin(const std::string &reason) { if (trace_) trace_->begin(reason); }
            void commit() {
                if (!trace_) return;
                writeSplitProgress("node-evolution:commit-start");
                trace_->commit();
                writeSplitProgress("node-evolution:commit-done");
            }
            void touch(OperationId operation) { if (trace_) trace_->touchOperation(operation, false); }

            bool prepare(SemanticId id, std::span<const int64_t> shape)
            {
                return prepareMany(std::span<const SemanticId>(&id, 1), shape);
            }

            bool prepareMany(std::span<const SemanticId> requested, std::span<const int64_t> shape)
            {
                if (!graph_.semanticTree() || requested.empty()) return true;
                auto &tree = *graph_.semanticTree();
                int64_t count = 1;
                for (const auto dimension : shape) {
                    if (dimension <= 0 || count > std::numeric_limits<int32_t>::max() / dimension) return false;
                    count *= dimension;
                }
                if (shape.empty()) return false;
                struct Plan { SemanticId id; wolvrix::lib::core::SemanticPathId parent;
                    std::vector<std::string> names; };
                std::vector<Plan> plans;
                plans.reserve(requested.size());
                slang::flat_hash_set<NameKey, NameKeyHash, std::equal_to<NameKey>> delta;
                std::unordered_set<SemanticId> seen;
                const auto occupied = [&](auto parent, const std::string &name) {
                    const NameKey key{parent, name};
                    return delta.contains(key) || retiredNames_.contains(key) || findName(parent, name);
                };
                // Simulate every current/next owner in one family before any
                // member is published. Existing Nodes keep their identities;
                // only new members receive collision suffixes.
                for (const auto id : requested) {
                    if (!id || members_.contains(id) || !seen.insert(id).second) continue;
                    const auto parent = tree.node(id).parent;
                    const std::string name(tree.name(id));
                    Plan plan{id, parent, {}};
                    plan.names.reserve(static_cast<std::size_t>(count));
                    for (int64_t index = 0; index < count; ++index) {
                        auto memberName = indexedName(name, shape, index);
                        while (occupied(parent, memberName)) memberName += "_0";
                        delta.insert({parent, memberName});
                        plan.names.push_back(std::move(memberName));
                    }
                    plans.push_back(std::move(plan));
                }
                std::vector<SemanticId> added;
                std::size_t addedCount = 0;
                for (const auto &plan : plans) {
                    if (plan.names.size() > added.max_size() - addedCount)
                        throw std::length_error("too many Semantic array members");
                    addedCount += plan.names.size();
                }
                added.reserve(addedCount);
                const auto pendingCheckpoint = pending_.size();
                try {
                    for (const auto &plan : plans) {
                        auto &members = members_[plan.id];
                        members.reserve(plan.names.size());
                        pending_.push_back(plan.id);
                        for (const auto &name : plan.names) {
                            const auto member = graph_.addSemanticNode({0, plan.parent, name, {}, {}});
                            added.push_back(member);
                            members.push_back(member);
                            if (trace_) {
                                slang::SmallVector<int64_t, 4> coordinates;
                                coordinates.resize(shape.size());
                                auto remaining = static_cast<int64_t>(members.size() - 1);
                                for (std::size_t axis = shape.size(); axis-- > 0;) {
                                    coordinates[axis] = remaining % shape[axis];
                                    remaining /= shape[axis];
                                }
                                trace_->lineage(plan.id, member,
                                    std::span<const int64_t>(coordinates.data(), coordinates.size()));
                            }
                        }
                    }
                    // Temporal edges are a declaration relation. Memberize
                    // both endpoints using the actual state family, before
                    // removing either aggregate identity.
                    for (const auto& plan : plans) for (const auto& use : incoming_[plan.id]) {
                        if (use.kind != "state_update") continue;
                        const auto source = members_.find(use.source);
                        if (source == members_.end() || source->second.size() != members_[plan.id].size()) continue;
                        for (std::size_t index = 0; index < source->second.size(); ++index)
                            graph_.addSemanticBoundaryUse({source->second[index], members_[plan.id][index], {}, {},
                                std::numeric_limits<uint32_t>::max(), "state_update"});
                    }
                } catch (...) {
                    for (auto it = added.rbegin(); it != added.rend(); ++it) graph_.eraseSemanticNode(*it);
                    for (const auto &plan : plans) members_.erase(plan.id);
                    pending_.resize(pendingCheckpoint);
                    throw;
                }
                return true;
            }

            slang::SmallVector<SemanticId, 4> elementIds(std::span<const SemanticId> ids, int64_t element) const
            {
                slang::SmallVector<SemanticId, 4> result;
                result.reserve(ids.size());
                for (const auto id : ids) {
                    const auto found = members_.find(id);
                    result.push_back(found == members_.end() ? id : found->second.at(static_cast<std::size_t>(element)));
                }
                return result;
            }

            void operation(OperationId operation, std::span<const SemanticId> original, int64_t element)
            {
                const auto ids = elementIds(original, element);
                graph_.setOpSemanticIds(operation, ids);
            }

            SemanticId directScalarSource(SemanticId parent, ValueId value) const
            {
                const auto incoming = incoming_.find(parent);
                if (incoming == incoming_.end()) return 0;
                const auto owners = graph_.valueSemanticIds(value);
                if (owners.size() != 1) return 0;
                const auto source = owners.front();
                if (source == parent || !originalNode(source) || split(source)) return 0;
                for (const auto &use : incoming->second)
                    if (use.kind == "data" && use.source == source && use.value == value) return source;
                return 0;
            }

            std::pair<SemanticId, ValueId> assignmentSourceMember(
                SemanticId parent, OperationId user, uint32_t operand, ValueId array,
                int64_t offset, const LogicalType &type) const
            {
                const auto width = graph_.valueLogicalType(array).leafWidth();
                if (type.width <= 0 || width < type.width || offset < 0 || offset % width) return {};
                const auto incoming = incoming_.find(parent);
                if (incoming == incoming_.end()) return {};
                SemanticId source = 0;
                for (const auto &use : incoming->second) {
                    if (use.kind != "data" || use.user != user || use.operandIndex != operand ||
                        use.value != array) continue;
                    if (use.source == parent || (source && source != use.source)) return {};
                    source = use.source;
                }
                const auto found = members_.find(source);
                const auto index = static_cast<std::size_t>(offset / width);
                if (found == members_.end() || arrayValue(source) != array || index >= found->second.size())
                    return {};
                const auto child = found->second[index];
                const auto anchors = graph_.semanticNodeAnchors(child);
                if (anchors.size() != 1) return {};
                auto sourceType = graph_.valueLogicalType(anchors.front());
                if (sourceType.width != width) return {};
                sourceType.width = type.width;
                if (sourceType != type) return {};
                return {child, anchors.front()};
            }

            slang::SmallVector<SemanticId, 4> namedArraySources(SemanticId target, int64_t leafWidth) const
            {
                slang::SmallVector<SemanticId, 4> sources;
                const auto incoming = incoming_.find(target);
                if (incoming == incoming_.end()) return sources;
                for (const auto &use : incoming->second) {
                    if (use.kind != "data" || !use.user || use.operandIndex != 0 || use.source == target ||
                        split(use.source) || !use.value || arrayValue(use.source) != use.value ||
                        graph_.valueLogicalType(use.value).leafWidth() < leafWidth) continue;
                    if (std::find(sources.begin(), sources.end(), use.source) == sources.end())
                        sources.push_back(use.source);
                }
                return sources;
            }

            SemanticId indexedAssignmentSource(SemanticId target, OperationId read, ValueId array,
                                               int64_t index, ValueId operand)
            {
                SemanticId result = 0;
                for (const auto parent : arrayOwners(array)) {
                    const auto children = members_.find(parent);
                    if (parent == target || children == members_.end() || index < 0 ||
                        index >= static_cast<int64_t>(children->second.size()) ||
                        !outgoing_.contains(parent)) continue;
                    const auto child = children->second[static_cast<std::size_t>(index)];
                    const auto owners = graph_.valueSemanticIds(operand);
                    if (std::find(owners.begin(), owners.end(), child) == owners.end()) continue;
                    const auto &uses = outgoingIndex(parent).operations;
                    const auto rows = uses.find(read);
                    if (rows == uses.end()) continue;
                    for (const auto row : rows->second) {
                        const auto &use = outgoing_.at(parent)[row];
                        if (use.target != target || use.value != array || use.operandIndex != 0) continue;
                        if (result && result != child) return 0;
                        result = child;
                    }
                }
                return result;
            }

            void addAssignmentBoundary(SemanticId parent, int64_t element, ValueId value,
                                       ValueId operand, SemanticId source)
            {
                const auto member = members_.at(parent).at(static_cast<std::size_t>(element));
                const auto assignment = graph_.valueDef(value);
                const auto owners = graph_.opSemanticIds(assignment);
                if (std::find(owners.begin(), owners.end(), member) == owners.end()) return;
                for (const auto row : graph_.semanticBoundaryUseIndicesForNode(member)) {
                    const auto &use = graph_.semanticBoundaryUses()[row];
                    if (use.user == assignment && use.operandIndex == 0 && use.value == operand) return;
                }
                graph_.addSemanticBoundaryUse({source, member, operand, assignment, 0, "data"});
            }

            void anchor(ValueId value, std::span<const SemanticId> original, int64_t element,
                        SemanticId directSource = 0)
            {
                slang::SmallVector<SemanticId, 4> ids;
                slang::SmallVector<std::pair<SemanticId, SemanticId>, 4> resolved;
                ids.reserve(original.size());
                resolved.reserve(original.size());
                for (const auto parent : original) {
                    const auto found = members_.find(parent);
                    if (found == members_.end()) ids.push_back(parent);
                    else {
                        const auto member = found->second.at(static_cast<std::size_t>(element));
                        ids.push_back(member);
                        resolved.emplace_back(parent, member);
                    }
                }
                graph_.addValueSemanticIds(value, std::span<const SemanticId>(ids.data(), ids.size()));
                for (const auto &[parent, member] : resolved) {
                    const bool hasIncoming = incoming_.contains(parent);
                    const bool hasOutgoing = outgoing_.contains(parent);
                    if (hasIncoming || hasOutgoing)
                        memberAnchorOwners_[value].push_back({parent, member});
                    buildMemberCone(parent, member, value, hasIncoming);
                    if (directSource) {
                        const auto assign = graph_.valueDef(value);
                        graph_.addSemanticBoundaryUse({directSource, member, graph_.opOperands(assign).front(),
                                                       assign, 0, "data"});
                    } else if (hasIncoming) {
                        migrateIncoming(parent, member, value);
                    }
                    if (hasOutgoing) {
                        const auto &index = outgoingIndex(parent);
                        const auto &outgoing = outgoing_.at(parent);
                        if (const auto rows = index.values.find(value); rows != index.values.end())
                            for (const auto ordinal : rows->second) {
                                const auto &originalUse = outgoing[ordinal];
                                if (!graph_.semanticTree()->contains(originalUse.target)) continue;
                                auto use = originalUse;
                                use.source = member;
                                graph_.addSemanticBoundaryUse(std::move(use));
                            }
                    }
                }
            }

            std::vector<std::pair<int64_t, OperationId>> retargetedReads(
                SemanticId parent, const LogicalType &scalar, int64_t elements) const
            {
                std::vector<std::pair<int64_t, OperationId>> reads;
                const auto outgoing = outgoing_.find(parent);
                if (outgoing == outgoing_.end()) return reads;
                for (const auto &use : outgoing->second) {
                    if (use.kind != "data" || !use.user || use.operandIndex != 0 || !use.value ||
                        std::none_of(graph_.valueUsers(use.value).begin(), graph_.valueUsers(use.value).end(),
                            [&](const auto &user) { return user.operation == use.user && user.operandIndex == 0; }) ||
                        graph_.opKind(use.user) != ::wolvrix::lib::dialect::grh::op::assign ||
                        graph_.opOperands(use.user).size() != 1 || graph_.opOperands(use.user).front() != use.value ||
                        graph_.opResults(use.user).size() != 1 ||
                        graph_.valueLogicalType(graph_.opResults(use.user).front()) != scalar) continue;
                    for (const auto attribute : graph_.opAttrRange(use.user)) {
                        if (attribute.key() != "firrtl.retargetedArrayReadOffset") continue;
                        const auto offset = attribute.value().get<int64_t>();
                        if (offset && *offset >= 0 && *offset % scalar.width == 0 &&
                            *offset / scalar.width < elements)
                            reads.emplace_back(*offset, use.user);
                    }
                }
                return reads;
            }

            void selectionBoundary(ValueId base, ValueId selected, OperationId user, int64_t offset)
            {
                for (const auto parent : arrayOwners(base)) {
                    const auto members = members_.find(parent);
                    if (members == members_.end()) continue;
                    const auto width = graph_.valueLogicalType(base).leafWidth();
                    if (width <= 0 || offset < 0 || offset % width || graph_.valueWidth(selected) != width) continue;
                    const auto index = static_cast<std::size_t>(offset / width);
                    if (index >= members->second.size()) continue;
                    if (const auto outgoing = outgoing_.find(parent); outgoing != outgoing_.end()) {
                        const auto &lookup = outgoingIndex(parent);
                        const auto users = lookup.operations.find(user);
                        const auto values = lookup.valuesWithoutUser.find(base);
                        const std::span<const std::size_t> userRows = users == lookup.operations.end() ?
                            std::span<const std::size_t>{} :
                            std::span<const std::size_t>(users->second.data(), users->second.size());
                        const std::span<const std::size_t> valueRows = values == lookup.valuesWithoutUser.end() ?
                            std::span<const std::size_t>{} :
                            std::span<const std::size_t>(values->second.data(), values->second.size());
                        std::size_t userIndex = 0;
                        std::size_t valueIndex = 0;
                        // The disjoint buckets retain original outgoing row order.
                        while (userIndex < userRows.size() || valueIndex < valueRows.size()) {
                            const auto ordinal = valueIndex == valueRows.size() ||
                                (userIndex < userRows.size() && userRows[userIndex] < valueRows[valueIndex]) ?
                                userRows[userIndex++] : valueRows[valueIndex++];
                            const auto &originalUse = outgoing->second[ordinal];
                            if (!graph_.semanticTree()->contains(originalUse.target)) continue;
                            auto use = originalUse;
                            use.source = members->second[index];
                            use.value = selected;
                            use.user = user;
                            use.operandIndex = 0;
                            graph_.addSemanticBoundaryUse(std::move(use));
                        }
                    }
                    const auto owners = graph_.opSemanticIds(user);
                    if (std::find(owners.begin(), owners.end(), parent) == owners.end()) continue;
                    auto operationOwners = std::vector<SemanticId>(owners.begin(), owners.end());
                    const auto parentOwner = std::find(operationOwners.begin(), operationOwners.end(), parent);
                    if (parentOwner != operationOwners.end()) {
                        operationOwners.erase(parentOwner);
                        operationOwners.push_back(members->second[index]);
                        graph_.setOpSemanticIds(user, operationOwners);
                    }
                }
            }

            void finish(SemanticId id)
            {
                const auto found = members_.find(id);
                if (found == members_.end() || !graph_.semanticTree()->contains(id)) return;
                std::unordered_map<OperationId, std::vector<SemanticId>, wolvrix::lib::core::OperationIdHash> consumers;
                slang::flat_hash_set<OperationId, wolvrix::lib::core::OperationIdHash> visiting;
                const std::vector<SemanticId> emptyOwners;
                const auto actualConsumers = [&](auto &&self, OperationId operation) -> const std::vector<SemanticId> & {
                    if (const auto cached = consumers.find(operation); cached != consumers.end()) return cached->second;
                    if (!visiting.insert(operation).second) return emptyOwners;
                    std::vector<SemanticId> owners;
                    slang::flat_hash_set<SemanticId> seenOwners;
                    const auto add = [&](SemanticId owner) {
                        if (owner != id && !members_.contains(owner) && seenOwners.insert(owner).second)
                            owners.push_back(owner);
                    };
                    for (const auto owner : graph_.opSemanticIds(operation)) add(owner);
                    for (const auto result : graph_.opResults(operation))
                        for (const auto owner : graph_.valueSemanticIds(result)) add(owner);
                    if (owners.empty()) for (const auto result : graph_.opResults(operation))
                        for (const auto &use : graph_.valueUsers(result))
                            for (const auto owner : self(self, use.operation)) add(owner);
                    visiting.erase(operation);
                    return consumers.emplace(operation, std::move(owners)).first->second;
                };
                bool residual = false;
                std::size_t maxOwnerCount = 0;
                for (const auto operation : graph_.semanticNodeOperations(id)) {
                        auto ids = graph_.opSemanticIds(operation);
                        maxOwnerCount = std::max(maxOwnerCount, ids.size());
                        const auto parentClaims = claims_.find(id);
                        const auto claim = parentClaims == claims_.end() ? nullptr : [&]() -> const std::vector<SemanticId> * {
                            const auto operationClaim = parentClaims->second.find(operation);
                            return operationClaim == parentClaims->second.end() ? nullptr : &operationClaim->second;
                        }();
                        if (isScaffold(graph_.opKind(operation)) && scaffolds_.insert(operation).second)
                            cleanupQueue_.push_back(operation);
                        std::vector<SemanticId> directAdditions;
                        const std::vector<SemanticId> *additions = claim;
                        bool covered = claim && !claim->empty();
                        if (!claim) {
                            // Other operation owners already survive this edit.
                            // Add only result owners; copying existing owners into
                            // the replacement would normalize a shared guard's
                            // complete consumer list for every split array.
                            covered = std::any_of(ids.begin(), ids.end(), [&](SemanticId owner) {
                                return owner != id && !members_.contains(owner);
                            });
                            for (const auto value : graph_.opResults(operation))
                                for (const auto owner : graph_.valueSemanticIds(value))
                                    if (owner != id && !members_.contains(owner)) directAdditions.push_back(owner);
                            covered = covered || !directAdditions.empty();
                            additions = covered ? &directAdditions : &actualConsumers(actualConsumers, operation);
                            covered = covered || !additions->empty();
                        }
                        if (!covered) {
                            residual = true;
                            continue;
                        }
                        // Shared combinational ownership is a set. State
                        // declarations/ports keep their planning order.
                        graph_.updateOpSemanticIds(operation, std::span<const SemanticId>(&id, 1), *additions,
                                                   !isScaffold(graph_.opKind(operation)));
                }
                if (maxOwnerCount >= 1024 && (id & 4095) == 0)
                    writeSplitProgress("members:shared-owners; id=" + std::to_string(id) +
                                       "; max=" + std::to_string(maxOwnerCount));
                if (!residual) retire(id);
            }

            void finishPending()
            {
                for (const auto id : pending_) finish(id);
                pending_.clear();
            }

            void indexedRead(ValueId value, SemanticId state, int64_t element)
            {
                const auto members = members_.find(state);
                if (members != members_.end() && outgoing_.contains(state))
                    indexedReads_.push_back({value, state, members->second.at(static_cast<std::size_t>(element))});
            }

            bool finishIndexedReads(bool keepDeclared)
            {
                constexpr auto noOperand = std::numeric_limits<uint32_t>::max();
                auto &tree = *graph_.semanticTree();
                std::vector<SemanticId> retired;
                for (const auto &[value, state, source] : indexedReads_) {
                    const auto anchors = memberAnchorOwners_.find(value);
                    if (anchors == memberAnchorOwners_.end()) continue;
                    const auto read = graph_.valueDef(value);
                    for (const auto &[parent, member] : anchors->second) {
                        if (member == source || !tree.contains(member)) continue;
                        const auto incoming = incoming_.find(parent);
                        if (incoming == incoming_.end()) continue;
                        const auto fromState = [&](const auto &use) {
                            return use.kind == "data" && use.source == state;
                        };
                        if (std::none_of(incoming->second.begin(), incoming->second.end(), fromState))
                            continue;
                        const wolvrix::lib::core::SemanticBoundaryUse sourceUse{
                            source, member, value, {}, noOperand, "data"};
                        const auto members = tree.operations(member);
                        const auto memberAnchors = tree.anchors(member);
                        const auto inputs = graph_.semanticBoundaryUseIndicesForNode(member);
                        const auto outputs = graph_.semanticBoundaryUseIndicesForSource(member);
                        // The consumer array may have been memberized before
                        // its state source existed. Resolve the original edge
                        // now, using the actual indexed read and member.
                        const bool isForwarder = memberAnchors.size() == 1 &&
                            *memberAnchors.begin() == wolvrix::lib::core::SemanticEntityRef{value.index, value.generation} &&
                            (members.empty() || (members.size() == 1 &&
                             *members.begin() == wolvrix::lib::core::SemanticEntityRef{read.index, read.generation})) &&
                            std::all_of(incoming->second.begin(), incoming->second.end(), fromState) &&
                            std::all_of(inputs.begin(), inputs.end(), [&](std::size_t row) {
                                return graph_.semanticBoundaryUses()[row] == sourceUse;
                            }) &&
                            std::all_of(outputs.begin(), outputs.end(), [&](std::size_t row) {
                                const auto &use = graph_.semanticBoundaryUses()[row];
                                return use.kind == "data" && use.value == value &&
                                    use.target != member && use.target != source;
                            });
                        if (!isForwarder || graph_.valueIsInput(value) || graph_.valueIsOutput(value) ||
                            graph_.valueIsInout(value) ||
                            (keepDeclared && (graph_.isDeclaredSymbol(graph_.valueSymbol(value)) ||
                                              graph_.isDeclaredSymbol(graph_.operationSymbol(read)))) ||
                            boundNodes_.contains(parent) || !graph_.semanticBindingsForNode(member).empty()) {
                            graph_.addSemanticBoundaryUse(sourceUse);
                            continue;
                        }
                        const slang::SmallVector<std::size_t, 4> rows(outputs.begin(), outputs.end());
                        for (const auto row : rows) {
                            auto use = graph_.semanticBoundaryUses()[row];
                            use.source = source;
                            graph_.addSemanticBoundaryUse(std::move(use));
                        }
                        retired.push_back(member);
                    }
                }
                if (!retired.empty()) {
                    std::sort(retired.begin(), retired.end());
                    retired.erase(std::unique(retired.begin(), retired.end()), retired.end());
                    graph_.replaceSemanticNodes(retired, {});
                }
                return !retired.empty();
            }

            bool forwardPackedScalarAliases()
            {
                const auto &tree = *graph_.semanticTree();
                slang::flat_hash_set<SemanticId> portNodes;
                for (const auto key : {"firrtl.semanticPortNodes", "firrtl.externalInstanceSemanticPortNodes"})
                    if (const auto ports = graph_.metadata(key))
                        if (const auto *ids = std::get_if<std::vector<int64_t>>(&*ports))
                            for (const auto id : *ids)
                                if (id > 0 && std::in_range<SemanticId>(id))
                                    portNodes.insert(static_cast<SemanticId>(id));

                struct Alias { SemanticId node, source; ValueId value, input; };
                std::vector<Alias> aliases;
                for (const auto &[parent, children] : members_) {
                    if (portNodes.contains(parent) || boundNodes_.contains(parent)) continue;
                    for (const auto node : children) {
                        if (!tree.contains(node) || portNodes.contains(node)) continue;
                        const auto anchors = tree.anchors(node);
                        if (anchors.size() != 1 || tree.operations(node).size() < 2) continue;
                        const auto ref = *anchors.begin();
                        const ValueId value{ref.index, ref.generation, graph_.id()};
                        if (graph_.valueWidth(value) != 1 || graph_.valueType(value) != ValueType::Logic ||
                            !graph_.valueShape(value).empty() || graph_.valueIsInput(value) ||
                            graph_.valueIsOutput(value) || graph_.valueIsInout(value) ||
                            graph_.valueSemanticIds(value).size() != 1 ||
                            !graph_.semanticBindingsForNode(node).empty() ||
                            !graph_.semanticBindingsForValue(value).empty()) continue;
                        const auto assignment = graph_.valueDef(value);
                        if (!assignment || graph_.opKind(assignment) != ::wolvrix::lib::dialect::grh::op::assign) continue;
                        const auto operands = graph_.opOperands(assignment);
                        const auto assignmentOwners = graph_.opSemanticIds(assignment);
                        if (operands.size() != 1 || assignmentOwners.size() != 1 || assignmentOwners.front() != node ||
                            !graph_.sameValueType(value, operands.front())) continue;
                        const auto input = operands.front();
                        const auto read = graph_.valueDef(input);
                        const auto owners = graph_.valueSemanticIds(input);
                        if (!read || graph_.opKind(read) != ::wolvrix::lib::dialect::grh::op::registerReadPort ||
                            owners.size() != 1 || owners.front() == node) continue;
                        const auto source = owners.front();
                        const auto readOwners = graph_.opSemanticIds(read);
                        if (std::find(readOwners.begin(), readOwners.end(), source) == readOwners.end()) continue;

                        // The extra owned operations reconstruct a shared
                        // array. A private computation or state/effect role
                        // cannot be discarded with the scalar forwarding name.
                        const auto operations = tree.operations(node);
                        if (!std::all_of(operations.begin(), operations.end(), [&](auto member) {
                            const OperationId operation{member.index, member.generation, graph_.id()};
                            if (operation == assignment) return true;
                            const auto kind = graph_.opKind(operation);
                            return graph_.opSemanticIds(operation).size() > 1 &&
                                (kind == ::wolvrix::lib::dialect::grh::op::assign || kind == ::wolvrix::lib::dialect::grh::op::arrayCreate ||
                                 kind == ::wolvrix::lib::dialect::grh::op::concat);
                        })) continue;
                        const auto edges = graph_.semanticBoundaryUses();
                        const auto incoming = graph_.semanticBoundaryUseIndicesForNode(node);
                        const auto outgoing = graph_.semanticBoundaryUseIndicesForSource(node);
                        if (!std::all_of(incoming.begin(), incoming.end(), [&](std::size_t row) {
                            const auto &use = edges[row];
                            return use.kind == "data" && ((use.user != assignment && use.value != input) ||
                                (use.source == source && use.value == input && use.operandIndex == 0));
                        }) || !std::all_of(outgoing.begin(), outgoing.end(), [&](std::size_t row) {
                            const auto &use = edges[row];
                            return use.kind == "data" && use.value == value &&
                                (!use.user || use.operandIndex < graph_.opOperands(use.user).size()) &&
                                use.target != source && use.target != node;
                        })) continue;
                        aliases.push_back({node, source, value, input});
                    }
                }
                if (aliases.empty()) return false;
                slang::flat_hash_set<SemanticId> candidates;
                for (const auto &alias : aliases) candidates.insert(alias.node);
                slang::flat_hash_set<SemanticId> retain;
                slang::flat_hash_set<OperationId, wolvrix::lib::core::OperationIdHash> checked;
                struct PackingOwners { OperationId operation; std::vector<SemanticId> consumers; };
                std::vector<PackingOwners> packingOwners;
                slang::flat_hash_set<OperationId, wolvrix::lib::core::OperationIdHash> deadPacking;
                const auto consumerOwners = [&](OperationId root) -> std::optional<std::vector<SemanticId>> {
                    if (deadPacking.contains(root)) return std::vector<SemanticId>{};
                    std::vector<SemanticId> result;
                    slang::flat_hash_set<OperationId, wolvrix::lib::core::OperationIdHash> visited;
                    slang::SmallVector<OperationId, 16> pending{root};
                    std::size_t remaining = 4096;
                    while (!pending.empty()) {
                        const auto operation = pending.back();
                        pending.pop_back();
                        if (remaining-- == 0) return std::nullopt;
                        if (!visited.insert(operation).second) continue;
                        const auto addOwner = [&](SemanticId owner) {
                            if (!candidates.contains(owner)) result.push_back(owner);
                        };
                        const auto first = result.size();
                        for (const auto owner : graph_.opSemanticIds(operation)) addOwner(owner);
                        const auto values = graph_.opResults(operation);
                        for (const auto value : values)
                            for (const auto owner : graph_.valueSemanticIds(value)) addOwner(owner);
                        if (result.size() != first) continue;
                        if (values.size() != 1 || !isScaffold(graph_.opKind(operation)) ||
                            operationEffect(graph_, operation) != core::OpEffect::Pure) return std::nullopt;
                        const auto value = values.front();
                        if (graph_.valueIsInput(value) || graph_.valueIsOutput(value) ||
                            graph_.valueIsInout(value) || !graph_.semanticBindingsForValue(value).empty())
                            return std::nullopt;
                        const auto &users = graph_.valueUsers(value);
                        if (users.size() > remaining || pending.size() > remaining - users.size())
                            return std::nullopt;
                        for (const auto &user : users)
                            pending.push_back(user.operation);
                    }
                    if (result.empty()) {
                        // A pure reconstruction with no observable consumers
                        // can lose its owners and be removed by the next DCE.
                        if (std::none_of(visited.begin(), visited.end(), [&](OperationId op) {
                            return graph_.valueUsers(graph_.opResults(op).front()).empty();
                        })) return std::nullopt;
                        deadPacking.insert(visited.begin(), visited.end());
                    }
                    std::sort(result.begin(), result.end());
                    result.erase(std::unique(result.begin(), result.end()), result.end());
                    return result;
                };
                for (const auto &alias : aliases)
                    for (const auto member : tree.operations(alias.node)) {
                        const OperationId operation{member.index, member.generation, graph_.id()};
                        if (operation == graph_.valueDef(alias.value) || !checked.insert(operation).second) continue;
                        const auto owners = graph_.opSemanticIds(operation);
                        if (!std::all_of(owners.begin(), owners.end(), [&](SemanticId owner) {
                            return candidates.contains(owner);
                        })) continue;
                        auto consumers = consumerOwners(operation);
                        if (!consumers) retain.insert(owners.begin(), owners.end());
                        else if (!consumers->empty()) packingOwners.push_back({operation, std::move(*consumers)});
                    }
                std::erase_if(aliases, [&](const Alias &alias) { return retain.contains(alias.node); });
                if (aliases.empty()) return false;
                for (const auto &packing : packingOwners) {
                    const auto owners = graph_.opSemanticIds(packing.operation);
                    if (std::none_of(owners.begin(), owners.end(), [&](SemanticId owner) { return retain.contains(owner); }))
                        graph_.updateOpSemanticIds(packing.operation, {}, packing.consumers);
                }
                std::sort(aliases.begin(), aliases.end(), [](const Alias &a, const Alias &b) { return a.node < b.node; });
                std::vector<SemanticId> retired;
                retired.reserve(aliases.size());
                for (const auto &alias : aliases) {
                    const auto rows = graph_.semanticBoundaryUseIndicesForSource(alias.node);
                    const slang::SmallVector<std::size_t, 4> outgoing(rows.begin(), rows.end());
                    for (const auto row : outgoing) {
                        auto use = graph_.semanticBoundaryUses()[row];
                        use.source = alias.source;
                        graph_.addSemanticBoundaryUse(std::move(use));
                    }
                    retired.push_back(alias.node);
                }
                // Keep shared operations available through their remaining
                // owners. Remove the names before forwarding their values.
                graph_.replaceSemanticNodes(retired, {});
                for (const auto &alias : aliases)
                    graph_.replaceAllUses(alias.value, alias.input);
                return true;
            }

            bool cleanupScaffolds(bool final = false)
            {
                auto pending = std::move(cleanupQueue_);
                cleanupQueue_.clear();
                if (final) {
                    pending.assign(scaffolds_.begin(), scaffolds_.end());
                    // Final cleanup order is independent of hash table layout.
                    std::sort(pending.begin(), pending.end(), [](OperationId left, OperationId right) {
                        return left.index < right.index;
                    });
                }
                slang::flat_hash_set<SemanticId> affectedParents;
                std::vector<OperationId> erasedOperations;
                bool changed = false;
                while (!pending.empty()) {
                    const auto operation = pending.back();
                    pending.pop_back();
                    if (!scaffolds_.contains(operation)) continue;
                    const auto results = graph_.opResults(operation);
                    bool live = false;
                    for (const auto result : results) {
                        if (graph_.valueUsers(result).empty() && !graph_.valueIsInput(result) &&
                            !graph_.valueIsOutput(result) && !graph_.valueIsInout(result)) {
                            const auto anchors = graph_.valueSemanticIds(result);
                            slang::SmallVector<SemanticId, 4> retained;
                            for (const auto owner : anchors) {
                                if (!members_.contains(owner)) retained.push_back(owner);
                                else affectedParents.insert(owner);
                            }
                            if (retained.size() != anchors.size())
                                graph_.setValueSemanticIds(result, std::span<const SemanticId>(retained.data(), retained.size()));
                        }
                        live = live || !graph_.valueUsers(result).empty() || !graph_.valueSemanticIds(result).empty() ||
                            graph_.valueIsInput(result) || graph_.valueIsOutput(result) || graph_.valueIsInout(result);
                    }
                    if (live) continue;
                    slang::SmallVector<ValueId, 4> removedValues;
                    removedValues.append(results.begin(), results.end());
                    const auto operands = graph_.opOperands(operation);
                    slang::SmallVector<OperationId, 4> predecessors;
                    for (const auto operand : operands) {
                        const auto producer = graph_.valueDef(operand);
                        if (producer && scaffolds_.contains(producer)) predecessors.push_back(producer);
                    }
                    for (const auto owner : graph_.opSemanticIds(operation))
                        if (members_.contains(owner)) affectedParents.insert(owner);
                    graph_.eraseOpDeferringSemanticRemoval(operation, erasedOperations);
                    for (const auto value : removedValues) {
                        graph_.eraseValueUnchecked(value);
                    }
                    scaffolds_.erase(operation);
                    pending.insert(pending.end(), predecessors.begin(), predecessors.end());
                    changed = true;
                }
                graph_.finishErasedOpSemanticRemoval(erasedOperations);
                for (const auto parent : affectedParents)
                    if (graph_.semanticTree()->contains(parent) && graph_.semanticTree()->operations(parent).empty()) {
                        // The old packed value may still serve an unsplit
                        // consumer; its IR lifetime does not retain the replaced
                        // array object's identity once every op has a real owner.
                        retire(parent);
                        changed = true;
                    }
                cleanupQueue_.swap(pending);
                return changed;
            }

        private:
            using NameKey = std::pair<wolvrix::lib::core::SemanticPathId, std::string>;
            struct NameKeyHash {
                std::size_t operator()(const NameKey &key) const noexcept {
                    return std::hash<std::string_view>{}(key.second) ^
                        (std::size_t(key.first) * 0x9e3779b9u);
                }
            };

            void retire(SemanticId id)
            {
                const auto &tree = *graph_.semanticTree();
                const NameKey name{tree.node(id).parent, std::string(tree.name(id))};
                retiredNames_.insert(name);
                graph_.eraseSemanticNode(id);
                const auto &children = members_.at(id);
                if (children.size() == 1) graph_.renameSemanticNode(children.front(), name.second);
            }

            using OperationClaims = slang::flat_hash_map<OperationId, std::vector<SemanticId>,
                wolvrix::lib::core::OperationIdHash>;

            struct ConeWorkItem
            {
                ValueId value;
                bool claims = false;
                bool migration = false;
            };

            struct IncomingMigrationIndex
            {
                slang::flat_hash_map<ValueId, slang::SmallVector<std::size_t, 2>, ValueIdHash> values;
                slang::flat_hash_map<OperationId, slang::SmallVector<std::size_t, 2>,
                    wolvrix::lib::core::OperationIdHash> operations;
                slang::flat_hash_map<SemanticId, std::size_t> sourceOrdinals;
                std::vector<uint32_t> matchedEpochs;
                uint32_t epoch = 0;
            };

            struct OutgoingMigrationIndex
            {
                slang::flat_hash_map<ValueId, slang::SmallVector<std::size_t, 2>, ValueIdHash> values;
                slang::flat_hash_map<OperationId, slang::SmallVector<std::size_t, 2>,
                    wolvrix::lib::core::OperationIdHash> operations;
                slang::flat_hash_map<ValueId, slang::SmallVector<std::size_t, 2>, ValueIdHash> valuesWithoutUser;
            };

            const OutgoingMigrationIndex &outgoingIndex(SemanticId parent)
            {
                auto [entry, inserted] = outgoingMigrationIndices_.try_emplace(parent);
                if (inserted) {
                    const auto &uses = outgoing_.at(parent);
                    for (std::size_t ordinal = 0; ordinal < uses.size(); ++ordinal) {
                        const auto &use = uses[ordinal];
                        if (use.kind != "data") continue;
                        entry->second.values[use.value].push_back(ordinal);
                        if (use.user) entry->second.operations[use.user].push_back(ordinal);
                        else entry->second.valuesWithoutUser[use.value].push_back(ordinal);
                    }
                }
                return entry->second;
            }

            struct MigrationMatch
            {
                std::size_t ordinal;
                SemanticId sourceMember;
                ValueId value;
            };

            struct IndexedRead {
                ValueId value;
                SemanticId state;
                SemanticId member;
            };

            static void ensureEpochCapacity(std::vector<uint32_t> &marks, std::size_t index)
            {
                if (index < marks.size()) return;
                const auto grown = std::max(index + 1, std::max<std::size_t>(marks.size() * 2, 1024));
                marks.resize(grown, 0);
            }

            void advanceEpoch(uint32_t &epoch, std::vector<uint32_t> &marks)
            {
                ++epoch;
                if (epoch == 0) {
                    std::fill(marks.begin(), marks.end(), 0);
                    epoch = 1;
                }
            }

            void buildMemberCone(SemanticId parent, SemanticId member, ValueId root, bool includeMigration)
            {
                advanceEpoch(claimEpoch_, claimSeen_);
                if (includeMigration) {
                    migrationReachedValues_.clear();
                    ++migrationEpoch_;
                    if (migrationEpoch_ == 0) {
                        std::fill(migrationOperationSeen_.begin(), migrationOperationSeen_.end(), 0);
                        std::fill(migrationValueSeen_.begin(), migrationValueSeen_.end(), 0);
                        migrationEpoch_ = 1;
                    }
                }
                OperationClaims *parentClaims = nullptr;
                conePendingScratch_.clear();
                conePendingScratch_.push_back({root, true, includeMigration});
                while (!conePendingScratch_.empty()) {
                    const auto item = conePendingScratch_.back();
                    conePendingScratch_.pop_back();
                    const auto operation = graph_.valueDef(item.value);
                    bool claimsOperands = false;
                    bool migrationOperands = false;
                    if (item.claims && operation) {
                        ensureEpochCapacity(claimSeen_, operation.index);
                        if (claimSeen_[operation.index] != claimEpoch_) {
                            claimSeen_[operation.index] = claimEpoch_;
                            const auto owners = graph_.opSemanticIds(operation);
                            if (graph_.semanticTree()->contains(parent)) {
                                const auto operations = graph_.semanticTree()->operations(parent);
                                // A shared packed op may have tens of thousands of owners;
                                // its parent Node normally has only a few operations.
                                if (operations.size() < owners.size()) {
                                    const wolvrix::lib::core::SemanticEntityRef ref{operation.index, operation.generation};
                                    claimsOperands = std::find(operations.begin(), operations.end(), ref) != operations.end();
                                } else {
                                    claimsOperands = std::find(owners.begin(), owners.end(), parent) != owners.end();
                                }
                            }
                            if (claimsOperands) {
                                if (!parentClaims) parentClaims = &claims_[parent];
                                auto &claimed = (*parentClaims)[operation];
                                // Each cone visits this op once. Repeated anchor
                                // calls are normalized by setOpSemanticIds at finish.
                                if (claimed.empty() || claimed.back() != member)
                                    claimed.push_back(member);
                            }
                        }
                    }
                    if (item.migration && item.value) {
                        ensureEpochCapacity(migrationValueSeen_, item.value.index);
                        if (migrationValueSeen_[item.value.index] != migrationEpoch_) {
                            migrationValueSeen_[item.value.index] = migrationEpoch_;
                            migrationReachedValues_.push_back(item.value);
                            bool boundary = false;
                            if (item.value != root) for (const auto owner : graph_.valueSemanticIds(item.value))
                                boundary = boundary || (owner != parent && owner != member);
                            if (!boundary && operation) {
                                ensureEpochCapacity(migrationOperationSeen_, operation.index);
                                if (migrationOperationSeen_[operation.index] != migrationEpoch_) {
                                    migrationOperationSeen_[operation.index] = migrationEpoch_;
                                    migrationOperands = true;
                                }
                            }
                        }
                    }
                    if (!claimsOperands && !migrationOperands) continue;
                    for (const auto operand : graph_.opOperands(operation))
                        conePendingScratch_.push_back({operand, claimsOperands, migrationOperands});
                }
            }

            void migrateIncoming(SemanticId parent, SemanticId member, ValueId root)
            {
                const auto incoming = incoming_.find(parent);
                if (incoming == incoming_.end()) return;
                auto [entry, inserted] = incomingMigrationIndices_.try_emplace(parent);
                auto &index = entry->second;
                if (inserted) {
                    index.matchedEpochs.resize(incoming->second.size(), 0);
                    for (std::size_t ordinal = 0; ordinal < incoming->second.size(); ++ordinal) {
                        const auto &use = incoming->second[ordinal];
                        if (use.kind != "data") continue;
                        if (use.value) index.values[use.value].push_back(ordinal);
                        if (use.user) index.operations[use.user].push_back(ordinal);
                        index.sourceOrdinals.try_emplace(use.source, ordinal);
                    }
                }
                advanceEpoch(index.epoch, index.matchedEpochs);
                migrationMatchesScratch_.clear();
                const auto matchOriginal = [&](std::size_t ordinal) {
                    const auto &use = incoming->second[ordinal];
                    if (members_.contains(use.source) || index.matchedEpochs[ordinal] == index.epoch) return;
                    index.matchedEpochs[ordinal] = index.epoch;
                    if (graph_.semanticTree()->contains(use.source))
                        migrationMatchesScratch_.push_back({ordinal, 0, {}});
                };
                for (const auto value : migrationReachedValues_) {
                    if (const auto found = index.values.find(value); found != index.values.end())
                        for (const auto ordinal : found->second) matchOriginal(ordinal);
                    const auto operation = graph_.valueDef(value);
                    if (operation && operation.index < migrationOperationSeen_.size() &&
                        migrationOperationSeen_[operation.index] == migrationEpoch_) {
                        if (const auto found = index.operations.find(operation); found != index.operations.end())
                            for (const auto ordinal : found->second) matchOriginal(ordinal);
                    }
                    // Split sources are matched once per actual reached anchor,
                    // irrespective of how many original uses named that source.
                    if (const auto anchors = memberAnchorOwners_.find(value); anchors != memberAnchorOwners_.end())
                        for (const auto &[source, sourceMember] : anchors->second)
                            if (const auto found = index.sourceOrdinals.find(source);
                                found != index.sourceOrdinals.end() && members_.contains(source))
                                migrationMatchesScratch_.push_back({found->second, sourceMember, value});
                }
                const auto order = [](const MigrationMatch &left, const MigrationMatch &right) {
                    if (left.ordinal != right.ordinal) return left.ordinal < right.ordinal;
                    if (left.sourceMember != right.sourceMember) return left.sourceMember < right.sourceMember;
                    if (left.value.index != right.value.index) return left.value.index < right.value.index;
                    return left.value.generation < right.value.generation;
                };
                std::sort(migrationMatchesScratch_.begin(), migrationMatchesScratch_.end(), order);
                const auto equal = [](const MigrationMatch &left, const MigrationMatch &right) {
                    return left.ordinal == right.ordinal && left.sourceMember == right.sourceMember && left.value == right.value;
                };
                migrationMatchesScratch_.erase(std::unique(migrationMatchesScratch_.begin(), migrationMatchesScratch_.end(), equal),
                                               migrationMatchesScratch_.end());
                for (const auto &match : migrationMatchesScratch_) {
                    if (match.sourceMember) {
                        graph_.addSemanticBoundaryUse({match.sourceMember, member, match.value, {},
                            std::numeric_limits<uint32_t>::max(), "data"});
                    } else {
                        auto use = incoming->second[match.ordinal];
                        use.target = member;
                        if (!(use.user && use.user.index < migrationOperationSeen_.size() &&
                              migrationOperationSeen_[use.user.index] == migrationEpoch_)) {
                            use.user = {};
                            use.operandIndex = std::numeric_limits<uint32_t>::max();
                        }
                        graph_.addSemanticBoundaryUse(std::move(use));
                    }
                }
            }

            static bool isScaffold(OperationKind kind)
            {
                return kind == ::wolvrix::lib::dialect::grh::op::assign || kind == ::wolvrix::lib::dialect::grh::op::arrayCreate ||
                    kind == ::wolvrix::lib::dialect::grh::op::concat || kind == ::wolvrix::lib::dialect::grh::op::sliceStatic ||
                    kind == ::wolvrix::lib::dialect::grh::op::sliceArray || kind == ::wolvrix::lib::dialect::grh::op::mux ||
                    kind == ::wolvrix::lib::dialect::grh::op::constant || kind == ::wolvrix::lib::dialect::grh::op::combArrayUpdate;
            }
            static std::string indexedName(std::string_view base, std::span<const int64_t> shape, int64_t index)
            {
                slang::SmallVector<int64_t, 4> coordinates;
                coordinates.resize(shape.size());
                for (std::size_t axis = shape.size(); axis-- > 0;) {
                    coordinates[axis] = index % shape[axis];
                    index /= shape[axis];
                }
                std::string name(base);
                for (std::size_t axis = 0; axis < shape.size(); ++axis)
                    if (shape[axis] != 1) name += "_" + std::to_string(coordinates[axis]);
                return name;
            }
            SemanticId findName(wolvrix::lib::core::SemanticPathId parent, std::string_view name) const
            {
                return graph_.semanticTree()->findNode(parent, name);
            }

            Graph &graph_;
            SemanticNodeEvolution *trace_;
            std::size_t initialNodeCapacity_;
            std::vector<SemanticId> arrayNodeIds_;
            std::vector<SemanticId> pending_;
            slang::flat_hash_set<NameKey, NameKeyHash, std::equal_to<NameKey>> retiredNames_;
            slang::flat_hash_map<SemanticId, std::vector<SemanticId>> members_;
            slang::flat_hash_map<SemanticId, ValueId> arrayValues_;
            slang::flat_hash_map<ValueId, std::vector<SemanticId>, ValueIdHash> arrayOwners_;
            slang::flat_hash_map<SemanticId, std::vector<wolvrix::lib::core::SemanticBoundaryUse>> incoming_, outgoing_;
            slang::flat_hash_map<ValueId, slang::SmallVector<std::pair<SemanticId, SemanticId>, 2>, ValueIdHash> memberAnchorOwners_;
            slang::flat_hash_set<SemanticId> boundNodes_;
            std::vector<IndexedRead> indexedReads_;
            slang::flat_hash_map<SemanticId, IncomingMigrationIndex> incomingMigrationIndices_;
            slang::flat_hash_map<SemanticId, OutgoingMigrationIndex> outgoingMigrationIndices_;
            std::vector<ValueId> migrationReachedValues_;
            std::vector<MigrationMatch> migrationMatchesScratch_;
            std::vector<ConeWorkItem> conePendingScratch_;
            std::vector<uint32_t> claimSeen_, migrationOperationSeen_, migrationValueSeen_;
            uint32_t claimEpoch_ = 0;
            uint32_t migrationEpoch_ = 0;
            slang::flat_hash_set<OperationId, wolvrix::lib::core::OperationIdHash> scaffolds_;
            std::vector<OperationId> cleanupQueue_;
            slang::flat_hash_map<SemanticId, OperationClaims> claims_;
        };

        std::optional<SliceGeometry> sliceGeometry(const Graph &graph, OperationId opId)
        {
            const auto operands = graph.opOperands(opId);
            const auto results = graph.opResults(opId);
            if (graph.opKind(opId) != ::wolvrix::lib::dialect::grh::op::sliceArray || operands.size() < 2 ||
                results.size() != 1)
            {
                return std::nullopt;
            }
            const ValueId base = operands[0];
            const auto shape = graph.valueShape(base);
            const int64_t baseWidth = graph.valueWidth(base);
            const std::size_t indexCount = operands.size() - 1;
            if (shape.empty() || baseWidth <= 0 || indexCount > shape.size())
            {
                return std::nullopt;
            }
            int64_t elementCount = 1;
            for (const int64_t dim : shape)
            {
                if (dim <= 0 || elementCount > std::numeric_limits<int64_t>::max() / dim)
                {
                    return std::nullopt;
                }
                elementCount *= dim;
            }
            if (baseWidth % elementCount != 0)
            {
                return std::nullopt;
            }
            int64_t width = baseWidth / elementCount;
            for (std::size_t i = indexCount; i < shape.size(); ++i)
            {
                if (width > std::numeric_limits<int64_t>::max() / shape[i])
                {
                    return std::nullopt;
                }
                width *= shape[i];
            }
            if (width <= 0 || graph.valueWidth(results[0]) != width)
            {
                return std::nullopt;
            }
            const auto resultShape = graph.valueShape(results[0]);
            if (!std::equal(resultShape.begin(), resultShape.end(), shape.begin() + indexCount,
                            shape.end()))
            {
                return std::nullopt;
            }

            int64_t linearIndex = 0;
            for (std::size_t i = 0; i < indexCount; ++i)
            {
                const auto index = detail::constantIndex(graph, operands[i + 1]);
                if (!index || *index >= static_cast<uint64_t>(shape[i]))
                {
                    return std::nullopt;
                }
                linearIndex = linearIndex * shape[i] + static_cast<int64_t>(*index);
            }
            if (linearIndex > (std::numeric_limits<int64_t>::max() - width + 1) / width)
            {
                return std::nullopt;
            }
            const int64_t offset = linearIndex * width;
            if (offset < 0 || offset > baseWidth - width)
            {
                return std::nullopt;
            }
            return SliceGeometry{offset, width};
        }

        std::optional<SliceGeometry> staticSliceGeometry(const Graph &graph, OperationId opId)
        {
            const auto operands = graph.opOperands(opId);
            const auto results = graph.opResults(opId);
            if (graph.opKind(opId) != ::wolvrix::lib::dialect::grh::op::sliceStatic || operands.size() != 1 ||
                results.size() != 1)
            {
                return std::nullopt;
            }
            std::optional<int64_t> start;
            std::optional<int64_t> end;
            for (const auto &attribute : graph.opAttrRange(opId))
            {
                if (attribute.key() == "sliceStart") start = attribute.value().get<int64_t>();
                if (attribute.key() == "sliceEnd") end = attribute.value().get<int64_t>();
            }
            if (!start || !end || *start < 0 || *end < *start ||
                *end >= graph.valueWidth(operands[0]))
            {
                return std::nullopt;
            }
            const int64_t width = *end - *start + 1;
            if (graph.valueWidth(results[0]) != width)
            {
                return std::nullopt;
            }
            return SliceGeometry{*start, width};
        }

        bool splitIdentityAssignment(const Graph& graph, OperationId operation, SemanticId owner)
        {
            if (!operation || graph.opKind(operation) != ::wolvrix::lib::dialect::grh::op::assign) return false;
            const auto operands = graph.opOperands(operation);
            const auto results = graph.opResults(operation);
            const auto owners = graph.opSemanticIds(operation);
            if (operands.size() != 1 || results.size() != 1 || owners.size() != 1 ||
                owners.front() != owner || !graph.sameValueType(operands.front(), results.front()) ||
                graph.valueIsOutput(results.front()) || graph.valueIsInout(results.front())) return false;
            for (const auto attribute : graph.opAttrRange(operation))
                if (attribute.key() != core::detail::kOriginModulesKey && !ingest::node::isAttribute(attribute.key()))
                    return false;
            return true;
        }

        bool normalizeConcatAnchors(Graph& graph)
        {
            auto* tree = graph.semanticTree();
            if (!tree || !tree->namesFlattened() ||
                graph.metadata("firrtl.nodeAnnotations") != wolvrix::lib::core::AttributeValue(true)) return false;

            struct Rewrite {
                wolvrix::lib::core::SemanticNodeState state;
                ValueId previous;
                ValueId replacement;
            };
            std::vector<Rewrite> rewrites;
            for (const auto node : tree->nodeIds()) {
                auto state = graph.semanticNodeState(node);
                if (state.anchors.size() != 1 || state.operations.empty()) continue;
                const auto previous = state.anchors.front();
                const auto type = graph.valueLogicalType(previous);
                if (type.kind != ValueType::Logic || !type.shape.empty() ||
                    graph.valueIsInput(previous) || graph.valueIsOutput(previous) ||
                    graph.valueIsInout(previous)) continue;

                ValueId current = previous;
                std::vector<OperationId> aliases;
                OperationId concat;
                while (const auto producer = graph.valueDef(current)) {
                    if (graph.opKind(producer) == ::wolvrix::lib::dialect::grh::op::concat) {
                        const auto results = graph.opResults(producer);
                        const auto owners = graph.opSemanticIds(producer);
                        if (results.size() == 1 && results.front() == current &&
                            owners.size() == 1 && owners.front() == node &&
                            graph.valueLogicalType(current) == type)
                            concat = producer;
                        break;
                    }
                    if (!splitIdentityAssignment(graph, producer, node)) break;
                    aliases.push_back(producer);
                    current = graph.opOperands(producer).front();
                }
                if (!concat || aliases.empty()) continue;
                bool complete = state.operations.size() == aliases.size() + 1 &&
                    std::find(state.operations.begin(), state.operations.end(), concat) != state.operations.end();
                for (const auto alias : aliases)
                    complete = complete &&
                        std::find(state.operations.begin(), state.operations.end(), alias) != state.operations.end();
                if (!complete) continue;

                const auto bindings = graph.semanticBindingsForNode(node);
                if (!std::all_of(bindings.begin(), bindings.end(), [&](const auto& binding) {
                    return binding.role == wolvrix::lib::core::SemanticBindingRole::Value &&
                        binding.value == previous && !binding.operation && binding.shape.empty() &&
                        binding.projection.empty() && binding.sourceBitOffset == 0 &&
                        binding.sourceBitWidth < 0;
                })) continue;

                state.operations = {concat};
                state.anchors.front() = current;
                graph.setAttr(concat, detail::kSplitConcatAnchor, true);
                rewrites.push_back({std::move(state), previous, current});
            }

            for (auto& rewrite : rewrites) {
                const auto node = rewrite.state.id;
                auto bindings = graph.semanticBindingsForNode(node);
                for (auto& binding : bindings) binding.value = rewrite.replacement;
                graph.replaceSemanticBindingsForNode(node, bindings);
                graph.replaceAllUses(rewrite.previous, rewrite.replacement);
                graph.replaceSemanticNodes(std::span(&node, 1),
                    std::span<const wolvrix::lib::core::SemanticNodeState>(&rewrite.state, 1));
            }
            return !rewrites.empty();
        }

        struct StaticArrayProjection
        {
            ValueId source;
            SliceGeometry geometry;
        };

        std::optional<StaticArrayProjection> staticArrayProjection(const Graph &graph, OperationId operation)
        {
            const auto kind = graph.opKind(operation);
            const auto geometry = kind == ::wolvrix::lib::dialect::grh::op::sliceArray ? sliceGeometry(graph, operation) :
                kind == ::wolvrix::lib::dialect::grh::op::sliceStatic ? staticSliceGeometry(graph, operation) : std::nullopt;
            if (!geometry) return std::nullopt;
            return StaticArrayProjection{graph.opOperands(operation)[0], *geometry};
        }

        void copyOperationMetadata(Graph &graph, OperationId target,
                                   const wolvrix::lib::core::Operation &source,
                                   std::span<const SemanticId> semantics)
        {
            for (const auto &attribute : source.attrs())
            {
                graph.setAttr(target, attribute.key, attribute.value);
            }
            if (source.srcLoc())
            {
                graph.setOpSrcLoc(target, *source.srcLoc());
            }
            graph.setOpSemanticIds(target, semantics);
        }

        void replaceOperationOperands(Graph &graph, OperationId op, std::span<const ValueId> operands)
        {
            graph.replaceOperands(op, operands);
        }

        void mergeRewriteMetadata(Graph &graph, OperationId target, OperationId source,
                                  OperationId producer, bool inheritSemanticOwners = true)
        {
            // Producer provenance does not transfer all its Node owners to a projection.
            struct Metadata {
                std::optional<wolvrix::lib::core::StringListView> origins;
                bool legacyNodes = false;
            };
            const auto scan = [&](OperationId operation) {
                Metadata result;
                if (!operation.valid()) return result;
                bool foundOrigins = false;
                for (const auto attribute : graph.opAttrRange(operation)) {
                    const auto key = attribute.key();
                    result.legacyNodes = result.legacyNodes || ingest::node::isAttribute(key);
                    if (!foundOrigins && key == core::detail::kOriginModulesKey) {
                        foundOrigins = true;
                        result.origins = attribute.value().get<std::vector<std::string>>();
                    }
                }
                return result;
            };
            const auto targetMetadata = scan(target);
            const auto sourceMetadata = source == target ? targetMetadata : scan(source);
            const auto producerMetadata = producer == target ? targetMetadata :
                producer == source ? sourceMetadata : scan(producer);
            std::vector<std::string> origins;
            for (const auto *metadata : {&sourceMetadata, &producerMetadata}) {
                if (metadata->origins)
                    for (const auto module : *metadata->origins) core::detail::appendOriginModule(origins, module);
            }
            if (!origins.empty() && (!targetMetadata.origins ||
                !std::equal(origins.begin(), origins.end(), targetMetadata.origins->begin(), targetMetadata.origins->end()))) {
                graph.setAttr(target, core::detail::kOriginModulesKey, std::move(origins));
            }
            if (targetMetadata.legacyNodes || sourceMetadata.legacyNodes || producerMetadata.legacyNodes) {
                auto attributes = ingest::node::read(graph, target);
                if (source.valid() && source != target) {
                    attributes = ingest::node::unite(std::move(attributes), ingest::node::read(graph, source),
                                                     ingest::node::MergeReason::SameComputation);
                }
                if (producer.valid() && producer != target) {
                    attributes = ingest::node::unite(std::move(attributes), ingest::node::read(graph, producer),
                                                     ingest::node::MergeReason::SameComputation);
                }
                ingest::node::write(graph, target, std::move(attributes));
            }

            if (inheritSemanticOwners && source.valid() && source != target)
            {
                auto semantics = graph.opSemanticIds(source);
                if (semantics.empty() && producer.valid())
                {
                    semantics = graph.opSemanticIds(producer);
                }
                graph.setOpSemanticIds(target, semantics);
            }
        }

        class GraphSplitter
        {
        public:
            GraphSplitter(Graph &graph, SplitStaticArrayPass::Stats &stats,
                          SemanticArrayNodes &nodes, bool keepDeclared, GraphEvolutionTrace *trace = nullptr)
                : graph_(graph), stats_(stats), trace_(trace), nodes_(nodes), keepDeclared_(keepDeclared)
            {
                for (const auto &binding : graph_.semanticBindings())
                {
                    using Role = wolvrix::lib::core::SemanticBindingRole;
                    if (trace_ && binding.role == Role::RegisterNext)
                        watchIndexedEvidence(binding.operation, binding.value);
                    if (!binding.value || binding.shape.empty() ||
                        (binding.role != Role::Value && binding.role != Role::RegisterCurrent &&
                         binding.role != Role::MemoryReadAddress)) continue;
                    const OperationId producer = graph_.valueDef(binding.value);
                    if (binding.operation && binding.operation != producer) continue;
                    // StateSplitter publishes actual current-state member reads.
                    if (binding.role == Role::RegisterCurrent && producer &&
                        (graph_.opKind(producer) == ::wolvrix::lib::dialect::grh::op::registerReadPort ||
                         graph_.opKind(producer) == ::wolvrix::lib::dialect::grh::op::registerReadArrayPort)) continue;
                    sourceBindings_[binding.value].push_back(binding);
                }
            }

            bool run()
            {
                // Snapshot only operations this phase can consume, preserving
                // their original order without copying the complete graph.
                std::vector<OperationId> operations;
                slang::flat_hash_set<OperationId, wolvrix::lib::core::OperationIdHash> arrayBitProjections;
                for (const auto opId : graph_.operations()) {
                    const auto kind = graph_.opKind(opId);
                    if (kind == ::wolvrix::lib::dialect::grh::op::sliceArray) {
                        operations.push_back(opId);
                    } else if (kind == ::wolvrix::lib::dialect::grh::op::sliceStatic && requestedStaticSlices_.contains(opId)) {
                        operations.push_back(opId);
                        const auto geometry = staticSliceGeometry(graph_, opId);
                        if (!graph_.semanticTree() || !geometry || geometry->width != 1) continue;
                        const auto base = graph_.opOperands(opId).front();
                        const auto producer = graph_.valueDef(base);
                        if (graph_.valueWidth(base) > 1 && graph_.valueShape(base).empty() &&
                            producer && graph_.opKind(producer) == ::wolvrix::lib::dialect::grh::op::sliceArray)
                            arrayBitProjections.insert(opId);
                    }
                }
                for (std::size_t index = 0; index < operations.size(); ++index)
                {
                    if ((index & ((1U << 20) - 1)) == 0)
                        writeSplitProgress("static-array-reads:scanned=" + std::to_string(index) +
                                           "/" + std::to_string(operations.size()) +
                                           "; rewritten=" + std::to_string(stats_.slicesRewritten + stats_.staticSlicesRewritten));
                    const OperationId opId = operations[index];
                    const auto kind = graph_.opKind(opId);
                    const bool arraySlice = kind == ::wolvrix::lib::dialect::grh::op::sliceArray;
                    const bool staticSlice = kind == ::wolvrix::lib::dialect::grh::op::sliceStatic &&
                        requestedStaticSlices_.contains(opId);
                    if (!arraySlice && !staticSlice)
                    {
                        continue;
                    }
                    if (arraySlice)
                    {
                        ++stats_.slicesVisited;
                    }
                    else
                    {
                        ++stats_.staticSlicesVisited;
                    }
                    const auto geometry = arraySlice ? sliceGeometry(graph_, opId) : staticSliceGeometry(graph_, opId);
                    if (!geometry)
                    {
                        if (arraySlice)
                        {
                            ++stats_.dynamicSlicesSkipped;
                        }
                        else
                        {
                            ++stats_.unsupportedSlicesSkipped;
                        }
                        traceRetain(opId, arraySlice ? "dynamic_or_invalid_index" : "unsupported_slice_geometry");
                        continue;
                    }
                    const ValueId base = graph_.opOperands(opId)[0];
                    const ValueId result = graph_.opResults(opId)[0];
                    if (staticSlice && hasNamedScalarProjection(opId, base, result, *geometry)) {
                        traceRetain(opId, "named_scalar_projection");
                        continue;
                    }
                    if (graph_.semanticTree() && nodes_.hasRetainedArrayOwner(base)) {
                        ++stats_.unsupportedSlicesSkipped;
                        traceRetain(opId, "retained_named_array_boundary");
                        continue;
                    }
                    if (graph_.valueIsInput(base) || graph_.valueIsOutput(base) || graph_.valueIsInout(base))
                    {
                        if (bindSelection(base, result, *geometry))
                        {
                            changed_ = true;
                            if (trace_) trace_->step("rewrite", "static_source_projection_bound",
                                {GraphEvolutionTrace::ref(base), GraphEvolutionTrace::ref(result),
                                 GraphEvolutionTrace::ref(opId)},
                                {GraphEvolutionTrace::ref(base), GraphEvolutionTrace::ref(result),
                                 GraphEvolutionTrace::ref(opId)}, selectionTraceGeometry(graph_, base, *geometry));
                        }
                        ++stats_.unsupportedSlicesSkipped;
                        traceRetain(opId, "port_array_boundary");
                        continue;
                    }
                    if (arrayBitProjections.contains(opId) && preserveMemberBitSlice(opId, base, *geometry)) {
                        requestedStaticSlices_.erase(opId);
                        ++stats_.staticSlicesRewritten;
                        splitValues_.insert(base);
                        changed_ = true;
                        continue;
                    }
                    SelectionKey key{base, geometry->offset, geometry->width,
                                     graph_.valueLogicalType(result)};
                    if (const auto found = cache_.find(key); found != cache_.end() && found->second == result)
                    {
                        cache_.erase(found);
                    }
                    const std::size_t createdCheckpoint = createdOps_.size();
                    const ValueId selected = select(key, opId, 0);
                    // Requests added during run() name newly created fallback
                    // views. The state phase requests existing views beforehand.
                    for (auto created = createdOps_.begin() + createdCheckpoint; created != createdOps_.end(); ++created) {
                        const auto createdKind = graph_.opKind(*created);
                        if (createdKind == ::wolvrix::lib::dialect::grh::op::sliceArray ||
                            (createdKind == ::wolvrix::lib::dialect::grh::op::sliceStatic && requestedStaticSlices_.contains(*created)))
                            operations.push_back(*created);
                    }
                    if (!selected.valid() || selected == base || selected == result)
                    {
                        ++stats_.unsupportedSlicesSkipped;
                        traceRetain(opId, "unsupported_selection");
                        continue;
                    }
                    if (graph_.valueLogicalType(selected) != key.type)
                    {
                        const auto describeType = [](const LogicalType &type) {
                            std::string text = std::string(wolvrix::lib::core::toString(type.kind)) +
                                " width=" + std::to_string(type.width) +
                                (type.isSigned ? " signed " : " unsigned ") +
                                std::string(wolvrix::lib::core::toString(type.domain)) + " shape=[";
                            for (std::size_t i = 0; i < type.shape.size(); ++i)
                            {
                                if (i != 0) text += ",";
                                text += std::to_string(type.shape[i]);
                            }
                            return text + "]";
                        };
                        throw std::runtime_error("split-static-array selected value type differs from slice result at op " +
                                                 std::to_string(opId.index) + ": expected " + describeType(key.type) +
                                                 ", selected value " + std::to_string(selected.index) + " has " +
                                                 describeType(graph_.valueLogicalType(selected)));
                    }
                    const OperationId producer = graph_.valueDef(base);
                    nodes_.touch(opId);
                    replaceOperands(opId, {selected});
                    if (arrayBitProjections.contains(opId)) {
                        // The physical operand is now one bit wide. The RHS
                        // still represents the bit selection of an array member.
                        graph_.setAttr(opId, "sliceStart", int64_t{0});
                        graph_.setAttr(opId, "sliceEnd", int64_t{0});
                    } else {
                        graph_.setOpKind(opId, ::wolvrix::lib::dialect::grh::op::assign);
                        uint8_t sliceAttributes = 0;
                        for (const auto attribute : graph_.opAttrRange(opId)) {
                            const auto key = attribute.key();
                            if (key == "sliceStart") sliceAttributes |= 1;
                            else if (key == "sliceEnd") sliceAttributes |= 2;
                            else if (key == "sliceWidth") sliceAttributes |= 4;
                        }
                        if (sliceAttributes & 1) graph_.eraseAttr(opId, "sliceStart");
                        if (sliceAttributes & 2) graph_.eraseAttr(opId, "sliceEnd");
                        if (sliceAttributes & 4) graph_.eraseAttr(opId, "sliceWidth");
                    }
                    mergeRewriteMetadata(graph_, opId, opId, producer);
                    // Preserve the selected member boundary on the rewritten operation.
                    nodes_.selectionBoundary(base, selected, opId, geometry->offset);
                    const bool selectedBinding = bindSelection(base, selected, *geometry);
                    const bool resultBinding = bindSelection(base, result, *geometry);
                    if (trace_ && (selectedBinding || resultBinding))
                        trace_->step("split", "source_member_projection_transferred",
                            {GraphEvolutionTrace::ref(base), GraphEvolutionTrace::ref(selected),
                             GraphEvolutionTrace::ref(result)},
                            {GraphEvolutionTrace::ref(base), GraphEvolutionTrace::ref(selected),
                             GraphEvolutionTrace::ref(result)}, selectionTraceGeometry(graph_, base, *geometry));
                    if (trace_) trace_->step("rewrite", "static_selection_forwarded",
                        {GraphEvolutionTrace::ref(opId), GraphEvolutionTrace::ref(result)},
                        {GraphEvolutionTrace::ref(opId), GraphEvolutionTrace::ref(result)},
                        selectionTraceGeometry(graph_, base, *geometry));
                    traceIndexedEvidence(opId);
                    splitValues_.insert(base);
                    if (arraySlice)
                    {
                        ++stats_.slicesRewritten;
                    }
                    else
                    {
                        ++stats_.staticSlicesRewritten;
                    }
                    changed_ = true;
                }
                stats_.valuesWithReadsSplit += splitValues_.size();
                return changed_;
            }

            ValueId selectStateValue(ValueId base, int64_t offset, const LogicalType &type,
                                     OperationId sourceOp)
            {
                SelectionKey key{base, offset, type.width, type};
                if (const ValueId selected = select(key, sourceOp, 1); selected.valid())
                {
                    changed_ = bindSelection(base, selected, {offset, type.width}) || changed_;
                    return selected;
                }
                const ValueId fallback = createView(::wolvrix::lib::dialect::grh::op::sliceStatic, {base}, key, sourceOp,
                                                    graph_.valueDef(base));
                requestStaticSlice(graph_.valueDef(fallback));
                return fallback;
            }

            void setSemanticProjection(std::span<const SemanticId> ids, int64_t element)
            {
                projection_ = nodes_.elementIds(ids, element);
                projectionVisited_.clear();
            }

            void clearSemanticProjection() { projection_.clear(); projectionVisited_.clear(); }

            bool hasDynamicConsumer(ValueId base, bool *hasSplitConsumer = nullptr,
                                    SemanticId* blocker = nullptr) const
            {
                if (hasSplitConsumer) *hasSplitConsumer = false;
                if (blocker) *blocker = 0;
                const auto baseOwners = nodes_.arrayOwners(base);
                const auto separateBoundary = [&](OperationId operation) {
                    if (baseOwners.empty()) return false;
                    bool separate = false;
                    const auto disjoint = [&](std::span<const SemanticId> owners) {
                        for (const auto owner : owners) {
                            if (!nodes_.originalNode(owner)) continue;
                            if (std::find(baseOwners.begin(), baseOwners.end(), owner) != baseOwners.end())
                                return false;
                            separate = true;
                        }
                        return true;
                    };
                    for (const auto result : graph_.opResults(operation)) {
                        if (!graph_.valueShape(result).empty() && !disjoint(graph_.valueSemanticIds(result)))
                            return false;
                    }
                    // Shared implementation still belongs to the source Node;
                    // another owner alone does not establish a separate snapshot.
                    return disjoint(graph_.opSemanticIds(operation)) && separate;
                };
                const auto blocked = [&](OperationId operation) {
                    if (!blocker) return true;
                    for (const auto result : graph_.opResults(operation))
                        for (const auto id : graph_.valueSemanticIds(result))
                            if (nodes_.originalNode(id) &&
                                std::find(baseOwners.begin(), baseOwners.end(), id) == baseOwners.end()) {
                                *blocker = id;
                                return true;
                            }
                    for (const auto id : graph_.opSemanticIds(operation))
                        if (nodes_.originalNode(id) &&
                            std::find(baseOwners.begin(), baseOwners.end(), id) == baseOwners.end()) {
                            *blocker = id;
                            return true;
                        }
                    return true;
                };
                std::unordered_set<ValueId, ValueIdHash> visited;
                std::vector<ValueId> pending{base};
                while (!pending.empty()) {
                    const auto value = pending.back();
                    pending.pop_back();
                    if (!visited.insert(value).second) continue;
                    for (const auto &use : graph_.valueUsers(value)) {
                        const auto operation = use.operation;
                        const auto kind = graph_.opKind(operation);
                        const auto projection = use.operandIndex == 0 &&
                            (kind == ::wolvrix::lib::dialect::grh::op::sliceArray || kind == ::wolvrix::lib::dialect::grh::op::sliceStatic) ?
                            staticArrayProjection(graph_, operation) : std::nullopt;
                        if (kind == ::wolvrix::lib::dialect::grh::op::combArrayUpdate) {
                            // Dynamic target coordinates do not dynamically read
                            // a data payload; that operand is an entry snapshot.
                            if (use.operandIndex != 0) {
                                if (hasSplitConsumer) *hasSplitConsumer = true;
                                continue;
                            }
                            // A different named Node reads this entire old value.
                            // Its own indexed write does not index the source snapshot.
                            if (separateBoundary(operation)) {
                                if (hasSplitConsumer) *hasSplitConsumer = true;
                                continue;
                            }
                            const auto& updates = updatePlan(operation).statics;
                            if (!updates) return blocked(operation);
                            std::vector<ValueId> live;
                            appendLiveUpdateInputs(graph_, operation, *updates, live);
                            if (std::find(live.begin(), live.end(), value) == live.end()) continue;
                        }
                        if (kind == ::wolvrix::lib::dialect::grh::op::sliceArray && use.operandIndex == 0) {
                            if (!projection) {
                                return blocked(operation);
                            }
                            if (hasSplitConsumer) *hasSplitConsumer = true;
                        }
                        if (kind == ::wolvrix::lib::dialect::grh::op::sliceStatic && use.operandIndex == 0 &&
                            requestedStaticSlices_.contains(operation) && projection) {
                            if (hasSplitConsumer) *hasSplitConsumer = true;
                        }
                        if (use.operandIndex == 1 && !graph_.valueShape(value).empty() &&
                            (kind == ::wolvrix::lib::dialect::grh::op::registerWritePort ||
                             kind == ::wolvrix::lib::dialect::grh::op::registerWriteMaskPort)) {
                            if (hasSplitConsumer) *hasSplitConsumer = true;
                        }
                        if (kind == ::wolvrix::lib::dialect::grh::op::assign || kind == ::wolvrix::lib::dialect::grh::op::arrayCreate ||
                            kind == ::wolvrix::lib::dialect::grh::op::concat || kind == ::wolvrix::lib::dialect::grh::op::mux ||
                            kind == ::wolvrix::lib::dialect::grh::op::combArrayUpdate || projection) {
                            for (const auto result : graph_.opResults(operation))
                                if (!graph_.valueShape(result).empty()) {
                                    const auto owners = nodes_.arrayOwners(result);
                                    const bool boundary = std::any_of(owners.begin(), owners.end(), [&](SemanticId owner) {
                                        return std::find(baseOwners.begin(), baseOwners.end(), owner) == baseOwners.end();
                                    });
                                    if (!boundary) pending.push_back(result);
                                }
                        }
                    }
                }
                return false;
            }

            bool hasUnsplitArrayInput(ValueId base, std::span<const OperationId> allowedReads = {},
                                     SemanticId* blocker = nullptr) const
            {
                if (blocker) *blocker = 0;
                const auto baseOwners = nodes_.arrayOwners(base);
                const auto finish = [&](bool value) {
                    if (value && blocker && !*blocker)
                        for (const auto owner : baseOwners)
                            if (!nodes_.split(owner)) { *blocker = owner; break; }
                    return value;
                };
                std::unordered_set<ValueId, ValueIdHash> visited;
                std::vector<ValueId> pending{base};
                while (!pending.empty()) {
                    const auto value = pending.back();
                    pending.pop_back();
                    if (!visited.insert(value).second || graph_.valueShape(value).empty()) continue;
                    const auto producer = graph_.valueDef(value);
                    if (std::find(allowedReads.begin(), allowedReads.end(), producer) != allowedReads.end()) continue;
                    if (value != base) {
                        bool boundary = false;
                        for (const auto owner : nodes_.arrayOwners(value)) {
                            if (std::find(baseOwners.begin(), baseOwners.end(), owner) != baseOwners.end()) continue;
                            if (!nodes_.split(owner)) {
                                if (blocker) *blocker = owner;
                                return finish(true);
                            }
                            boundary = true;
                        }
                        if (boundary) continue;
                    }
                    if (!producer || graph_.valueIsInput(value) || graph_.valueIsInout(value)) return finish(true);
                    switch (graph_.opKind(producer)) {
                    case ::wolvrix::lib::dialect::grh::op::constant:
                        break;
                    case ::wolvrix::lib::dialect::grh::op::combArrayUpdate: {
                        const auto& updates = updatePlan(producer).statics;
                        if (!updates) return finish(true);
                        appendLiveUpdateInputs(graph_, producer, *updates, pending);
                        break;
                    }
                    case ::wolvrix::lib::dialect::grh::op::sliceArray:
                    case ::wolvrix::lib::dialect::grh::op::sliceStatic:
                        if (const auto projection = staticArrayProjection(graph_, producer))
                            pending.push_back(projection->source);
                        else return finish(true);
                        break;
                    case ::wolvrix::lib::dialect::grh::op::assign:
                    case ::wolvrix::lib::dialect::grh::op::arrayCreate:
                    case ::wolvrix::lib::dialect::grh::op::concat:
                    case ::wolvrix::lib::dialect::grh::op::mux:
                        for (const auto operand : graph_.opOperands(producer)) pending.push_back(operand);
                        break;
                    default:
                        return finish(true);
                    }
                }
                return finish(false);
            }

            bool splitSemanticArrays()
            {
                if (!graph_.semanticTree()) return false;
                writeSplitProgress("split-semantic-arrays:start; candidates=" +
                                   std::to_string(nodes_.arrayNodeIds().size()));
                bool changed = false;
                std::size_t candidateVisits = 0;
                double preparationTotal = 0, selectionTotal = 0, anchorTotal = 0, finishTotal = 0, cleanupTotal = 0;
                std::unordered_map<SemanticId, bool> decisions;
                std::unordered_set<SemanticId> visiting;
                const auto splitNode = [&](auto &&self, SemanticId id) -> bool {
                    if ((++candidateVisits & 4095) == 0)
                        writeSplitProgress("split-semantic-arrays:visited=" + std::to_string(candidateVisits) +
                                           "; current=" + std::to_string(id));
                    if (nodes_.split(id)) return true;
                    if (const auto found = decisions.find(id); found != decisions.end()) return found->second;
                    if (!visiting.insert(id).second) return false;
                    const auto finish = [&](bool success, std::string_view reason, SemanticId blocker = 0,
                                            std::optional<uint64_t> update = {}, std::optional<uint64_t> axis = {}) {
                        visiting.erase(id);
                        decisions[id] = success;
                        if (auto* observer = graph_.semanticExchangeObserver())
                            observer->decision(id, success ? "replace" : "retain", reason,
                                blocker ? std::span<const SemanticId>(&blocker, 1) : std::span<const SemanticId>{},
                                update, axis);
                        return success;
                    };
                    const auto base = nodes_.arrayValue(id);
                    if (!base) return finish(false, "missing_array_anchor");
                    if (const auto dynamic = ownedDynamicUpdate(base)) {
                        ++stats_.semanticArrayDynamicSkipped;
                        return finish(false, "dynamic_update_index", 0, dynamic->update, dynamic->axis);
                    }
                    for (const auto operation : graph_.semanticTree()->operations(id))
                        if (::wolvrix::lib::dialect::grh::isRegisterWritePortKind(graph_.opKind(
                                OperationId{operation.index, operation.generation, graph_.id()})))
                            return finish(false, "register_writer_boundary");
                    const auto type = graph_.valueLogicalType(base);
                    LogicalType scalar = type;
                    scalar.width = type.leafWidth();
                    scalar.shape.clear();
                    const int64_t elements = scalar.width > 0 ? type.width / scalar.width : 0;
                    const bool restoreNamedReads = scalar.width == 1 && nodes_.arrayOwners(base).size() == 1 &&
                        !graph_.valueIsInput(base) && !graph_.valueIsOutput(base) && !graph_.valueIsInout(base) &&
                        graph_.semanticBindingsForNode(id).empty() && graph_.semanticBindingsForValue(base).empty();
                    const auto retargetedReads = restoreNamedReads ? nodes_.retargetedReads(id, scalar, elements) :
                        std::vector<std::pair<int64_t, OperationId>>{};
                    SemanticId consumerBlocker = 0;
                    const bool hasDynamicReads = hasDynamicConsumer(base, nullptr,
                        graph_.semanticExchangeObserver() ? &consumerBlocker : nullptr);
                    // A cycle-repaired pack already has independent scalar producers.
                    // Its dynamic users can keep indexing a pack rebuilt from the members.
                    const bool rebuildPack = hasDynamicReads && !retargetedReads.empty() &&
                        hasScalarPack(base, scalar);
                    if (hasDynamicReads && !rebuildPack) {
                        ++stats_.semanticArrayDynamicSkipped;
                        return finish(false, "dynamic_consumer_index", consumerBlocker);
                    }
                    if (!canSplitSemanticArray(base)) {
                        ++stats_.semanticArrayUnsupportedSkipped;
                        return finish(false, "unsupported_array_producer");
                    }
                    for (const auto upstream : upstreamArrayNodes(base))
                        if (!self(self, upstream)) {
                            ++stats_.semanticArrayBoundarySkipped;
                            return finish(false, "unsplit_upstream_array", upstream);
                        }
                    // A scalar pack can conceal an upstream array from the
                    // structural scan. Build members for its named sources
                    // first so the lane walk can retain an indexed reference.
                    for (const auto source : nodes_.namedArraySources(id, type.leafWidth()))
                        self(self, source);
                    SemanticId blocker = 0;
                    if (hasUnsplitArrayInput(base, {}, &blocker)) {
                        ++stats_.semanticArrayBoundarySkipped;
                        return finish(false, "unsplit_array_input", blocker);
                    }
                    const auto producer = graph_.valueDef(base);
                    if (!producer) return finish(false, "missing_array_producer");
                    const auto preparationStarted = std::chrono::steady_clock::now();
                    if (!nodes_.prepare(id, type.shape)) {
                        ++stats_.semanticArrayNameCollisionSkipped;
                        return finish(false, "member_name_collision");
                    }
                    const auto preparationFinished = std::chrono::steady_clock::now();
                    // Each scalar read can use its named member even when
                    // other consumers read the packed array.
                    slang::flat_hash_set<int64_t> scalarReads;
                    if (restoreNamedReads) {
                        for (const auto &use : graph_.valueUsers(base)) {
                            const auto read = use.operation;
                            const auto geometry = sliceGeometry(graph_, read);
                            if (use.operandIndex == 0 && geometry && geometry->width == scalar.width &&
                                graph_.valueLogicalType(graph_.opResults(read).front()) == scalar)
                                scalarReads.insert(geometry->offset);
                        }
                    }
                    for (const auto &[offset, read] : retargetedReads)
                        scalarReads.insert(offset);
                    if (elements >= 256 || (candidateVisits & 4095) == 0)
                        writeSplitProgress("split-semantic-arrays:materialize=" + std::to_string(id) +
                                           "; elements=" + std::to_string(elements));
                    double selectionSeconds = 0.0;
                    double anchorSeconds = 0.0;
                    std::vector<ValueId> packedMembers;
                    for (int64_t element = 0; element < elements; ++element) {
                        if ((element & ((1U << 16) - 1)) == 0 && element != 0)
                            writeSplitProgress("split-semantic-arrays:materialize=" + std::to_string(id) +
                                               "; element=" + std::to_string(element) +
                                               "/" + std::to_string(elements));
                        setSemanticProjection(std::span<const SemanticId>(&id, 1), element);
                        const auto selectionStarted = std::chrono::steady_clock::now();
                        const auto offset = element * scalar.width;
                        const auto [sourceMember, sourceValue] = namedMemberSource(id, base, offset, scalar);
                        auto member = sourceValue ? sourceValue : selectStateValue(base, offset, scalar, producer);
                        const auto rhs = member;
                        // A member can share the entire named RHS value.
                        // Give the member its own assignment before anchoring it.
                        const bool wholeScalar = graph_.valueLogicalType(member) == scalar;
                        const auto source = sourceMember ? sourceMember :
                            (wholeScalar || scalarReads.contains(offset)) ? nodes_.directScalarSource(id, member) : 0;
                        if (source || rebuildPack) {
                            const SelectionKey key{base, offset, scalar.width, scalar};
                            if (wholeScalar) {
                                member = createView(::wolvrix::lib::dialect::grh::op::assign, {member}, key, producer, producer);
                            } else {
                                // The flattened source still owns the wider lane.
                                // UsedBits can narrow it if no other reader needs the high bits.
                                const SelectionKey lowBits{member, 0, scalar.width, scalar};
                                member = createView(::wolvrix::lib::dialect::grh::op::sliceStatic, {member}, lowBits, producer, producer);
                                namedMemberSlices_.insert(graph_.valueDef(member));
                            }
                            cache_.insert_or_assign(key, member);
                        }
                        const auto anchorStarted = std::chrono::steady_clock::now();
                        nodes_.anchor(member, std::span<const SemanticId>(&id, 1), element, source);
                        if (!source) rememberIndexedAssignment(id, base, offset, scalar.width, member);
                        if (rebuildPack) packedMembers.push_back(member);
                        if (source || rebuildPack) for (const auto &[readOffset, read] : retargetedReads) {
                            if (readOffset != offset || graph_.opOperands(read).front() != rhs) continue;
                            nodes_.touch(read);
                            replaceOperands(read, {member});
                            nodes_.selectionBoundary(base, member, read, offset);
                        }
                        selectionSeconds += std::chrono::duration<double>(anchorStarted - selectionStarted).count();
                        anchorSeconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - anchorStarted).count();
                        if (elements >= 256 && (element & 63) == 63)
                            writeSplitProgress("members:id=" + std::to_string(id) + "; element=" + std::to_string(element) +
                                               "; select_s=" + std::to_string(selectionSeconds) +
                                               "; anchor_s=" + std::to_string(anchorSeconds));
                    }
                    clearSemanticProjection();
                    if (rebuildPack) {
                        const SelectionKey key{base, 0, type.width, type};
                        const auto pack = createView(::wolvrix::lib::dialect::grh::op::arrayCreate,
                                                     packedMembers, key, producer, {});
                        graph_.setOpSemanticIds(graph_.valueDef(pack), {});
                        graph_.replaceAllUses(base, pack);
                    }
                    if (elements >= 256) writeSplitProgress("members:before-finish; id=" + std::to_string(id));
                    const auto finishStarted = std::chrono::steady_clock::now();
                    nodes_.finish(id);
                    const auto cleanupStarted = std::chrono::steady_clock::now();
                    if (elements >= 256) writeSplitProgress("members:before-cleanup; id=" + std::to_string(id));
                    nodes_.cleanupScaffolds();
                    const auto cleanupFinished = std::chrono::steady_clock::now();
                    preparationTotal += std::chrono::duration<double>(preparationFinished - preparationStarted).count();
                    selectionTotal += selectionSeconds;
                    anchorTotal += anchorSeconds;
                    finishTotal += std::chrono::duration<double>(cleanupStarted - finishStarted).count();
                    cleanupTotal += std::chrono::duration<double>(cleanupFinished - cleanupStarted).count();
                    if (elements >= 256 || (candidateVisits & 255) == 0)
                        writeSplitProgress("members:timing; id=" + std::to_string(id) +
                            "; prepare_s=" + std::to_string(std::chrono::duration<double>(preparationFinished - preparationStarted).count()) +
                            "; select_s=" + std::to_string(selectionSeconds) +
                            "; anchor_s=" + std::to_string(anchorSeconds) +
                            "; finish_s=" + std::to_string(std::chrono::duration<double>(cleanupStarted - finishStarted).count()) +
                            "; cleanup_s=" + std::to_string(std::chrono::duration<double>(cleanupFinished - cleanupStarted).count()));
                    if (elements >= 256) writeSplitProgress("members:done; id=" + std::to_string(id));
                    changed = true;
                    return finish(true, "static_array_split");
                };
                for (const auto id : nodes_.arrayNodeIds()) splitNode(splitNode, id);
                writeSplitProgress("split-semantic-arrays:done; prepare_s=" + std::to_string(preparationTotal) +
                                   "; select_s=" + std::to_string(selectionTotal) +
                                   "; anchor_s=" + std::to_string(anchorTotal) +
                                   "; finish_s=" + std::to_string(finishTotal) +
                                   "; cleanup_s=" + std::to_string(cleanupTotal));
                return changed;
            }

            void requestStaticSlice(OperationId op)
            {
                if (!namedMemberSlices_.contains(op)) requestedStaticSlices_.insert(op);
            }

            void preserveIndexedAssignments()
            {
                for (const auto &read : indexedAssignments_) {
                    const auto assignment = graph_.valueDef(read.member);
                    if (!assignment || graph_.opKind(assignment) != ::wolvrix::lib::dialect::grh::op::assign) continue;
                    const auto operands = graph_.opOperands(assignment);
                    if (operands.size() != 1) continue;
                    const auto input = operands.front();
                    if (graph_.valueSemanticIds(input).size() < 2 || !graph_.sameValueType(input, read.member))
                        continue;
                    const auto definition = graph_.valueDef(input);
                    if (!definition || operationEffect(graph_, definition) != core::OpEffect::Pure) continue;
                    const auto source =
                        nodes_.indexedAssignmentSource(read.target, read.read, read.array, read.sourceElement, input);
                    if (source) nodes_.addAssignmentBoundary(read.target, read.targetElement, read.member, input, source);
                }
            }

        private:
            bool hasScalarPack(ValueId value, const LogicalType &scalar) const
            {
                if (graph_.valueShape(value).size() != 1 || graph_.valueShape(value).front() < 2) return false;
                const auto width = graph_.valueWidth(value);
                for (auto operation = graph_.valueDef(value); operation; operation = graph_.valueDef(value)) {
                    const auto operands = graph_.opOperands(operation);
                    const auto kind = graph_.opKind(operation);
                    if (kind == ::wolvrix::lib::dialect::grh::op::concat ||
                        kind == ::wolvrix::lib::dialect::grh::op::arrayCreate) {
                        return operands.size() == static_cast<std::size_t>(width / scalar.width) &&
                            std::ranges::all_of(operands, [&](ValueId operand) {
                                return graph_.valueLogicalType(operand) == scalar;
                            });
                    }
                    if (kind != ::wolvrix::lib::dialect::grh::op::assign || operands.size() != 1 ||
                        graph_.valueWidth(operands.front()) != width || !nodes_.arrayOwners(operands.front()).empty())
                        return false;
                    value = operands.front();
                }
                return false;
            }

            std::pair<SemanticId, ValueId> namedMemberSource(SemanticId target, ValueId base,
                                                           int64_t offset, const LogicalType &type) const
            {
                for (unsigned depth = 0; depth < 256; ++depth) {
                    const auto operation = graph_.valueDef(base);
                    if (!operation) return {};
                    const auto operands = graph_.opOperands(operation);
                    const auto kind = graph_.opKind(operation);
                    uint32_t operandIndex = 0;
                    if (kind == ::wolvrix::lib::dialect::grh::op::assign) {
                        if (operands.size() != 1 || graph_.valueWidth(base) != graph_.valueWidth(operands.front()) ||
                            graph_.valueType(base) != graph_.valueType(operands.front()) ||
                            graph_.valueDomain(base) != graph_.valueDomain(operands.front()) ||
                            graph_.valueSigned(base) != graph_.valueSigned(operands.front())) return {};
                    } else if (kind == ::wolvrix::lib::dialect::grh::op::sliceArray || kind == ::wolvrix::lib::dialect::grh::op::sliceStatic) {
                        const auto projection = staticArrayProjection(graph_, operation);
                        if (!projection || offset > projection->geometry.width - type.width) return {};
                        offset += projection->geometry.offset;
                    } else if (kind == ::wolvrix::lib::dialect::grh::op::concat || kind == ::wolvrix::lib::dialect::grh::op::arrayCreate) {
                        const bool concat = kind == ::wolvrix::lib::dialect::grh::op::concat;
                        int64_t position = concat ? graph_.valueWidth(base) : 0;
                        for (; operandIndex < operands.size(); ++operandIndex) {
                            const auto operandWidth = graph_.valueWidth(operands[operandIndex]);
                            const auto low = concat ? position - operandWidth : position;
                            if (offset >= low && offset - low <= operandWidth - type.width) {
                                offset -= low;
                                break;
                            }
                            position += concat ? -operandWidth : operandWidth;
                        }
                        if (operandIndex == operands.size()) return {};
                    } else {
                        return {};
                    }
                    base = operands[operandIndex];
                    const auto source = nodes_.assignmentSourceMember(target, operation, operandIndex, base, offset, type);
                    if (source.first) return source;
                    // An unproven named boundary cannot supply a downstream member.
                    if (!nodes_.arrayOwners(base).empty()) return {};
                }
                return {};
            }

            struct IndexedAssignment {
                SemanticId target;
                int64_t targetElement;
                ValueId member;
                OperationId read;
                ValueId array;
                int64_t sourceElement;
            };

            void rememberIndexedAssignment(SemanticId target, ValueId base,
                                           int64_t offset, int64_t width, ValueId member)
            {
                const auto element = offset / width;
                // Follow the packed lane back to the original indexed read.
                // Multi-piece computations have no single source at this slot.
                for (unsigned depth = 0; depth < 256; ++depth) {
                    const auto definition = graph_.valueDef(base);
                    if (!definition) return;
                    const auto inputs = graph_.opOperands(definition);
                    switch (graph_.opKind(definition)) {
                    case ::wolvrix::lib::dialect::grh::op::assign:
                        if (inputs.size() != 1 ||
                            graph_.valueWidth(inputs.front()) != graph_.valueWidth(base)) return;
                        base = inputs.front();
                        break;
                    case ::wolvrix::lib::dialect::grh::op::concat:
                    case ::wolvrix::lib::dialect::grh::op::arrayCreate: {
                        const bool concat = graph_.opKind(definition) == ::wolvrix::lib::dialect::grh::op::concat;
                        int64_t position = concat ? graph_.valueWidth(base) : 0;
                        ValueId selected;
                        for (const auto operand : inputs) {
                            const auto operandWidth = graph_.valueWidth(operand);
                            const auto low = concat ? position - operandWidth : position;
                            if (offset >= low && offset - low <= operandWidth - width) {
                                selected = operand;
                                offset -= low;
                                break;
                            }
                            position += concat ? -operandWidth : operandWidth;
                        }
                        if (!selected) return;
                        base = selected;
                        break;
                    }
                    case ::wolvrix::lib::dialect::grh::op::sliceArray: {
                        const auto geometry = sliceGeometry(graph_, definition);
                        if (!geometry || offset != 0 || geometry->width != width) return;
                        const auto source = inputs.front();
                        if (graph_.valueLogicalType(source).leafWidth() != width) return;
                        if (!nodes_.arrayOwners(source).empty())
                            indexedAssignments_.push_back({target, element, member, definition, source,
                                                           geometry->offset / width});
                        return;
                    }
                    default:
                        return;
                    }
                }
            }

            struct UpdatePlan {
                std::optional<std::vector<StaticCombArrayUpdate>> statics;
                std::optional<DynamicUpdateEvidence> dynamic;
            };

            const UpdatePlan& updatePlan(OperationId operation) const
            {
                const auto [found, inserted] = updatePlans_.try_emplace(operation);
                if (inserted) {
                    found->second.statics = staticCombArrayUpdates(graph_, operation);
                    if (!found->second.statics) found->second.dynamic = dynamicCombArrayUpdate(graph_, operation);
                }
                return found->second;
            }

            std::optional<DynamicUpdateEvidence> ownedDynamicUpdate(ValueId base) const
            {
                const auto roots = nodes_.arrayOwners(base);
                std::unordered_set<ValueId, ValueIdHash> visited;
                std::vector<ValueId> pending{base};
                while (!pending.empty()) {
                    const auto value = pending.back(); pending.pop_back();
                    if (!visited.insert(value).second || graph_.valueShape(value).empty()) continue;
                    if (value != base) {
                        const auto owners = nodes_.arrayOwners(value);
                        if (std::any_of(owners.begin(), owners.end(), [&](SemanticId id) {
                            return std::find(roots.begin(), roots.end(), id) == roots.end();
                        })) continue;
                    }
                    const auto producer = graph_.valueDef(value);
                    if (!producer) continue;
                    if (graph_.opKind(producer) == ::wolvrix::lib::dialect::grh::op::combArrayUpdate) {
                        const auto& plan = updatePlan(producer);
                        if (plan.dynamic) return plan.dynamic;
                        appendLiveUpdateInputs(graph_, producer, *plan.statics, pending);
                    } else {
                        const auto operands = graph_.opOperands(producer);
                        pending.insert(pending.end(), operands.begin(), operands.end());
                    }
                }
                return std::nullopt;
            }

            std::vector<SemanticId> upstreamArrayNodes(ValueId base) const
            {
                const auto roots = nodes_.arrayOwners(base);
                std::vector<SemanticId> result;
                std::unordered_set<ValueId, ValueIdHash> visited;
                std::vector<ValueId> pending{base};
                while (!pending.empty()) {
                    const auto value = pending.back();
                    pending.pop_back();
                    if (!visited.insert(value).second || graph_.valueShape(value).empty()) continue;
                    bool boundary = false;
                    if (value != base) for (const auto owner : nodes_.arrayOwners(value)) {
                        if (std::find(roots.begin(), roots.end(), owner) != roots.end()) continue;
                        if (std::find(result.begin(), result.end(), owner) == result.end()) result.push_back(owner);
                        boundary = true;
                    }
                    if (boundary) continue;
                    const auto producer = graph_.valueDef(value);
                    if (producer) {
                        if (graph_.opKind(producer) == ::wolvrix::lib::dialect::grh::op::sliceArray ||
                            graph_.opKind(producer) == ::wolvrix::lib::dialect::grh::op::sliceStatic) {
                            if (const auto projection = staticArrayProjection(graph_, producer))
                                pending.push_back(projection->source);
                            continue;
                        }
                        if (graph_.opKind(producer) == ::wolvrix::lib::dialect::grh::op::combArrayUpdate)
                            if (const auto& updates = updatePlan(producer).statics; updates) {
                                appendLiveUpdateInputs(graph_, producer, *updates, pending);
                                continue;
                            }
                        const auto operands = graph_.opOperands(producer);
                        pending.insert(pending.end(), operands.begin(), operands.end());
                    }
                }
                return result;
            }

            bool canSplitSemanticArray(ValueId base)
            {
                const auto type = graph_.valueLogicalType(base);
                if (type.kind != ValueType::Logic || type.shape.empty() || type.leafWidth() <= 0 ||
                    graph_.valueIsInput(base) ||
                    graph_.valueIsOutput(base) || graph_.valueIsInout(base)) return false;
                if (keepDeclared_ && graph_.isDeclaredSymbol(graph_.valueSymbol(base))) return false;
                const auto producer = graph_.valueDef(base);
                if (!producer) return false;
                switch (graph_.opKind(producer)) {
                case ::wolvrix::lib::dialect::grh::op::combArrayUpdate:
                    return updatePlan(producer).statics.has_value();
                case ::wolvrix::lib::dialect::grh::op::sliceArray:
                case ::wolvrix::lib::dialect::grh::op::sliceStatic:
                    return staticArrayProjection(graph_, producer).has_value();
                case ::wolvrix::lib::dialect::grh::op::assign:
                case ::wolvrix::lib::dialect::grh::op::arrayCreate:
                case ::wolvrix::lib::dialect::grh::op::concat:
                case ::wolvrix::lib::dialect::grh::op::mux:
                    return true;
                default:
                    return false;
                }
            }

            void adoptProjection(ValueId value)
            {
                if (projection_.empty()) return;
                std::vector<ValueId> pending{value};
                while (!pending.empty()) {
                    const auto current = pending.back();
                    pending.pop_back();
                    const auto operation = graph_.valueDef(current);
                    if (!operation || !viewOps_.contains(operation) || !projectionVisited_.insert(operation).second) continue;
                    graph_.addOpSemanticIds(operation, projection_);
                    const auto operands = graph_.opOperands(operation);
                    pending.insert(pending.end(), operands.begin(), operands.end());
                }
            }

            struct IndexedEvidenceDependencies
            {
                ValueId payload;
                std::vector<OperationId> producers;
            };

            void watchIndexedEvidence(OperationId writer, ValueId payload)
            {
                if (const auto previous = indexedEvidenceDependencies_.find(writer);
                    previous != indexedEvidenceDependencies_.end())
                {
                    for (const auto producer : previous->second.producers)
                    {
                        const auto found = indexedEvidence_.find(producer);
                        if (found == indexedEvidence_.end()) continue;
                        std::erase(found->second, std::pair{writer, previous->second.payload});
                        if (found->second.empty()) indexedEvidence_.erase(found);
                    }
                    indexedEvidenceDependencies_.erase(previous);
                }
                if (!writer || !payload) return;
                const auto kind = graph_.opKind(writer);
                if (kind != ::wolvrix::lib::dialect::grh::op::registerWriteArrayPort &&
                    kind != ::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort) return;
                const auto count = ::wolvrix::lib::dialect::grh::arrayPortIndexCount(graph_, writer);
                const auto operands = graph_.opOperands(writer);
                if (!count || operands.size() <= *count + 1 || operands[*count + 1] != payload) return;
                IndexedEvidenceDependencies dependencies{payload, {}};
                for (std::size_t axis = 0; axis < *count; ++axis)
                {
                    ValueId index = operands[axis + 1];
                    if (!index) continue;
                    const int32_t width = graph_.valueWidth(index);
                    if (graph_.valueType(index) != ValueType::Logic || width <= 0) continue;
                    for (unsigned depth = 0; depth < 16; ++depth)
                    {
                        const auto producer = graph_.valueDef(index);
                        if (!producer) break;
                        if (std::find(dependencies.producers.begin(), dependencies.producers.end(), producer) ==
                            dependencies.producers.end()) dependencies.producers.push_back(producer);
                        auto &dependents = indexedEvidence_[producer];
                        const auto dependent = std::pair{writer, payload};
                        if (std::find(dependents.begin(), dependents.end(), dependent) == dependents.end())
                            dependents.push_back(dependent);
                        const auto arguments = graph_.opOperands(producer);
                        if (graph_.opKind(producer) != ::wolvrix::lib::dialect::grh::op::assign || arguments.size() != 1 || !arguments[0] ||
                            graph_.valueWidth(arguments[0]) != width || graph_.valueType(arguments[0]) != ValueType::Logic)
                            break;
                        index = arguments[0];
                    }
                }
                indexedEvidenceDependencies_.emplace(writer, std::move(dependencies));
            }

            void traceIndexedEvidence(OperationId producer)
            {
                if (!trace_) return;
                const auto found = indexedEvidence_.find(producer);
                if (found == indexedEvidence_.end()) return;
                const auto dependents = found->second;
                std::vector<GraphEvolutionTrace::Ref> refs{GraphEvolutionTrace::ref(producer)};
                for (const auto result : graph_.opResults(producer)) refs.push_back(GraphEvolutionTrace::ref(result));
                bool affected = false;
                for (const auto &[writer, payload] : dependents)
                {
                    watchIndexedEvidence(writer, payload);
                    const auto current = indexedEvidenceDependencies_.find(writer);
                    if (current == indexedEvidenceDependencies_.end() ||
                        std::find(current->second.producers.begin(), current->second.producers.end(), producer) ==
                            current->second.producers.end()) continue;
                    refs.push_back(GraphEvolutionTrace::ref(writer));
                    refs.push_back(GraphEvolutionTrace::ref(payload));
                    affected = true;
                }
                if (affected) trace_->step("rewrite", "indexed_update_index_rewritten", refs, refs);
            }

            void traceRetain(OperationId op, const char *reason)
            {
                if (trace_) trace_->step("retain", reason,
                    {GraphEvolutionTrace::ref(op)}, {GraphEvolutionTrace::ref(op)});
            }

            std::optional<wolvrix::lib::core::SemanticBinding> projectedBinding(
                const wolvrix::lib::core::SemanticBinding &source, ValueId base, ValueId target,
                const SliceGeometry &geometry) const
            {
                if (source.sourceWidth <= 0 || geometry.offset < 0 || geometry.width <= 0 ||
                    geometry.offset % source.sourceWidth || geometry.width % source.sourceWidth)
                    return std::nullopt;
                const LogicalType targetType = graph_.valueLogicalType(target);
                if (targetType.kind != ValueType::Logic || targetType.leafWidth() != source.sourceWidth ||
                    targetType.isSigned != source.sourceSigned || targetType.width != geometry.width)
                    return std::nullopt;
                auto binding = source;
                if (binding.projection.empty()) binding.projection.assign(binding.shape.size(), -1);
                std::vector<std::size_t> openAxes;
                int64_t volume = 1;
                for (std::size_t axis = 0; axis < binding.shape.size(); ++axis)
                {
                    if (binding.projection[axis] != -1) continue;
                    const int64_t extent = binding.shape[axis];
                    if (extent <= 0 || volume > std::numeric_limits<int64_t>::max() / extent)
                        return std::nullopt;
                    volume *= extent;
                    openAxes.push_back(axis);
                }
                if (volume > std::numeric_limits<int64_t>::max() / source.sourceWidth ||
                    volume * source.sourceWidth != graph_.valueWidth(base)) return std::nullopt;
                const auto normalized = [](auto dimensions) {
                    std::vector<int64_t> result;
                    for (const int64_t extent : dimensions) if (extent != 1) result.push_back(extent);
                    return result;
                };
                std::vector<int64_t> sourceShape;
                for (const auto axis : openAxes) sourceShape.push_back(binding.shape[axis]);
                const auto physicalShape = graph_.valueShape(base);
                if (!physicalShape.empty() && normalized(physicalShape) != normalized(sourceShape))
                    return std::nullopt;
                const int64_t cells = geometry.width / source.sourceWidth;
                const int64_t first = geometry.offset / source.sourceWidth;
                if (first > volume - cells || first % cells) return std::nullopt;
                const auto targetShape = normalized(targetType.shape);
                std::optional<std::size_t> prefix;
                for (std::size_t count = 0; count <= openAxes.size(); ++count)
                {
                    int64_t suffixCells = 1;
                    std::vector<int64_t> suffix;
                    for (std::size_t axis = count; axis < openAxes.size(); ++axis)
                    {
                        suffixCells *= binding.shape[openAxes[axis]];
                        suffix.push_back(binding.shape[openAxes[axis]]);
                    }
                    if (suffixCells == cells && normalized(suffix) == targetShape) prefix = count;
                }
                if (!prefix) return std::nullopt;
                int64_t remaining = first / cells;
                for (std::size_t axis = *prefix; axis-- > 0;)
                {
                    const auto sourceAxis = openAxes[axis];
                    binding.projection[sourceAxis] = remaining % binding.shape[sourceAxis];
                    remaining /= binding.shape[sourceAxis];
                }
                if (remaining) return std::nullopt;
                binding.value = target;
                if (binding.operation) binding.operation = graph_.valueDef(target);
                return binding;
            }

            bool bindSelection(ValueId base, ValueId target, const SliceGeometry &geometry)
            {
                if (sourceBindings_.empty()) return false;
                const LogicalType type = graph_.valueLogicalType(target);
                std::vector<SelectionKey> pending{{base, geometry.offset, geometry.width, type}};
                std::unordered_set<SelectionKey, SelectionKeyHash> visited;
                bool changed = false;
                while (!pending.empty())
                {
                    const SelectionKey key = std::move(pending.back());
                    pending.pop_back();
                    if (!visited.insert(key).second || visited.size() > 256) continue;
                    if (const auto found = sourceBindings_.find(key.base); found != sourceBindings_.end())
                    {
                        // Insertion can rehash this index or append to the same value.
                        const auto sources = found->second;
                        bool transferred = false;
                        bool contextTransferred = false;
                        for (const auto &source : sources)
                        {
                            auto binding = projectedBinding(source, key.base, target, {key.offset, key.width});
                            if (!binding) continue;
                            auto &endpoints = sourceBindings_[target];
                            if (std::find(endpoints.begin(), endpoints.end(), *binding) != endpoints.end()) continue;
                            graph_.addSemanticBinding(*binding);
                            contextTransferred = contextTransferred || binding->operation.valid();
                            endpoints.push_back(std::move(*binding));
                            changed = transferred = true;
                        }
                        if (trace_ && transferred)
                        {
                            std::vector<GraphEvolutionTrace::Ref> refs{
                                GraphEvolutionTrace::ref(key.base), GraphEvolutionTrace::ref(target)};
                            if (contextTransferred) refs.push_back(GraphEvolutionTrace::ref(graph_.valueDef(target)));
                            trace_->step("rewrite", "static_source_projection_bound", refs, refs,
                                selectionTraceGeometry(graph_, key.base, {key.offset, key.width}));
                        }
                    }
                    const OperationId producer = graph_.valueDef(key.base);
                    if (!producer) continue;
                    const auto operands = graph_.opOperands(producer);
                    const auto push = [&](ValueId value, int64_t offset) {
                        if (offset >= 0 && key.width <= graph_.valueWidth(value) &&
                            offset <= graph_.valueWidth(value) - key.width)
                            pending.push_back({value, offset, key.width, type});
                    };
                    if (graph_.opKind(producer) == ::wolvrix::lib::dialect::grh::op::assign && operands.size() == 1 &&
                        graph_.valueWidth(operands[0]) == graph_.valueWidth(key.base))
                        push(operands[0], key.offset);
                    else if (graph_.opKind(producer) == ::wolvrix::lib::dialect::grh::op::sliceArray ||
                             graph_.opKind(producer) == ::wolvrix::lib::dialect::grh::op::sliceStatic)
                    {
                        if (const auto projection = staticArrayProjection(graph_, producer))
                            push(projection->source, projection->geometry.offset + key.offset);
                    }
                    else if (graph_.opKind(producer) == ::wolvrix::lib::dialect::grh::op::arrayCreate ||
                             graph_.opKind(producer) == ::wolvrix::lib::dialect::grh::op::concat)
                    {
                        int64_t offset = graph_.opKind(producer) == ::wolvrix::lib::dialect::grh::op::concat
                            ? graph_.valueWidth(key.base) : 0;
                        for (const ValueId operand : operands)
                        {
                            const int64_t width = graph_.valueWidth(operand);
                            const int64_t low = graph_.opKind(producer) == ::wolvrix::lib::dialect::grh::op::concat
                                ? offset - width : offset;
                            if (key.offset >= low && key.offset - low <= width - key.width)
                            {
                                push(operand, key.offset - low);
                                break;
                            }
                            offset += graph_.opKind(producer) == ::wolvrix::lib::dialect::grh::op::concat ? -width : width;
                        }
                    }
                }
                return changed;
            }

            bool hasNamedScalarProjection(OperationId slice, ValueId base, ValueId result,
                                          const SliceGeometry &geometry) const
            {
                if (!graph_.semanticTree() || graph_.valueSigned(base) || !graph_.valueShape(base).empty() ||
                    !graph_.valueShape(result).empty()) return false;

                const auto sources = graph_.valueSemanticIds(base);
                const auto targets = graph_.opSemanticIds(slice);
                if (sources.empty() || targets.empty()) return false;
                auto producer = graph_.valueDef(base);
                if (producer && graph_.opKind(producer) == ::wolvrix::lib::dialect::grh::op::assign) {
                    const auto operands = graph_.opOperands(producer);
                    if (operands.size() != 1 || !graph_.sameValueType(operands.front(), base)) return false;
                    producer = graph_.valueDef(operands.front());
                }
                if (!producer) return false;
                if (graph_.opKind(producer) == ::wolvrix::lib::dialect::grh::op::concat) {
                    const auto operands = graph_.opOperands(producer);
                    if (geometry.offset == 0 || geometry.width <= 1 ||
                        geometry.offset + geometry.width != graph_.valueWidth(base) ||
                        operands.size() < 2 || geometry.width <= graph_.valueWidth(operands.front())) return false;
                } else if (graph_.opKind(producer) != ::wolvrix::lib::dialect::grh::op::mux || geometry.offset != 0 ||
                           geometry.width >= graph_.valueWidth(base)) {
                    return false;
                }

                // Retain the real source use for downstream width and bit-slice planning.
                const auto edges = graph_.semanticBoundaryUses();
                for (const auto index : graph_.semanticBoundaryUseIndicesForValue(base)) {
                    const auto &edge = edges[index];
                    if (edge.value == base && edge.source != edge.target && edge.kind == "data" &&
                        (!edge.user || (edge.user == slice && edge.operandIndex == 0)) &&
                        std::ranges::find(sources, edge.source) != sources.end() &&
                        std::ranges::find(targets, edge.target) != targets.end()) return true;
                }
                return false;
            }

            bool preserveMemberBitSlice(OperationId slice, ValueId base, const SliceGeometry &geometry)
            {
                const auto read = graph_.valueDef(base);
                if (!read || graph_.opKind(read) != ::wolvrix::lib::dialect::grh::op::assign ||
                    graph_.opOperands(read).size() != 1 || !graph_.valueSemanticIds(base).empty() ||
                    !graph_.semanticBindingsForValue(base).empty()) return false;
                const auto member = graph_.opOperands(read).front();
                if (!graph_.sameValueType(base, member) || !graph_.valueShape(member).empty()) return false;

                const auto owners = graph_.opSemanticIds(slice);
                const auto memberOwners = graph_.valueSemanticIds(member);
                const auto inputs = graph_.semanticBoundaryUsesForOperation(read);
                if (inputs.size() != 1) return false;
                auto use = inputs.front();
                if (use.kind != "data" || use.operandIndex != 0 || use.value != member ||
                    std::ranges::find(owners, use.target) == owners.end() ||
                    !graph_.semanticBoundaryUsesForOperation(slice).empty()) return false;

                ValueId source = member;
                if (const auto found = bitSliceMembers_.find(use.source); found != bitSliceMembers_.end()) {
                    if (found->second.original != member) return false;
                    source = found->second.isolated;
                } else {
                    if (std::ranges::find(memberOwners, use.source) == memberOwners.end()) return false;
                    if (memberOwners.size() > 1) {
                        source = isolateBitSliceMember(use.source, member, read);
                        if (!source) return false;
                        bitSliceMembers_.emplace(use.source, BitSliceMember{member, source});
                    }
                }
                // The array read already names the flattened member. Keep that
                // member on the live bit-slice operand so DCE and SplitNodes
                // can still see which member and bit the consumer reads.
                nodes_.touch(slice);
                graph_.replaceOperand(slice, 0, source);
                use.value = source;
                use.user = slice;
                graph_.addSemanticBoundaryUse(std::move(use));
                if (trace_) trace_->step("rewrite", "named_member_bit_slice_preserved",
                    {GraphEvolutionTrace::ref(slice), GraphEvolutionTrace::ref(base)},
                    {GraphEvolutionTrace::ref(slice), GraphEvolutionTrace::ref(source)},
                    selectionTraceGeometry(graph_, base, geometry));
                return true;
            }

            ValueId isolateBitSliceMember(SemanticId owner, ValueId member, OperationId read)
            {
                const auto producer = graph_.valueDef(member);
                if (!producer || operationEffect(graph_, producer) != core::OpEffect::Pure ||
                    graph_.semanticTree()->anchors(owner).size() != 1 ||
                    !graph_.semanticBindingsForNode(owner).empty()) return {};
                auto incoming = graph_.semanticBoundaryUsesForNode(owner);
                if (incoming.size() != 1) return {};
                auto &forward = incoming.front();
                const auto owners = graph_.valueSemanticIds(member);
                if (forward.kind != "data" || forward.user || forward.value != member ||
                    forward.source == owner || std::ranges::find(owners, forward.source) == owners.end()) return {};

                // Separate this named read from other aliases of the same SSA
                // value. Their physical uses do not describe this member's cuts.
                slang::SmallVector<SemanticId, 4> remaining;
                for (const auto id : owners) if (id != owner) remaining.push_back(id);
                const SelectionKey key{member, 0, graph_.valueWidth(member), graph_.valueLogicalType(member)};
                const auto isolated = createView(::wolvrix::lib::dialect::grh::op::assign, {member}, key, read, {});
                const auto assignment = graph_.valueDef(isolated);
                graph_.setOpSemanticIds(assignment, std::span<const SemanticId>(&owner, 1));
                graph_.setValueSemanticIds(isolated, std::span<const SemanticId>(&owner, 1));
                graph_.setValueSemanticIds(member, remaining);
                forward.user = assignment;
                forward.operandIndex = 0;
                graph_.replaceSemanticBoundaryUsesForNode(owner, incoming);
                return isolated;
            }

            ValueId select(const SelectionKey &key, OperationId sourceOp, unsigned depth)
            {
                if (depth >= 256)
                {
                    return ValueId::invalid();
                }
                if (const auto found = cache_.find(key); found != cache_.end())
                {
                    adoptProjection(found->second);
                    return found->second;
                }
                if (!visiting_.insert(key).second)
                {
                    return ValueId::invalid();
                }
                const std::size_t opCheckpoint = createdOps_.size();
                const std::size_t cacheCheckpoint = cacheOrder_.size();
                const auto finish = [&](ValueId value) {
                    visiting_.erase(key);
                    if (value.valid())
                    {
                        adoptProjection(value);
                        if (cache_.emplace(key, value).second)
                        {
                            cacheOrder_.push_back(key);
                        }
                        return value;
                    }
                    while (cacheOrder_.size() > cacheCheckpoint)
                    {
                        cache_.erase(cacheOrder_.back());
                        cacheOrder_.pop_back();
                    }
                    while (createdOps_.size() > opCheckpoint)
                    {
                        if (trace_) trace_->step("delete", "selection_transaction_rolled_back",
                            {GraphEvolutionTrace::ref(createdOps_.back()),
                             GraphEvolutionTrace::ref(createdValues_[createdOps_.size() - 1])}, {});
                        requestedStaticSlices_.erase(createdOps_.back());
                        viewOps_.erase(createdOps_.back());
                        ingest::node::recordDead(graph_, createdOps_.back());
                        graph_.eraseOpUnchecked(createdOps_.back());
                        createdOps_.pop_back();
                        --stats_.opsCreated;
                    }
                    while (createdValues_.size() > opCheckpoint)
                    {
                        graph_.eraseValueUnchecked(createdValues_.back());
                        createdValues_.pop_back();
                    }
                    return ValueId::invalid();
                };

                const int64_t baseWidth = graph_.valueWidth(key.base);
                if (key.offset < 0 || key.width <= 0 || key.offset > baseWidth - key.width)
                {
                    return finish(ValueId::invalid());
                }
                const bool whole = key.offset == 0 && key.width == baseWidth;
                if (depth > 0 && whole && graph_.valueLogicalType(key.base) == key.type)
                {
                    return finish(key.base);
                }
                if (depth > 0 && graph_.semanticTree() && nodes_.hasRetainedArrayOwner(key.base))
                    return finish(ValueId::invalid());

                const OperationId producer = graph_.valueDef(key.base);
                if (producer.valid() && ingest::node::mayInline(graph_, sourceOp, producer))
                {
                    const auto sourceOperands = graph_.opOperands(producer);
                    if (graph_.opKind(producer) == ::wolvrix::lib::dialect::grh::op::arrayCreate)
                    {
                        const auto shape = graph_.valueShape(key.base);
                        if (!shape.empty() && shape.front() > 0 &&
                            sourceOperands.size() == static_cast<std::size_t>(shape.front()) &&
                            baseWidth % shape.front() == 0)
                        {
                            const int64_t elementWidth = baseWidth / shape.front();
                            const int64_t elementIndex = key.offset / elementWidth;
                            const int64_t localOffset = key.offset % elementWidth;
                            if (elementIndex >= 0 && elementIndex < shape.front() &&
                                localOffset <= elementWidth - key.width)
                            {
                                // Keep the selected ID across recursive arena mutations.
                                const ValueId operand = sourceOperands[static_cast<std::size_t>(elementIndex)];
                                SelectionKey nested{operand, localOffset, key.width, key.type};
                                return finish(select(nested, sourceOp, depth + 1));
                            }
                        }
                    }
                    // Recursive selection creates views in the same operand
                    // arena. Keep IDs owned across those mutations.
                    slang::SmallVector<ValueId, 4> operands;
                    operands.append(sourceOperands.begin(), sourceOperands.end());
                    switch (graph_.opKind(producer))
                    {
                    case ::wolvrix::lib::dialect::grh::op::combArrayUpdate:
                    {
                        const auto& updates = updatePlan(producer).statics;
                        if (!updates) break;
                        const ValueId original = operands.front();
                        // Find the last definite covering update before requesting
                        // the old value. Dead base dependencies can contain a false loop.
                        std::size_t first = 0;
                        ValueId selected;
                        bool partial = false;
                        for (std::size_t index = 0; index < updates->size(); ++index) {
                            const auto& update = (*updates)[index];
                            const auto low = update.region.offset, high = low + update.region.width;
                            if (high <= key.offset || low >= key.offset + key.width) continue;
                            if (low > key.offset || high < key.offset + key.width) { partial = true; break; }
                            if (detail::constantIndex(graph_, update.enable) == 1) first = index + 1;
                        }
                        if (partial) {
                            std::vector<int64_t> boundaries{key.offset, key.offset + key.width};
                            for (const auto& update : *updates) {
                                for (const auto boundary : {update.region.offset, update.region.offset + update.region.width})
                                    if (boundary > key.offset && boundary < key.offset + key.width)
                                        boundaries.push_back(boundary);
                            }
                            std::sort(boundaries.begin(), boundaries.end());
                            boundaries.erase(std::unique(boundaries.begin(), boundaries.end()), boundaries.end());
                            std::vector<ValueId> pieces;
                            for (std::size_t index = boundaries.size() - 1; index > 0; --index) {
                                auto type = key.type;
                                type.width = boundaries[index] - boundaries[index - 1];
                                type.shape.clear();
                                const auto piece = select({key.base, boundaries[index - 1], type.width, type},
                                                          sourceOp, depth + 1);
                                if (!piece) return finish(ValueId::invalid());
                                pieces.push_back(piece);
                            }
                            return finish(createView(::wolvrix::lib::dialect::grh::op::concat, pieces, key, sourceOp, producer));
                        }
                        if (first) {
                            const auto& update = (*updates)[first - 1];
                            selected = select({update.data, key.offset - update.region.offset, key.width, key.type},
                                              sourceOp, depth + 1);
                        } else selected = select({original, key.offset, key.width, key.type}, sourceOp, depth + 1);
                        if (!selected) return finish(ValueId::invalid());
                        for (std::size_t index = first; index < updates->size(); ++index) {
                            const auto update = (*updates)[index];
                            const auto low = update.region.offset, high = low + update.region.width;
                            if (high <= key.offset || low >= key.offset + key.width) continue;
                            const auto data = select({update.data, key.offset - low, key.width, key.type},
                                                     sourceOp, depth + 1);
                            if (!data) return finish(ValueId::invalid());
                            selected = createView(::wolvrix::lib::dialect::grh::op::mux, {update.enable, data, selected},
                                                  key, sourceOp, producer);
                        }
                        return finish(selected);
                    }
                    case ::wolvrix::lib::dialect::grh::op::assign:
                        if (operands.size() == 1 && graph_.valueWidth(operands[0]) == baseWidth)
                        {
                            const auto rhs = graph_.valueDef(operands[0]);
                            if (!projection_.empty() && !whole && key.offset == 0 &&
                                key.type.shape.empty() && graph_.valueShape(key.base).empty() &&
                                graph_.sameValueType(key.base, operands[0]) &&
                                rhs && graph_.opKind(rhs) == ::wolvrix::lib::dialect::grh::op::mux &&
                                graph_.valueSemanticIds(key.base).size() == 1)
                            {
                                // Keep the scalar producer alive so UsedBits can
                                // narrow it and turn the member into a named copy.
                                return finish(createView(::wolvrix::lib::dialect::grh::op::sliceStatic, {key.base},
                                                         key, sourceOp, producer));
                            }
                            SelectionKey nested{operands[0], key.offset, key.width, key.type};
                            return finish(select(nested, sourceOp, depth + 1));
                        }
                        break;
                    case ::wolvrix::lib::dialect::grh::op::arrayCreate:
                    {
                        const auto shape = graph_.valueShape(key.base);
                        if (shape.empty() || shape.front() <= 0 ||
                            operands.size() != static_cast<std::size_t>(shape.front()) ||
                            baseWidth % shape.front() != 0)
                        {
                            break;
                        }
                        const int64_t elementWidth = baseWidth / shape.front();
                        if (key.offset % elementWidth == 0 && key.width % elementWidth == 0)
                        {
                            const int64_t first = key.offset / elementWidth;
                            const int64_t count = key.width / elementWidth;
                            if (count > 1 && first >= 0 && first + count <= shape.front())
                            {
                                return finish(createArrayGroup(
                                    key, std::span<const ValueId>(operands).subspan(static_cast<std::size_t>(first),
                                                                                   static_cast<std::size_t>(count)),
                                    sourceOp, producer));
                            }
                        }
                        const int64_t elementIndex = key.offset / elementWidth;
                        const int64_t localOffset = key.offset % elementWidth;
                        if (elementIndex < 0 || elementIndex >= shape.front() ||
                            localOffset > elementWidth - key.width)
                        {
                            break;
                        }
                        SelectionKey nested{operands[static_cast<std::size_t>(elementIndex)], localOffset,
                                            key.width, key.type};
                        return finish(select(nested, sourceOp, depth + 1));
                    }
                    case ::wolvrix::lib::dialect::grh::op::concat:
                    {
                        if (key.type.shape.empty())
                        {
                            std::vector<ValueId> selectedOperands;
                            int64_t high = baseWidth;
                            for (const ValueId operand : operands)
                            {
                                const int64_t operandWidth = graph_.valueWidth(operand);
                                const int64_t low = high - operandWidth;
                                const int64_t begin = std::max(key.offset, low);
                                const int64_t end = std::min(key.offset + key.width, high);
                                if (begin < end)
                                {
                                    LogicalType nestedType = key.type;
                                    nestedType.width = end - begin;
                                    SelectionKey nested{operand, begin - low, end - begin, nestedType};
                                    const ValueId selected = select(nested, sourceOp, depth + 1);
                                    if (!selected.valid())
                                    {
                                        return finish(ValueId::invalid());
                                    }
                                    selectedOperands.push_back(selected);
                                }
                                high = low;
                            }
                            if (selectedOperands.size() == 1)
                            {
                                return finish(selectedOperands.front());
                            }
                            if (!selectedOperands.empty())
                            {
                                return finish(createView(::wolvrix::lib::dialect::grh::op::concat, selectedOperands, key,
                                                         sourceOp, producer));
                            }
                            break;
                        }
                        int64_t high = baseWidth;
                        for (const ValueId operand : operands)
                        {
                            const int64_t operandWidth = graph_.valueWidth(operand);
                            const int64_t low = high - operandWidth;
                            if (key.offset >= low && key.offset + key.width <= high)
                            {
                                SelectionKey nested{operand, key.offset - low, key.width, key.type};
                                return finish(select(nested, sourceOp, depth + 1));
                            }
                            high = low;
                        }
                        break;
                    }
                    case ::wolvrix::lib::dialect::grh::op::sliceArray:
                    case ::wolvrix::lib::dialect::grh::op::sliceStatic:
                    {
                        if (const auto projection = staticArrayProjection(graph_, producer)) {
                            SelectionKey nested{projection->source, projection->geometry.offset + key.offset,
                                                key.width, key.type};
                            return finish(select(nested, sourceOp, depth + 1));
                        }
                        break;
                    }
                    case ::wolvrix::lib::dialect::grh::op::mux:
                    {
                        if (operands.size() != 3 || graph_.valueWidth(operands[0]) != 1 ||
                            graph_.valueWidth(operands[1]) != baseWidth ||
                            graph_.valueWidth(operands[2]) != baseWidth)
                        {
                            break;
                        }
                        const ValueId condition = operands[0];
                        SelectionKey trueKey{operands[1], key.offset, key.width, key.type};
                        SelectionKey falseKey{operands[2], key.offset, key.width, key.type};
                        const ValueId trueValue = select(trueKey, sourceOp, depth + 1);
                        if (!trueValue.valid())
                        {
                            return finish(ValueId::invalid());
                        }
                        const ValueId falseValue = select(falseKey, sourceOp, depth + 1);
                        if (!falseValue.valid())
                        {
                            return finish(ValueId::invalid());
                        }
                        const auto selected = createView(::wolvrix::lib::dialect::grh::op::mux,
                                                         {condition, trueValue, falseValue}, key, sourceOp, producer);
                        // The projected arms still share the original FIRRTL when condition.
                        if (core::readAttribute<bool>(graph_, producer, "firrtl.when").value_or(false))
                            graph_.setAttr(graph_.valueDef(selected), "firrtl.when", true);
                        return finish(selected);
                    }
                    default:
                        break;
                    }
                }

                if (depth > 0)
                {
                    if (whole)
                    {
                        return finish(createView(::wolvrix::lib::dialect::grh::op::assign, {key.base}, key, sourceOp, producer));
                    }
                    const ValueId fallback = createView(::wolvrix::lib::dialect::grh::op::sliceStatic, {key.base}, key,
                                                        sourceOp, producer);
                    requestStaticSlice(graph_.valueDef(fallback));
                    return finish(fallback);
                }
                // A top-level unsupported selection is a no-op, not a
                // selection result. Caching its whole base would poison a
                // later recursive request for the same partial selection.
                return finish(ValueId::invalid());
            }

            ValueId createView(OperationKind kind, std::initializer_list<ValueId> operands,
                               const SelectionKey &key, OperationId sourceOp, OperationId producer,
                               const LogicalType *resultType = nullptr)
            {
                return createView(kind, std::span<const ValueId>(operands.begin(), operands.size()), key,
                                  sourceOp, producer, resultType);
            }

            ValueId createView(OperationKind kind, std::span<const ValueId> operands,
                               const SelectionKey &key, OperationId sourceOp, OperationId producer,
                               const LogicalType *resultType = nullptr)
            {
                if (createdOps_.empty())
                {
                    constexpr std::size_t kReserveBatch = 131072;
                    graph_.reserveValueCapacity(graph_.values().size() + kReserveBatch);
                    graph_.reserveOperationCapacity(graph_.operations().size() + kReserveBatch);
                }
                const ValueId result = graph_.createTemporaryValue(resultType ? *resultType : key.type);
                const OperationId op = graph_.createTemporaryOperation(kind);
                for (const ValueId operand : operands)
                {
                    graph_.addOperand(op, operand);
                }
                graph_.addResult(op, result);
                if (std::find(operands.begin(), operands.end(), result) != operands.end())
                {
                    throw std::runtime_error("split-static-array created a self-referential view");
                }
                if (kind == ::wolvrix::lib::dialect::grh::op::sliceStatic)
                {
                    graph_.setAttr(op, "sliceStart", key.offset);
                    graph_.setAttr(op, "sliceEnd", key.offset + key.width - 1);
                }
                if (const auto location = graph_.opSrcLoc(sourceOp))
                {
                    graph_.setOpSrcLoc(op, *location);
                }
                mergeRewriteMetadata(graph_, op, sourceOp, producer, projection_.empty());
                if (!projection_.empty()) {
                    graph_.setOpSemanticIds(op, projection_);
                }
                // Intermediate data/old-value projections belong to the member's
                // op set, but only the final selected value is its anchor.
                createdOps_.push_back(op);
                createdValues_.push_back(result);
                viewOps_.insert(op);
                if (trace_) trace_->step("split", "selection_view_materialized",
                    {GraphEvolutionTrace::ref(sourceOp)},
                    {GraphEvolutionTrace::ref(sourceOp), GraphEvolutionTrace::ref(op),
                     GraphEvolutionTrace::ref(result)},
                    selectionTraceGeometry(graph_, key.base, {key.offset, key.width}));
                ++stats_.opsCreated;
                return result;
            }

            ValueId createArrayGroup(const SelectionKey &key, std::span<const ValueId> elements,
                                     OperationId sourceOp, OperationId producer)
            {
                const std::vector<ValueId> groupElements(elements.begin(), elements.end());
                LogicalType groupType = graph_.valueLogicalType(groupElements.front());
                groupType.width = key.width;
                groupType.shape.insert(groupType.shape.begin(), static_cast<int64_t>(groupElements.size()));
                const ValueId group = createView(::wolvrix::lib::dialect::grh::op::arrayCreate, groupElements, key,
                                                 sourceOp, producer, &groupType);
                if (groupType == key.type)
                {
                    return group;
                }
                return createView(::wolvrix::lib::dialect::grh::op::assign, {group}, key, sourceOp, producer);
            }

            void replaceOperands(OperationId op, std::initializer_list<ValueId> operands)
            {
                graph_.replaceOperands(op, std::span<const ValueId>(operands.begin(), operands.size()));
            }

            Graph &graph_;
            SplitStaticArrayPass::Stats &stats_;
            GraphEvolutionTrace *trace_ = nullptr;
            SemanticArrayNodes &nodes_;
            bool keepDeclared_ = false;
            slang::SmallVector<SemanticId, 4> projection_;
            slang::flat_hash_set<OperationId, wolvrix::lib::core::OperationIdHash> projectionVisited_;
            slang::flat_hash_set<OperationId, wolvrix::lib::core::OperationIdHash> viewOps_;
            std::unordered_map<ValueId, std::vector<wolvrix::lib::core::SemanticBinding>, ValueIdHash> sourceBindings_;
            std::unordered_map<OperationId, std::vector<std::pair<OperationId, ValueId>>,
                               wolvrix::lib::core::OperationIdHash> indexedEvidence_;
            std::unordered_map<OperationId, IndexedEvidenceDependencies,
                               wolvrix::lib::core::OperationIdHash> indexedEvidenceDependencies_;
            slang::flat_hash_map<SelectionKey, ValueId, SelectionKeyHash> cache_;
            slang::flat_hash_set<SelectionKey, SelectionKeyHash> visiting_;
            std::unordered_set<ValueId, ValueIdHash> splitValues_;
            slang::flat_hash_set<OperationId, wolvrix::lib::core::OperationIdHash> requestedStaticSlices_;
            slang::flat_hash_set<OperationId, wolvrix::lib::core::OperationIdHash> namedMemberSlices_;
            struct BitSliceMember { ValueId original, isolated; };
            std::unordered_map<SemanticId, BitSliceMember> bitSliceMembers_;
            std::vector<SelectionKey> cacheOrder_;
            std::vector<OperationId> createdOps_;
            std::vector<ValueId> createdValues_;
            mutable std::unordered_map<OperationId, UpdatePlan, wolvrix::lib::core::OperationIdHash> updatePlans_;
            std::vector<IndexedAssignment> indexedAssignments_;
            bool changed_ = false;
        };

        struct IndexedStatePort
        {
            OperationId op;
            int64_t element = 0;
            int64_t count = 1;
            std::size_t prefixAxes = 0;
            ValueId dynamicIndex{};
        };

        struct StateFamily
        {
            OperationId declaration;
            std::string symbol;
            LogicalType type;
            int64_t elements = 0;
            int32_t leafWidth = 0;
            bool declared = false;
            bool dynamic = false;
            bool unsupported = false;
            std::vector<OperationId> wholeReads;
            std::vector<OperationId> wholeWrites;
            std::vector<IndexedStatePort> indexedReads;
            std::vector<IndexedStatePort> indexedWrites;
            std::vector<OperationId> allReads;
            std::vector<OperationId> allWrites;
            std::vector<std::string> memberNames;
            std::vector<std::string> memberInitValues;
            std::vector<SemanticId> currentNodes;
            std::vector<SemanticId> nextNodes;
        };

        GraphEvolutionTrace::Geometry memberTraceGeometry(const StateFamily &family, int64_t element)
        {
            std::vector<int64_t> coordinates(family.type.shape.size());
            int64_t remaining = element;
            for (std::size_t axis = family.type.shape.size(); axis-- > 0;)
            {
                coordinates[axis] = remaining % family.type.shape[axis];
                remaining /= family.type.shape[axis];
            }
            return {"array-member", GraphEvolutionTrace::ref(family.declaration), family.type.shape,
                    std::move(coordinates), element * family.leafWidth, family.leafWidth, element};
        }

        class StateSplitter
        {
        public:
            StateSplitter(Graph &graph, GraphSplitter &splitter, SplitStaticArrayPass::Stats &stats,
                          bool keepDeclared, bool splitMixed, SemanticArrayNodes &nodes, GraphEvolutionTrace *trace = nullptr)
                : graph_(graph), splitter_(splitter), stats_(stats), keepDeclared_(keepDeclared),
                  splitMixed_(splitMixed), trace_(trace), nodes_(nodes)
            {
            }

            bool run()
            {
                collectFamilies();
                captureBindings();
                std::vector<StateFamily *> eligible;
                for (StateFamily &family : families_)
                {
                    prepareSemanticNodes(family);
                    ++stats_.stateArraysVisited;
                    SemanticId dynamicBlocker = 0;
                    if (graph_.semanticTree() && !family.currentNodes.empty()) {
                        for (const auto read : family.allReads)
                            for (const auto value : graph_.opResults(read)) {
                                if (graph_.opKind(read) == ::wolvrix::lib::dialect::grh::op::registerReadArrayPort &&
                                    graph_.valueShape(value).empty()) continue;
                                SemanticId blocker = 0;
                                family.dynamic = splitter_.hasDynamicConsumer(value, nullptr,
                                    graph_.semanticExchangeObserver() ? &blocker : nullptr) || family.dynamic;
                                if (!dynamicBlocker) dynamicBlocker = blocker;
                            }
                    }
                    if (keepDeclared_ && family.declared)
                    {
                        ++stats_.stateArraysDeclaredSkipped;
                        traceRetain(family, "declared_symbol_retained");
                        continue;
                    }
                    if (family.dynamic || !withinMixedSplitBudget(family))
                    {
                        ++stats_.stateArraysDynamicSkipped;
                        traceRetain(family, "dynamic_state_index", dynamicBlocker);
                        continue;
                    }
                    if (family.unsupported || (family.wholeReads.empty() && family.indexedReads.empty()) ||
                        !prepareMembers(family) || !supportsFamilyGeometry(family) || !supportsBindings(family))
                    {
                        ++stats_.stateArraysUnsupportedSkipped;
                        traceRetain(family, "unsupported_state_family");
                        continue;
                    }
                    eligible.push_back(&family);
                }
                for (StateFamily *family : eligible)
                {
                    std::vector<SemanticId> allOwners = family->currentNodes;
                    allOwners.insert(allOwners.end(), family->nextNodes.begin(), family->nextNodes.end());
                    if (!canPrepareMemberNames(*family) || !nodes_.prepareMany(allOwners, family->type.shape))
                    {
                        ++stats_.stateArraysUnsupportedSkipped;
                        traceRetain(*family, "member_symbol_collision");
                        continue;
                    }
                    if (!prepareMemberNames(*family))
                        throw std::logic_error("preflighted state member names became unavailable");
                    splitFamily(*family);
                    if (auto* observer = graph_.semanticExchangeObserver())
                        for (const auto id : allOwners)
                            observer->decision(id, "replace", "state_array_split");
                    nodes_.finishPending();
                    nodes_.cleanupScaffolds();
                    changed_ = true;
                }
                return changed_;
            }

        private:
            bool withinMixedSplitBudget(const StateFamily &family) const
            {
                if (!splitMixed_) return true;
                const auto dynamic = [](const IndexedStatePort &port) { return port.dynamicIndex.valid(); };
                const auto dynamicReads = static_cast<std::size_t>(std::ranges::count_if(family.indexedReads, dynamic));
                const auto dynamicWrites = static_cast<std::size_t>(std::ranges::count_if(family.indexedWrites, dynamic));
                if (!dynamicReads && !dynamicWrites) return true;
                const auto staticReads = family.indexedReads.size() - dynamicReads;
                const auto staticAccesses = staticReads + family.indexedWrites.size() - dynamicWrites;
                const bool fixedTargets = !family.indexedWrites.empty() && dynamicWrites == 0;
                // A shared read view costs one read per lane. Every dynamic or
                // whole writer, however, needs an actual writer on every lane.
                constexpr std::size_t maxExpandedWriters = 1024;
                if (family.type.width > 4096 || family.elements < 2 || family.elements > 256 ||
                    dynamicReads > 256 || dynamicWrites + family.wholeWrites.size() >
                        maxExpandedWriters / static_cast<std::size_t>(family.elements) ||
                    staticAccesses < dynamicReads + dynamicWrites ||
                    graph_.opAttrRange(family.declaration).find("firrtl.memoryPipeline"))
                    return false;
                // Even with purely dynamic reads, small static-write tables
                // need only one machine word for the shared read view.
                if (!staticReads && !(fixedTargets && family.elements <= 8 && family.type.width <= 64))
                    return false;
                // Above the usual row limit, require at least one static access
                // per member on average and no indexed write expansion.
                if (family.elements > 128 && !(fixedTargets && staticAccesses >= static_cast<std::size_t>(family.elements)))
                    return false;
                // Mixed manifests can include SystemVerilog helper modules.
                const auto location = graph_.opSrcLoc(family.declaration);
                return (location && location->pass == "ingest-firrtl") ||
                    (!family.allWrites.empty() && std::ranges::all_of(family.allWrites, [&](OperationId writer) {
                        return graph_.opAttrRange(writer).find("firrtl.clockOperand").has_value();
                    }));
            }

            void traceRetain(const StateFamily &family, const char *reason, SemanticId blocker = 0)
            {
                const auto op = family.declaration;
                if (trace_) trace_->step("retain", reason,
                    {GraphEvolutionTrace::ref(op)}, {GraphEvolutionTrace::ref(op)});
                if (auto* observer = graph_.semanticExchangeObserver()) {
                    std::vector<SemanticId> owners = family.currentNodes;
                    for (const auto id : family.nextNodes)
                        if (std::find(owners.begin(), owners.end(), id) == owners.end()) owners.push_back(id);
                    for (const auto id : owners)
                        observer->decision(id, "retain", reason,
                            blocker ? std::span<const SemanticId>(&blocker, 1) : std::span<const SemanticId>{});
                }
            }

            using SemanticBinding = wolvrix::lib::core::SemanticBinding;
            using SemanticBindingRole = wolvrix::lib::core::SemanticBindingRole;

            bool supportsFamilyGeometry(const StateFamily &family) const
            {
                for (const auto read : family.wholeReads) {
                    const auto results = graph_.opResults(read);
                    if (results.size() != 1 || graph_.valueWidth(results[0]) != family.type.width) return false;
                }
                for (const auto &read : family.indexedReads) {
                    const auto results = graph_.opResults(read.op);
                    if (results.size() != 1 || graph_.valueWidth(results[0]) != read.count * family.leafWidth)
                        return false;
                    const auto shape = graph_.valueShape(results[0]);
                    if (shape.size() != family.type.shape.size() - read.prefixAxes ||
                        !std::equal(shape.begin(), shape.end(), family.type.shape.begin() + read.prefixAxes))
                        return false;
                }
                const auto validWriter = [&](OperationId writer, const IndexedStatePort *selected) {
                    const auto source = graph_.getOperation(writer);
                    const auto event = ::wolvrix::lib::dialect::grh::firstEventOperandIndex(source);
                    const auto indices = selected ? ::wolvrix::lib::dialect::grh::arrayPortIndexCount(source)
                                                 : std::optional<std::size_t>{0};
                    if (!event || !indices || *event > source.operands().size() ||
                        *event <= 1 + *indices) return false;
                    const auto data = source.operands()[1 + *indices];
                    const bool fill = source.kind() == ::wolvrix::lib::dialect::grh::op::registerFillPort;
                    const auto width = selected ? selected->count * family.leafWidth
                                                : fill ? family.leafWidth : family.type.width;
                    if (graph_.valueWidth(data) != width) return false;
                    const bool masked = source.kind() == ::wolvrix::lib::dialect::grh::op::registerWriteMaskPort ||
                                        source.kind() == ::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort;
                    return !masked || (*event > 2 + *indices &&
                        graph_.valueWidth(source.operands()[2 + *indices]) == width);
                };
                for (const auto writer : family.wholeWrites) if (!validWriter(writer, nullptr)) return false;
                for (const auto &writer : family.indexedWrites) if (!validWriter(writer.op, &writer)) return false;
                return true;
            }

            void captureBindings()
            {
                std::unordered_set<ValueId, ValueIdHash> reads;
                std::unordered_set<OperationId, wolvrix::lib::core::OperationIdHash> writes;
                for (const StateFamily &family : families_)
                {
                    for (const OperationId op : family.allReads)
                    {
                        const auto results = graph_.opResults(op);
                        if (results.size() == 1) reads.insert(results[0]);
                    }
                    for (const OperationId op : family.wholeWrites) writes.insert(op);
                    for (const auto &port : family.indexedWrites) writes.insert(port.op);
                }
                for (const auto &binding : graph_.semanticBindings())
                {
                    if (binding.operation && writes.contains(binding.operation))
                        writerBindings_[binding.operation].push_back(binding);
                    if (binding.value && reads.contains(binding.value) &&
                        (binding.role == SemanticBindingRole::Value ||
                         binding.role == SemanticBindingRole::RegisterCurrent ||
                         binding.role == SemanticBindingRole::MemoryReadAddress) &&
                        (!binding.operation || binding.operation == graph_.valueDef(binding.value)))
                        readBindings_[binding.value].push_back(binding);
                }
            }

            std::optional<SemanticBinding> memberBinding(const SemanticBinding &source,
                                                         const StateFamily &family, int64_t element,
                                                         bool alreadySelected = false) const
            {
                if (source.sourceWidth != family.leafWidth) return std::nullopt;
                SemanticBinding binding = source;
                if (binding.projection.empty()) binding.projection.assign(binding.shape.size(), -1);
                std::vector<int64_t> sourceDimensions;
                std::vector<int64_t> physicalDimensions;
                for (std::size_t axis = 0; axis < binding.shape.size(); ++axis)
                {
                    if (binding.projection[axis] == -1)
                    {
                        if (binding.shape[axis] <= 0) return std::nullopt;
                        if (binding.shape[axis] != 1) sourceDimensions.push_back(binding.shape[axis]);
                    }
                }
                for (const int64_t extent : family.type.shape)
                    if (extent != 1) physicalDimensions.push_back(extent);
                const bool selected = alreadySelected && sourceDimensions != physicalDimensions;
                if (selected && (sourceDimensions.size() > physicalDimensions.size() ||
                    !std::equal(sourceDimensions.rbegin(), sourceDimensions.rend(), physicalDimensions.rbegin())))
                    return std::nullopt;
                if (!selected && sourceDimensions != physicalDimensions) return std::nullopt;
                if (alreadySelected && binding.shape == family.type.shape)
                {
                    int64_t remaining = element;
                    for (std::size_t axis = binding.shape.size(); axis-- > 0;)
                    {
                        const int64_t coordinate = remaining % binding.shape[axis];
                        remaining /= binding.shape[axis];
                        if (binding.projection[axis] != -1 && binding.projection[axis] != coordinate)
                            return std::nullopt;
                    }
                }
                int64_t selectedElements = 1;
                for (const auto extent : sourceDimensions) {
                    if (selectedElements > std::numeric_limits<int64_t>::max() / extent) return std::nullopt;
                    selectedElements *= extent;
                }
                int64_t remaining = selected ? element % selectedElements : element;
                for (std::size_t axis = binding.shape.size(); axis-- > 0;)
                {
                    if (binding.projection[axis] == -1)
                    {
                        binding.projection[axis] = remaining % binding.shape[axis];
                        remaining /= binding.shape[axis];
                    }
                }
                if (remaining != 0) return std::nullopt;
                const auto &owners = source.role == SemanticBindingRole::RegisterNext ? family.nextNodes : family.currentNodes;
                if ((source.role == SemanticBindingRole::RegisterCurrent || source.role == SemanticBindingRole::RegisterNext) &&
                    std::find(owners.begin(), owners.end(), source.semantic) != owners.end()) {
                    const auto members = nodes_.elementIds(std::span<const SemanticId>(&source.semantic, 1), element);
                    binding.semantic = members.front();
                }
                return binding;
            }

            bool supportsBindings(const StateFamily &family) const
            {
                for (const OperationId op : family.wholeReads)
                {
                    const auto results = graph_.opResults(op);
                    if (results.size() != 1) return false;
                    const auto found = readBindings_.find(results[0]);
                    if (found == readBindings_.end()) continue;
                    for (const auto &binding : found->second)
                        if (binding.role == SemanticBindingRole::RegisterCurrent &&
                            !memberBinding(binding, family, 0)) return false;
                }
                for (const auto &port : family.indexedReads) {
                    const auto results = graph_.opResults(port.op);
                    const auto found = readBindings_.find(results[0]);
                    if (found == readBindings_.end()) continue;
                    for (const auto &binding : found->second)
                        if (binding.role == SemanticBindingRole::RegisterCurrent &&
                            (port.dynamicIndex || !memberBinding(binding, family, port.element, true) ||
                             !memberBinding(binding, family, port.element + port.count - 1, true))) return false;
                }
                const auto supportedWriter = [&](OperationId op, int64_t element, bool indexed) {
                    const auto found = writerBindings_.find(op);
                    if (found == writerBindings_.end()) return true;
                    const auto operands = graph_.opOperands(op);
                    const auto indexCount = indexed ? ::wolvrix::lib::dialect::grh::arrayPortIndexCount(graph_, op)
                                                    : std::optional<std::size_t>{0};
                    if (!indexCount || operands.size() <= 1 + *indexCount) return false;
                    for (const auto &binding : found->second)
                        if (binding.role == SemanticBindingRole::RegisterNext &&
                            (binding.value != operands[1 + *indexCount] ||
                             !memberBinding(binding, family, element, indexed))) return false;
                    return true;
                };
                for (const OperationId op : family.wholeWrites)
                    if (!supportedWriter(op, 0, false)) return false;
                for (const auto &port : family.indexedWrites) {
                    if (port.dynamicIndex && writerBindings_.contains(port.op)) return false;
                    if (!supportedWriter(port.op, port.element, true) ||
                        !supportedWriter(port.op, port.element + port.count - 1, true)) return false;
                }
                return true;
            }

            void bindMemberRead(const StateFamily &family, OperationId sourceOp, ValueId source,
                                OperationId read, ValueId value, int64_t element, bool indexed = false)
            {
                const auto found = readBindings_.find(source);
                if (found == readBindings_.end()) return;
                for (const auto &binding : found->second)
                {
                    auto projected = memberBinding(binding, family, element, indexed);
                    if (!projected) continue;
                    projected->value = value;
                    if (projected->operation == sourceOp) projected->operation = read;
                    graph_.addSemanticBinding(std::move(*projected));
                }
            }

            void bindMemberWriter(const StateFamily &family, OperationId source, OperationId target,
                                  ValueId data, int64_t element, bool indexed = false)
            {
                const auto found = writerBindings_.find(source);
                if (found == writerBindings_.end()) return;
                std::vector<SemanticBinding> replacements;
                replacements.reserve(found->second.size());
                for (const auto &binding : found->second)
                {
                    auto replacement = binding;
                    if (binding.role == SemanticBindingRole::RegisterNext)
                    {
                        auto projected = memberBinding(binding, family, element, indexed);
                        if (!projected) throw std::logic_error("validated state binding lost its source geometry");
                        replacement = std::move(*projected);
                        replacement.value = data;
                    }
                    replacement.operation = target;
                    replacements.push_back(std::move(replacement));
                }
                graph_.replaceSemanticBindingsForOperation(target, replacements);
                if (trace_)
                {
                    std::vector<GraphEvolutionTrace::Ref> before{GraphEvolutionTrace::ref(source)};
                    std::vector<GraphEvolutionTrace::Ref> after{GraphEvolutionTrace::ref(target)};
                    for (const auto &binding : found->second)
                        if (binding.value) before.push_back(GraphEvolutionTrace::ref(binding.value));
                    for (const auto &binding : replacements)
                        if (binding.value) after.push_back(GraphEvolutionTrace::ref(binding.value));
                    trace_->step("rewrite", "state_writer_bindings_transferred", std::move(before), std::move(after),
                                 memberTraceGeometry(family, element));
                }
            }

            std::optional<IndexedStatePort> staticElementRange(const StateFamily &family, OperationId op,
                                                              std::span<const ValueId> indices) const
            {
                if (indices.size() > family.type.shape.size())
                {
                    return std::nullopt;
                }
                int64_t linear = 0;
                for (std::size_t i = 0; i < indices.size(); ++i)
                {
                    const auto index = detail::constantIndex(graph_, indices[i]);
                    if (!index && splitMixed_ && indices.size() == 1 && family.type.shape.size() == 1 &&
                        graph_.valueType(indices[i]) == ValueType::Logic && graph_.valueShape(indices[i]).empty() &&
                        graph_.valueWidth(indices[i]) <= 64 && !graph_.valueSigned(indices[i]) &&
                        !detail::boundedConstantIndex(graph_, indices[i]))
                        return IndexedStatePort{op, 0, 1, 1, indices[i]};
                    if (family.type.shape[i] <= 0 || !index ||
                        *index >= static_cast<uint64_t>(family.type.shape[i]) ||
                        linear > std::numeric_limits<int64_t>::max() / family.type.shape[i])
                    {
                        return std::nullopt;
                    }
                    linear = linear * family.type.shape[i] + static_cast<int64_t>(*index);
                }
                int64_t count = 1;
                for (std::size_t axis = indices.size(); axis < family.type.shape.size(); ++axis) {
                    const auto extent = family.type.shape[axis];
                    if (extent <= 0 || count > std::numeric_limits<int64_t>::max() / extent)
                        return std::nullopt;
                    count *= extent;
                }
                if (linear > std::numeric_limits<int64_t>::max() / count) return std::nullopt;
                return IndexedStatePort{op, linear * count, count, indices.size()};
            }

            void collectFamilies()
            {
                struct Reference {
                    OperationId operation;
                    std::string_view symbol;
                };
                std::unordered_map<std::string, std::size_t> bySymbol;
                std::vector<Reference> references;
                // No graph mutations occur until collection completes. Borrow
                // attribute text and retain only actual register references.
                for (const OperationId op : graph_.operations())
                {
                    const auto attributes = graph_.opAttrRange(op);
                    if (const auto attribute = attributes.find("regSymbol"))
                        if (const auto text = attribute->value().get<std::string>())
                            references.push_back({op, *text});
                    if (graph_.opKind(op) != ::wolvrix::lib::dialect::grh::op::registerDecl)
                    {
                        continue;
                    }
                    LogicalType type = ::wolvrix::lib::dialect::grh::stateLogicalType(graph_, op);
                    if (type.shape.empty())
                    {
                        continue;
                    }
                    StateFamily family;
                    family.declaration = op;
                    family.symbol = std::string(graph_.symbolText(graph_.operationSymbol(op)));
                    family.type = std::move(type);
                    family.declared = graph_.isDeclaredSymbol(graph_.operationSymbol(op));
                    if (attributes.find("firrtl.memory"))
                    {
                        family.unsupported = true;
                    }
                    int64_t elements = 1;
                    for (const int64_t dim : family.type.shape)
                    {
                        if (dim <= 0 || elements > std::numeric_limits<int64_t>::max() / dim)
                        {
                            family.unsupported = true;
                            break;
                        }
                        elements *= dim;
                    }
                    family.elements = elements;
                    if (family.symbol.empty())
                    {
                        family.unsupported = true;
                    }
                    bySymbol[family.symbol] = families_.size();
                    familyByDeclaration_[op] = families_.size();
                    families_.push_back(std::move(family));
                }
                // Resolve after all declarations, including references that
                // precede their declaration. Preserve original reference order.
                for (const auto& reference : references)
                {
                    const OperationId op = reference.operation;
                    registerPortsBySymbol_[std::string(reference.symbol)].push_back(op);
                    const auto found = bySymbol.find(std::string(reference.symbol));
                    if (found == bySymbol.end())
                    {
                        continue;
                    }
                    StateFamily &family = families_[found->second];
                    switch (graph_.opKind(op))
                    {
                    case ::wolvrix::lib::dialect::grh::op::registerReadPort:
                        family.allReads.push_back(op);
                        family.wholeReads.push_back(op);
                        break;
                    case ::wolvrix::lib::dialect::grh::op::registerReadArrayPort:
                    {
                        family.allReads.push_back(op);
                        const auto selected = staticElementRange(family, op, graph_.opOperands(op));
                        if (!selected)
                        {
                            family.dynamic = true;
                        }
                        else
                        {
                            family.indexedReads.push_back(*selected);
                        }
                        break;
                    }
                    case ::wolvrix::lib::dialect::grh::op::registerWritePort:
                    case ::wolvrix::lib::dialect::grh::op::registerWriteMaskPort:
                    case ::wolvrix::lib::dialect::grh::op::registerFillPort:
                        family.allWrites.push_back(op);
                        family.wholeWrites.push_back(op);
                        break;
                    case ::wolvrix::lib::dialect::grh::op::registerWriteArrayPort:
                    case ::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort:
                    {
                        family.allWrites.push_back(op);
                        const auto indexCount = ::wolvrix::lib::dialect::grh::arrayPortIndexCount(graph_, op);
                        if (!indexCount)
                        {
                            family.unsupported = true;
                            break;
                        }
                        const auto operands = graph_.opOperands(op);
                        if (*indexCount >= operands.size())
                        {
                            family.unsupported = true;
                            break;
                        }
                        const auto selected = staticElementRange(
                            family, op, std::span<const ValueId>(operands).subspan(1, *indexCount));
                        if (!selected)
                        {
                            family.dynamic = true;
                        }
                        else
                        {
                            family.indexedWrites.push_back(*selected);
                        }
                        break;
                    }
                    case ::wolvrix::lib::dialect::grh::op::registerDecl:
                        break;
                    default:
                        family.unsupported = true;
                        break;
                    }
                }
            }

            bool prepareMembers(StateFamily &family)
            {
                if (family.type.kind != ValueType::Logic || family.elements <= 1)
                {
                    return false;
                }
                family.leafWidth = family.type.leafWidth();
                if (family.leafWidth <= 0 || family.elements > std::numeric_limits<int32_t>::max() ||
                    family.type.width != family.elements * family.leafWidth)
                {
                    return false;
                }
                try
                {
                    const ::wolvrix::lib::dialect::grh::InitSpec init = ::wolvrix::lib::dialect::grh::stateInitSpec(
                        graph_, family.declaration);
                    if (init.size() != 1)
                    {
                        return false;
                    }
                    const auto &step = init.front();
                    if (step.start.value_or(0) != 0 || step.count.value_or(family.elements) != family.elements ||
                        step.seed || step.random)
                    {
                        return false;
                    }
                    family.memberInitValues.resize(static_cast<std::size_t>(family.elements));
                    if (step.kind == ::wolvrix::lib::dialect::grh::InitKind::Constant)
                    {
                        auto bits = slang::SVInt::fromString(step.value);
                        bits.setSigned(family.type.isSigned);
                        bits = bits.resize(family.type.width);
                        for (int64_t i = 0; i < family.elements; ++i)
                        {
                            family.memberInitValues[static_cast<std::size_t>(i)] =
                                bits.slice((i + 1) * family.leafWidth - 1, i * family.leafWidth)
                                    .toString(slang::LiteralBase::Hex, true, family.leafWidth);
                        }
                    }
                    else if (step.kind == ::wolvrix::lib::dialect::grh::InitKind::Fill)
                    {
                        auto bits = slang::SVInt::fromString(step.value);
                        bits.setSigned(family.type.isSigned);
                        bits = bits.resize(family.leafWidth);
                        const std::string literal = bits.toString(slang::LiteralBase::Hex, true, family.leafWidth);
                        std::fill(family.memberInitValues.begin(), family.memberInitValues.end(), literal);
                    }
                    else
                    {
                        return false;
                    }
                }
                catch (const std::exception &)
                {
                    return false;
                }

                assignMemberNames(family);
                return true;
            }

            void assignMemberNames(StateFamily &family)
            {
                family.memberNames.clear();
                family.memberNames.reserve(static_cast<std::size_t>(family.elements));
                for (int64_t linear = 0; linear < family.elements; ++linear)
                {
                    std::vector<int64_t> coordinates(family.type.shape.size());
                    int64_t remaining = linear;
                    for (std::size_t i = family.type.shape.size(); i-- > 0;)
                    {
                        coordinates[i] = remaining % family.type.shape[i];
                        remaining /= family.type.shape[i];
                    }
                    std::string name = family.symbol;
                    for (std::size_t i = 0; i < coordinates.size(); ++i)
                    {
                        if (family.type.shape[i] != 1)
                        {
                            name += "_" + std::to_string(coordinates[i]);
                        }
                    }
                    family.memberNames.push_back(std::move(name));
                }
            }

            void updateDeclaredSymbol(SymbolId old, const std::string &name)
            {
                if (!graph_.isDeclaredSymbol(old))
                {
                    return;
                }
                graph_.removeDeclaredSymbol(old);
                graph_.addDeclaredSymbol(graph_.lookupSymbol(name));
                if (trace_)
                {
                    std::vector<GraphEvolutionTrace::Ref> refs{GraphEvolutionTrace::graphRef(graph_)};
                    if (const auto value = graph_.findValue(name)) refs.push_back(GraphEvolutionTrace::ref(value));
                    if (const auto operation = graph_.findOperation(name)) refs.push_back(GraphEvolutionTrace::ref(operation));
                    trace_->step("rewrite", "declared_symbol_transferred", refs, refs);
                }
            }

            bool renameCollision(const std::string &name)
            {
                const OperationId op = graph_.findOperation(name);
                const ValueId value = graph_.findValue(name);
                if (!op.valid() && !value.valid())
                {
                    return true;
                }
                const std::string renamed = name + "_0";
                if (graph_.findOperation(renamed).valid() || graph_.findValue(renamed).valid())
                {
                    return false;
                }
                if (value.valid())
                {
                    if (graph_.valueIsInput(value) || graph_.valueIsOutput(value) || graph_.valueIsInout(value))
                    {
                        return false;
                    }
                    const SymbolId old = graph_.valueSymbol(value);
                    graph_.setValueSymbol(value, graph_.internSymbol(renamed));
                    updateDeclaredSymbol(old, renamed);
                    if (trace_) trace_->step("rewrite", "state_symbol_collision_renamed",
                        {GraphEvolutionTrace::ref(value)}, {GraphEvolutionTrace::ref(value)});
                }
                else
                {
                    if (graph_.opKind(op) != ::wolvrix::lib::dialect::grh::op::registerDecl)
                    {
                        return false;
                    }
                    const SymbolId old = graph_.operationSymbol(op);
                    graph_.setOpSymbol(op, graph_.internSymbol(renamed));
                    if (trace_) trace_->step("rewrite", "state_symbol_collision_renamed",
                        {GraphEvolutionTrace::ref(op)}, {GraphEvolutionTrace::ref(op)});
                    if (const auto found = registerPortsBySymbol_.find(name); found != registerPortsBySymbol_.end())
                    {
                        std::vector<OperationId> references = std::move(found->second);
                        registerPortsBySymbol_.erase(found);
                        for (const OperationId reference : references)
                        {
                            graph_.setAttr(reference, "regSymbol", renamed);
                            if (trace_) trace_->step("rewrite", "state_symbol_collision_renamed",
                                {GraphEvolutionTrace::ref(reference)}, {GraphEvolutionTrace::ref(reference)});
                        }
                        registerPortsBySymbol_[renamed] = std::move(references);
                    }
                    updateDeclaredSymbol(old, renamed);
                    if (const auto found = familyByDeclaration_.find(op); found != familyByDeclaration_.end())
                    {
                        StateFamily &other = families_[found->second];
                        other.symbol = renamed;
                        assignMemberNames(other);
                    }
                }
                ++stats_.stateSymbolsRenamed;
                changed_ = true;
                return true;
            }

            bool canPrepareMemberNames(const StateFamily &family) const
            {
                for (const auto &name : family.memberNames) {
                    const auto operation = graph_.findOperation(name);
                    const auto value = graph_.findValue(name);
                    if (!operation && !value) continue;
                    const auto replacement = name + "_0";
                    if (graph_.findOperation(replacement) || graph_.findValue(replacement)) return false;
                    if (value && (graph_.valueIsInput(value) || graph_.valueIsOutput(value) || graph_.valueIsInout(value)))
                        return false;
                    if (!value && graph_.opKind(operation) != ::wolvrix::lib::dialect::grh::op::registerDecl) return false;
                }
                return true;
            }

            bool prepareMemberNames(StateFamily &family)
            {
                return std::all_of(family.memberNames.begin(), family.memberNames.end(),
                                   [&](const std::string &name) { return renameCollision(name); });
            }

            void prepareSemanticNodes(StateFamily &family)
            {
                const auto declarationOwners = graph_.opSemanticIds(family.declaration);
                family.currentNodes.assign(declarationOwners.begin(), declarationOwners.end());
                for (const auto read : family.wholeReads)
                    for (const auto value : graph_.opResults(read))
                        for (const auto anchor : graph_.valueSemanticIds(value))
                            if (std::find(family.currentNodes.begin(), family.currentNodes.end(), anchor) == family.currentNodes.end())
                                family.currentNodes.push_back(anchor);
                const auto appendWriters = [&](OperationId writer) {
                    for (const auto owner : graph_.opSemanticIds(writer))
                        if (std::find(family.nextNodes.begin(), family.nextNodes.end(), owner) == family.nextNodes.end())
                            family.nextNodes.push_back(owner);
                };
                for (const auto writer : family.allWrites) appendWriters(writer);
            }

            LogicalType memberType(const StateFamily &family) const
            {
                LogicalType type = family.type;
                type.width = family.leafWidth;
                type.shape.clear();
                return type;
            }

            std::vector<SemanticId> readMemberOwners(const StateFamily &family,
                                                     std::span<const SemanticId> owners,
                                                     int64_t element, int64_t local) const
            {
                std::vector<SemanticId> result;
                result.reserve(owners.size());
                for (const auto owner : owners) {
                    const bool state = std::find(family.currentNodes.begin(), family.currentNodes.end(), owner) !=
                                       family.currentNodes.end();
                    const auto projected = nodes_.elementIds(std::span<const SemanticId>(&owner, 1), state ? element : local);
                    result.insert(result.end(), projected.begin(), projected.end());
                }
                return result;
            }

            void splitFamily(StateFamily &family)
            {
                const LogicalType scalarType = memberType(family);
                registerPortsBySymbol_.erase(family.symbol);
                const auto declarationSource = graph_.getOperation(family.declaration);
                const std::vector<SemanticId> declarationSemantics(
                    graph_.opSemanticIds(family.declaration).begin(), graph_.opSemanticIds(family.declaration).end());
                for (int64_t i = 0; i < family.elements; ++i)
                {
                    const std::string &name = family.memberNames[static_cast<std::size_t>(i)];
                    const SymbolId memberSymbol = graph_.internSymbol(name);
                    if (!memberSymbol.valid())
                    {
                        throw std::runtime_error("split-static-array member symbol is already bound: " + name);
                    }
                    const OperationId member = graph_.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl, memberSymbol);
                    copyOperationMetadata(graph_, member, declarationSource, declarationSemantics);
                    nodes_.operation(member, declarationSemantics, i);
                    ::wolvrix::lib::dialect::grh::setStateLogicalType(graph_, member, scalarType);
                    ::wolvrix::lib::dialect::grh::setStateInitSpec(
                        graph_, member, {{::wolvrix::lib::dialect::grh::InitKind::Constant,
                                          family.memberInitValues[static_cast<std::size_t>(i)]}});
                    if (family.declared)
                    {
                        graph_.addDeclaredSymbol(graph_.operationSymbol(member));
                        if (trace_) trace_->step("rewrite", "declared_state_member_added",
                            {GraphEvolutionTrace::graphRef(graph_), GraphEvolutionTrace::ref(family.declaration)},
                            {GraphEvolutionTrace::graphRef(graph_), GraphEvolutionTrace::ref(member)});
                    }
                    ++stats_.opsCreated;
                    ++stats_.stateMembersCreated;
                    if (trace_) trace_->step("split", "state_member_declaration",
                        {GraphEvolutionTrace::ref(family.declaration)}, {GraphEvolutionTrace::ref(member)},
                        memberTraceGeometry(family, i));
                }

                ValueId dynamicReadView;
                bool mixed = false;
                for (const IndexedStatePort &port : family.indexedReads)
                {
                    if (port.dynamicIndex) {
                        if (!dynamicReadView) dynamicReadView = wholeReadView(family);
                        nodes_.touch(port.op);
                        // Prepending the base keeps original address boundary uses
                        // on the address and leaves the result and all its uses live.
                        graph_.insertOperand(port.op, 0, dynamicReadView);
                        graph_.setOpKind(port.op, ::wolvrix::lib::dialect::grh::op::sliceArray);
                        graph_.eraseAttr(port.op, "regSymbol");
                        if (trace_) trace_->step("rewrite", "dynamic_state_read_selected",
                            {GraphEvolutionTrace::ref(port.op)},
                            {GraphEvolutionTrace::ref(port.op), GraphEvolutionTrace::ref(dynamicReadView)});
                        ++stats_.stateReadsRewritten;
                        mixed = true;
                        continue;
                    }
                    if (port.prefixAxes != family.type.shape.size()) {
                        rewriteWholeRead(family, port.op, scalarType, port.element, port.count, port.prefixAxes);
                        continue;
                    }
                    nodes_.touch(port.op);
                    replaceOperationOperands(graph_, port.op, {});
                    graph_.setOpKind(port.op, ::wolvrix::lib::dialect::grh::op::registerReadPort);
                    graph_.setAttr(port.op, "regSymbol", family.memberNames[static_cast<std::size_t>(port.element)]);
                    registerPortsBySymbol_[family.memberNames[static_cast<std::size_t>(port.element)]].push_back(port.op);
                    const auto results = graph_.opResults(port.op);
                    const std::vector<SemanticId> oldOwners(graph_.opSemanticIds(port.op).begin(), graph_.opSemanticIds(port.op).end());
                    graph_.setOpSemanticIds(port.op, readMemberOwners(family, oldOwners, port.element, 0));
                    graph_.addOpSemanticIds(port.op, nodes_.elementIds(family.currentNodes, port.element));
                    if (results.size() == 1)
                    {
                        nodes_.anchor(results[0], family.currentNodes, port.element);
                        if (declarationSemantics.size() == 1)
                            nodes_.indexedRead(results[0], declarationSemantics.front(), port.element);
                        bindMemberRead(family, port.op, results[0], port.op, results[0], port.element, true);
                        for (const OperationId originalRead : family.wholeReads)
                        {
                            const auto originalResults = graph_.opResults(originalRead);
                            if (originalResults.size() == 1)
                                bindMemberRead(family, originalRead, originalResults[0], port.op,
                                               results[0], port.element);
                        }
                    }
                    ++stats_.stateReadsRewritten;
                    if (trace_) {
                        std::vector<GraphEvolutionTrace::Ref> refs{GraphEvolutionTrace::ref(port.op)};
                        for (const auto value : graph_.opResults(port.op)) refs.push_back(GraphEvolutionTrace::ref(value));
                        trace_->step("rewrite", "static_state_read_selected", refs, refs,
                                     memberTraceGeometry(family, port.element));
                        // Full current bindings are shared with this live endpoint.
                        for (const auto original : family.wholeReads)
                            trace_->step("rewrite", "state_current_projection_transferred",
                                {GraphEvolutionTrace::ref(original), GraphEvolutionTrace::ref(port.op)},
                                {GraphEvolutionTrace::ref(original), GraphEvolutionTrace::ref(port.op)},
                                memberTraceGeometry(family, port.element));
                    }
                }
                for (const OperationId op : family.wholeReads)
                {
                    rewriteWholeRead(family, op, scalarType);
                }
                for (const IndexedStatePort &port : family.indexedWrites)
                {
                    rewriteIndexedWrite(family, port);
                    mixed |= port.dynamicIndex.valid();
                }
                for (const OperationId op : family.wholeWrites)
                {
                    rewriteWholeWrite(family, op, scalarType);
                }
                if (family.declared)
                {
                    graph_.removeDeclaredSymbol(graph_.operationSymbol(family.declaration));
                    if (trace_) trace_->step("rewrite", "declared_state_array_removed",
                        {GraphEvolutionTrace::graphRef(graph_), GraphEvolutionTrace::ref(family.declaration)},
                        {GraphEvolutionTrace::graphRef(graph_)});
                }
                graph_.eraseOpUnchecked(family.declaration);
                ++stats_.stateArraysSplit;
                stats_.stateMixedArraysSplit += mixed;
            }

            ValueId wholeReadView(StateFamily &family)
            {
                // Dynamic reads share the same arrayCreate regardless of the
                // number of addresses. Static reads still access one scalar.
                for (const auto read : family.wholeReads) {
                    const auto value = graph_.opResults(read).front();
                    if (graph_.valueLogicalType(value) == family.type) return value;
                }
                const auto read = graph_.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::registerReadPort);
                const auto value = graph_.createTemporaryValue(family.type);
                graph_.addResult(read, value);
                graph_.setAttr(read, "regSymbol", family.symbol);
                graph_.setOpSemanticIds(read, family.currentNodes);
                graph_.copyOpSrcLoc(read, graph_, family.declaration);
                family.wholeReads.push_back(read);
                ++stats_.opsCreated;
                if (trace_) trace_->step("split", "dynamic_state_read_view",
                    {GraphEvolutionTrace::ref(family.declaration)},
                    {GraphEvolutionTrace::ref(family.declaration), GraphEvolutionTrace::ref(read),
                     GraphEvolutionTrace::ref(value)});
                return value;
            }

            void rewriteWholeRead(const StateFamily &family, OperationId op, const LogicalType &scalarType,
                                  int64_t first = 0, int64_t count = 0, std::size_t prefixAxes = 0)
            {
                const bool indexed = prefixAxes != 0;
                if (count == 0) count = family.elements;
                LogicalType aggregateType = family.type;
                aggregateType.width = static_cast<int32_t>(count * family.leafWidth);
                aggregateType.shape.erase(aggregateType.shape.begin(), aggregateType.shape.begin() + prefixAxes);
                nodes_.touch(op);
                const ValueId originalResult = graph_.opResults(op)[0];
                const auto source = graph_.getOperation(op);
                const std::vector<SemanticId> opSemantics(graph_.opSemanticIds(op).begin(), graph_.opSemanticIds(op).end());
                const std::vector<SemanticId> valueSemantics(
                    graph_.valueSemanticIds(originalResult).begin(), graph_.valueSemanticIds(originalResult).end());
                const auto valueLocation = graph_.valueSrcLoc(originalResult);
                std::vector<ValueId> members;
                members.reserve(static_cast<std::size_t>(count));
                for (int64_t offset = 0; offset < count; ++offset)
                {
                    const int64_t i = first + offset;
                    const ValueId value = graph_.createTemporaryValue(scalarType);
                    const OperationId read = graph_.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::registerReadPort);
                    graph_.addResult(read, value);
                    copyOperationMetadata(graph_, read, source, opSemantics);
                    graph_.setOpSemanticIds(read, readMemberOwners(family, opSemantics, i, offset));
                    graph_.setAttr(read, "regSymbol", family.memberNames[static_cast<std::size_t>(i)]);
                    registerPortsBySymbol_[family.memberNames[static_cast<std::size_t>(i)]].push_back(read);
                    graph_.setValueSemanticIds(value, readMemberOwners(family, valueSemantics, i, offset));
                    nodes_.anchor(value, family.currentNodes, i);
                    if (valueLocation)
                    {
                        graph_.setValueSrcLoc(value, *valueLocation);
                    }
                    bindMemberRead(family, op, originalResult, read, value, i, indexed);
                    members.push_back(value);
                    ++stats_.opsCreated;
                    if (trace_) trace_->step("split", "state_current_member_read",
                        {GraphEvolutionTrace::ref(op), GraphEvolutionTrace::ref(originalResult)},
                        {GraphEvolutionTrace::ref(op), GraphEvolutionTrace::ref(originalResult),
                         GraphEvolutionTrace::ref(read), GraphEvolutionTrace::ref(value)},
                        memberTraceGeometry(family, i));
                }

                std::vector<ValueId> level = std::move(members);
                for (std::size_t dimension = aggregateType.shape.size(); dimension-- > 1;)
                {
                    LogicalType rowType = scalarType;
                    rowType.shape.assign(aggregateType.shape.begin() + dimension, aggregateType.shape.end());
                    rowType.width = family.leafWidth;
                    for (const int64_t dim : rowType.shape)
                    {
                        rowType.width *= static_cast<int32_t>(dim);
                    }
                    const std::size_t dim = static_cast<std::size_t>(aggregateType.shape[dimension]);
                    std::vector<ValueId> rows;
                    rows.reserve(level.size() / dim);
                    for (std::size_t offset = 0; offset < level.size(); offset += dim)
                    {
                        const ValueId row = graph_.createTemporaryValue(rowType);
                        const OperationId create = graph_.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::arrayCreate);
                        for (std::size_t i = 0; i < dim; ++i)
                        {
                            graph_.addOperand(create, level[offset + i]);
                        }
                        graph_.addResult(create, row);
                        copyOperationMetadata(graph_, create, source, opSemantics);
                        graph_.eraseAttr(create, "regSymbol");
                        graph_.setValueSemanticIds(row, valueSemantics);
                        if (valueLocation)
                        {
                            graph_.setValueSrcLoc(row, *valueLocation);
                        }
                        rows.push_back(row);
                        if (trace_) trace_->step("split", "state_aggregate_reconstruction",
                            {GraphEvolutionTrace::ref(op)},
                            {GraphEvolutionTrace::ref(op), GraphEvolutionTrace::ref(create), GraphEvolutionTrace::ref(row)});
                        ++stats_.opsCreated;
                    }
                    level = std::move(rows);
                }

                if (graph_.valueLogicalType(originalResult) == aggregateType)
                {
                    replaceOperationOperands(graph_, op, level);
                    graph_.setOpKind(op, ::wolvrix::lib::dialect::grh::op::arrayCreate);
                }
                else
                {
                    const ValueId packed = graph_.createTemporaryValue(aggregateType);
                    const OperationId create = graph_.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::arrayCreate);
                    for (const ValueId member : level)
                    {
                        graph_.addOperand(create, member);
                    }
                    graph_.addResult(create, packed);
                    copyOperationMetadata(graph_, create, source, opSemantics);
                    graph_.eraseAttr(create, "regSymbol");
                    graph_.setValueSemanticIds(packed, valueSemantics);
                    if (valueLocation)
                    {
                        graph_.setValueSrcLoc(packed, *valueLocation);
                    }
                    replaceOperationOperands(graph_, op, std::span<const ValueId>(&packed, 1));
                    graph_.setOpKind(op, ::wolvrix::lib::dialect::grh::op::assign);
                    if (trace_) trace_->step("split", "state_packed_view_reconstruction",
                        {GraphEvolutionTrace::ref(op)},
                        {GraphEvolutionTrace::ref(op), GraphEvolutionTrace::ref(create), GraphEvolutionTrace::ref(packed)});
                    ++stats_.opsCreated;
                }
                graph_.eraseAttr(op, "regSymbol");
                requestWholeReadViews(originalResult);
                if (!indexed) ++stats_.stateWholeReadsRebuilt;
                ++stats_.stateReadsRewritten;
            }

            void requestWholeReadViews(ValueId root)
            {
                struct ReadView
                {
                    ValueId value;
                    bool scalarMember;
                };
                std::unordered_map<ValueId, uint8_t, ValueIdHash> visited{{root, 1}};
                std::vector<ReadView> pending{{root, false}};
                while (!pending.empty())
                {
                    const auto [value, scalarMember] = pending.back();
                    pending.pop_back();
                    for (const auto &user : graph_.valueUsers(value))
                    {
                        const OperationId op = user.operation;
                        const auto results = graph_.opResults(op);
                        if (results.size() != 1)
                        {
                            continue;
                        }
                        const ValueId result = results.front();
                        bool forward = false;
                        bool nextScalarMember = scalarMember;
                        switch (graph_.opKind(op))
                        {
                        case ::wolvrix::lib::dialect::grh::op::sliceStatic:
                            splitter_.requestStaticSlice(op);
                            forward = true;
                            break;
                        case ::wolvrix::lib::dialect::grh::op::sliceArray:
                            forward = user.operandIndex == 0;
                            nextScalarMember = graph_.valueShape(result).empty() && sliceGeometry(graph_, op).has_value();
                            break;
                        case ::wolvrix::lib::dialect::grh::op::concat:
                        case ::wolvrix::lib::dialect::grh::op::arrayCreate:
                            forward = true;
                            break;
                        case ::wolvrix::lib::dialect::grh::op::assign:
                            forward = graph_.opOperands(op).size() == 1 &&
                                graph_.valueWidth(result) == graph_.valueWidth(value);
                            break;
                        case ::wolvrix::lib::dialect::grh::op::mux:
                            // A static array read already exposes the scalar member. Keep
                            // slices of its downstream scalar computation for SplitNodes.
                            forward = !(scalarMember && graph_.valueShape(result).empty()) &&
                                user.operandIndex > 0 && graph_.opOperands(op).size() == 3 &&
                                graph_.valueWidth(result) == graph_.valueWidth(value);
                            break;
                        default:
                            break;
                        }
                        if (!forward)
                        {
                            continue;
                        }
                        const uint8_t visit = nextScalarMember ? 2 : 1;
                        auto &seen = visited[result];
                        if (!(seen & visit))
                        {
                            seen |= visit;
                            pending.push_back({result, nextScalarMember});
                        }
                    }
                }
            }

            ValueId memberWriteEnable(const IndexedStatePort &port, ValueId enable, int64_t element,
                                      std::span<const SemanticId> owners)
            {
                namespace op = ::wolvrix::lib::dialect::grh::op;
                const auto create = [&](OperationKind kind, const LogicalType &type, std::span<const ValueId> inputs) {
                    const auto operation = graph_.createTemporaryOperation(kind);
                    const auto result = graph_.createTemporaryValue(type);
                    graph_.replaceOperands(operation, inputs);
                    graph_.addResult(operation, result);
                    graph_.copyOpSrcLoc(operation, graph_, port.op);
                    nodes_.operation(operation, owners, element);
                    if (trace_) trace_->step("split", "dynamic_state_writer_decode",
                        {GraphEvolutionTrace::ref(port.op)}, {GraphEvolutionTrace::ref(port.op),
                         GraphEvolutionTrace::ref(operation), GraphEvolutionTrace::ref(result)});
                    ++stats_.opsCreated;
                    return result;
                };
                const auto addressType = graph_.valueLogicalType(port.dynamicIndex);
                const auto coordinate = create(op::constant, addressType, {});
                graph_.setAttr(graph_.valueDef(coordinate), "constValue",
                               std::to_string(addressType.width) + "'d" + std::to_string(element));
                auto bit = graph_.valueLogicalType(enable);
                bit.isSigned = false;
                if (addressType.domain == core::LogicDomain::FourState) bit.domain = addressType.domain;
                const auto matched = create(op::eq, bit, std::array{port.dynamicIndex, coordinate});
                return create(op::bitAnd, bit, std::array{enable, matched});
            }

            void transferDynamicWriteUses(std::span<const core::SemanticBoundaryUse> uses, OperationId writer,
                                         ValueId guarded, std::span<const SemanticId> owners, int64_t element)
            {
                for (auto use : uses) {
                    // prepareMany already projected the group's state_update relation.
                    if (use.operandIndex == std::numeric_limits<uint32_t>::max()) continue;
                    if (std::ranges::find(owners, use.target) != owners.end())
                        use.target = nodes_.elementIds(std::span<const SemanticId>(&use.target, 1), element).front();
                    if (use.operandIndex < 2) {
                        const auto guard = graph_.valueDef(guarded);
                        use.user = use.operandIndex == 0 ? guard : graph_.valueDef(graph_.opOperands(guard)[1]);
                        use.operandIndex = 0;
                    } else {
                        use.user = writer;
                        --use.operandIndex;
                    }
                    use.value = graph_.opOperands(use.user)[use.operandIndex];
                    graph_.addSemanticBoundaryUse(std::move(use));
                }
            }

            void rewriteIndexedWrite(const StateFamily &family, const IndexedStatePort &port)
            {
                nodes_.touch(port.op);
                const auto source = graph_.getOperation(port.op);
                const auto indexCount = ::wolvrix::lib::dialect::grh::arrayPortIndexCount(source);
                const auto eventStart = ::wolvrix::lib::dialect::grh::firstEventOperandIndex(source);
                if (!indexCount || !eventStart)
                {
                    throw std::invalid_argument("validated array write lost its operand geometry");
                }
                const bool masked = source.kind() == ::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort;
                const std::vector<SemanticId> ownerIds(graph_.opSemanticIds(port.op).begin(), graph_.opSemanticIds(port.op).end());
                const auto targetKind = masked ? ::wolvrix::lib::dialect::grh::op::registerWriteMaskPort
                                               : ::wolvrix::lib::dialect::grh::op::registerWritePort;
                const std::size_t dataIndex = 1 + *indexCount;
                const auto dataBase = source.operands()[dataIndex];
                const auto scalarType = memberType(family);
                auto maskType = scalarType;
                if (masked) {
                    maskType = graph_.valueLogicalType(source.operands()[dataIndex + 1]);
                    maskType.width = family.leafWidth;
                    maskType.shape.clear();
                }
                const auto boundaryUses = port.dynamicIndex ? graph_.semanticBoundaryUsesForOperation(port.op) :
                    std::vector<core::SemanticBoundaryUse>{};
                const auto count = port.dynamicIndex ? family.elements : port.count;
                for (int64_t offset = 0; offset < count; ++offset) {
                    const int64_t element = port.element + offset;
                    // A narrow unsigned address cannot name the remaining rows.
                    if (port.dynamicIndex && std::bit_width(static_cast<uint64_t>(element)) >
                        static_cast<unsigned>(graph_.valueWidth(port.dynamicIndex))) break;
                    splitter_.setSemanticProjection(ownerIds, element);
                    const auto data = port.prefixAxes == family.type.shape.size() ? dataBase :
                        splitter_.selectStateValue(dataBase, offset * family.leafWidth, scalarType, port.op);
                    const auto guarded = port.dynamicIndex ?
                        memberWriteEnable(port, source.operands()[0], element, ownerIds) : ValueId{};
                    std::vector<ValueId> operands{guarded ? guarded : source.operands()[0], data};
                    if (masked) {
                        const auto maskBase = source.operands()[dataIndex + 1];
                        operands.push_back(port.prefixAxes == family.type.shape.size() ? maskBase :
                            splitter_.selectStateValue(maskBase, offset * family.leafWidth, maskType, port.op));
                    }
                    splitter_.clearSemanticProjection();
                    operands.insert(operands.end(), source.operands().begin() + *eventStart, source.operands().end());
                    const auto target = offset == 0 ? port.op : graph_.createTemporaryOperation(targetKind);
                    if (offset != 0) {
                        copyOperationMetadata(graph_, target, source, ownerIds);
                        ++stats_.opsCreated;
                    }
                    replaceOperationOperands(graph_, target, operands);
                    graph_.setOpKind(target, targetKind);
                    for (const auto key : {"firrtl.clockOperand", "firrtl.asyncResetOperand"})
                        if (const auto attribute = source.attr(key))
                            graph_.setAttr(target, key, std::get<int64_t>(*attribute) - static_cast<int64_t>(*indexCount));
                    const auto &name = family.memberNames[static_cast<std::size_t>(element)];
                    graph_.setAttr(target, "regSymbol", name);
                    registerPortsBySymbol_[name].push_back(target);
                    bindMemberWriter(family, port.op, target, data, element, true);
                    nodes_.operation(target, ownerIds, element);
                    if (guarded) transferDynamicWriteUses(boundaryUses, target, guarded, ownerIds, element);
                    // A FIRRTL write Node owns its write operations. A data
                    // operand can also feed named combinational consumers.
                    if (!port.dynamicIndex) nodes_.anchor(data, ownerIds, element);
                    if (trace_) trace_->step("rewrite", guarded ? "dynamic_state_write_guarded" : "static_state_write_selected",
                        {GraphEvolutionTrace::ref(port.op), GraphEvolutionTrace::ref(family.declaration),
                         GraphEvolutionTrace::ref(dataBase)},
                        {GraphEvolutionTrace::ref(target), GraphEvolutionTrace::ref(data)},
                        memberTraceGeometry(family, element));
                }
                ++stats_.stateWritesRewritten;
            }

            void rewriteWholeWrite(const StateFamily &family, OperationId op, const LogicalType &scalarType)
            {
                nodes_.touch(op);
                const auto source = graph_.getOperation(op);
                const auto eventStart = ::wolvrix::lib::dialect::grh::firstEventOperandIndex(source);
                if (!eventStart)
                {
                    throw std::invalid_argument("validated whole write lost its operand geometry");
                }
                const std::vector<SemanticId> semantics(graph_.opSemanticIds(op).begin(), graph_.opSemanticIds(op).end());
                const bool fill = source.kind() == ::wolvrix::lib::dialect::grh::op::registerFillPort;
                const bool masked = source.kind() == ::wolvrix::lib::dialect::grh::op::registerWriteMaskPort;
                const OperationKind targetKind = masked ? ::wolvrix::lib::dialect::grh::op::registerWriteMaskPort
                                                        : ::wolvrix::lib::dialect::grh::op::registerWritePort;
                const ValueId dataBase = source.operands()[1];
                LogicalType maskType = scalarType;
                if (masked)
                {
                    maskType = graph_.valueLogicalType(source.operands()[2]);
                    maskType.width = family.leafWidth;
                    maskType.shape.clear();
                }
                for (int64_t i = 0; i < family.elements; ++i)
                {
                    splitter_.setSemanticProjection(semantics, i);
                    const ValueId data = fill ? dataBase : splitter_.selectStateValue(
                        dataBase, i * family.leafWidth, scalarType, op);
                    std::vector<ValueId> operands{source.operands()[0], data};
                    if (masked)
                    {
                        const ValueId mask = splitter_.selectStateValue(
                            source.operands()[2], i * family.leafWidth, maskType, op);
                        operands.push_back(mask);
                    }
                    splitter_.clearSemanticProjection();
                    operands.insert(operands.end(), source.operands().begin() + *eventStart, source.operands().end());
                    OperationId target = op;
                    if (i != 0)
                    {
                        target = graph_.createTemporaryOperation(targetKind);
                        copyOperationMetadata(graph_, target, source, semantics);
                        ++stats_.opsCreated;
                    }
                    replaceOperationOperands(graph_, target, operands);
                    graph_.setOpKind(target, targetKind);
                    graph_.setAttr(target, "regSymbol", family.memberNames[static_cast<std::size_t>(i)]);
                    registerPortsBySymbol_[family.memberNames[static_cast<std::size_t>(i)]].push_back(target);
                    bindMemberWriter(family, op, target, data, i);
                    nodes_.operation(target, semantics, i);
                    nodes_.anchor(data, semantics, i);
                    if (trace_) trace_->step("split", "whole_state_writer_projected",
                        {GraphEvolutionTrace::ref(op), GraphEvolutionTrace::ref(dataBase)},
                        {GraphEvolutionTrace::ref(target), GraphEvolutionTrace::ref(data)},
                        memberTraceGeometry(family, i));
                }
                ++stats_.stateWholeWritesSplit;
                ++stats_.stateWritesRewritten;
            }

            Graph &graph_;
            GraphSplitter &splitter_;
            SplitStaticArrayPass::Stats &stats_;
            bool keepDeclared_ = false;
            bool splitMixed_ = false;
            GraphEvolutionTrace *trace_ = nullptr;
            SemanticArrayNodes &nodes_;
            bool changed_ = false;
            std::vector<StateFamily> families_;
            std::unordered_map<ValueId, std::vector<SemanticBinding>, ValueIdHash> readBindings_;
            std::unordered_map<OperationId, std::vector<SemanticBinding>,
                               wolvrix::lib::core::OperationIdHash> writerBindings_;
            std::unordered_map<OperationId, std::size_t, wolvrix::lib::core::OperationIdHash> familyByDeclaration_;
            std::unordered_map<std::string, std::vector<OperationId>> registerPortsBySymbol_;
        };
    } // namespace

    SplitStaticArrayPass::SplitStaticArrayPass()
        : SplitStaticArrayPass(SplitStaticArrayOptions{})
    {
    }

    SplitStaticArrayPass::SplitStaticArrayPass(SplitStaticArrayOptions options)
        : core::Pass("split-static-array", "split-static-array",
               "Scalarize statically indexed combinational and state arrays", detail::validateRtlInput, false), options_(std::move(options))
    {
    }

    core::PassResult SplitStaticArrayPass::run()
    {
        stats_ = {};
        core::PassResult result;
        const auto selectedGraphs = graphs();
        stats_.graphs = selectedGraphs.size();
        for (Graph *graph : selectedGraphs)
        {
            try
            {
                std::unique_ptr<GraphEvolutionTrace> trace;
                if (!options_.traceNodeEvolution.empty()) {
                    auto path = options_.traceNodeEvolution;
                    const auto marker = path.find("{graph}");
                    if (marker != std::string::npos) {
                        std::string name = graph->symbol();
                        for (auto& c : name) if (c == '/' || c == '\\') c = '_';
                        path.replace(marker, 7, name);
                    } else if (selectedGraphs.size() != 1) {
                        throw std::invalid_argument("multi-graph evolution trace requires {graph} in path");
                    }
                    trace = std::make_unique<GraphEvolutionTrace>(*graph, path, id(),
                        options_.traceInputSha256, options_.traceSourceEndpoints);
                    result.artifacts.push_back(path);
                }
                std::unique_ptr<SemanticNodeEvolution> nodeTrace;
                if (!options_.traceSemanticNodes.empty() || graph->semanticExchangeObserver()) {
                    auto path = options_.traceSemanticNodes;
                    const auto marker = path.find("{graph}");
                    if (marker != std::string::npos) {
                        std::string name = graph->symbol();
                        for (auto &c : name) if (c == '/' || c == '\\') c = '_';
                        path.replace(marker, 7, name);
                    } else if (!path.empty() && selectedGraphs.size() != 1) {
                        throw std::invalid_argument("multi-graph semantic Node trace requires {graph} in path");
                    }
                    nodeTrace = std::make_unique<SemanticNodeEvolution>(*graph, path, id(), options_.traceInputSha256, true);
                    if (!path.empty()) result.artifacts.push_back(path);
                }
                const auto originalNodeCapacity = graph->semanticTree() ? graph->semanticTree()->nodeCapacity() : 0;
                SemanticArrayNodes nodes(*graph, nodeTrace.get());
                GraphSplitter splitter(*graph, stats_, nodes, keepDeclaredSymbols(), trace.get());
                // Decide named combinational dependencies before state families
                // consume their whole-array values; state-dependent candidates
                // are retried after state memberization.
                // Legacy Node evidence keeps its phase transactions. Public
                // connections are committed after all physical reads and
                // obsolete packed views have been rewritten.
                nodes.begin("array_split");
                bool changed = splitter.splitSemanticArrays();
                nodes.commit();
                StateSplitter stateSplitter(*graph, splitter, stats_, keepDeclaredSymbols(),
                                           options_.splitMixedStateArrays, nodes, trace.get());
                writeSplitProgress("state-array-split:start");
                nodes.begin("state_array_split");
                changed = stateSplitter.run() || changed;
                nodes.commit();
                writeSplitProgress("state-array-split:done");
                writeSplitProgress("static-array-reads:start");
                nodes.begin("static_array_reads_rewritten");
                changed = splitter.run() || changed;
                nodes.commit();
                writeSplitProgress("static-array-reads:done");
                nodes.begin("member_array_split");
                const bool nodesChanged = splitter.splitSemanticArrays();
                changed = nodesChanged || changed;
                nodes.commit();
                // Member materialization may add fallback views; process them
                // using the same ordinary static-selection machinery.
                if (nodesChanged) {
                    writeSplitProgress("member-views-rewritten:start");
                    nodes.begin("member_views_rewritten");
                    changed = splitter.run() || changed;
                    nodes.commit();
                    writeSplitProgress("member-views-rewritten:done");
                }
                writeSplitProgress("obsolete-packed-views-removed:start");
                nodes.begin("obsolete_packed_views_removed");
                splitter.preserveIndexedAssignments();
                changed = nodes.cleanupScaffolds(true) || changed;
                if (graph->semanticTree())
                    changed = nodes.finishIndexedReads(keepDeclaredSymbols()) || changed;
                if (!keepDeclaredSymbols() && graph->semanticTree() && graph->semanticTree()->namesFlattened() &&
                    graph->metadata("firrtl.nodeAnnotations") == wolvrix::lib::core::AttributeValue(true))
                    changed = nodes.forwardPackedScalarAliases() || changed;
                nodes.commit();
                writeSplitProgress("obsolete-packed-views-removed:done");
                if (!keepDeclaredSymbols() && graph->semanticTree() && graph->semanticTree()->namesFlattened() &&
                    graph->metadata("firrtl.nodeAnnotations") == wolvrix::lib::core::AttributeValue(true)) {
                    changed = normalizeConcatAnchors(*graph) || changed;
                    detail::recordCommonExprSourceOrder(*graph, originalNodeCapacity);
                    changed = true;
                }
                writeSplitProgress("split-static-array:rewrites-done");
                if (trace) trace->finish();
                if (nodeTrace) {
                    if (graph->semanticExchangeObserver()) writeSplitProgress("public-pass-commit:start");
                    nodeTrace->finish();
                    if (graph->semanticExchangeObserver()) writeSplitProgress("public-pass-commit:done");
                }
                stats_.semanticNodesReplaced += nodes.replacementCount();
                stats_.semanticMembersCreated += nodes.memberCount();
                stats_.semanticResidualNodes += nodes.residualCount();
                writeSplitProgress("split-static-array:done; replaced=" + std::to_string(nodes.replacementCount()) +
                                   "; members=" + std::to_string(nodes.memberCount()));
                if (changed)
                {
                    ++stats_.changedGraphs;
                    result.changed = true;
                }
            }
            catch (const std::exception &exception)
            {
                error(*graph, exception.what());
                result.failed = true;
                return result;
            }
        }
        if (options_.splitMixedStateArrays)
            logInfo("stateMixedSplit=" + std::to_string(stats_.stateMixedArraysSplit));
        logDebug("graphs=" + std::to_string(stats_.graphs) +
                 ", changedGraphs=" + std::to_string(stats_.changedGraphs) +
                 ", slices=" + std::to_string(stats_.slicesVisited) +
                 ", rewritten=" + std::to_string(stats_.slicesRewritten) +
                 ", staticSlices=" + std::to_string(stats_.staticSlicesVisited) +
                 ", staticRewritten=" + std::to_string(stats_.staticSlicesRewritten) +
                 ", stateArrays=" + std::to_string(stats_.stateArraysVisited) +
                 ", stateSplit=" + std::to_string(stats_.stateArraysSplit) +
                 ", stateMixedSplit=" + std::to_string(stats_.stateMixedArraysSplit) +
                 ", stateMembers=" + std::to_string(stats_.stateMembersCreated) +
                 ", semanticReplaced=" + std::to_string(stats_.semanticNodesReplaced) +
                 ", semanticMembers=" + std::to_string(stats_.semanticMembersCreated) +
                 ", semanticResidual=" + std::to_string(stats_.semanticResidualNodes) +
                 ", semanticDynamicKept=" + std::to_string(stats_.semanticArrayDynamicSkipped) +
                 ", semanticBoundaryKept=" + std::to_string(stats_.semanticArrayBoundarySkipped) +
                 ", semanticUnsupportedKept=" + std::to_string(stats_.semanticArrayUnsupportedSkipped) +
                 ", semanticCollisionKept=" + std::to_string(stats_.semanticArrayNameCollisionSkipped) +
                 ", created=" + std::to_string(stats_.opsCreated));
        return result;
    }

} // namespace wolvrix::lib::transform
