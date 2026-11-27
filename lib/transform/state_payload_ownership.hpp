#ifndef WOLVRIX_TRANSFORM_STATE_PAYLOAD_OWNERSHIP_HPP
#define WOLVRIX_TRANSFORM_STATE_PAYLOAD_OWNERSHIP_HPP

#include "core/wolvrix.hpp"
#include "dialect/grh/builders.hpp"
#include "core/op_definition.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace wolvrix::lib::transform::detail {

// Plan only membership edits. The caller publishes the complete plan after
// analysis, so no borrowed graph span survives a mutableStore()/observer call.
template<typename LiveOperation, typename LiveValue, typename EligibleOwner>
class StatePayloadOwnership {
    using OperationId = core::OperationId;
    using ValueId = core::ValueId;
    using SemanticId = core::SemanticId;
    using Kind = core::OperationKind;
    struct Proof {
        SemanticId consumer = 0;
        OperationId writer;
        bool operator==(const Proof &) const = default;
    };
    struct Cached { uint8_t status = 0; Proof proof; };
    struct SourceCurrent { SemanticId current = 0; bool conflict = false; };
    struct SourceBinding { OperationId writer; ValueId value; bool conflict = false; };
    const core::Graph &graph_;
    LiveOperation liveOperation_;
    LiveValue liveValue_;
    EligibleOwner eligibleOwner_;
    std::unordered_map<OperationId, Cached, core::OperationIdHash> cache_;
    std::unordered_map<OperationId, std::vector<std::pair<SemanticId, ValueId>>, core::OperationIdHash> nextBindings_;
    std::unordered_map<SemanticId, SourceCurrent> sourceCurrents_;
    std::unordered_map<SemanticId, SourceBinding> sourceBindings_;
    std::size_t work_ = 0;
    bool exhausted_ = false;

    bool step(std::size_t count = 1) {
        if (exhausted_ || count > 100000 - work_) {
            exhausted_ = true;
            return false;
        }
        work_ += count;
        return true;
    }
    static bool reconstruction(Kind kind) {
        return kind == wolvrix::lib::dialect::grh::op::assign || kind == wolvrix::lib::dialect::grh::op::concat ||
               kind == wolvrix::lib::dialect::grh::op::arrayCreate || kind == wolvrix::lib::dialect::grh::op::sliceStatic || kind == wolvrix::lib::dialect::grh::op::mux;
    }
    std::optional<std::string> storageSymbol(OperationId writer) const {
        const auto attr = graph_.opAttrRange(writer).find("regSymbol");
        const auto text = attr ? attr->value().template get<std::string>() : std::nullopt;
        return text ? std::optional<std::string>{*text} : std::nullopt;
    }
    Proof writerProof(OperationId writer, std::size_t slot, ValueId value) {
        const auto kind = graph_.opKind(writer);
        if (kind != wolvrix::lib::dialect::grh::op::registerWritePort && kind != wolvrix::lib::dialect::grh::op::registerWriteArrayPort) return {};
        const auto indices = kind == wolvrix::lib::dialect::grh::op::registerWriteArrayPort ? ::wolvrix::lib::dialect::grh::arrayPortIndexCount(graph_, writer) :
            std::optional<std::size_t>{0};
        const auto operands = graph_.opOperands(writer);
        if (!indices || slot != 1 + *indices || slot >= operands.size() || operands[slot] != value) return {};
        const auto owners = graph_.opSemanticIds(writer);
        if (owners.size() != 1 || !step(owners.size())) return {};
        const auto consumer = owners.front();
        const auto *tree = graph_.semanticTree();
        if (!tree || !tree->contains(consumer)) return {};
        const auto symbol = storageSymbol(writer);
        if (!symbol) return {};
        const auto declaration = graph_.findOperation(*symbol);
        if (!declaration || !liveOperation_(declaration) || graph_.opKind(declaration) != wolvrix::lib::dialect::grh::op::registerDecl) return {};
        const auto current = graph_.opSemanticIds(declaration);
        if (current.empty() || !step(current.size())) return {};
        bool relation = false;
        for (const auto owner : current)
            for (const auto row : graph_.semanticBoundaryUseIndicesForNode(owner)) {
                if (!step()) return {};
                const auto &use = graph_.semanticBoundaryUses()[row];
                if (use.kind == "state_update" && use.source == consumer && use.target == owner &&
                    use.user == writer && !use.value) relation = true;
            }
        // A source-scope relation can recover a writer only from a single real
        // owned state duty. The source index also rejects another current which
        // cannot be seen through the declaration's target-indexed references.
        const bool sourceScope = !relation;
        if (sourceScope) {
            if (!step(2)) return {};
            const auto source = sourceCurrents_.find(consumer);
            if (current.size() != 1 || !tree->contains(current.front()) || source == sourceCurrents_.end() ||
                source->second.conflict || source->second.current != current.front()) return {};
            if (const auto binding = sourceBindings_.find(consumer); binding != sourceBindings_.end())
                if (binding->second.conflict || binding->second.writer != writer || binding->second.value != value) return {};
        }
        const auto owned = tree->operations(consumer);
        if (owned.size() > 4096 || !step(owned.size())) return {};
        bool ownsWriter = false;
        for (const auto ref : owned) {
            const OperationId operation{ref.index, ref.generation, graph_.id()};
            if (!liveOperation_(operation)) continue;
            if (::wolvrix::lib::dialect::grh::isRegisterWritePortKind(graph_.opKind(operation)) && storageSymbol(operation) != symbol) return {};
            if (sourceScope && operation != writer && core::operationEffect(graph_, operation) != core::OpEffect::Pure)
                return {};
            ownsWriter |= operation == writer;
        }
        if (sourceScope && !ownsWriter) return {};
        // Missing transient bindings are allowed only because the native
        // writer/current/declaration relationship above already proves context.
        if (const auto bindings = nextBindings_.find(writer); bindings != nextBindings_.end())
            for (const auto &[owner, boundValue] : bindings->second)
                if (!step() || owner != consumer || boundValue != value) return {};
        return {consumer, writer};
    }
    Proof prove(OperationId operation, unsigned depth) {
        if (!step() || !liveOperation_(operation)) return {};
        if (depth > 64) { exhausted_ = true; return {}; }
        if (const auto found = cache_.find(operation); found != cache_.end())
            return found->second.status == 2 ? found->second.proof : Proof{};
        if (cache_.size() >= 4096) { exhausted_ = true; return {}; }
        if (!reconstruction(graph_.opKind(operation)) ||
            core::operationEffect(graph_, operation) != core::OpEffect::Pure) return {};
        cache_.emplace(operation, Cached{1, {}});
        const auto finish = [&](Proof proof) {
            auto &cached = cache_.at(operation);
            cached = {static_cast<uint8_t>(proof.consumer ? 2 : 3), proof};
            return proof;
        };
        const auto results = graph_.opResults(operation);
        const auto owners = graph_.opSemanticIds(operation);
        if (results.size() != 1 || owners.empty() || owners.size() > 1024 || !step(owners.size())) return finish({});
        const auto value = results.front();
        if (!liveValue_(value) || graph_.valueIsInput(value) || graph_.valueIsOutput(value) || graph_.valueIsInout(value))
            return finish({});
        const bool candidate = std::all_of(owners.begin(), owners.end(), eligibleOwner_);
        if (candidate && !graph_.valueSemanticIds(value).empty()) return finish({});
        // A foreign reconstruction is accepted only as an existing single-owner
        // part of the final next consumer. Its owner must match the writer proof.
        if (!candidate && owners.size() != 1) return finish({});
        const auto users = graph_.valueUsers(value);
        if (!step(users.size())) return finish({});
        Proof result;
        for (const auto &user : users) {
            if (!liveOperation_(user.operation)) continue;
            const auto operands = graph_.opOperands(user.operation);
            if (user.operandIndex >= operands.size() || operands[user.operandIndex] != value) return finish({});
            auto next = writerProof(user.operation, user.operandIndex, value);
            if (!next.consumer) next = prove(user.operation, depth + 1);
            if (!next.consumer || (result.consumer && next != result)) return finish({});
            result = next;
        }
        if (!candidate && result.consumer != owners.front()) return finish({});
        if (!candidate)
            for (const auto anchor : graph_.valueSemanticIds(value))
                if (!step() || anchor != result.consumer) return finish({});
        return finish(result);
    }

public:
    struct Plan {
        OperationId operation;
        std::vector<SemanticId> originalOwners;
        SemanticId consumer;
        OperationId writer;
    };
    StatePayloadOwnership(const core::Graph &graph, LiveOperation liveOperation, LiveValue liveValue,
                          EligibleOwner eligibleOwner)
        : graph_(graph), liveOperation_(std::move(liveOperation)), liveValue_(std::move(liveValue)),
          eligibleOwner_(std::move(eligibleOwner)) {
        for (const auto &binding : graph_.semanticBindings()) {
            if (binding.role == core::SemanticBindingRole::Value || binding.role == core::SemanticBindingRole::Predicate)
                continue;
            const bool next = binding.role == core::SemanticBindingRole::RegisterNext;
            if (next)
                nextBindings_[binding.operation].push_back({binding.semantic, binding.value});
            const auto [source, inserted] = sourceBindings_.try_emplace(binding.semantic,
                SourceBinding{binding.operation, binding.value, !next});
            if (!next || (!inserted && (source->second.writer != binding.operation || source->second.value != binding.value)))
                source->second.conflict = true;
        }
        const auto *tree = graph_.semanticTree();
        for (const auto &use : graph_.semanticBoundaryUses()) {
            if (use.kind != "state_update" || !tree || !tree->contains(use.source) || !tree->contains(use.target)) continue;
            const auto [source, inserted] = sourceCurrents_.try_emplace(use.source, SourceCurrent{use.target, false});
            if ((!inserted && source->second.current != use.target) || use.user || use.value ||
                use.operandIndex != std::numeric_limits<uint32_t>::max()) source->second.conflict = true;
        }
    }

    std::size_t work() const { return work_; }
    bool exhausted() const { return exhausted_; }

    std::optional<Plan> plan(OperationId operation) {
        if (!liveOperation_(operation) || !reconstruction(graph_.opKind(operation))) return std::nullopt;
        const auto owners = graph_.opSemanticIds(operation);
        if (owners.empty() || owners.size() > 1024 || !step(owners.size()) ||
            !std::all_of(owners.begin(), owners.end(), eligibleOwner_)) return std::nullopt;
        const auto proof = prove(operation, 0);
        if (!proof.consumer || exhausted_) return std::nullopt;
        return Plan{operation, {owners.begin(), owners.end()}, proof.consumer, proof.writer};
    }
};

} // namespace wolvrix::lib::transform::detail
#endif
