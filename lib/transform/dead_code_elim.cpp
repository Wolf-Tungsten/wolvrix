#include "transform/dead_code_elim.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "input_validation.hpp"
#include "dirty_worklist.hpp"
#include "transform/node_evolution.hpp"

#include "dialect/grh/comb_array_update.hpp"
#include "core/wolvrix.hpp"
#include "core/op_definition.hpp"
#include "ingest/node_attributes.hpp"
#include "constant_index.hpp"
#include "state_payload_ownership.hpp"
#include "write_coverage.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <exception>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace wolvrix::lib::transform
{

    namespace
    {
        using wolvrix::lib::core::OperationId;
        using wolvrix::lib::core::OperationIdHash;
        using wolvrix::lib::core::OperationKind;
        using wolvrix::lib::core::ValueId;
        using wolvrix::lib::core::ValueIdHash;

        struct IncomingPortUseKey
        {
            uint32_t value = 0;
            uint32_t operation = 0;
            uint32_t operand = 0;
            bool operator==(const IncomingPortUseKey &) const = default;
        };

        struct IncomingPortUseHash
        {
            std::size_t operator()(const IncomingPortUseKey &key) const noexcept
            {
                std::size_t hash = key.value;
                hash ^= static_cast<std::size_t>(key.operation) + 0x9e3779b9u + (hash << 6) + (hash >> 2);
                hash ^= static_cast<std::size_t>(key.operand) + 0x9e3779b9u + (hash << 6) + (hash >> 2);
                return hash;
            }
        };

        // A liveness region is a set of half-open flat bit intervals.  The
        // DCE root mask still records why an item is live; the region records
        // which part of a value is needed.  Keeping this separate from the
        // root mask lets aggregate/array values shed operands that are only
        // present in an overwritten slice.
        struct LiveRegion
        {
            using Range = std::pair<int64_t, int64_t>;

            LiveRegion() = default;
            LiveRegion(const LiveRegion &other) : first_(other.first_)
            {
                if (other.ranges_) ranges_ = std::make_unique<std::vector<Range>>(*other.ranges_);
            }
            LiveRegion(LiveRegion &&) noexcept = default;
            LiveRegion &operator=(LiveRegion &&) noexcept = default;

            static LiveRegion allBits()
            {
                LiveRegion result;
                result.first_ = {1, 0};
                return result;
            }

            bool all() const noexcept { return first_.first > first_.second; }
            bool empty() const noexcept { return first_.first == first_.second; }

            std::span<const Range> ranges() const noexcept
            {
                if (ranges_) return *ranges_;
                if (first_.first < first_.second) return {&first_, 1};
                return {};
            }

            // Used by ordered range mappings and by the general merge below.
            void append(int64_t begin, int64_t end)
            {
                if (begin >= end) return;
                if (empty()) {
                    first_ = {begin, end};
                } else if (ranges_) {
                    if (begin <= ranges_->back().second)
                        ranges_->back().second = std::max(ranges_->back().second, end);
                    else
                        ranges_->emplace_back(begin, end);
                } else if (begin <= first_.second) {
                    first_.second = std::max(first_.second, end);
                } else {
                    ranges_ = std::make_unique<std::vector<Range>>();
                    ranges_->reserve(2);
                    ranges_->push_back(first_);
                    ranges_->emplace_back(begin, end);
                }
            }

            bool merge(const LiveRegion &other)
            {
                if (all() || other.empty()) return false;
                if (other.all()) {
                    *this = allBits();
                    return true;
                }
                if (!ranges_ && !other.ranges_) {
                    if (empty()) {
                        first_ = other.first_;
                    } else if (first_.first <= other.first_.second && other.first_.first <= first_.second) {
                        const Range merged{std::min(first_.first, other.first_.first),
                                           std::max(first_.second, other.first_.second)};
                        if (merged == first_) return false;
                        first_ = merged;
                    } else {
                        const auto [begin, end] = std::minmax(first_, other.first_);
                        ranges_ = std::make_unique<std::vector<Range>>(std::initializer_list<Range>{begin, end});
                    }
                    return true;
                }
                auto left = ranges();
                auto right = other.ranges();
                LiveRegion merged;
                while (!left.empty() && !right.empty()) {
                    auto &next = left.front() < right.front() ? left : right;
                    merged.append(next.front().first, next.front().second);
                    next = next.subspan(1);
                }
                for (const auto [begin, end] : left) merged.append(begin, end);
                for (const auto [begin, end] : right) merged.append(begin, end);
                if (std::ranges::equal(ranges(), merged.ranges())) return false;
                *this = std::move(merged);
                return true;
            }

            static LiveRegion interval(int64_t begin, int64_t end)
            {
                LiveRegion result;
                if (begin < end) result.first_ = {begin, end};
                return result;
            }

        private:
            // Equal endpoints denote empty demand, reversed endpoints denote all bits.
            // Disjoint intervals are uncommon and spill out of line.
            Range first_{};
            std::unique_ptr<std::vector<Range>> ranges_;
        };

        struct StorageInfo
        {
            OperationId declOp = OperationId::invalid();
            std::vector<OperationId> writePorts;
            bool live = false;
            bool declaredRoot = false;
            uint32_t rootMask = 0;
            LiveRegion region;
        };

        enum RootMaskBit : uint32_t
        {
            kRootPort = 1u << 0,
            kRootDeclaredValue = 1u << 1,
            kRootDeclaredStorage = 1u << 2,
            kRootInstance = 1u << 3,
            kRootBlackbox = 1u << 4,
            kRootSystemFunction = 1u << 5,
            kRootSystemTask = 1u << 6,
            kRootDpicImport = 1u << 7,
            kRootDpicCall = 1u << 8,
            kRootXmrWrite = 1u << 9,
        };

        struct RootMaskDesc
        {
            uint32_t bit = 0;
            const char *name = "";
        };

        constexpr std::array<RootMaskDesc, 10> kRootMaskTable = {{{kRootPort, "port"},
                                                                   {kRootDeclaredValue, "declared_value"},
                                                                   {kRootDeclaredStorage, "declared_storage"},
                                                                   {kRootInstance, "instance"},
                                                                   {kRootBlackbox, "blackbox"},
                                                                   {kRootSystemFunction, "system_function"},
                                                                   {kRootSystemTask, "system_task"},
                                                                   {kRootDpicImport, "dpic_import"},
                                                                   {kRootDpicCall, "dpic_call"},
                                                                   {kRootXmrWrite, "xmr_write"}}};

        bool isObservableBoundaryOp(OperationKind kind)
        {
            switch (kind)
            {
            case ::wolvrix::lib::dialect::grh::op::instance:
            case ::wolvrix::lib::dialect::grh::op::blackbox:
            case ::wolvrix::lib::dialect::grh::op::systemFunction:
            case ::wolvrix::lib::dialect::grh::op::systemTask:
            case ::wolvrix::lib::dialect::grh::op::dpicImport:
            case ::wolvrix::lib::dialect::grh::op::dpicCall:
            case ::wolvrix::lib::dialect::grh::op::xmrWrite:
                return true;
            default:
                return false;
            }
        }

        uint32_t rootMaskForObservableBoundaryOp(OperationKind kind)
        {
            switch (kind)
            {
            case ::wolvrix::lib::dialect::grh::op::instance:
                return kRootInstance;
            case ::wolvrix::lib::dialect::grh::op::blackbox:
                return kRootBlackbox;
            case ::wolvrix::lib::dialect::grh::op::systemFunction:
                return kRootSystemFunction;
            case ::wolvrix::lib::dialect::grh::op::systemTask:
                return kRootSystemTask;
            case ::wolvrix::lib::dialect::grh::op::dpicImport:
                return kRootDpicImport;
            case ::wolvrix::lib::dialect::grh::op::dpicCall:
                return kRootDpicCall;
            case ::wolvrix::lib::dialect::grh::op::xmrWrite:
                return kRootXmrWrite;
            default:
                return 0;
            }
        }

        bool isDisabledFirrtlAssertion(const core::Graph &graph, OperationId operation,
                                       OperationKind kind, std::span<const ValueId> operands,
                                       std::span<const ValueId> results, bool enabled)
        {
            if (!enabled || kind != ::wolvrix::lib::dialect::grh::op::systemTask || operands.empty() || !results.empty())
                return false;
            const auto effectKind = graph.opAttrRange(operation).find("firrtl.effectKind");
            const auto effectName = effectKind ? effectKind->value().get<std::string>() : std::nullopt;
            if (!effectName || *effectName != "assert") return false;
            const auto statementKind = graph.opAttrRange(operation).find("firrtl.statementKind");
            const auto statementName = statementKind ? statementKind->value().get<std::string>() : std::nullopt;
            if (!statementName || *statementName != "assert") return false;
            const auto enable = operands.front();
            if (!enable.valid() || graph.valueType(enable) != core::ValueType::Logic ||
                graph.valueWidth(enable) != 1 || graph.valueSigned(enable) ||
                !graph.valueShape(enable).empty())
                return false;
            return detail::constantIndex(graph, enable) == 0;
        }

        bool isStateDeclOp(OperationKind kind)
        {
            switch (kind)
            {
            case ::wolvrix::lib::dialect::grh::op::registerDecl:
            case ::wolvrix::lib::dialect::grh::op::latch:
                return true;
            default:
                return false;
            }
        }

        bool isStateReadOp(OperationKind kind)
        {
            switch (kind)
            {
            case ::wolvrix::lib::dialect::grh::op::registerReadPort:
            case ::wolvrix::lib::dialect::grh::op::registerReadArrayPort:
            case ::wolvrix::lib::dialect::grh::op::latchReadPort:
                return true;
            default:
                return false;
            }
        }

        bool isStateWriteOp(OperationKind kind)
        {
            switch (kind)
            {
            case ::wolvrix::lib::dialect::grh::op::registerWritePort:
            case ::wolvrix::lib::dialect::grh::op::registerWriteMaskPort:
            case ::wolvrix::lib::dialect::grh::op::registerWriteArrayPort:
            case ::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort:
            case ::wolvrix::lib::dialect::grh::op::registerFillPort:
            case ::wolvrix::lib::dialect::grh::op::latchWritePort:
                return true;
            default:
                return false;
            }
        }

        StorageInfo &ensureStorage(std::unordered_map<std::string, StorageInfo> &map, const std::string &sym)
        {
            auto [it, inserted] = map.try_emplace(sym);
            (void)inserted;
            return it->second;
        }

        std::unordered_map<std::string, StorageInfo> *storageMapForKind(
            OperationKind kind,
            std::unordered_map<std::string, StorageInfo> &regInfos,
            std::unordered_map<std::string, StorageInfo> &latchInfos)
        {
            switch (kind)
            {
            case ::wolvrix::lib::dialect::grh::op::registerDecl:
            case ::wolvrix::lib::dialect::grh::op::registerReadPort:
            case ::wolvrix::lib::dialect::grh::op::registerReadArrayPort:
            case ::wolvrix::lib::dialect::grh::op::registerWritePort:
            case ::wolvrix::lib::dialect::grh::op::registerWriteMaskPort:
            case ::wolvrix::lib::dialect::grh::op::registerWriteArrayPort:
            case ::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort:
            case ::wolvrix::lib::dialect::grh::op::registerFillPort:
                return &regInfos;
            case ::wolvrix::lib::dialect::grh::op::latch:
            case ::wolvrix::lib::dialect::grh::op::latchReadPort:
            case ::wolvrix::lib::dialect::grh::op::latchWritePort:
                return &latchInfos;
            default:
                return nullptr;
            }
        }

        // Screening/storage propagation only needs the operation kind and one
        // symbol attribute.  Borrow those fields directly from the graph so
        // the hot liveness walk does not allocate an Operation snapshot.
        std::optional<std::string> getStorageSymbol(const wolvrix::lib::core::Graph &graph,
                                                     OperationId opId)
        {
            const OperationKind kind = graph.opKind(opId);
            switch (kind)
            {
            case ::wolvrix::lib::dialect::grh::op::registerDecl:
            case ::wolvrix::lib::dialect::grh::op::latch: {
                const auto symbol = graph.operationSymbol(opId);
                const auto text = graph.symbolText(symbol);
                if (!text.empty())
                {
                    return std::string(text);
                }
                return std::nullopt;
            }
            case ::wolvrix::lib::dialect::grh::op::registerReadPort:
            case ::wolvrix::lib::dialect::grh::op::registerReadArrayPort:
            case ::wolvrix::lib::dialect::grh::op::registerWritePort:
            case ::wolvrix::lib::dialect::grh::op::registerWriteMaskPort:
            case ::wolvrix::lib::dialect::grh::op::registerWriteArrayPort:
            case ::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort:
            case ::wolvrix::lib::dialect::grh::op::registerFillPort:
            case ::wolvrix::lib::dialect::grh::op::latchReadPort:
            case ::wolvrix::lib::dialect::grh::op::latchWritePort: {
                const std::string_view key =
                    (kind == ::wolvrix::lib::dialect::grh::op::latchReadPort || kind == ::wolvrix::lib::dialect::grh::op::latchWritePort)
                        ? "latchSymbol" : "regSymbol";
                for (const auto &attribute : graph.opAttrRange(opId))
                {
                    if (attribute.key() != key)
                    {
                        continue;
                    }
                    if (const auto text = attribute.value().get<std::string>())
                    {
                        return std::string(*text);
                    }
                    return std::nullopt;
                }
                return std::nullopt;
            }
            default:
                return std::nullopt;
            }
        }

        LiveRegion clampRegion(const LiveRegion &region, int64_t width)
        {
            if (width <= 0) return {};
            if (region.all()) return LiveRegion::allBits();
            LiveRegion result;
            for (const auto [begin, end] : region.ranges())
                result.append(std::max<int64_t>(0, begin), std::min(width, end));
            const auto ranges = result.ranges();
            if (ranges.size() == 1 && ranges.front() == LiveRegion::Range{0, width})
                return LiveRegion::allBits();
            return result;
        }

        LiveRegion mapSliceRegion(const LiveRegion &resultRegion, int64_t offset, int64_t width)
        {
            if (resultRegion.all()) return LiveRegion::interval(offset, offset + width);
            LiveRegion result;
            for (const auto [begin, end] : resultRegion.ranges()) {
                const auto lo = std::max<int64_t>(0, begin);
                const auto hi = std::min(width, end);
                if (lo < hi) result.append(offset + lo, offset + hi);
            }
            return result;
        }

        LiveRegion mapPackedOperandRegion(const LiveRegion &resultRegion,
                                          int64_t offset, int64_t width)
        {
            // The operand occupies [offset, offset + width) in the packed
            // result. Intersect demand there, then subtract its low-bit offset
            // to recover operand-local coordinates. Concat computes offsets
            // in reverse operand order; ArrayCreate computes them forwards.
            if (resultRegion.all()) return LiveRegion::allBits();
            LiveRegion result;
            for (const auto [begin, end] : resultRegion.ranges()) {
                const auto lo = std::max<int64_t>(begin, offset);
                const auto hi = std::min<int64_t>(end, offset + width);
                if (lo < hi) result.append(lo - offset, hi - offset);
            }
            return result;
        }

        LiveRegion mapArraySliceRegion(const LiveRegion &resultRegion,
                                       std::span<const ValueId> operands,
                                       const wolvrix::lib::core::Graph &graph,
                                       int64_t resultWidth)
        {
            if (operands.size() < 2) return {};
            const auto base = operands[0];
            const auto shape = graph.valueShape(base);
            if (shape.empty()) return LiveRegion::allBits();
            const auto indexCount = operands.size() - 1;
            if (indexCount > shape.size()) return LiveRegion::allBits();
            int64_t elementCount = 1;
            int64_t linearIndex = 0;
            for (std::size_t i = 0; i < indexCount; ++i) {
                if (shape[i] <= 0 || elementCount > std::numeric_limits<int64_t>::max() / shape[i])
                    return LiveRegion::allBits();
                const auto index = detail::constantIndex(graph, operands[i + 1]);
                if (!index || *index >= static_cast<uint64_t>(shape[i])) return LiveRegion::allBits();
                linearIndex = linearIndex * shape[i] + static_cast<int64_t>(*index);
                elementCount *= shape[i];
            }
            if (elementCount <= 0 || graph.valueWidth(base) % elementCount != 0)
                return LiveRegion::allBits();
            const auto elementWidth = graph.valueWidth(base) / elementCount;
            return mapSliceRegion(resultRegion, linearIndex * elementWidth,
                                  resultWidth);
        }

        struct CombArrayUpdateGroupDemand
        {
            ValueId enable;
            std::vector<ValueId> indices;
            uint64_t singletonZeroIndices = 0;
            ValueId data;
            std::size_t operandOffset = 0;
            // -1 includes four-state X/Z: it must retain the previous value.
            int enableValue = -1;
            bool noEffect = false;
            bool outOfBounds = false;
            bool staticTarget = false;
            int64_t offset = 0;
            int64_t width = 0;
        };

        struct CombArrayUpdateDemand
        {
            ValueId base;
            int64_t width = 0;
            std::size_t firstGroup = 0;
            std::size_t baseOperand = 0;
            std::vector<CombArrayUpdateGroupDemand> groups;
        };

        CombArrayUpdateDemand arrayUpdateDemand(const wolvrix::lib::core::Graph &graph,
                                             OperationId operation)
        {
            const ::wolvrix::lib::dialect::grh::CombArrayUpdateView updates(graph, operation);
            CombArrayUpdateDemand demand;
            demand.base = updates.base();
            demand.width = graph.valueWidth(demand.base);
            const auto shape = graph.valueShape(demand.base);
            demand.groups.reserve(updates.size());
            std::size_t operandOffset = 1;
            for (const auto entry : updates)
            {
                CombArrayUpdateGroupDemand group;
                group.enable = entry.enable;
                group.indices.assign(entry.indices.begin(), entry.indices.end());
                group.data = entry.data;
                group.operandOffset = operandOffset;
                operandOffset += entry.indices.size() + 2;
                if (const auto enable = detail::constantIndex(graph, entry.enable))
                    group.enableValue = *enable == 0 ? 0 : 1;
                group.noEffect = group.enableValue == 0;
                group.staticTarget = entry.indices.size() <= shape.size();
                int64_t linear = 0;
                int64_t prefixElements = 1;
                for (std::size_t axis = 0; axis < entry.indices.size(); ++axis)
                {
                    if (axis >= shape.size() || shape[axis] <= 0 ||
                        prefixElements > std::numeric_limits<int64_t>::max() / shape[axis])
                    {
                        group.staticTarget = false;
                        continue;
                    }
                    prefixElements *= shape[axis];
                    const auto index = detail::boundedConstantIndex(graph, entry.indices[axis]);
                    if (axis < 64 && shape[axis] == 1 && index && *index == 0)
                        group.singletonZeroIndices |= uint64_t{1} << axis;
                    if (index && *index >= static_cast<uint64_t>(shape[axis]))
                        group.noEffect = group.outOfBounds = true;
                    if (!index || *index >= static_cast<uint64_t>(shape[axis]))
                        group.staticTarget = false;
                    if (group.staticTarget)
                        linear = linear * shape[axis] + static_cast<int64_t>(*index);
                }
                if (group.staticTarget && demand.width % prefixElements == 0)
                {
                    group.width = demand.width / prefixElements;
                    group.offset = linear * group.width;
                }
                else group.staticTarget = false;
                demand.groups.push_back(std::move(group));
                // A definite whole write is an exact new initial snapshot.
                // Its enable and every earlier group cease to be operands.
                if (entry.indices.empty() && demand.groups.back().enableValue == 1)
                {
                    demand.base = entry.data;
                    demand.firstGroup = demand.groups.size();
                    demand.baseOperand = operandOffset - 1;
                }
            }
            return demand;
        }

        // Graph::replaceOperands removes positional native references. Restore
        // only the original slots that still represent real dependencies;
        // synthetic zeros deliberately have no old source boundary.
        void replaceDceOperands(wolvrix::lib::core::Graph &graph, OperationId operation,
                                  std::span<const ValueId> operands,
                                  std::span<const std::size_t> oldIndices,
                                  std::string_view reason)
        {
            const auto oldOperandsSpan = graph.opOperands(operation);
            const auto oldCount = oldOperandsSpan.size();
            if (oldIndices.size() != operands.size())
                throw std::logic_error("DCE operand rewrite mapping has the wrong size");
            const auto references = graph.semanticBoundaryUsesForOperation(operation);
            if (auto *observer = graph.semanticExchangeObserver();
                observer && !observer->diagnosticOperationRemovalOnly()) {
                observer->prepareOperandRewrites(operation);
                const std::vector<ValueId> oldOperands(oldOperandsSpan.begin(), oldOperandsSpan.end());
                std::vector<uint8_t> oldUsed(oldCount, 0);
                constexpr auto noSlot = std::numeric_limits<uint32_t>::max();
                for (std::size_t index = 0; index < oldIndices.size(); ++index) {
                    const auto oldIndex = oldIndices[index];
                    if (oldIndex >= oldCount) {
                        observer->operandRewritten(operation, noSlot, ValueId::invalid(),
                            static_cast<uint32_t>(index), operands[index], reason);
                    } else {
                        if (oldUsed[oldIndex])
                            throw std::logic_error("DCE operand rewrite maps one old slot more than once");
                        oldUsed[oldIndex] = 1;
                        if (oldIndex != index || oldOperands[oldIndex] != operands[index])
                            observer->operandRewritten(operation, static_cast<uint32_t>(oldIndex), oldOperands[oldIndex],
                                static_cast<uint32_t>(index), operands[index], reason);
                    }
                }
                for (std::size_t index = 0; index < oldCount; ++index)
                    if (!oldUsed[index])
                        observer->operandRewritten(operation, static_cast<uint32_t>(index), oldOperands[index],
                            noSlot, ValueId::invalid(), reason);
            }
            graph.replaceOperands(operation, operands);
            if (references.empty()) return;
            std::vector<std::size_t> newIndices(oldCount, std::numeric_limits<std::size_t>::max());
            for (std::size_t index = 0; index < oldIndices.size(); ++index)
                if (oldIndices[index] < oldCount) {
                    if (newIndices[oldIndices[index]] != std::numeric_limits<std::size_t>::max())
                        throw std::logic_error("DCE operand rewrite maps one old slot more than once");
                    newIndices[oldIndices[index]] = index;
                }
            for (auto reference : references)
            {
                if (!reference.source || reference.user != operation || reference.operandIndex >= oldCount) continue;
                const auto index = newIndices[reference.operandIndex];
                if (index == std::numeric_limits<std::size_t>::max()) continue;
                reference.value = operands[index];
                reference.operandIndex = static_cast<uint32_t>(index);
                graph.addSemanticBoundaryUse(std::move(reference));
            }
        }

        LiveRegion subtractCombArrayUpdateTarget(const LiveRegion &region, int64_t width,
                                              int64_t offset, int64_t targetWidth)
        {
            LiveRegion result;
            const auto subtract = [&](int64_t begin, int64_t end) {
                if (begin < offset)
                    result.append(begin, std::min(end, offset));
                if (end > offset + targetWidth)
                    result.append(std::max(begin, offset + targetWidth), end);
            };
            if (region.all()) subtract(0, width);
            else for (const auto [begin, end] : region.ranges()) subtract(begin, end);
            return result;
        }

        // Walk writes backwards in result coordinates. Only definite writes
        // kill prior demand; an unknown enable/index always preserves it.
        template <typename Mark>
        LiveRegion propagateCombArrayUpdateDemand(const CombArrayUpdateDemand &demand,
                                               const LiveRegion &resultRegion,
                                               Mark &&mark,
                                               std::vector<uint8_t> *retained = nullptr)
        {
            LiveRegion prior = resultRegion;
            for (std::size_t i = demand.groups.size(); i-- > demand.firstGroup;)
            {
                const auto &group = demand.groups[i];
                if (prior.empty() || group.noEffect) continue;
                const auto local = group.staticTarget ?
                    mapPackedOperandRegion(prior, group.offset, group.width) : LiveRegion::allBits();
                if (local.empty()) continue;
                if (retained) (*retained)[i] = 1;
                mark(group.enable, LiveRegion::allBits(), static_cast<uint32_t>(group.operandOffset));
                for (std::size_t axis = 0; axis < group.indices.size(); ++axis)
                    // A proven zero on an extent-one axis has no variable
                    // address dependency. The physical operand is replaced
                    // by the defined-zero repair below before its old def
                    // is erased. Other addresses keep the ordinary group
                    // demand rules, including unknowns and out-of-bounds.
                    if (axis >= 64 || (group.singletonZeroIndices & (uint64_t{1} << axis)) == 0)
                        mark(group.indices[axis], LiveRegion::allBits(),
                             static_cast<uint32_t>(group.operandOffset + 1 + axis));
                mark(group.data, local,
                     static_cast<uint32_t>(group.operandOffset + 1 + group.indices.size()));
                if (group.staticTarget && group.enableValue == 1)
                    prior = subtractCombArrayUpdateTarget(prior, demand.width, group.offset, group.width);
            }
            mark(demand.base, prior, static_cast<uint32_t>(demand.baseOperand));
            return prior;
        }

        std::string jsonEscape(std::string_view text)
        {
            std::string out;
            out.reserve(text.size() + 8);
            for (const unsigned char ch : text)
            {
                switch (ch)
                {
                case '\\':
                    out.append("\\\\");
                    break;
                case '"':
                    out.append("\\\"");
                    break;
                case '\b':
                    out.append("\\b");
                    break;
                case '\f':
                    out.append("\\f");
                    break;
                case '\n':
                    out.append("\\n");
                    break;
                case '\r':
                    out.append("\\r");
                    break;
                case '\t':
                    out.append("\\t");
                    break;
                default:
                    if (ch < 0x20)
                    {
                        static constexpr char kHex[] = "0123456789abcdef";
                        out.append("\\u00");
                        out.push_back(kHex[(ch >> 4) & 0xf]);
                        out.push_back(kHex[ch & 0xf]);
                    }
                    else
                    {
                        out.push_back(static_cast<char>(ch));
                    }
                    break;
                }
            }
            return out;
        }

        std::string maskToKey(uint32_t mask)
        {
            if (mask == 0)
            {
                return "none";
            }
            std::string out;
            for (const auto &entry : kRootMaskTable)
            {
                if ((mask & entry.bit) == 0)
                {
                    continue;
                }
                if (!out.empty())
                {
                    out.push_back('|');
                }
                out.append(entry.name);
            }
            return out;
        }

        std::string prefixAtDepth(std::string_view sym, std::size_t depth)
        {
            std::size_t parts = 1;
            for (std::size_t i = 0; i < sym.size(); ++i)
            {
                if (sym[i] != '$')
                {
                    continue;
                }
                if (parts >= depth)
                {
                    return std::string(sym.substr(0, i));
                }
                ++parts;
            }
            return std::string(sym);
        }

    } // namespace

    DeadCodeElimPass::DeadCodeElimPass()
        : core::Pass("dead-code-elim", "dead-code-elim", "Remove unused operations and values", detail::validateRtlInput, false),
          options_({})
    {
    }

    DeadCodeElimPass::DeadCodeElimPass(DeadCodeElimOptions options)
        : core::Pass("dead-code-elim", "dead-code-elim", "Remove unused operations and values", detail::validateRtlInput, false),
          options_(std::move(options))
    {
    }

    core::PassResult DeadCodeElimPass::run()
    {
        const auto timingStart = std::chrono::steady_clock::now();
        stats_ = {};
        core::PassResult result;
        bool anyChanged = false;
        const std::size_t graphCount = design().graphs().size();
        auto *dirty = getSessionValue<detail::DirtyWorklist>("simplify.dirty");
        const auto activeGraphs = dirty ? dirty->take(id()) : std::nullopt;
        if (dirty && dirty->active && !activeGraphs) return {};
        std::unordered_set<std::string> changedGraphNames;
        logDebug("begin graphs=" + std::to_string(graphCount));
        std::size_t changedGraphs = 0;

        if (!options_.traceSemanticNodes.empty())
            for (const auto &entry : design().graphs())
                if (const auto *tree = entry.second->semanticTree(); tree && tree->pathCount() > 1)
                {
                    error("private Node JSONL requires a flattened/root-only tree; use the public SemanticNode exchange for hierarchical DCE");
                    result.failed = true;
                    return result;
                }

        for (const auto &entry : design().graphs())
        {
            if (activeGraphs && !activeGraphs->contains(entry.first)) continue;
            wolvrix::lib::core::Graph &graph = *entry.second;
            const auto *exchangeObserver = graph.semanticExchangeObserver();
            const bool diagnosticOperationRemovalOnly = exchangeObserver &&
                exchangeObserver->diagnosticOperationRemovalOnly();
            bool graphChanged = false;
            const auto graphTimingStart = std::chrono::steady_clock::now();

            const auto opSpan = graph.operations();
            const auto valueSpan = graph.values();
            if (opSpan.empty() && valueSpan.empty() && !graph.semanticTree())
            {
                continue;
            }

            std::unique_ptr<SemanticNodeEvolution> nodeTrace;
            if (!options_.traceSemanticNodes.empty() || graph.semanticExchangeObserver())
            {
                auto path = options_.traceSemanticNodes;
                if (!path.empty() && graphCount > 1) path += "." + std::to_string(graph.id().index);
                nodeTrace = std::make_unique<SemanticNodeEvolution>(
                    graph, path, id(), options_.traceInputSha256, true);
                nodeTrace->begin("remove-unobserved-operations-values-and-nodes");
            }

            uint32_t maxValueIndex = 0;
            for (const auto valueId : valueSpan)
            {
                if (valueId.valid())
                {
                    maxValueIndex = std::max(maxValueIndex, valueId.index);
                }
            }
            uint32_t maxOpIndex = 0;
            for (const auto opId : opSpan)
            {
                if (opId.valid())
                {
                    maxOpIndex = std::max(maxOpIndex, opId.index);
                }
            }

            std::vector<uint8_t> isPort;
            std::vector<uint8_t> isPortRoot;
            std::vector<uint8_t> isIncomingPort;
            std::vector<uint8_t> isDeclaredValue;
            std::vector<uint32_t> liveValueMask;
            std::vector<uint32_t> liveOpMask;
            std::vector<LiveRegion> liveValueRegion;
            std::vector<LiveRegion> liveOpRegion;
            std::vector<OperationId> defOpByValue;
            std::vector<uint32_t> valueDemandedBy;
            if (maxValueIndex > 0)
            {
                isPort.assign(static_cast<std::size_t>(maxValueIndex + 1), 0);
                isPortRoot.assign(static_cast<std::size_t>(maxValueIndex + 1), 0);
                isIncomingPort.assign(static_cast<std::size_t>(maxValueIndex + 1), 0);
                isDeclaredValue.assign(static_cast<std::size_t>(maxValueIndex + 1), 0);
                liveValueMask.assign(static_cast<std::size_t>(maxValueIndex + 1), 0);
                liveValueRegion.resize(static_cast<std::size_t>(maxValueIndex + 1));
                defOpByValue.assign(static_cast<std::size_t>(maxValueIndex + 1), OperationId::invalid());
                if (graph.semanticExchangeObserver() && !diagnosticOperationRemovalOnly)
                    valueDemandedBy.resize(liveValueMask.size());
            }
            if (maxOpIndex > 0)
            {
                liveOpMask.assign(static_cast<std::size_t>(maxOpIndex + 1), 0);
                liveOpRegion.resize(static_cast<std::size_t>(maxOpIndex + 1));
            }

            auto markPort = [&](ValueId valueId, bool root, bool incoming) {
                if (!valueId.valid())
                {
                    return;
                }
                if (valueId.index >= isPort.size())
                {
                    return;
                }
                isPort[valueId.index] = 1;
                if (root) isPortRoot[valueId.index] = 1;
                if (incoming) isIncomingPort[valueId.index] = 1;
            };
            for (const auto &port : graph.inputPorts())
            {
                markPort(port.value, false, true);
            }
            for (const auto &port : graph.outputPorts())
            {
                markPort(port.value, true, false);
            }
            for (const auto &port : graph.inoutPorts())
            {
                markPort(port.in, false, true);
                markPort(port.out, true, false);
                markPort(port.oe, true, false);
            }

            struct OpInfo
            {
                OperationId id;
                OperationKind kind = ::wolvrix::lib::dialect::grh::op::constant;
                uint64_t singletonIndexOperands = 0;
                std::span<const ValueId> operands;
                std::span<const ValueId> results;
            };

            std::vector<OpInfo> ops;
            ops.reserve(opSpan.size());
            std::unordered_map<uint32_t, CombArrayUpdateDemand> arrayUpdateDemands;
            std::vector<int32_t> opIndexById;
            if (maxOpIndex > 0)
            {
                opIndexById.assign(static_cast<std::size_t>(maxOpIndex + 1), -1);
            }

            for (const auto opId : opSpan)
            {
                if (!opId.valid())
                {
                    continue;
                }
                OpInfo info;
                info.id = opId;
                info.kind = graph.opKind(opId);
                info.operands = graph.opOperands(opId);
                info.results = graph.opResults(opId);
                const std::size_t infoIndex = ops.size();
                ops.push_back(std::move(info));
                if (ops.back().kind == ::wolvrix::lib::dialect::grh::op::combArrayUpdate)
                    arrayUpdateDemands.emplace(opId.index, arrayUpdateDemand(graph, opId));
                ++stats_.operationsVisited;
                if (opId.index < opIndexById.size())
                {
                    opIndexById[opId.index] = static_cast<int32_t>(infoIndex);
                }
                for (const auto valueId : ops.back().results)
                {
                    if (valueId.valid() && valueId.index < defOpByValue.size())
                    {
                        defOpByValue[valueId.index] = opId;
                    }
                }
            }

            std::unordered_map<std::string, StorageInfo> regInfos;
            std::unordered_map<std::string, StorageInfo> latchInfos;
            regInfos.reserve(1024);
            latchInfos.reserve(128);

            for (const auto &info : ops)
            {
                switch (info.kind)
                {
                case ::wolvrix::lib::dialect::grh::op::registerDecl:
                case ::wolvrix::lib::dialect::grh::op::latch: {
                    auto sym = getStorageSymbol(graph, info.id);
                    if (sym)
                    {
                        ensureStorage(*storageMapForKind(info.kind, regInfos, latchInfos), *sym).declOp = info.id;
                    }
                    break;
                }
                case ::wolvrix::lib::dialect::grh::op::registerReadPort:
                case ::wolvrix::lib::dialect::grh::op::registerReadArrayPort:
                case ::wolvrix::lib::dialect::grh::op::latchReadPort:
                    break;
                case ::wolvrix::lib::dialect::grh::op::registerWritePort:
                case ::wolvrix::lib::dialect::grh::op::registerWriteMaskPort:
                case ::wolvrix::lib::dialect::grh::op::registerWriteArrayPort:
                case ::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort:
                case ::wolvrix::lib::dialect::grh::op::registerFillPort:
                case ::wolvrix::lib::dialect::grh::op::latchWritePort: {
                    auto sym = getStorageSymbol(graph, info.id);
                    auto *map = storageMapForKind(info.kind, regInfos, latchInfos);
                    if (sym && map)
                    {
                        ensureStorage(*map, *sym).writePorts.push_back(info.id);
                    }
                    break;
                }
                default:
                    break;
                }
            }

            // Ordered whole-register writers can be dead even when their
            // storage is live. Prove coverage before seeding family liveness.
            for (auto &[symbol, info] : regInfos)
                detail::pruneShadowedRegisterWrites(graph, symbol, info.declOp, info.writePorts);

            // Keep the indexed operation and its layout, but a defined zero
            // selecting the only element need not keep a named index cone.
            // The ordinary undemanded-operand repair supplies a typed zero
            // before erasing the old producer. Unknown/OOB indices still matter.
            std::unordered_map<uint32_t, std::vector<int64_t>> indexedStateShapes;
            for (auto &info : ops)
            {
                std::span<const int64_t> shape;
                std::size_t firstIndex = 1;
                std::size_t indexCount = 0;
                if (info.kind == ::wolvrix::lib::dialect::grh::op::sliceArray && info.operands.size() >= 2)
                {
                    shape = graph.valueShape(info.operands.front());
                    indexCount = info.operands.size() - 1;
                }
                else if (info.kind == ::wolvrix::lib::dialect::grh::op::registerReadArrayPort ||
                         info.kind == ::wolvrix::lib::dialect::grh::op::registerWriteArrayPort ||
                         info.kind == ::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort)
                {
                    const auto symbol = getStorageSymbol(graph, info.id);
                    const auto indices = ::wolvrix::lib::dialect::grh::arrayPortIndexCount(graph, info.id);
                    if (!symbol || !indices) continue;
                    const auto storage = regInfos.find(*symbol);
                    if (storage == regInfos.end() || !storage->second.declOp.valid()) continue;
                    const auto declaration = storage->second.declOp;
                    auto found = indexedStateShapes.find(declaration.index);
                    if (found == indexedStateShapes.end())
                    {
                        try {
                            found = indexedStateShapes.emplace(declaration.index,
                                ::wolvrix::lib::dialect::grh::stateLogicalType(graph, declaration).shape).first;
                        } catch (const std::exception &) { continue; }
                    }
                    shape = found->second;
                    firstIndex = info.kind == ::wolvrix::lib::dialect::grh::op::registerReadArrayPort ? 0 : 1;
                    indexCount = *indices;
                }
                if (indexCount > shape.size() || firstIndex + indexCount > info.operands.size()) continue;
                for (std::size_t axis = 0; axis < indexCount; ++axis)
                {
                    const auto slot = firstIndex + axis;
                    if (slot < 64 && shape[axis] == 1 &&
                        detail::boundedConstantIndex(graph, info.operands[slot]) == 0)
                        info.singletonIndexOperands |= uint64_t{1} << slot;
                }
            }

            struct ValueWorkItem
            {
                ValueId id = ValueId::invalid();
                uint32_t deltaMask = 0;
                LiveRegion region;
            };
            struct OpWorkItem
            {
                OperationId id = OperationId::invalid();
                uint32_t deltaMask = 0;
                LiveRegion region;
            };
            constexpr uint32_t noOperand = std::numeric_limits<uint32_t>::max();
            auto *provenanceObserver = graph.semanticExchangeObserver();
            if (diagnosticOperationRemovalOnly) provenanceObserver = nullptr;
            const auto* diagnosticNoLiveness = std::getenv("WOLVRIX_DEAD_ANCHOR_DIAGNOSTIC_NO_LIVENESS");
            if (diagnosticNoLiveness && *diagnosticNoLiveness) {
                const auto* diagnosticPath = std::getenv("WOLVRIX_DEAD_ANCHOR_DIAGNOSTIC");
                if (std::string_view(diagnosticNoLiveness) != "1" || !diagnosticPath || !*diagnosticPath)
                    throw std::invalid_argument(
                        "dead-anchor no-liveness diagnostic requires its diagnostic path and value 1");
                provenanceObserver = nullptr;
            }
            using RootKind = core::SemanticLivenessRootKind;
            using EdgeKind = core::SemanticLivenessEdgeKind;
            using StartKind = core::SemanticLivenessStartKind;
            const auto emitRoot = [&](RootKind rootKind, uint32_t entity, uint32_t generation,
                                      OperationKind operationKind = ::wolvrix::lib::dialect::grh::op::constant,
                                      uint32_t rootIdentity = 0, uint32_t rootGeneration = 0,
                                      std::string_view storageSymbol = {},
                                      std::optional<uint32_t> clockOperand = {}) {
                if (!provenanceObserver) return;
                provenanceObserver->livenessRoot({rootKind, entity, generation, operationKind,
                    rootIdentity, rootGeneration, storageSymbol, clockOperand});
            };
            const auto emitProvenanceEdge = [&](EdgeKind edgeKind, uint32_t from, uint32_t fromGeneration, uint32_t to,
                                                uint32_t toGeneration, std::optional<uint32_t> slot = {},
                                                std::string_view storageSymbol = {},
                                                bool clockOperand = false) {
                if (!provenanceObserver) return;
                provenanceObserver->livenessEdge({edgeKind, from, fromGeneration, to, toGeneration,
                    slot, storageSymbol, clockOperand});
            };
            const auto isClockOperand = [&](OperationId operation, uint32_t operand) {
                if (!operation.valid() || operand == noOperand) return false;
                const auto value = graph.getOperation(operation).attr("firrtl.clockOperand");
                if (!value) return false;
                const auto *clockSlot = std::get_if<int64_t>(&*value);
                return clockSlot && *clockSlot >= 0 && static_cast<uint64_t>(*clockSlot) == operand;
            };
            std::unordered_set<IncomingPortUseKey, IncomingPortUseHash> liveIncomingPortUses;

            const auto fullRegion = LiveRegion::allBits();
            auto markValueLive = [&](ValueId valueId, uint32_t mask, const LiveRegion &region,
                                     std::deque<ValueWorkItem> &worklist,
                                     OperationId demandedBy = OperationId::invalid(),
                                     uint32_t demandedOperand = noOperand) {
                if (!valueId.valid() || valueId.index >= liveValueMask.size())
                {
                    return;
                }
                const auto width = graph.valueWidth(valueId);
                auto normalized = clampRegion(region, width);
                // An empty demand on a positive-width value carries no data
                // dependency. Preserve the historical structural treatment of
                // zero-width roots until their IR contract changes.
                if (normalized.empty() && width > 0) return;
                if (provenanceObserver && demandedBy.valid() && demandedBy.index < liveOpMask.size() &&
                    liveOpMask[demandedBy.index] != 0)
                    emitProvenanceEdge(EdgeKind::OperationOperand, demandedBy.index, demandedBy.generation,
                        valueId.index, valueId.generation,
                        demandedOperand == noOperand ? std::optional<uint32_t>{} : demandedOperand, {},
                        isClockOperand(demandedBy, demandedOperand));
                if (demandedBy.valid() && graph.semanticTree() &&
                    ((valueId.index < isIncomingPort.size() && isIncomingPort[valueId.index]) ||
                     graph.valueSemanticIds(valueId).size() > 1))
                {
                    liveIncomingPortUses.insert({valueId.index, demandedBy.index, noOperand});
                    if (demandedOperand != noOperand)
                        liveIncomingPortUses.insert({valueId.index, demandedBy.index, demandedOperand});
                }
                const uint32_t prevMask = liveValueMask[valueId.index];
                if (prevMask == 0 && !valueDemandedBy.empty()) valueDemandedBy[valueId.index] = demandedBy.index;
                const uint32_t deltaMask = mask & ~prevMask;
                const bool regionChanged = liveValueRegion[valueId.index].merge(normalized);
                if (deltaMask == 0 && !regionChanged) return;
                liveValueMask[valueId.index] = prevMask | deltaMask;
                // Newly demanded bits inherit all of the value's root reasons.
                const uint32_t propagationMask = regionChanged ? liveValueMask[valueId.index] : deltaMask;
                worklist.push_back({valueId, propagationMask, std::move(normalized)});
            };
            auto markOpLive = [&](OperationId opId, uint32_t mask, const LiveRegion &region,
                                  std::deque<OpWorkItem> &worklist) {
                if (!opId.valid() || opId.index >= liveOpMask.size())
                {
                    return;
                }
                const uint32_t prevMask = liveOpMask[opId.index];
                const uint32_t deltaMask = mask & ~prevMask;
                const bool regionChanged = liveOpRegion[opId.index].merge(region);
                if (deltaMask == 0 && !regionChanged) return;
                liveOpMask[opId.index] = prevMask | deltaMask;
                const uint32_t propagationMask = regionChanged ? liveOpMask[opId.index] : deltaMask;
                worklist.push_back({opId, propagationMask, region});
            };
            auto markStorageLive = [&](std::unordered_map<std::string, StorageInfo> &map,
                                       const std::string &sym,
                                       uint32_t mask,
                                       const LiveRegion &region,
                                       std::deque<OpWorkItem> &worklist,
                                       OperationId trigger = OperationId::invalid()) {
                auto it = map.find(sym);
                if (it == map.end())
                {
                    return;
                }
                it->second.live = true;
                const uint32_t deltaMask = mask & ~it->second.rootMask;
                const bool regionChanged = it->second.region.merge(region);
                if (deltaMask == 0 && !regionChanged) return;
                it->second.rootMask |= deltaMask;
                const uint32_t propagationMask = regionChanged ? it->second.rootMask : deltaMask;
                const auto markFamilyOperation = [&](OperationId target) {
                    if (!target.valid()) return;
                    if (provenanceObserver && trigger.valid())
                        emitProvenanceEdge(EdgeKind::StateFamily, trigger.index, trigger.generation,
                            target.index, target.generation, {}, sym);
                    else if (provenanceObserver)
                        emitRoot(RootKind::DeclaredStorage, target.index, target.generation,
                            graph.opKind(target), it->second.declOp.index,
                            it->second.declOp.generation, sym);
                    markOpLive(target, propagationMask, region, worklist);
                };
                markFamilyOperation(it->second.declOp);
                for (const auto writeOp : it->second.writePorts) markFamilyOperation(writeOp);
            };

            if (keepDeclaredSymbols())
            {
                for (const auto sym : graph.declaredSymbols())
                {
                    const ValueId valueId = graph.findValue(sym);
                    if (valueId.valid() && valueId.index < isDeclaredValue.size())
                    {
                        isDeclaredValue[valueId.index] = 1;
                    }
                    const OperationId opId = graph.findOperation(sym);
                    if (!opId.valid())
                    {
                        continue;
                    }
                    const OperationKind kind = graph.opKind(opId);
                    auto symText = getStorageSymbol(graph, opId);
                    auto *map = storageMapForKind(kind, regInfos, latchInfos);
                    if (symText && map)
                    {
                        ensureStorage(*map, *symText).declaredRoot = true;
                    }
                }
            }

            std::deque<ValueWorkItem> liveValueWorklist;
            std::deque<OpWorkItem> liveOpWorklist;

            for (const auto valueId : valueSpan)
            {
                if (!valueId.valid() || valueId.index >= isPort.size())
                {
                    continue;
                }
                if (isPortRoot[valueId.index] != 0)
                {
                    if (provenanceObserver)
                        emitRoot(RootKind::OutputPort, valueId.index, valueId.generation);
                    markValueLive(valueId, kRootPort, fullRegion, liveValueWorklist);
                }
                if (valueId.index < isDeclaredValue.size() && isDeclaredValue[valueId.index] != 0)
                {
                    if (provenanceObserver)
                        emitRoot(RootKind::DeclaredValue, valueId.index, valueId.generation);
                    markValueLive(valueId, kRootDeclaredValue, fullRegion, liveValueWorklist);
                }
            }

            for (auto &[sym, info] : regInfos)
            {
                if (info.declaredRoot)
                {
                    markStorageLive(regInfos, sym, kRootDeclaredStorage, LiveRegion::allBits(), liveOpWorklist);
                }
            }
            for (auto &[sym, info] : latchInfos)
            {
                if (info.declaredRoot)
                {
                    markStorageLive(latchInfos, sym, kRootDeclaredStorage, LiveRegion::allBits(), liveOpWorklist);
                }
            }

            for (const auto &info : ops)
            {
                if (isObservableBoundaryOp(info.kind))
                {
                    if (isDisabledFirrtlAssertion(graph, info.id, info.kind, info.operands,
                                                  info.results, options_.dropDisabledFirrtlAssertions))
                        continue;
                    const uint32_t rootMask = rootMaskForObservableBoundaryOp(info.kind);
                    if (rootMask != 0)
                    {
                        if (provenanceObserver)
                            emitRoot(RootKind::ObservableOperation, info.id.index, info.id.generation,
                                info.kind, info.id.index, info.id.generation, {},
                                info.kind == ::wolvrix::lib::dialect::grh::op::systemTask && !info.operands.empty() ?
                                    std::optional<uint32_t>(static_cast<uint32_t>(info.operands.size() - 1)) :
                                    std::optional<uint32_t>{});
                        markOpLive(info.id, rootMask, LiveRegion::allBits(), liveOpWorklist);
                    }
                }
            }

            while (!liveValueWorklist.empty() || !liveOpWorklist.empty())
            {
                while (!liveValueWorklist.empty())
                {
                    const ValueWorkItem item = std::move(liveValueWorklist.front());
                    liveValueWorklist.pop_front();
                    const ValueId valueId = item.id;
                    if (!valueId.valid() || valueId.index >= defOpByValue.size())
                    {
                        continue;
                    }
                    const OperationId defOp = defOpByValue[valueId.index];
                    if (defOp.valid())
                    {
                        if (provenanceObserver) {
                            uint32_t resultSlot = noOperand;
                            const auto results = graph.opResults(defOp);
                            for (std::size_t index = 0; index < results.size(); ++index)
                                if (results[index] == valueId) {
                                    resultSlot = static_cast<uint32_t>(index);
                                    break;
                                }
                            if (resultSlot == noOperand)
                                throw std::logic_error("live Value definition is missing its result slot");
                            emitProvenanceEdge(EdgeKind::ValueDefinition, valueId.index, valueId.generation,
                                defOp.index, defOp.generation, resultSlot);
                        }
                        markOpLive(defOp, item.deltaMask, item.region, liveOpWorklist);
                    }
                }

                while (!liveOpWorklist.empty())
                {
                    const OpWorkItem item = std::move(liveOpWorklist.front());
                    liveOpWorklist.pop_front();
                    const OperationId opId = item.id;
                    if (!opId.valid() || opId.index >= opIndexById.size())
                    {
                        continue;
                    }
                    const int32_t opIdx = opIndexById[opId.index];
                    if (opIdx < 0 || static_cast<std::size_t>(opIdx) >= ops.size())
                    {
                        continue;
                    }

                    const OpInfo &info = ops[static_cast<std::size_t>(opIdx)];
                    if (isStateReadOp(info.kind) || isStateWriteOp(info.kind) || isStateDeclOp(info.kind))
                    {
                        auto sym = getStorageSymbol(graph, opId);
                        auto *map = storageMapForKind(info.kind, regInfos, latchInfos);
                        if (sym && map)
                        {
                            // Indexed-read demand is local to the selected
                            // result, not the whole storage. Until indices are
                            // mapped explicitly, retain the entire family.
                            if (info.kind == ::wolvrix::lib::dialect::grh::op::registerReadArrayPort)
                                markStorageLive(*map, *sym, item.deltaMask, LiveRegion::allBits(), liveOpWorklist, opId);
                            else
                                markStorageLive(*map, *sym, item.deltaMask, item.region, liveOpWorklist, opId);
                        }
                    }

                    const auto markOperand = [&](std::size_t index, const LiveRegion &region) {
                        if (index < 64 && (info.singletonIndexOperands & (uint64_t{1} << index))) return;
                        if (index < info.operands.size())
                            markValueLive(info.operands[index], item.deltaMask, region, liveValueWorklist, opId,
                                          static_cast<uint32_t>(index));
                    };
                    const auto markAllOperands = [&]() {
                        for (std::size_t i = 0; i < info.operands.size(); ++i)
                            markOperand(i, fullRegion);
                    };

                    // Storage demand uses whole-state coordinates; indexed
                    // write/fill data uses coordinates local to one row.
                    // Keep data and controls full-live until the indexed or
                    // broadcast inverse map is explicit.
                    if (info.kind == ::wolvrix::lib::dialect::grh::op::registerWriteArrayPort ||
                        info.kind == ::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort ||
                        info.kind == ::wolvrix::lib::dialect::grh::op::registerFillPort) {
                        markAllOperands();
                        continue;
                    }

                    // State writes have a storage-family dependency, but the
                    // data operand only needs the region demanded by the
                    // corresponding read.  Enables, indices and clocks remain
                    // control dependencies and are conservatively full-live.
                    if (isStateWriteOp(info.kind) && !info.operands.empty()) {
                        constexpr std::size_t dataIndex = 1;
                        for (std::size_t i = 0; i < info.operands.size(); ++i)
                            markOperand(i, i == dataIndex ? item.region : fullRegion);
                        continue;
                    }

                    switch (info.kind) {
                    case ::wolvrix::lib::dialect::grh::op::assign:
                        markOperand(0, item.region);
                        break;
                    case ::wolvrix::lib::dialect::grh::op::concat: {
                        if (item.region.all()) {
                            markAllOperands();
                            break;
                        }
                        int64_t offset = 0;
                        for (std::size_t i = info.operands.size(); i-- > 0;) {
                            const auto width = graph.valueWidth(info.operands[i]);
                            markOperand(i, mapPackedOperandRegion(item.region, offset, width));
                            offset += width;
                        }
                        break;
                    }
                    case ::wolvrix::lib::dialect::grh::op::arrayCreate: {
                        int64_t offset = 0;
                        for (std::size_t i = 0; i < info.operands.size(); ++i) {
                            const auto width = graph.valueWidth(info.operands[i]);
                            // ArrayCreate places element i at flat bit offset
                            // i*W; demand maps back by subtracting that offset.
                            markOperand(i, mapPackedOperandRegion(item.region, offset, width));
                            offset += width;
                        }
                        break;
                    }
                    case ::wolvrix::lib::dialect::grh::op::sliceStatic: {
                        int64_t start = 0;
                        if (const auto attr = graph.opAttrRange(opId).find("sliceStart"))
                            start = attr->value().get<int64_t>().value_or(0);
                        const auto resultWidth = info.results.empty() ? graph.valueWidth(info.operands[0]) :
                                                  graph.valueWidth(info.results[0]);
                        markOperand(0, mapSliceRegion(item.region, start, resultWidth));
                        break;
                    }
                    case ::wolvrix::lib::dialect::grh::op::sliceArray: {
                        const auto resultWidth = info.results.empty() ? graph.valueWidth(info.operands[0]) :
                                                  graph.valueWidth(info.results[0]);
                        markOperand(0, mapArraySliceRegion(item.region, info.operands, graph, resultWidth));
                        for (std::size_t i = 1; i < info.operands.size(); ++i)
                            markOperand(i, fullRegion);
                        break;
                    }
                    case ::wolvrix::lib::dialect::grh::op::combArrayUpdate: {
                        const auto &demand = arrayUpdateDemands.at(opId.index);
                        if (demand.width <= 0) markAllOperands();
                        else propagateCombArrayUpdateDemand(demand, item.region,
                            [&](ValueId value, const LiveRegion &region, uint32_t operand) {
                                markValueLive(value, item.deltaMask, region, liveValueWorklist, opId, operand);
                            });
                        break;
                    }
                    case ::wolvrix::lib::dialect::grh::op::mux:
                        markOperand(0, fullRegion);
                        markOperand(1, item.region);
                        markOperand(2, item.region);
                        break;
                    default:
                        markAllOperands();
                        break;
                    }
                }
            }

            if (!options_.outputKey.empty())
            {
                auto recordSample = [&](std::vector<std::string> &samples, const std::string &sym) {
                    if (samples.size() >= options_.sampleLimit)
                    {
                        return;
                    }
                    samples.push_back(sym);
                };
                auto emitPrefixCounts = [&](std::ostringstream &out, const std::map<std::string, std::size_t> &counts, std::size_t limit) {
                    out << "[";
                    std::vector<std::pair<std::string, std::size_t>> items(counts.begin(), counts.end());
                    std::sort(items.begin(), items.end(), [](const auto &lhs, const auto &rhs) {
                        if (lhs.second != rhs.second)
                        {
                            return lhs.second > rhs.second;
                        }
                        return lhs.first < rhs.first;
                    });
                    for (std::size_t i = 0; i < items.size() && i < limit; ++i)
                    {
                        if (i != 0)
                        {
                            out << ",";
                        }
                        out << "{\"prefix\":\"" << jsonEscape(items[i].first) << "\",\"count\":" << items[i].second << "}";
                    }
                    out << "]";
                };
                auto emitSamples = [&](std::ostringstream &out, const std::vector<std::string> &samples) {
                    out << "[";
                    for (std::size_t i = 0; i < samples.size(); ++i)
                    {
                        if (i != 0)
                        {
                            out << ",";
                        }
                        out << "\"" << jsonEscape(samples[i]) << "\"";
                    }
                    out << "]";
                };
                auto emitMaskCounts = [&](std::ostringstream &out, const std::map<uint32_t, std::size_t> &counts) {
                    out << "{";
                    bool first = true;
                    for (const auto &[mask, count] : counts)
                    {
                        if (!first)
                        {
                            out << ",";
                        }
                        first = false;
                        out << "\"" << jsonEscape(maskToKey(mask)) << "\":" << count;
                    }
                    out << "}";
                };

                std::size_t liveRegisters = 0;
                std::size_t deadRegisters = 0;
                std::size_t liveRegistersWithPort = 0;
                std::size_t liveRegistersWithBoundary = 0;
                std::size_t liveRegistersWithDeclared = 0;
                std::size_t liveRegistersPortOnly = 0;
                std::size_t liveRegistersBoundaryOnly = 0;
                std::size_t liveRegistersPortAndBoundary = 0;
                std::map<std::string, std::size_t> livePrefixCounts;
                std::map<std::string, std::size_t> deadPrefixCounts;
                std::map<std::string, std::size_t> boundaryOnlyPrefixCounts;
                std::map<uint32_t, std::size_t> liveRegisterMaskCounts;
                std::map<std::string, std::size_t> liveRegisterRootBitCounts;
                std::vector<std::string> liveSamples;
                std::vector<std::string> deadSamples;
                std::vector<std::string> boundaryOnlySamples;

                constexpr uint32_t kBoundaryMask = kRootInstance | kRootBlackbox | kRootSystemFunction |
                                                   kRootSystemTask | kRootDpicImport | kRootDpicCall | kRootXmrWrite;
                constexpr std::size_t kPrefixDepth = 5;
                constexpr std::size_t kPrefixLimit = 20;

                for (const auto &[sym, info] : regInfos)
                {
                    const std::string prefix = prefixAtDepth(sym, kPrefixDepth);
                    if (info.live)
                    {
                        ++liveRegisters;
                        ++liveRegisterMaskCounts[info.rootMask];
                        livePrefixCounts[prefix] += 1;
                        recordSample(liveSamples, sym);

                        const bool hasPort = (info.rootMask & kRootPort) != 0;
                        const bool hasBoundary = (info.rootMask & kBoundaryMask) != 0;
                        const bool hasDeclared = (info.rootMask & (kRootDeclaredValue | kRootDeclaredStorage)) != 0;
                        if (hasPort)
                        {
                            ++liveRegistersWithPort;
                        }
                        if (hasBoundary)
                        {
                            ++liveRegistersWithBoundary;
                        }
                        if (hasDeclared)
                        {
                            ++liveRegistersWithDeclared;
                        }
                        if (hasPort && !hasBoundary)
                        {
                            ++liveRegistersPortOnly;
                        }
                        if (hasBoundary && !hasPort)
                        {
                            ++liveRegistersBoundaryOnly;
                            boundaryOnlyPrefixCounts[prefix] += 1;
                            recordSample(boundaryOnlySamples, sym);
                        }
                        if (hasBoundary && hasPort)
                        {
                            ++liveRegistersPortAndBoundary;
                        }
                        for (const auto &desc : kRootMaskTable)
                        {
                            if ((info.rootMask & desc.bit) != 0)
                            {
                                liveRegisterRootBitCounts[std::string(desc.name)] += 1;
                            }
                        }
                    }
                    else
                    {
                        ++deadRegisters;
                        deadPrefixCounts[prefix] += 1;
                        recordSample(deadSamples, sym);
                    }
                }

                std::ostringstream report;
                report << "{";
                report << "\"graph\":\"" << jsonEscape(graph.symbol()) << "\",";
                report << "\"keepDeclaredSymbols\":" << (keepDeclaredSymbols() ? "true" : "false") << ",";
                report << "\"registers\":{";
                report << "\"total\":" << regInfos.size() << ",";
                report << "\"live\":" << liveRegisters << ",";
                report << "\"dead\":" << deadRegisters << ",";
                report << "\"liveWithPort\":" << liveRegistersWithPort << ",";
                report << "\"liveWithBoundary\":" << liveRegistersWithBoundary << ",";
                report << "\"liveWithDeclared\":" << liveRegistersWithDeclared << ",";
                report << "\"livePortOnly\":" << liveRegistersPortOnly << ",";
                report << "\"liveBoundaryOnly\":" << liveRegistersBoundaryOnly << ",";
                report << "\"livePortAndBoundary\":" << liveRegistersPortAndBoundary << ",";
                report << "\"liveRootBitCounts\":{";
                bool firstRootBit = true;
                for (const auto &[name, count] : liveRegisterRootBitCounts)
                {
                    if (!firstRootBit)
                    {
                        report << ",";
                    }
                    firstRootBit = false;
                    report << "\"" << jsonEscape(name) << "\":" << count;
                }
                report << "},";
                report << "\"liveMaskCounts\":";
                emitMaskCounts(report, liveRegisterMaskCounts);
                report << ",";
                report << "\"topLivePrefixes\":";
                emitPrefixCounts(report, livePrefixCounts, kPrefixLimit);
                report << ",";
                report << "\"topDeadPrefixes\":";
                emitPrefixCounts(report, deadPrefixCounts, kPrefixLimit);
                report << ",";
                report << "\"topBoundaryOnlyPrefixes\":";
                emitPrefixCounts(report, boundaryOnlyPrefixCounts, kPrefixLimit);
                report << ",";
                report << "\"liveSamples\":";
                emitSamples(report, liveSamples);
                report << ",";
                report << "\"deadSamples\":";
                emitSamples(report, deadSamples);
                report << ",";
                report << "\"boundaryOnlySamples\":";
                emitSamples(report, boundaryOnlySamples);
                report << "}";
                report << "}";
                setSessionValue(options_.outputKey, report.str(), "stats");
            }

            // A frozen graph's value span belongs to its view.  The first
            // erase thaws the graph and releases that view, so retain the ID
            // traversal before beginning mutations.
            const auto removalTimingStart = std::chrono::steady_clock::now();
            const auto analysisMs = static_cast<std::size_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                removalTimingStart - graphTimingStart).count());
            stats_.analysisMs += analysisMs;
            const std::vector<ValueId> valueOrder(valueSpan.begin(), valueSpan.end());
            // Demand, rather than physical Value survival or a shared op's
            // survival, determines which named boundaries are still useful.
            std::vector<core::SemanticId> retiredNodes;
            std::vector<uint8_t> retirementKinds;
            std::vector<core::SemanticNodeDceDeletionEvidence> deletionEvidence;
            struct RetentionEvidence {
                core::SemanticId node;
                uint32_t mask;
                uint8_t kind;
                uint32_t anchor, operation, demandingOperation;
                core::SemanticId consumer;
                    std::size_t boundaryUseIndex;
                    uint32_t activeStateOperation, activeStateClockOperand, activeStateClockValue;
                    uint32_t effectRootOperation, effectRootOperandCount;
                    uint32_t effectRootClockOperand, effectRootClockValue;
            };
            std::vector<RetentionEvidence> retainedEvidence;
            std::size_t retiredNameBytes = 0;
            std::size_t aliasSharedValues = 0, aliasIncompleteValues = 0, aliasNextFallbackUses = 0;
            std::size_t aliasNextPayloadWork = 0, aliasNextPayloadOps = 0, aliasNextPayloadOwners = 0;
            std::span<const core::SemanticBoundaryUse> boundaryUses;
            if (const auto *tree = graph.semanticTree())
            {
                constexpr uint8_t demanded = 1, anchored = 2, residual = 4,
                    protectedBoundary = 8, state = 16, port = 32, zero = 64,
                    activeState = 128;
                std::vector<uint8_t> flags(tree->nodeCapacity(), 0);
                constexpr uint8_t ownsLiveOperation = 1, requiredAliasBoundary = 2, reclaimedAliasDemand = 4,
                    provenDeadStateOwner = 8;
                std::vector<uint8_t> aliasFlags(tree->nodeCapacity(), 0);
                std::vector<uint32_t> demandMasks;
                std::vector<uint32_t> anchorWitness, operationWitness;
                std::vector<uint32_t> anchorCounts, demandedAnchorCounts;
                std::vector<uint32_t> ownedOperationCounts, liveOwnedOperationCounts;
                std::vector<uint8_t> memoryNodes;
                std::vector<std::size_t> boundaryWitness;
                std::vector<uint32_t> activeStateOperation, activeStateClockOperand, activeStateClockValue;
                std::vector<uint32_t> effectRootOperation, effectRootOperandCount;
                std::vector<uint32_t> effectRootClockOperand, effectRootClockValue;
                if (graph.semanticExchangeObserver() && !diagnosticOperationRemovalOnly)
                {
                    demandMasks.resize(tree->nodeCapacity());
                    anchorWitness.resize(tree->nodeCapacity());
                    operationWitness.resize(tree->nodeCapacity());
                    anchorCounts.resize(tree->nodeCapacity());
                    demandedAnchorCounts.resize(tree->nodeCapacity());
                    ownedOperationCounts.resize(tree->nodeCapacity());
                    liveOwnedOperationCounts.resize(tree->nodeCapacity());
                    memoryNodes.resize(tree->nodeCapacity());
                    boundaryWitness.assign(tree->nodeCapacity(), std::numeric_limits<std::size_t>::max());
                    activeStateOperation.resize(tree->nodeCapacity());
                    activeStateClockOperand.assign(tree->nodeCapacity(), noOperand);
                    activeStateClockValue.resize(tree->nodeCapacity());
                    effectRootOperation.resize(tree->nodeCapacity());
                    effectRootOperandCount.resize(tree->nodeCapacity());
                    effectRootClockOperand.assign(tree->nodeCapacity(), noOperand);
                    effectRootClockValue.resize(tree->nodeCapacity());
                }
                const auto emitNodeStart = [&](core::SemanticId node, StartKind startKind,
                                               uint32_t entity, uint32_t generation, uint32_t ownerCount = 0) {
                    if (!provenanceObserver) return;
                    provenanceObserver->livenessStart({startKind, node, entity, generation, ownerCount});
                };
                // Port identity comes from the frontend's exact formal map.
                // Flattened aliases may share the physical incoming Value,
                // so neither its owner list nor its liveness alone is enough.
                const auto formalNames = graph.metadata("firrtl.semanticPortNames");
                const auto formalNodes = graph.metadata("firrtl.semanticPortNodes");
                if (formalNames || formalNodes)
                {
                    const auto *names = formalNames ? std::get_if<std::vector<std::string>>(&*formalNames) : nullptr;
                    const auto *nodes = formalNodes ? std::get_if<std::vector<int64_t>>(&*formalNodes) : nullptr;
                    if (!names || !nodes || names->size() != nodes->size())
                        throw std::invalid_argument("DCE semantic port map sizes differ");
                    std::unordered_map<std::string_view, core::SemanticId> portNodes;
                    for (std::size_t index = 0; index < names->size(); ++index)
                    {
                        const auto node = (*nodes)[index];
                        if (node <= 0 || static_cast<uint64_t>(node) >
                            std::numeric_limits<core::SemanticId>::max())
                            continue;
                        if (!portNodes.emplace((*names)[index], static_cast<core::SemanticId>(node)).second)
                            throw std::invalid_argument("DCE semantic port map has duplicate names");
                    }
                    struct InputBoundary {
                        core::SemanticLivenessInputPort port;
                        bool ownsValue;
                    };
                    std::vector<InputBoundary> inputBoundaries;
                    std::unordered_multimap<core::SemanticId, std::size_t> unanchoredInputs;
                    const auto collectInputBoundary = [&](std::string_view name, ValueId value, bool inout) {
                        const auto found = portNodes.find(name);
                        if (found == portNodes.end() || !tree->contains(found->second) || !value) return;
                        const auto owners = graph.valueSemanticIds(value);
                        const bool ownsValue = std::find(owners.begin(), owners.end(), found->second) != owners.end();
                        if (!ownsValue) unanchoredInputs.emplace(found->second, inputBoundaries.size());
                        inputBoundaries.push_back({{found->second, value, name, inout}, ownsValue});
                    };
                    for (const auto &input : graph.inputPorts()) collectInputBoundary(input.name, input.value, false);
                    for (const auto &input : graph.inoutPorts()) collectInputBoundary(input.name, input.in, true);
                    if (!unanchoredInputs.empty())
                        for (const auto &binding : graph.semanticBindings())
                        {
                            if (!binding.value || binding.operation) continue;
                            const auto [first, last] = unanchoredInputs.equal_range(binding.semantic);
                            for (auto input = first; input != last; ++input)
                                if (inputBoundaries[input->second].port.value == binding.value)
                                    inputBoundaries[input->second].ownsValue = true;
                        }
                    for (const auto &input : inputBoundaries)
                    {
                        if (!input.ownsValue) continue;
                        const auto node = input.port.node;
                        flags[node] |= protectedBoundary | port;
                        if (!anchorWitness.empty()) anchorWitness[node] = input.port.value.index;
                        if (provenanceObserver) provenanceObserver->livenessInputPort(input.port);
                    }
                }
                for (core::SemanticId node = 1; node < tree->nodeCapacity(); ++node)
                {
                    if (!tree->contains(node)) continue;
                    for (const auto anchor : tree->anchors(node))
                    {
                        flags[node] |= anchored;
                        if (!anchorCounts.empty())
                        {
                            if (anchorCounts[node] == std::numeric_limits<uint32_t>::max())
                                throw std::length_error("too many SemanticTree anchors for a Node");
                            ++anchorCounts[node];
                        }
                        const bool incomingAlias = anchor.index < isIncomingPort.size() &&
                            isIncomingPort[anchor.index] &&
                            (anchor.index >= isPortRoot.size() || !isPortRoot[anchor.index]);
                        if (!incomingAlias && anchor.index < liveValueMask.size() &&
                            liveValueMask[anchor.index] != 0)
                        {
                            flags[node] |= demanded;
                            if (!demandMasks.empty())
                            {
                                demandMasks[node] |= liveValueMask[anchor.index];
                                if (!anchorWitness[node]) anchorWitness[node] = anchor.index;
                            }
                            if (!demandedAnchorCounts.empty())
                            {
                                if (demandedAnchorCounts[node] == std::numeric_limits<uint32_t>::max())
                                    throw std::length_error("too many demanded SemanticTree anchors for a Node");
                                ++demandedAnchorCounts[node];
                            }
                            if (anchor.index < isPort.size() && isPort[anchor.index]) flags[node] |= port;
                        }
                    }
                }
                for (const auto &binding : graph.semanticBindings())
                {
                    if (binding.sourceWidth == 0 ||
                        std::find(binding.shape.begin(), binding.shape.end(), 0) != binding.shape.end())
                        flags[binding.semantic] |= protectedBoundary | zero;
                }
                for (const auto &info : ops)
                {
                    const bool memoryDecl = !memoryNodes.empty() && info.kind == ::wolvrix::lib::dialect::grh::op::registerDecl &&
                        graph.opAttrRange(info.id).find("firrtl.memory");
                    const bool stateOperation = info.kind == ::wolvrix::lib::dialect::grh::op::registerDecl || info.kind == ::wolvrix::lib::dialect::grh::op::latch ||
                        ::wolvrix::lib::dialect::grh::isRegisterWritePortKind(info.kind) || info.kind == ::wolvrix::lib::dialect::grh::op::latchWritePort;
                    const bool operationLive = info.id.index < liveOpMask.size() && liveOpMask[info.id.index] != 0;
                    const auto owners = (!ownedOperationCounts.empty() || memoryDecl || stateOperation || operationLive) ?
                        graph.opSemanticIds(info.id) : std::span<const core::SemanticId>{};
                    if (memoryDecl)
                        for (const auto node : owners) memoryNodes[node] = 1;
                    if (stateOperation)
                        for (const auto node : owners)
                        {
                            flags[node] |= state;
                            if (operationLive && owners.size() == 1)
                            {
                                flags[node] |= activeState;
                                if (!activeStateOperation.empty() && activeStateOperation[node] == 0 &&
                                    (isStateWriteOp(info.kind) || info.kind == ::wolvrix::lib::dialect::grh::op::latchWritePort))
                                {
                                    activeStateOperation[node] = info.id.index;
                                    const auto clockSlot = graph.getOperation(info.id).attr("firrtl.clockOperand");
                                    if (clockSlot) {
                                        if (const auto *slot = std::get_if<int64_t>(&*clockSlot);
                                            slot && *slot >= 0 && static_cast<uint64_t>(*slot) < info.operands.size()) {
                                            activeStateClockOperand[node] = static_cast<uint32_t>(*slot);
                                            activeStateClockValue[node] = info.operands[*slot].index;
                                        }
                                    }
                                }
                            }
                        }
                    if (!operationLive) continue;
                    for (const auto node : owners)
                    {
                        aliasFlags[node] |= ownsLiveOperation;
                        if (isObservableBoundaryOp(info.kind))
                        {
                            flags[node] |= protectedBoundary;
                            if (!effectRootOperation.empty() && info.kind == ::wolvrix::lib::dialect::grh::op::systemTask &&
                                effectRootOperation[node] == 0)
                            {
                                effectRootOperation[node] = info.id.index;
                                effectRootOperandCount[node] = static_cast<uint32_t>(info.operands.size());
                                if (!info.operands.empty()) {
                                    effectRootClockOperand[node] = static_cast<uint32_t>(info.operands.size() - 1);
                                    effectRootClockValue[node] = info.operands.back().index;
                                }
                            }
                        }
                    }
                }
                boundaryUses = graph.semanticBoundaryUses();
                struct DeadStateFamily {
                    OperationId declaration;
                    std::vector<OperationId> writers;
                };
                std::unordered_map<core::SemanticId, DeadStateFamily> deadStateFamilies;
                std::size_t deadStateProofWork = 0;
                constexpr std::size_t deadStateProofLimit = 1000000, deadStateOwnerLimit = 16384;
                const auto deadStateFamily = [&](core::SemanticId node) -> const DeadStateFamily * {
                    if (const auto found = deadStateFamilies.find(node); found != deadStateFamilies.end())
                        return found->second.declaration ? &found->second : nullptr;
                    if (deadStateFamilies.size() >= deadStateOwnerLimit || deadStateProofWork >= deadStateProofLimit)
                        return nullptr;
                    auto &cached = deadStateFamilies[node];
                    DeadStateFamily proof;
                    const auto owned = tree->operations(node);
                    if (owned.size() > 4096) return nullptr;
                    for (const auto ref : owned)
                    {
                        if (++deadStateProofWork > deadStateProofLimit) return nullptr;
                        const OperationId operation{ref.index, ref.generation, graph.id()};
                        const auto index = operation.index < opIndexById.size() ? opIndexById[operation.index] : -1;
                        if (index < 0 || ops[static_cast<std::size_t>(index)].id != operation ||
                            operation.index >= liveOpMask.size() || liveOpMask[operation.index]) return nullptr;
                        const auto kind = graph.opKind(operation);
                        if (!::wolvrix::lib::dialect::grh::isRegisterWritePortKind(kind))
                        {
                            if (core::operationEffect(graph, operation) != core::OpEffect::Pure) return nullptr;
                            continue;
                        }
                        if (kind != ::wolvrix::lib::dialect::grh::op::registerWritePort) return nullptr;
                        const auto symbolAttribute = graph.opAttrRange(operation).find("regSymbol");
                        const auto symbol = symbolAttribute ? symbolAttribute->value().get<std::string>() : std::nullopt;
                        if (!symbol) return nullptr;
                        const auto family = regInfos.find(std::string(*symbol));
                        if (family == regInfos.end() || family->second.live || !family->second.declOp) return nullptr;
                        const auto declaration = family->second.declOp;
                        const auto declarationIndex = declaration.index < opIndexById.size() ?
                            opIndexById[declaration.index] : -1;
                        if (declarationIndex < 0 || ops[static_cast<std::size_t>(declarationIndex)].id != declaration ||
                            declaration.index >= liveOpMask.size() || liveOpMask[declaration.index] ||
                            graph.opKind(declaration) != ::wolvrix::lib::dialect::grh::op::registerDecl ||
                            !::wolvrix::lib::dialect::grh::stateLogicalType(graph, declaration).shape.empty() ||
                            (proof.declaration && proof.declaration != declaration)) return nullptr;
                        // CSR coverage may have removed dead writers from
                        // writePorts. Every writer owned here is also checked
                        // directly against the complete operation snapshot.
                        for (const auto writer : family->second.writePorts)
                        {
                            const auto writerIndex = writer.index < opIndexById.size() ? opIndexById[writer.index] : -1;
                            if (++deadStateProofWork > deadStateProofLimit || writerIndex < 0 ||
                                ops[static_cast<std::size_t>(writerIndex)].id != writer || writer.index >= liveOpMask.size() ||
                                liveOpMask[writer.index]) return nullptr;
                        }
                        proof.declaration = declaration;
                        proof.writers.push_back(operation);
                    }
                    if (!proof.declaration || proof.writers.empty()) return nullptr;
                    cached = std::move(proof);
                    return &cached;
                };
                // A hold next-state leaf and other declaration/external
                // relations can have no operation or physical operand.
                for (const auto &use : boundaryUses)
                    if (use.kind != "data" && use.kind != "clock")
                    {
                        if (!keepDeclaredSymbols() && use.kind == "state_update" && !use.value && use.source &&
                            use.source < flags.size() && tree->contains(use.source) &&
                            (flags[use.source] & demanded) &&
                            !(flags[use.source] & (protectedBoundary | activeState | zero | port)) &&
                            !(aliasFlags[use.source] & ownsLiveOperation))
                            if (const auto *family = deadStateFamily(use.source))
                            {
                                const auto currentOwners = graph.opSemanticIds(family->declaration);
                                const auto relationWork = currentOwners.size() + (use.user ? family->writers.size() : 0);
                                if (deadStateProofWork <= deadStateProofLimit &&
                                    relationWork <= deadStateProofLimit - deadStateProofWork)
                                {
                                    deadStateProofWork += relationWork;
                                    if (std::find(currentOwners.begin(), currentOwners.end(), use.target) != currentOwners.end() &&
                                        (!use.user || std::find(family->writers.begin(), family->writers.end(), use.user) !=
                                            family->writers.end()))
                                    {
                                        // This relation belonged to actual dead
                                        // storage, not an implicit live hold.
                                        aliasFlags[use.source] |= provenDeadStateOwner;
                                        continue;
                                    }
                                }
                            }
                        if (use.source < aliasFlags.size()) aliasFlags[use.source] |= requiredAliasBoundary;
                        if (use.target < aliasFlags.size()) aliasFlags[use.target] |= requiredAliasBoundary;
                    }
                for (const auto &binding : graph.semanticBindings())
                    if (binding.role != core::SemanticBindingRole::Value &&
                        binding.role != core::SemanticBindingRole::Predicate && binding.semantic < aliasFlags.size())
                        aliasFlags[binding.semantic] |= requiredAliasBoundary;
                const auto aliasEligible = [&](core::SemanticId node) {
                    return tree->contains(node) && (flags[node] & demanded) &&
                        !(flags[node] & (protectedBoundary | activeState | zero)) &&
                        (!(flags[node] & state) || (aliasFlags[node] & provenDeadStateOwner)) &&
                        !(aliasFlags[node] & (ownsLiveOperation | requiredAliasBoundary | reclaimedAliasDemand));
                };
                struct SharedAliasUses {
                    struct Target {
                        core::SemanticId node;
                        bool precise;
                    };
                    ValueId value;
                    bool inspected = false;
                    bool complete = true;
                    bool hasProducerPeer = false;
                    std::vector<core::SemanticId> sources;
                    std::vector<Target> targets;
                };
                std::unordered_map<uint32_t, SharedAliasUses> sharedAliasUses;
                if (!keepDeclaredSymbols())
                    for (core::SemanticId node = 1; node < tree->nodeCapacity(); ++node)
                    {
                        if (!aliasEligible(node)) continue;
                        for (const auto anchor : tree->anchors(node))
                        {
                            if (anchor.index >= liveValueMask.size() || !liveValueMask[anchor.index] ||
                                (anchor.index < isPort.size() && isPort[anchor.index])) continue;
                            const ValueId value{anchor.index, anchor.generation, graph.id()};
                            if (graph.valueSemanticIds(value).size() > 1)
                                sharedAliasUses.try_emplace(value.index, SharedAliasUses{value});
                        }
                    }
                for (auto &[index, uses] : sharedAliasUses)
                {
                    const auto definition = graph.valueDef(uses.value);
                    if (!definition || definition.index >= liveOpMask.size() || !liveOpMask[definition.index]) continue;
                    const auto owners = graph.opSemanticIds(definition);
                    std::unordered_set<core::SemanticId> ownerIndex;
                    if (owners.size() > 8) ownerIndex.insert(owners.begin(), owners.end());
                    for (const auto member : graph.valueSemanticIds(uses.value))
                        if (tree->contains(member) && (owners.size() > 8 ? ownerIndex.contains(member) :
                            std::find(owners.begin(), owners.end(), member) != owners.end()))
                        {
                            // A live producer owning its anchored result keeps
                            // ordinary demand; it is not an alias candidate.
                            uses.hasProducerPeer = true;
                            break;
                        }
                }
                struct AliasReferenceKey {
                    uint32_t value, valueGeneration, target, user, userGeneration, operand;
                    bool operator==(const AliasReferenceKey &) const = default;
                    bool operator<(const AliasReferenceKey &other) const {
                        return std::tie(value, valueGeneration, target, user, userGeneration, operand) <
                            std::tie(other.value, other.valueGeneration, other.target, other.user,
                                     other.userGeneration, other.operand);
                    }
                };
                struct AliasReference {
                    AliasReferenceKey key;
                    core::SemanticId source;
                };
                std::vector<AliasReference> aliasReferences;
                // Index only Values with a reclaimable shared identity. A
                // sorted compact table avoids rescanning a large consumer's
                // full reference list once for every input Value.
                if (!sharedAliasUses.empty()) for (const auto &use : boundaryUses)
                {
                    const auto found = sharedAliasUses.find(use.value.index);
                    if (found == sharedAliasUses.end() || !found->second.hasProducerPeer ||
                        use.value != found->second.value || !use.source || !tree->contains(use.source)) continue;
                    if (!use.user)
                        aliasReferences.push_back({{use.value.index, use.value.generation, use.target, 0, 0, 0}, use.source});
                    else if (use.user.index < liveOpMask.size() && liveOpMask[use.user.index])
                    {
                        aliasReferences.push_back({{use.value.index, use.value.generation, use.target,
                            use.user.index, use.user.generation, use.operandIndex}, use.source});
                        if (use.user == graph.valueDef(use.value) && use.operandIndex == noOperand)
                            aliasReferences.push_back({{use.value.index, use.value.generation, use.target, 0, 0, 1}, use.source});
                    }
                }
                std::sort(aliasReferences.begin(), aliasReferences.end(), [](const auto &left, const auto &right) {
                    return left.key == right.key ? left.source < right.source : left.key < right.key;
                });
                aliasReferences.erase(std::unique(aliasReferences.begin(), aliasReferences.end(),
                    [](const auto &left, const auto &right) {
                        return left.key == right.key && left.source == right.source;
                    }), aliasReferences.end());
                const auto aliasReference = [&](const AliasReferenceKey &key) -> std::span<const AliasReference> {
                    const auto found = std::lower_bound(aliasReferences.begin(), aliasReferences.end(), key,
                        [](const auto &reference, const auto &wanted) { return reference.key < wanted; });
                    if (found == aliasReferences.end() || !(found->key == key)) return {};
                    const auto end = std::upper_bound(found, aliasReferences.end(), key,
                        [](const auto &wanted, const auto &reference) { return wanted < reference.key; });
                    return {&*found, static_cast<std::size_t>(end - found)};
                };
                struct AliasSources {
                    std::span<const AliasReference> primary, wildcard;
                    bool precise = false;
                    bool empty() const { return primary.empty() && wildcard.empty(); }
                };
                const auto operandAliasSource = [&](ValueId value, OperationId user, uint32_t operand,
                                                     core::SemanticId target) {
                    AliasSources selected{
                        aliasReference({value.index, value.generation, target,
                            user.index, user.generation, operand}),
                        aliasReference({value.index, value.generation, target,
                            user.index, user.generation, noOperand}), true};
                    if (selected.empty())
                        selected.primary = aliasReference({value.index, value.generation, target, 0, 0, 1});
                    if (selected.empty()) {
                        selected.primary = aliasReference({value.index, value.generation, target, 0, 0, 0});
                        selected.precise = false;
                    }
                    return selected;
                };
                // A projected state payload can reuse a physical computation
                // already owned by its source expression. Split then adds the
                // next-state owner without adding another named operand use.
                // Prove that specific ownership through real state relations,
                // never through a generated Node's spelling.
                using NextPayload = std::unordered_set<OperationId, OperationIdHash>;
                std::unordered_map<core::SemanticId, NextPayload> nextPayloads;
                std::size_t nextPayloadCached = 0, nextPayloadWork = 0;
                constexpr std::size_t nextPayloadNodeLimit = 4096, nextPayloadCacheLimit = 100000;
                constexpr std::size_t nextPayloadOwnerLimit = 16384, nextPayloadWorkLimit = 1000000;
                const auto nextPayloadContains = [&](core::SemanticId target, OperationId wanted) {
                    if (const auto found = nextPayloads.find(target); found != nextPayloads.end())
                        return found->second.contains(wanted);
                    if (nextPayloads.size() >= nextPayloadOwnerLimit || nextPayloadWork >= nextPayloadWorkLimit)
                        return false;
                    auto &covered = nextPayloads[target];
                    const auto owned = tree->operations(target);
                    if (owned.size() > nextPayloadNodeLimit) return false;
                    OperationId stateDeclaration;
                    std::vector<ValueId> pending;
                    for (const auto ref : owned)
                    {
                        if (++nextPayloadWork > nextPayloadWorkLimit) return false;
                        const OperationId writer{ref.index, ref.generation, graph.id()};
                        const auto writerIndex = writer.index < opIndexById.size() ? opIndexById[writer.index] : -1;
                        if (writerIndex < 0 || ops[static_cast<std::size_t>(writerIndex)].id != writer ||
                            writer.index >= liveOpMask.size() ||
                            !liveOpMask[writer.index]) continue;
                        const auto kind = graph.opKind(writer);
                        if (!::wolvrix::lib::dialect::grh::isRegisterWritePortKind(kind)) continue;
                        if (kind != ::wolvrix::lib::dialect::grh::op::registerWritePort) return false;
                        const auto symbolAttribute = graph.opAttrRange(writer).find("regSymbol");
                        const auto symbol = symbolAttribute ? symbolAttribute->value().get<std::string>() : std::nullopt;
                        if (!symbol) return false;
                        const auto storage = regInfos.find(std::string(*symbol));
                        if (storage == regInfos.end() || !storage->second.declOp) return false;
                        const auto declaration = storage->second.declOp;
                        if (graph.opKind(declaration) != ::wolvrix::lib::dialect::grh::op::registerDecl ||
                            !::wolvrix::lib::dialect::grh::stateLogicalType(graph, declaration).shape.empty() ||
                            (stateDeclaration && stateDeclaration != declaration)) return false;
                        stateDeclaration = declaration;
                        bool stateRelation = false;
                        const auto currentOwners = graph.opSemanticIds(declaration);
                        if (currentOwners.size() > nextPayloadWorkLimit - nextPayloadWork) return false;
                        nextPayloadWork += currentOwners.size();
                        for (const auto current : currentOwners)
                            for (const auto index : graph.semanticBoundaryUseIndicesForNode(current))
                            {
                                if (++nextPayloadWork > nextPayloadWorkLimit) return false;
                                const auto &use = boundaryUses[index];
                                if (use.kind == "state_update" && use.source == target && use.target == current &&
                                    !use.value && (!use.user || use.user == writer)) stateRelation = true;
                            }
                        const auto operands = graph.opOperands(writer);
                        if (!stateRelation || operands.size() < 3) return false;
                        pending.push_back(operands[1]);
                    }
                    if (!stateDeclaration) return false; // A hold relation has no live writer.
                    while (!pending.empty())
                    {
                        if (++nextPayloadWork > nextPayloadWorkLimit)
                        { covered.clear(); return false; }
                        const auto value = pending.back();
                        pending.pop_back();
                        const auto operation = graph.valueDef(value);
                        if (!operation || operation.index >= liveOpMask.size() || !liveOpMask[operation.index] ||
                            covered.contains(operation) ||
                            core::operationEffect(graph, operation) != core::OpEffect::Pure) continue;
                        const auto owners = graph.opSemanticIds(operation);
                        if (owners.size() > nextPayloadWorkLimit - nextPayloadWork)
                        { covered.clear(); return false; }
                        nextPayloadWork += owners.size();
                        if (std::find(owners.begin(), owners.end(), target) == owners.end()) continue;
                        if (covered.size() >= nextPayloadNodeLimit ||
                            nextPayloadCached + covered.size() >= nextPayloadCacheLimit)
                        { covered.clear(); return false; }
                        covered.insert(operation);
                        const auto operands = graph.opOperands(operation);
                        if (operands.size() > nextPayloadNodeLimit - pending.size())
                        { covered.clear(); return false; }
                        pending.insert(pending.end(), operands.begin(), operands.end());
                    }
                    nextPayloadCached += covered.size();
                    return covered.contains(wanted);
                };
                const auto inspectSharedAliasUses = [&](ValueId value) -> const SharedAliasUses & {
                    auto &result = sharedAliasUses.at(value.index);
                    if (result.inspected) return result;
                    result.inspected = true;
                    for (const auto &user : graph.valueUsers(value))
                    {
                        if (!liveIncomingPortUses.contains({value.index, user.operation.index,
                                                           static_cast<uint32_t>(user.operandIndex)}))
                            continue;
                        const auto owners = graph.opSemanticIds(user.operation);
                        if (owners.empty()) { result.complete = false; break; }
                        bool missing = false;
                        bool conflictingSources = false;
                        std::optional<core::SemanticId> commonSource;
                        for (const auto target : owners)
                        {
                            // Match the frontend's actual source evidence at
                            // this operand. Keep every known source; a missing
                            // owner is not an empty source set.
                            const auto selected = operandAliasSource(value, user.operation, user.operandIndex, target);
                            result.targets.push_back({target, !selected.empty() && selected.precise});
                            if (selected.empty()) { missing = true; continue; }
                            for (const auto references : {selected.primary, selected.wildcard})
                                for (const auto &reference : references)
                                {
                                    if (commonSource && *commonSource != reference.source) conflictingSources = true;
                                    else if (!commonSource) commonSource = reference.source;
                                    result.sources.push_back(reference.source);
                                }
                        }
                        if (result.complete && missing)
                        {
                            // The next-payload proof only fills an absent owner
                            // from one unambiguous donor, never from a set.
                            if (!commonSource || conflictingSources) result.complete = false;
                            else for (const auto target : owners)
                                if (operandAliasSource(value, user.operation, user.operandIndex, target).empty() &&
                                    !nextPayloadContains(target, user.operation))
                                { result.complete = false; break; }
                            if (result.complete) ++aliasNextFallbackUses;
                        }
                        if (!result.complete) break;
                    }
                    std::sort(result.sources.begin(), result.sources.end());
                    result.sources.erase(std::unique(result.sources.begin(), result.sources.end()), result.sources.end());
                    std::sort(result.targets.begin(), result.targets.end(), [](const auto &left, const auto &right) {
                        return left.node < right.node;
                    });
                    std::size_t targetCount = 0;
                    for (const auto target : result.targets)
                        if (targetCount && result.targets[targetCount - 1].node == target.node)
                            result.targets[targetCount - 1].precise &= target.precise;
                        else result.targets[targetCount++] = target;
                    result.targets.resize(targetCount);
                    if (!result.complete) ++aliasIncompleteValues;
                    return result;
                };
                if (!keepDeclaredSymbols())
                    for (core::SemanticId node = 1; node < tree->nodeCapacity(); ++node)
                    {
                        if (!aliasEligible(node)) continue;
                        bool covered = true;
                        for (const auto anchor : tree->anchors(node))
                        {
                            if (anchor.index >= liveValueMask.size() || !liveValueMask[anchor.index]) continue;
                            const ValueId value{anchor.index, anchor.generation, graph.id()};
                            if ((anchor.index < isPort.size() && isPort[anchor.index]) ||
                                graph.valueSemanticIds(value).size() < 2)
                            { covered = false; break; }
                            const auto found = sharedAliasUses.find(value.index);
                            if (found == sharedAliasUses.end() || !found->second.hasProducerPeer)
                            { covered = false; break; }
                            const auto &uses = inspectSharedAliasUses(value);
                            if (!uses.complete || std::binary_search(uses.sources.begin(), uses.sources.end(), node))
                            { covered = false; break; }
                        }
                        if (!covered) continue;
                        flags[node] &= static_cast<uint8_t>(~demanded);
                        aliasFlags[node] |= reclaimedAliasDemand;
                        if (!demandMasks.empty())
                        {
                            demandMasks[node] = 0;
                            demandedAnchorCounts[node] = 0;
                            anchorWitness[node] = 0;
                        }
                    }
                aliasSharedValues = sharedAliasUses.size();
                aliasNextPayloadWork = nextPayloadWork;
                aliasNextPayloadOps = nextPayloadCached;
                aliasNextPayloadOwners = nextPayloads.size();
                const auto ordinaryLive = [&](core::SemanticId node) {
                    return (flags[node] & (demanded | protectedBoundary | activeState)) != 0;
                };
                const auto live = [&](core::SemanticId node) {
                    return ordinaryLive(node) || (flags[node] & residual) != 0;
                };
                std::vector<core::SemanticId> boundaryQueue;
                std::vector<uint8_t> boundaryQueued;
                if (!boundaryUses.empty()) boundaryQueued.resize(tree->nodeCapacity());
                const auto applyBoundaryUse = [&](std::size_t useIndex, core::SemanticId target) {
                    if (useIndex >= boundaryUses.size()) return;
                    const auto &use = boundaryUses[useIndex];
                    if (use.target != target || !use.source || !use.value.valid() ||
                        use.source >= tree->nodeCapacity() || !tree->contains(use.source) ||
                        use.value.index >= liveValueMask.size() || !liveValueMask[use.value.index])
                        return;
                    const bool incomingAlias = use.value.index < isIncomingPort.size() &&
                        isIncomingPort[use.value.index] &&
                        (use.value.index >= isPortRoot.size() || !isPortRoot[use.value.index]);
                    const bool reclaimedAlias = (aliasFlags[use.source] & reclaimedAliasDemand) != 0;
                    if (!incomingAlias && !reclaimedAlias) return;
                    if (!use.user.valid() && (!reclaimedAlias ||
                        (use.kind != "data" && use.kind != "clock"))) return;
                    if (!use.user.valid() && !incomingAlias && use.kind == "data" &&
                        !(flags[target] & (protectedBoundary | activeState | zero | port | state)) &&
                        !(aliasFlags[target] & requiredAliasBoundary))
                    {
                        const auto found = sharedAliasUses.find(use.value.index);
                        if (found != sharedAliasUses.end() && found->second.value == use.value)
                        {
                            const auto &uses = found->second;
                            const auto covered = std::lower_bound(uses.targets.begin(), uses.targets.end(), target,
                                [](const auto &entry, core::SemanticId wanted) { return entry.node < wanted; });
                            // A named fallback cannot override complete exact
                            // input evidence. A target selected as a source in
                            // its own right still needs its forwarding chain.
                            if (uses.inspected && uses.complete && covered != uses.targets.end() &&
                                covered->node == target && covered->precise &&
                                !std::binary_search(uses.sources.begin(), uses.sources.end(), use.source) &&
                                !std::binary_search(uses.sources.begin(), uses.sources.end(), target)) return;
                        }
                    }
                    if (use.user.valid() && (use.user.index >= liveOpMask.size() ||
                        liveOpMask[use.user.index] == 0)) return;
                    const auto operand = use.operandIndex;
                    if (use.user.valid() && operand != noOperand)
                    {
                        const auto operands = graph.opOperands(use.user);
                        if (operand >= operands.size() || operands[operand] != use.value) return;
                    }
                    if (use.user.valid() &&
                        !liveIncomingPortUses.contains({use.value.index, use.user.index, operand})) return;
                    if (provenanceObserver) {
                        if (use.user.valid())
                            emitProvenanceEdge(EdgeKind::OperationOperand, use.user.index, use.user.generation,
                                use.value.index, use.value.generation,
                                operand == noOperand ? std::optional<uint32_t>{} : operand, {},
                                use.kind == "clock");
                        provenanceObserver->livenessBoundary(use);
                    }
                    const bool wasLive = live(use.source);
                    flags[use.source] |= demanded;
                    if (incomingAlias) flags[use.source] |= port;
                    if (!demandMasks.empty())
                    {
                        demandMasks[use.source] |= liveValueMask[use.value.index];
                        if (!anchorWitness[use.source]) anchorWitness[use.source] = use.value.index;
                        if (!operationWitness[use.source]) operationWitness[use.source] = use.user.index;
                        if (boundaryWitness[use.source] == std::numeric_limits<std::size_t>::max())
                            boundaryWitness[use.source] = useIndex;
                    }
                    if (!wasLive && !boundaryQueued.empty() && !boundaryQueued[use.source])
                    {
                        boundaryQueued[use.source] = 1;
                        boundaryQueue.push_back(use.source);
                    }
                };
                for (std::size_t index = 0; index < boundaryUses.size(); ++index)
                {
                    const auto target = boundaryUses[index].target;
                    if (target && target < tree->nodeCapacity() && tree->contains(target) && live(target))
                        applyBoundaryUse(index, target);
                }
                std::size_t boundaryCursor = 0;
                for (; boundaryCursor < boundaryQueue.size(); ++boundaryCursor)
                {
                    const auto target = boundaryQueue[boundaryCursor];
                    for (const auto index : graph.semanticBoundaryUseIndicesForNode(target))
                        applyBoundaryUse(index, target);
                }
                // An unused scalar identity can own packed reconstruction
                // scaffolds which physically serve a different real state
                // consumer. Prove that consumer before changing any membership.
                if (!keepDeclaredSymbols())
                {
                    std::vector<uint8_t> helperEligible(flags.size());
                    for (core::SemanticId node = 1; node < helperEligible.size(); ++node)
                        helperEligible[node] = tree->contains(node) && !ordinaryLive(node) &&
                            !(flags[node] & (state | zero | port)) && !(aliasFlags[node] & requiredAliasBoundary);
                    if (formalNodes)
                        if (const auto *nodes = std::get_if<std::vector<int64_t>>(&*formalNodes))
                            for (const auto node : *nodes)
                                if (node > 0 && static_cast<uint64_t>(node) < helperEligible.size()) helperEligible[node] = 0;
                    // Even an unused named forwarding relation is not evidence
                    // that its source identity is an implementation-only owner.
                    for (const auto &use : boundaryUses)
                        if (use.source < helperEligible.size()) helperEligible[use.source] = 0;
                    for (const auto &binding : graph.semanticBindings())
                        if (binding.semantic < helperEligible.size() &&
                            ((binding.role != core::SemanticBindingRole::Value &&
                              binding.role != core::SemanticBindingRole::Predicate) ||
                             (binding.value.index < liveValueMask.size() && liveValueMask[binding.value.index])))
                            helperEligible[binding.semantic] = 0;
                    const auto operationLive = [&](OperationId operation) {
                        const auto index = operation.index < opIndexById.size() ? opIndexById[operation.index] : -1;
                        return index >= 0 && ops[static_cast<std::size_t>(index)].id == operation &&
                            operation.index < liveOpMask.size() && liveOpMask[operation.index] != 0;
                    };
                    const auto valueLive = [&](ValueId value) {
                        return value.valid() && value.graph == graph.id() && !value.generation &&
                            value.index < liveValueMask.size() && liveValueMask[value.index] != 0;
                    };
                    const auto ownerEligible = [&](core::SemanticId node) {
                        return node < helperEligible.size() && helperEligible[node] != 0;
                    };
                    detail::StatePayloadOwnership ownership(graph, operationLive, valueLive, ownerEligible);
                    using HelperPlan = decltype(ownership)::Plan;
                    std::vector<HelperPlan> plans;
                    for (const auto &info : ops)
                    {
                        if (!operationLive(info.id) || info.results.size() != 1 || !valueLive(info.results.front()) ||
                            !graph.valueSemanticIds(info.results.front()).empty()) continue;
                        const auto owners = graph.opSemanticIds(info.id);
                        if (owners.empty() || !std::all_of(owners.begin(), owners.end(), ownerEligible)) continue;
                        if (auto plan = ownership.plan(info.id)) plans.push_back(std::move(*plan));
                        if (ownership.exhausted()) break;
                    }
                    stats_.helperOwnershipWork += ownership.work();
                    if (ownership.exhausted())
                    {
                        ++stats_.helperOwnershipBudgetExhaustions;
                        plans.clear(); // Never publish an arbitrary budget-limited subset.
                    }
                    // A shared identity group moves together. A proof for just
                    // one suffix must not strand another live implementation
                    // or choose one of several consumers for the same group.
                    std::unordered_map<core::SemanticId, std::size_t> ownerGroups;
                    std::vector<std::size_t> parents;
                    const auto group = [&](auto &&self, std::size_t index) -> std::size_t {
                        return parents[index] == index ? index : parents[index] = self(self, parents[index]);
                    };
                    std::unordered_map<OperationId, std::size_t, OperationIdHash> plannedOperations;
                    for (std::size_t index = 0; index < plans.size(); ++index)
                    {
                        plannedOperations.emplace(plans[index].operation, index);
                        std::optional<std::size_t> first;
                        for (const auto owner : plans[index].originalOwners)
                        {
                            const auto [entry, inserted] = ownerGroups.emplace(owner, parents.size());
                            if (inserted) parents.push_back(entry->second);
                            const auto root = group(group, entry->second);
                            if (first) parents[root] = group(group, *first);
                            else first = root;
                        }
                    }
                    std::vector<uint8_t> rejectedGroups(parents.size());
                    std::unordered_map<std::size_t, std::pair<core::SemanticId, OperationId>> consumers;
                    for (const auto &plan : plans)
                    {
                        const auto root = group(group, ownerGroups.at(plan.originalOwners.front()));
                        const auto proof = std::pair{plan.consumer, plan.writer};
                        const auto [entry, inserted] = consumers.emplace(root, proof);
                        if (!inserted && entry->second != proof) rejectedGroups[root] = 1;
                    }
                    std::size_t groupWork = 0;
                    bool groupBudgetExhausted = false;
                    for (const auto &[owner, index] : ownerGroups)
                    {
                        const auto root = group(group, index);
                        const auto owned = tree->operations(owner);
                        if (owned.size() > 4096) { rejectedGroups[root] = 1; continue; }
                        if (owned.size() > 100000 - groupWork) { groupBudgetExhausted = true; break; }
                        groupWork += owned.size();
                        for (const auto ref : owned)
                        {
                            const OperationId operation{ref.index, ref.generation, graph.id()};
                            if (operationLive(operation) && !plannedOperations.contains(operation)) rejectedGroups[root] = 1;
                        }
                    }
                    std::erase_if(plans, [&](const auto &plan) {
                        return rejectedGroups[group(group, ownerGroups.at(plan.originalOwners.front()))] != 0;
                    });
                    stats_.helperOwnershipWork += groupWork;
                    if (groupBudgetExhausted)
                    {
                        ++stats_.helperOwnershipBudgetExhaustions;
                        plans.clear();
                    }
                    for (const auto &plan : plans)
                    {
                        const auto owners = graph.opSemanticIds(plan.operation);
                        if (!std::equal(owners.begin(), owners.end(), plan.originalOwners.begin(), plan.originalOwners.end()))
                            throw std::logic_error("DCE helper ownership changed during read-only planning");
                    }
                    for (const auto &plan : plans)
                    {
                        if (auto *observer = graph.semanticExchangeObserver(); observer && !diagnosticOperationRemovalOnly)
                        {
                            const std::string reason = "unanchored_state_payload_helper;consumer=" +
                                std::to_string(plan.consumer) + ";writer=" + std::to_string(plan.writer.index);
                            for (const auto owner : plan.originalOwners)
                                observer->decision(owner, "replace", reason, {&plan.consumer, 1}, {}, {},
                                                   {0, plan.operation.index, plan.writer.index});
                        }
                        graph.setOpSemanticIds(plan.operation, {&plan.consumer, 1});
                        for (const auto owner : plan.originalOwners)
                            aliasFlags[owner] &= static_cast<uint8_t>(~ownsLiveOperation);
                        ++stats_.helperOpsReowned;
                        stats_.helperOwnersReleased += plan.originalOwners.size();
                        graphChanged = true;
                    }
                    if (!plans.empty())
                        for (auto &info : ops)
                        {
                            // The first membership edit can thaw a frozen view.
                            info.operands = graph.opOperands(info.id);
                            info.results = graph.opResults(info.id);
                        }
                }
                // Ordinary demand decides which shared memberships may retire.
                // Discover all uncovered implementations before retaining any
                // residual owner, so operation traversal order cannot choose
                // an arbitrary subset of an uncertain original owner set.
                std::vector<OperationId> uncoveredOperations;
                for (const auto &info : ops)
                {
                    const auto owners = graph.opSemanticIds(info.id);
                    const bool operationLive = info.id.index < liveOpMask.size() && liveOpMask[info.id.index] != 0;
                    if (!ownedOperationCounts.empty())
                        for (const auto node : owners)
                        {
                            if (ownedOperationCounts[node] == std::numeric_limits<uint32_t>::max() ||
                                (operationLive && liveOwnedOperationCounts[node] == std::numeric_limits<uint32_t>::max()))
                                throw std::length_error("too many final owned operations for a SemanticTree Node");
                            ++ownedOperationCounts[node];
                            if (operationLive) ++liveOwnedOperationCounts[node];
                        }
                    if (!operationLive) continue;
                    // Membership and final witnesses now agree. In particular,
                    // retired helper aliases never get stale owned-op starts.
                    for (const auto node : owners)
                    {
                        aliasFlags[node] |= ownsLiveOperation;
                        if (provenanceObserver)
                            emitNodeStart(node, StartKind::OwnedOperation, info.id.index,
                                info.id.generation, static_cast<uint32_t>(owners.size()));
                        if (!demandMasks.empty())
                        {
                            demandMasks[node] |= liveOpMask[info.id.index];
                            if (!operationWitness[node]) operationWitness[node] = info.id.index;
                        }
                    }
                    if (!owners.empty() && std::none_of(owners.begin(), owners.end(), ordinaryLive))
                        uncoveredOperations.push_back(info.id);
                }
                for (const auto operation : uncoveredOperations)
                {
                    const auto owners = graph.opSemanticIds(operation);
                    if (provenanceObserver)
                        provenanceObserver->livenessResidual({operation, owners});
                    for (const auto node : owners)
                    {
                        flags[node] |= residual;
                        if (!boundaryQueued.empty() && !boundaryQueued[node])
                        {
                            boundaryQueued[node] = 1;
                            boundaryQueue.push_back(node);
                        }
                    }
                }
                // Residual Nodes can themselves consume exact input aliases.
                // Their boundary dependencies become live only after the
                // simultaneous residual decision above.
                for (; boundaryCursor < boundaryQueue.size(); ++boundaryCursor)
                {
                    const auto target = boundaryQueue[boundaryCursor];
                    for (const auto index : graph.semanticBoundaryUseIndicesForNode(target))
                        applyBoundaryUse(index, target);
                }
                if (provenanceObserver) for (const auto &binding : graph.semanticBindings())
                {
                    if (binding.semantic >= flags.size() || !tree->contains(binding.semantic) ||
                        !live(binding.semantic) ||
                        !(binding.sourceWidth == 0 ||
                          std::find(binding.shape.begin(), binding.shape.end(), 0) != binding.shape.end()))
                        continue;
                    provenanceObserver->livenessBinding(binding);
                }
                for (core::SemanticId node = 1; node < tree->nodeCapacity(); ++node)
                {
                    if (!tree->contains(node)) continue;
                    if (live(node))
                    {
                        if (provenanceObserver)
                            for (const auto anchor : tree->anchors(node))
                            {
                                const bool incomingAlias = anchor.index < isIncomingPort.size() &&
                                    isIncomingPort[anchor.index] &&
                                    (anchor.index >= isPortRoot.size() || !isPortRoot[anchor.index]);
                                if (!incomingAlias && anchor.index < liveValueMask.size() &&
                                    liveValueMask[anchor.index] != 0)
                                    emitNodeStart(node, StartKind::Anchor, anchor.index, anchor.generation);
                            }
                        if (provenanceObserver && anchorWitness[node] == 0 &&
                            operationWitness[node] == 0 && boundaryWitness[node] ==
                                std::numeric_limits<std::size_t>::max() && (flags[node] & zero) == 0)
                            emitNodeStart(node, StartKind::Unresolved, 0, 0);
                        if (!demandMasks.empty())
                        {
                            const auto anchor = anchorWitness[node];
                            const auto requesting = anchor ? valueDemandedBy[anchor] : 0;
                            core::SemanticId consumer = 0;
                            if (requesting)
                            {
                                const auto owners = graph.opSemanticIds(OperationId{requesting, 0, graph.id()});
                                if (owners.size() == 1 && owners[0] != node && live(owners[0])) consumer = owners[0];
                            }
                            const bool sharedAnchor = anchor &&
                                graph.valueSemanticIds(ValueId{anchor, 0, graph.id()}).size() > 1;
                            retainedEvidence.push_back({node, demandMasks[node], static_cast<uint8_t>(
                                (flags[node] & residual) ? 7 : (flags[node] & zero) ? 1 : (flags[node] & port) ? 2 :
                                (flags[node] & protectedBoundary) ? 3 : (flags[node] & demanded) ?
                                    sharedAnchor ? 6 : 4 : 5),
                                anchor, operationWitness[node], requesting, consumer, boundaryWitness[node],
                                activeStateOperation[node], activeStateClockOperand[node], activeStateClockValue[node],
                                effectRootOperation[node], effectRootOperandCount[node], effectRootClockOperand[node],
                                effectRootClockValue[node]});
                        }
                        continue;
                    }
                    retiredNodes.push_back(node);
                    retirementKinds.push_back(((flags[node] & state) && !(flags[node] & activeState)) ?
                        (!memoryNodes.empty() && memoryNodes[node]) ? 3 : 1 :
                        (flags[node] & anchored) ? 2 : 0);
                    if (!ownedOperationCounts.empty())
                        deletionEvidence.push_back({anchorCounts[node], demandedAnchorCounts[node],
                            ownedOperationCounts[node], liveOwnedOperationCounts[node],
                            static_cast<bool>(flags[node] & port), static_cast<bool>(flags[node] & protectedBoundary),
                            static_cast<bool>(flags[node] & state), !memoryNodes.empty() && memoryNodes[node],
                            static_cast<bool>(flags[node] & zero)});
                    retiredNameBytes += tree->name(node).size();
                }
            }
            if (auto *observer = graph.semanticExchangeObserver(); observer && !diagnosticOperationRemovalOnly)
            {
                for (std::size_t i = 0; i < retiredNodes.size(); ++i)
                    observer->decision(retiredNodes[i], "delete", retirementKinds[i] == 3 ? "memory_without_live_ports" :
                        retirementKinds[i] == 1 ? "dead_state_family" :
                        retirementKinds[i] == 2 ? "dead_owner_anchor" : "no_observable_node_demand",
                        {}, {}, {}, {}, deletionEvidence[i]);
                std::unordered_map<uint64_t, std::string> reasons;
                for (const auto &evidence : retainedEvidence)
                {
                    const uint64_t key = (static_cast<uint64_t>(evidence.kind) << 32) | evidence.mask;
                    auto [found, inserted] = reasons.try_emplace(key);
                    if (inserted)
                        found->second = evidence.kind == 1 ? "root:zero_width" : evidence.kind == 2 ? "root:port" :
                            std::string(evidence.kind == 3 ? "effect:" : evidence.kind == 4 ? "demand:" :
                                evidence.kind == 6 ? "shared_anchor_demand:" :
                                evidence.kind == 7 ? "residual:" : "implementation:") +
                                maskToKey(evidence.mask);
                    const auto witnesses = evidence.consumer ? std::span<const core::SemanticId>(&evidence.consumer, 1) :
                        std::span<const core::SemanticId>{};
                    std::string reason = found->second;
                    if (evidence.boundaryUseIndex != std::numeric_limits<std::size_t>::max())
                    {
                        const auto &use = boundaryUses[evidence.boundaryUseIndex];
                        reason += ";boundary_source=" + std::to_string(use.source) +
                            ";boundary_target=" + std::to_string(use.target) +
                            ";boundary_value=" + std::to_string(use.value.index) +
                            ";boundary_user=" + std::to_string(use.user.index) +
                            ";boundary_operand_index=" + std::to_string(use.operandIndex) +
                            ";boundary_kind=" + use.kind;
                    }
                    if (evidence.activeStateOperation)
                        reason += ";active_state_operation=" + std::to_string(evidence.activeStateOperation) +
                            ";active_state_clock_operand=" + std::to_string(evidence.activeStateClockOperand) +
                            ";active_state_clock_value=" + std::to_string(evidence.activeStateClockValue);
                    if (evidence.effectRootOperation)
                        reason += ";effect_root_operation=" + std::to_string(evidence.effectRootOperation) +
                            ";effect_root_kind=system_task;effect_root_operand_count=" +
                            std::to_string(evidence.effectRootOperandCount) +
                            ";effect_root_clock_operand=" + std::to_string(evidence.effectRootClockOperand) +
                            ";effect_root_clock_value=" + std::to_string(evidence.effectRootClockValue);
                    observer->decision(evidence.node, "retain", reason, witnesses, {}, {},
                        {evidence.anchor, evidence.operation, evidence.demandingOperation});
                }
            }
            // Decide physical group removal only after the liveness fixed
            // point. Earlier work items can cover only part of the final demand.
            const auto keepsSemanticOwner = [&](std::span<const core::SemanticId> owners) {
                return owners.empty() || std::any_of(owners.begin(), owners.end(), [&](auto owner) {
                    return !std::binary_search(retiredNodes.begin(), retiredNodes.end(), owner);
                });
            };
            bool arrayUpdateRewritten = false;
            for (const auto &[opIndex, demand] : arrayUpdateDemands)
            {
                if (opIndex >= liveOpMask.size() || liveOpMask[opIndex] == 0 || demand.width <= 0)
                    continue;
                const auto infoIndex = opIndexById[opIndex];
                const auto operation = ops[static_cast<std::size_t>(infoIndex)].id;
                std::vector<uint8_t> retained(demand.groups.size(), 0);
                const auto baseRegion = propagateCombArrayUpdateDemand(demand, liveOpRegion[opIndex],
                    [](ValueId, const LiveRegion &, uint32_t) {}, &retained);
                std::vector<ValueId> operands{demand.base};
                std::vector<std::size_t> oldIndices{demand.baseOperand};
                std::vector<int64_t> counts;
                for (std::size_t i = demand.firstGroup; i < demand.groups.size(); ++i)
                {
                    if (!retained[i]) continue;
                    const auto &group = demand.groups[i];
                    operands.push_back(group.enable);
                    operands.insert(operands.end(), group.indices.begin(), group.indices.end());
                    operands.push_back(group.data);
                    for (std::size_t index = 0; index < group.indices.size() + 2; ++index)
                        oldIndices.push_back(group.operandOffset + index);
                    counts.push_back(static_cast<int64_t>(group.indices.size()));
                }
                // Even an entirely overwritten base is structurally required
                // by CombArrayUpdate. Give it a defined, owner-local zero rather
                // than leave an erased producer behind that operand.
                const bool needsDefinedBase = baseRegion.empty() && !counts.empty();
                const auto oldBaseDef = graph.valueDef(demand.base);
                const auto owners = graph.opSemanticIds(operation);
                const std::vector<wolvrix::lib::core::SemanticId> ownerIds(owners.begin(), owners.end());
                const auto zeroOwners = oldBaseDef.valid() ? graph.opSemanticIds(oldBaseDef) :
                    std::span<const wolvrix::lib::core::SemanticId>{};
                const bool hasZeroBase = needsDefinedBase && oldBaseDef.valid() &&
                    graph.opKind(oldBaseDef) == ::wolvrix::lib::dialect::grh::op::constant &&
                    detail::constantIndex(graph, demand.base) == 0 &&
                    keepsSemanticOwner(zeroOwners) &&
                    std::all_of(ownerIds.begin(), ownerIds.end(), [&](auto owner) {
                        return std::find(zeroOwners.begin(), zeroOwners.end(), owner) != zeroOwners.end();
                    });
                if (needsDefinedBase && hasZeroBase)
                {
                    liveValueMask[demand.base.index] |= liveOpMask[opIndex];
                    liveOpMask[oldBaseDef.index] |= liveOpMask[opIndex];
                }
                if (counts.size() == demand.groups.size() && (!needsDefinedBase || hasZeroBase)) continue;
                if (needsDefinedBase && !hasZeroBase)
                {
                    const auto zero = graph.createValue(graph.valueLogicalType(demand.base));
                    const auto constant = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::constant);
                    graph.setAttr(constant, "constValue", std::string("0"));
                    graph.addResult(constant, zero);
                    if (!ownerIds.empty()) graph.setOpSemanticIds(constant, ownerIds);
                    operands[0] = zero;
                    oldIndices[0] = std::numeric_limits<std::size_t>::max();
                    if (zero.index >= liveValueMask.size())
                    {
                        liveValueMask.resize(static_cast<std::size_t>(zero.index) + 1);
                        liveValueRegion.resize(liveValueMask.size());
                    }
                    if (constant.index >= liveOpMask.size())
                    {
                        liveOpMask.resize(static_cast<std::size_t>(constant.index) + 1);
                        liveOpRegion.resize(liveOpMask.size());
                    }
                    liveValueMask[zero.index] = liveOpMask[opIndex];
                    liveOpMask[constant.index] = liveOpMask[opIndex];
                }
                if (auto *observer = graph.semanticExchangeObserver();
                    observer && !diagnosticOperationRemovalOnly && !ownerIds.empty())
                {
                    std::string reason = "array_update_group_pruning;demand=";
                    if (liveOpRegion[opIndex].all()) reason += "all";
                    else for (const auto [begin, end] : liveOpRegion[opIndex].ranges())
                        reason += "[" + std::to_string(begin) + "," + std::to_string(end) + ")";
                    if (needsDefinedBase) reason += ";base=defined_zero";
                    else if (demand.firstGroup != 0)
                        reason += ";base=whole_group_" + std::to_string(demand.firstGroup - 1);
                    for (std::size_t i = 0; i < demand.groups.size(); ++i)
                    {
                        if (retained[i]) continue;
                        const auto &group = demand.groups[i];
                        reason += ";group=" + std::to_string(i) + ":";
                        if (i + 1 == demand.firstGroup) reason += "rebased_whole";
                        else if (i < demand.firstGroup) reason += "overwritten";
                        else if (group.enableValue == 0) reason += "disabled";
                        else if (group.outOfBounds) reason += "index_out_of_bounds";
                        else if (group.staticTarget &&
                                 mapPackedOperandRegion(liveOpRegion[opIndex], group.offset, group.width).empty())
                            reason += "disjoint";
                        else reason += "overwritten";
                        if (group.staticTarget)
                            reason += "@" + std::to_string(group.offset) + ":" + std::to_string(group.width);
                    }
                    for (const auto owner : ownerIds)
                        observer->decision(owner, "replace", reason, {}, {}, {}, {0, operation.index, 0});
                }
                replaceDceOperands(graph, operation, operands, oldIndices, "array_update_group_pruning");
                if (counts.empty())
                {
                    graph.setOpKind(operation, ::wolvrix::lib::dialect::grh::op::assign);
                    graph.eraseAttr(operation, "indexCounts");
                }
                else graph.setAttr(operation, "indexCounts", std::move(counts));
                graphChanged = true;
                arrayUpdateRewritten = true;
            }
            // The first mutation thaws frozen storage, invalidating every
            // borrowed operand/result span, including otherwise untouched ops.
            if (arrayUpdateRewritten)
                for (auto &info : ops)
                {
                    info.kind = graph.opKind(info.id);
                    info.operands = graph.opOperands(info.id);
                    info.results = graph.opResults(info.id);
                }
            // Packed/array demand can leave structurally required lanes with
            // no observable contribution. Replace those operand slots before
            // deleting their pure or state-read producers, keeping IR and native
            // dependency traversal free of newly undriven placeholders.
            struct DeadOperandPlaceholder
            {
                ValueId original;
                std::vector<wolvrix::lib::core::ValueUser> users;
            };
            std::vector<DeadOperandPlaceholder> placeholders;
            for (const auto &info : ops)
            {
                if (info.id.index < liveOpMask.size() && liveOpMask[info.id.index] != 0) continue;
                if (info.results.empty()) continue;
                for (const auto value : info.results)
                {
                    if (graph.valueWidth(value) <= 0 || graph.valueType(value) != wolvrix::lib::core::ValueType::Logic ||
                        graph.valueIsInput(value) || graph.valueIsOutput(value) || graph.valueIsInout(value) ||
                        (value.index < liveValueMask.size() && liveValueMask[value.index] != 0)) continue;
                    DeadOperandPlaceholder placeholder{value, {}};
                    for (const auto user : graph.valueUsers(value))
                        if (user.operation.index < liveOpMask.size() && liveOpMask[user.operation.index] != 0)
                            placeholder.users.push_back(user);
                    if (placeholder.users.empty()) continue;
                    const auto effect = wolvrix::lib::core::operationEffect(graph, info.id);
                    if (effect != wolvrix::lib::core::OpEffect::Pure &&
                        effect != wolvrix::lib::core::OpEffect::ReadState) continue;
                    // Reuse already materialized internal zeros on a second
                    // DCE. They carry no named anchor and no demanded bits.
                    if (info.kind == ::wolvrix::lib::dialect::grh::op::constant &&
                        graph.valueSemanticIds(value).empty() && detail::constantIndex(graph, value) == 0)
                    {
                        const auto owners = graph.opSemanticIds(info.id);
                        // Split can share a zero across many Node owners.
                        // Build one membership index rather than scan that
                        // owner vector once for every user's owner.
                        std::unordered_set<wolvrix::lib::core::SemanticId> ownerIndex;
                        if (owners.size() > 8)
                        {
                            ownerIndex.reserve(owners.size());
                            ownerIndex.insert(owners.begin(), owners.end());
                        }
                        const bool allUsersOwned = std::all_of(placeholder.users.begin(), placeholder.users.end(),
                            [&](const auto user) {
                                const auto userOwners = graph.opSemanticIds(user.operation);
                                return std::all_of(userOwners.begin(), userOwners.end(), [&](auto owner) {
                                    return owners.size() > 8 ? ownerIndex.contains(owner) :
                                        std::find(owners.begin(), owners.end(), owner) != owners.end();
                                });
                            });
                        if (allUsersOwned && keepsSemanticOwner(owners))
                        {
                            for (const auto user : placeholder.users)
                                liveOpMask[info.id.index] |= liveOpMask[user.operation.index];
                            liveValueMask[value.index] |= liveOpMask[info.id.index];
                            continue;
                        }
                    }
                    placeholders.push_back(std::move(placeholder));
                }
            }
            struct DeadOperandRewrite
            {
                OperationId operation;
                std::vector<ValueId> operands;
                std::vector<std::size_t> oldIndices;
            };
            std::vector<DeadOperandRewrite> operandRewrites;
            std::unordered_map<uint32_t, std::size_t> rewriteByOperation;
            using ZeroTypeKey = std::tuple<core::ValueType, int32_t, bool, core::LogicDomain,
                                           std::vector<int64_t>>;
            struct DefinedZero
            {
                ValueId value;
                OperationId operation;
                std::vector<core::SemanticId> owners;
            };
            std::map<ZeroTypeKey, DefinedZero> definedZeros;
            for (const auto &placeholder : placeholders)
            {
                std::vector<wolvrix::lib::core::SemanticId> owners;
                for (const auto user : placeholder.users)
                    for (const auto owner : graph.opSemanticIds(user.operation)) owners.push_back(owner);
                std::sort(owners.begin(), owners.end());
                owners.erase(std::unique(owners.begin(), owners.end()), owners.end());
                const auto type = graph.valueLogicalType(placeholder.original);
                const ZeroTypeKey key{type.kind, type.width, type.isSigned, type.domain, type.shape};
                const auto [zeroEntry, zeroInserted] = definedZeros.try_emplace(key);
                auto &definedZero = zeroEntry->second;
                if (zeroInserted)
                {
                    definedZero.value = graph.createValue(type);
                    definedZero.operation = graph.createTemporaryOperation(::wolvrix::lib::dialect::grh::op::constant);
                    graph.setAttr(definedZero.operation, "constValue", std::string("0"));
                    graph.addResult(definedZero.operation, definedZero.value);
                }
                definedZero.owners.insert(definedZero.owners.end(), owners.begin(), owners.end());
                const auto zero = definedZero.value;
                for (const auto user : placeholder.users)
                {
                    const auto [found, inserted] = rewriteByOperation.emplace(user.operation.index, operandRewrites.size());
                    if (inserted)
                    {
                        const auto original = graph.opOperands(user.operation);
                        DeadOperandRewrite rewrite{user.operation, {original.begin(), original.end()}, {}};
                        rewrite.oldIndices.reserve(original.size());
                        for (std::size_t index = 0; index < original.size(); ++index) rewrite.oldIndices.push_back(index);
                        operandRewrites.push_back(std::move(rewrite));
                    }
                    auto &rewrite = operandRewrites[found->second];
                    rewrite.operands[user.operandIndex] = zero;
                    rewrite.oldIndices[user.operandIndex] = std::numeric_limits<std::size_t>::max();
                }
                if (auto *observer = graph.semanticExchangeObserver();
                    observer && !diagnosticOperationRemovalOnly && !owners.empty())
                {
                    const auto reason = "undemanded_operand_defined_zero;value=" +
                        std::to_string(placeholder.original.index);
                    for (const auto owner : owners)
                        for (const auto user : placeholder.users)
                            observer->decision(owner, "replace", reason, {}, {}, {}, {0, user.operation.index, 0});
                }
                graphChanged = true;
            }
            for (auto &[type, zero] : definedZeros)
            {
                std::sort(zero.owners.begin(), zero.owners.end());
                zero.owners.erase(std::unique(zero.owners.begin(), zero.owners.end()), zero.owners.end());
                if (!zero.owners.empty()) graph.setOpSemanticIds(zero.operation, zero.owners);
            }
            for (const auto &rewrite : operandRewrites)
                replaceDceOperands(graph, rewrite.operation, rewrite.operands, rewrite.oldIndices,
                                   "undemanded_operand_defined_zero");
            if (!placeholders.empty())
                for (auto &info : ops)
                {
                    info.operands = graph.opOperands(info.id);
                    info.results = graph.opResults(info.id);
                }
            ingest::node::DeadRootBatch deadRoots(graph);
            if (auto *observer = graph.semanticExchangeObserver(); observer && !diagnosticOperationRemovalOnly) {
                std::vector<OperationId> removedOperations;
                for (const auto &info : ops)
                    if (info.id.valid() && (info.id.index >= liveOpMask.size() || liveOpMask[info.id.index] == 0))
                        removedOperations.push_back(info.id);
                observer->prepareOperationRemovals(removedOperations, retiredNodes);
            }
            for (const auto &info : ops)
            {
                if (info.id.valid() && info.id.index < liveOpMask.size() && liveOpMask[info.id.index] != 0)
                {
                    continue;
                }
                deadRoots.record(info.id);
                if (graph.eraseOpUnchecked(info.id))
                {
                    graphChanged = true;
                    ++stats_.opsRemoved;
                }
            }
            deadRoots.flush();

            std::vector<ValueId> deadValues;
            for (const auto valueId : valueOrder)
            {
                if (!valueId.valid())
                {
                    continue;
                }
                if (graph.valueIsInput(valueId) || graph.valueIsOutput(valueId) ||
                    graph.valueIsInout(valueId))
                {
                    continue;
                }
                if (valueId.index < liveValueMask.size() && liveValueMask[valueId.index] != 0)
                {
                    continue;
                }
                if (keepDeclaredSymbols() && valueId.index < isDeclaredValue.size() &&
                    isDeclaredValue[valueId.index] != 0)
                {
                    continue;
                }
                if (!graph.valueUsers(valueId).empty())
                {
                    continue;
                }
                const OperationId defOp = graph.valueDef(valueId);
                if (defOp.valid() && defOp.index < liveOpMask.size() && liveOpMask[defOp.index] != 0)
                {
                    continue;
                }
                deadValues.push_back(valueId);
            }
            for (const auto valueId : deadValues)
            {
                if (graph.eraseValueUnchecked(valueId))
                {
                    graphChanged = true;
                    ++stats_.valuesRemoved;
                }
            }

            const auto semanticTimingStart = std::chrono::steady_clock::now();
            const auto removalMs = static_cast<std::size_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                semanticTimingStart - removalTimingStart).count());
            stats_.removalMs += removalMs;
            if (!retiredNodes.empty()) graph.replaceSemanticNodes(retiredNodes, {});
            auto semanticStats = graph.pruneSemanticTree();
            semanticStats.removedNodes += retiredNodes.size();
            semanticStats.removedNameBytes += retiredNameBytes;
            if (nodeTrace)
            {
                nodeTrace->commit();
                nodeTrace->finish();
            }
            const auto semanticPruneMs = static_cast<std::size_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - semanticTimingStart).count());
            stats_.semanticPruneMs += semanticPruneMs;
            stats_.semanticNodesRemoved += semanticStats.removedNodes;
            stats_.semanticNameBytesRemoved += semanticStats.removedNameBytes;
            stats_.semanticNodesRetained += semanticStats.retainedNodes;
            stats_.semanticIndirectNodesRetained += semanticStats.retainedIndirectNodes;
            stats_.semanticIds += semanticStats.semanticIds;
            const bool semanticChanged = semanticStats.removedNodes != 0;
            if (!options_.outputKey.empty())
            {
                std::ostringstream phase;
                phase << "{\"graph\":\"" << jsonEscape(graph.symbol()) << "\",";
                phase << "\"analysisMs\":" << analysisMs << ",\"removalMs\":" << removalMs
                      << ",\"semanticPruneMs\":" << semanticPruneMs << ",";
                phase << "\"semantic\":{\"nodesRemoved\":" << semanticStats.removedNodes
                      << ",\"nameBytesRemoved\":" << semanticStats.removedNameBytes
                      << ",\"nodesRetained\":" << semanticStats.retainedNodes
                      << ",\"indirectNodesRetained\":" << semanticStats.retainedIndirectNodes
                      << ",\"ids\":" << semanticStats.semanticIds << "},";
                phase << "\"aliasProof\":{\"sharedValues\":" << aliasSharedValues
                      << ",\"incompleteValues\":" << aliasIncompleteValues
                      << ",\"nextFallbackUses\":" << aliasNextFallbackUses
                      << ",\"nextPayloadWork\":" << aliasNextPayloadWork
                      << ",\"nextPayloadCachedOps\":" << aliasNextPayloadOps
                      << ",\"nextPayloadOwners\":" << aliasNextPayloadOwners << "},";
                phase << "\"helperOwnership\":{\"operations\":" << stats_.helperOpsReowned
                      << ",\"releasedMemberships\":" << stats_.helperOwnersReleased
                      << ",\"work\":" << stats_.helperOwnershipWork
                      << ",\"budgetExhaustions\":" << stats_.helperOwnershipBudgetExhaustions << "}}";
                setSessionValue(options_.outputKey + ".phase", phase.str(), "stats");
            }

            anyChanged = anyChanged || graphChanged || semanticChanged;
            if (graphChanged || semanticChanged) ++changedGraphs;
            if (graphChanged) changedGraphNames.insert(entry.first);
        }

        result.changed = anyChanged;
        result.failed = false;
        if (dirty) {
            for (const auto& graph : changedGraphNames)
                dirty->enqueue("redundant-elim", graph);
        }
        stats_.graphs = graphCount;
        stats_.changedGraphs = changedGraphs;
        std::string message = "graphs=" + std::to_string(graphCount);
        message.append(", changedGraphs=");
        message.append(std::to_string(changedGraphs));
        message.append(result.changed ? ", changed=true" : ", changed=false");
        logDebug(std::move(message));
        if (std::getenv("WOLVRIX_SIMPLIFY_PHASE_TIMING") != nullptr)
        {
            std::fprintf(stderr, "[simplify-phase] pass=dead-code-elim %lldms\n",
                         static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                                    std::chrono::steady_clock::now() - timingStart)
                                                    .count()));
            std::fprintf(stderr,
                         "[dce-phase] analysis_ms=%zu removal_ms=%zu semantic_prune_ms=%zu "
                         "semantic_nodes_removed=%zu semantic_name_bytes_removed=%zu semantic_ids=%zu\n",
                         stats_.analysisMs, stats_.removalMs, stats_.semanticPruneMs,
                         stats_.semanticNodesRemoved, stats_.semanticNameBytesRemoved, stats_.semanticIds);
        }
        return result;
    }

} // namespace wolvrix::lib::transform
