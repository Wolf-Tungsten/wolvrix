#include "transform/comb_lane_pack.hpp"

#include "comb_lane_pack_accumulate.hpp"
#include "core/detail/rewrite_provenance.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "input_validation.hpp"
#include "transform/dead_code_elim.hpp"

#include <algorithm>
#include <array>
#include <iomanip>
#include <limits>
#include <map>
#include <optional>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace wolvrix::lib::transform {
namespace {

using namespace core;
namespace grh = dialect::grh;
namespace op = grh::op;

struct RootCandidate {
    ValueId value;
    OperationId producer;
    OperationId anchor;
    std::size_t anchorOrder;
    int32_t width;
    std::size_t treeNodes;
    bool storageData;
};

using Group = std::vector<RootCandidate>;
using Attributes = std::vector<std::pair<std::string, AttributeValue>>;

struct Signature {
    // Invalid operation kind denotes an opaque leaf. Shape and kind are fixed
    // by admission to analysis (scalar Logic), including for opaque leaves.
    OperationKind kind{};
    int32_t width = 0;
    bool isSigned = false;
    LogicDomain domain = LogicDomain::FourState;
    uint32_t attributes = 0;
    std::array<uint32_t, 3> children{};

    friend bool operator==(const Signature&, const Signature&) = default;
};

struct SignatureHash {
    std::size_t operator()(const Signature& key) const noexcept {
        std::size_t hash = static_cast<std::size_t>(key.kind);
        auto add = [&](std::size_t part) {
            hash ^= part + 0x9e3779b9u + (hash << 6) + (hash >> 2);
        };
        add(static_cast<uint32_t>(key.width));
        add(key.isSigned);
        add(static_cast<unsigned>(key.domain));
        add(key.attributes);
        for (auto child : key.children) {
            add(child);
        }
        return hash;
    }
};

enum class NodeState : uint8_t { Unvisited, Visiting, Invalid, Leaf, Internal };

struct AnalyzedNode {
    NodeState state = NodeState::Unvisited;
    uint32_t signature = 0;
    uint32_t nodes = 0;
};

bool scalarLogic(const Graph& graph, ValueId value) {
    return value && graph.valueType(value) == ValueType::Logic &&
        graph.valueWidth(value) > 0 && graph.valueShape(value).empty();
}

bool supportedNode(const Graph& graph, ValueId value, OperationId producer,
                   const CombLanePackOptions& options) {
    if (!producer || graph.opResults(producer).size() != 1) {
        return false;
    }
    const auto kind = graph.opKind(producer);
    switch (kind) {
    case op::assign:
    case op::bitNot:
    case op::bitAnd:
    case op::bitOr:
    case op::bitXor:
    case op::bitXnor:
    case op::mux:
        break;
    default:
        return false;
    }

    const auto inputs = graph.opOperands(producer);
    const bool mux = kind == op::mux;
    const std::size_t arity = mux ? 3 : (kind == op::assign || kind == op::bitNot ? 1 : 2);
    if (inputs.size() != arity || (mux && !options.enableMux)) {
        return false;
    }
    const auto width = graph.valueWidth(value);
    for (std::size_t i = 0; i < inputs.size(); ++i) {
        if (!scalarLogic(graph, inputs[i]) ||
            graph.valueWidth(inputs[i]) != (mux && i == 0 ? 1 : width)) {
            return false;
        }
    }
    if (mux && !options.twoState) {
        // With X/Z, the mux merges branches or forwards a selected Z. The
        // replicated mask and bitwise operations cannot preserve those results.
        return graph.valueDomain(value) == LogicDomain::TwoState &&
            std::ranges::all_of(inputs, [&](ValueId input) {
                return graph.valueDomain(input) == LogicDomain::TwoState;
            });
    }
    return true;
}

Attributes readAttributes(const Graph& graph, OperationId producer) {
    Attributes attributes;
    const auto raw = graph.opAttrRange(producer);
    attributes.reserve(raw.size());
    for (const auto attr : raw) {
        attributes.emplace_back(attr.key(), attr.value().toOwned());
    }
    std::ranges::sort(attributes, {}, &Attributes::value_type::first);
    return attributes;
}

void formatAttributes(std::ostream& out, const Attributes& attributes) {
    out << '{';
    for (const auto& [name, value] : attributes) {
        out << std::quoted(name) << '=' << value.index() << ':';
        std::visit([&](const auto& attr) {
            using T = std::decay_t<decltype(attr)>;
            if constexpr (std::is_same_v<T, std::string>) {
                out << std::quoted(attr);
            } else if constexpr (std::is_arithmetic_v<T>) {
                out << attr;
            } else {
                out << '[';
                for (const auto& element : attr) {
                    if constexpr (std::is_same_v<T, std::vector<std::string>>) {
                        out << std::quoted(element);
                    } else {
                        out << element;
                    }
                    out << ',';
                }
                out << ']';
            }
        }, value);
        out << ';';
    }
    out << '}';
}

class Analysis {
public:
    Analysis(const Graph& graph, const CombLanePackOptions& options, std::size_t valueSlots)
        : graph_(graph), options_(options), nodes_(valueSlots) {}

    AnalyzedNode analyze(ValueId value) {

        start(value);
        if (nodes_[value.index].state != NodeState::Visiting) {
            return nodes_[value.index];
        }

        // Iterative postorder keeps deep assign chains off the call stack.
        stack_.clear();
        stack_.push_back({value});
        while (!stack_.empty()) {
            auto& frame = stack_.back();
            auto& node = nodes_[frame.value.index];
            const auto producer = graph_.valueDef(frame.value);
            const auto operands = graph_.opOperands(producer);
            if (frame.next == operands.size()) {
                auto key = typeSignature(frame.value);
                key.kind = graph_.opKind(producer);
                key.children = frame.children;
                key.attributes = internAttributes(producer);
                node = {NodeState::Internal, intern(key), frame.count};
                stack_.pop_back();
                continue;
            }

            const auto operand = operands[frame.next];
            auto& child = nodes_[operand.index];
            if (child.state == NodeState::Unvisited) {
                start(operand);
                if (child.state == NodeState::Visiting) {
                    stack_.push_back({operand});
                    continue;
                }
            }
            if (child.state == NodeState::Visiting || child.state == NodeState::Invalid ||
                child.nodes > options_.maxTreeNodes - frame.count) {
                node = {NodeState::Invalid};
                stack_.pop_back();
                continue;
            }
            frame.children[frame.next++] = child.signature;
            frame.count += child.nodes;
        }
        return nodes_[value.index];
    }

    const AnalyzedNode& operator[](ValueId value) const {
        return nodes_[value.index];
    }

    void format(std::ostream& out, ValueId value) const {
        const auto key = typeSignature(value);
        const auto producer = graph_.valueDef(value);
        const bool internal = nodes_[value.index].state == NodeState::Internal;
        out << (internal ? core::toString(graph_.opKind(producer)) : "leaf")
            << '(' << key.width << ',' << key.isSigned << ',' << core::toString(key.domain);
        if (internal) {
            formatAttributes(out, readAttributes(graph_, producer));
            for (const auto input : graph_.opOperands(producer)) {
                out << '|';
                format(out, input);
            }
        }
        out << ')';
    }

private:
    Signature typeSignature(ValueId value) const {
        return {.width = graph_.valueWidth(value), .isSigned = graph_.valueSigned(value),
                .domain = graph_.valueDomain(value)};
    }

    void start(ValueId value) {
        auto& node = nodes_[value.index];
        if (node.state != NodeState::Unvisited) {
            return;
        }
        if (!scalarLogic(graph_, value)) {
            node.state = NodeState::Invalid;
        } else if (supportedNode(graph_, value, graph_.valueDef(value), options_)) {
            node.state = NodeState::Visiting;
        } else {
            node = {NodeState::Leaf, intern(typeSignature(value)), 0};
        }
    }

    uint32_t intern(const Signature& key) {
        return signatures_.try_emplace(key, static_cast<uint32_t>(signatures_.size() + 1)).first->second;
    }

    uint32_t internAttributes(OperationId producer) {
        if (graph_.opAttrRange(producer).empty()) {
            return 0;
        }
        auto attributes = readAttributes(graph_, producer);
        std::ostringstream key;
        key << std::hexfloat;
        formatAttributes(key, attributes);
        return attributes_.try_emplace(std::move(key).str(), static_cast<uint32_t>(attributes_.size() + 1))
            .first->second;
    }

    struct Frame {
        ValueId value;
        std::size_t next = 0;
        uint32_t count = 1;
        std::array<uint32_t, 3> children{};
    };

    const Graph& graph_;
    const CombLanePackOptions& options_;
    std::vector<AnalyzedNode> nodes_;
    std::unordered_map<Signature, uint32_t, SignatureHash> signatures_;
    std::unordered_map<std::string, uint32_t> attributes_;
    std::vector<Frame> stack_;
};

class Dependencies {
public:
    Dependencies(const Graph& graph, std::span<const ValueId> values, std::size_t slots)
        : graph_(graph), values_(values), heads_(slots + 1), incoming_(slots),
          rootStamp_(slots), visitStamp_(slots) {
        const auto operations = graph.operations();
        for (auto operation : operations) {
            const auto operands = graph.opOperands(operation);
            const auto results = graph.opResults(operation);
            if (operands.empty() || results.empty()) {
                continue;
            }
            uint32_t inputs = 0;
            for (auto operand : operands) {
                if (operand) {
                    heads_[operand.index + std::size_t{1}] += results.size();
                    ++inputs;
                }
            }
            for (auto result : results) {
                incoming_[result.index] += inputs;
            }
        }
        for (std::size_t i = 1; i < heads_.size(); ++i) {
            heads_[i] += heads_[i - 1];
        }
        edges_.resize(heads_.back());
        auto cursor = heads_;
        for (auto operation : operations) {
            const auto results = graph.opResults(operation);
            if (results.empty()) {
                continue;
            }
            for (auto operand : graph.opOperands(operation)) {
                if (operand) {
                    for (auto result : results) {
                        edges_[cursor[operand.index]++] = result.index;
                    }
                }
            }
        }
        rank_ = peel({}, {});
    }

    bool hasCrossRootDependency(std::span<const RootCandidate> roots) {
        uint32_t minRank = unpeeled;
        advanceEpoch(rootStamp_, rootEpoch_);
        for (const auto& root : roots) {
            rootStamp_[root.value.index] = rootEpoch_;
            minRank = std::min(minRank, rank_[root.value.index]);
        }
        for (const auto& root : roots) {
            const auto rank = rank_[root.value.index];
            if (rank != unpeeled && rank == minRank) {
                continue;
            }
            advanceEpoch(visitStamp_, visitEpoch_);
            pending_.clear();
            pending_.push_back(root.value);
            visitStamp_[root.value.index] = visitEpoch_;
            while (!pending_.empty()) {
                const auto value = pending_.back();
                pending_.pop_back();
                const auto producer = graph_.valueDef(value);
                if (!producer) {
                    continue;
                }
                for (auto input : graph_.opOperands(producer)) {
                    if (!input || rank_[input.index] < minRank) {
                        continue;
                    }
                    if (rootStamp_[input.index] == rootEpoch_) {
                        return true;
                    }
                    if (visitStamp_[input.index] != visitEpoch_) {
                        visitStamp_[input.index] = visitEpoch_;
                        pending_.push_back(input);
                    }
                }
            }
        }
        return false;
    }

    // Treat all roots that share a packed result as one value. A cycle in this
    // conservative dependency graph can span several individually legal groups.
    // Reject every group that could not be peeled before changing the graph.
    std::size_t removeCyclicGroups(std::vector<Group>& groups) const {
        if (groups.empty()) {
            return 0;
        }
        std::vector<uint32_t> representative(incoming_.size());
        std::vector<uint32_t> nextMember(incoming_.size());
        for (const auto& group : groups) {
            const auto first = group.front().value.index;
            auto last = first;
            for (const auto& root : std::span(group).subspan(1)) {
                representative[root.value.index] = first;
                nextMember[last] = root.value.index;
                last = root.value.index;
            }
        }
        const auto contractedRank = peel(representative, nextMember);
        const auto size = groups.size();
        std::erase_if(groups, [&](const Group& group) {
            return contractedRank[group.front().value.index] == unpeeled;
        });
        return size - groups.size();
    }

private:
    static constexpr uint32_t unpeeled = std::numeric_limits<uint32_t>::max();

    static void advanceEpoch(std::vector<uint32_t>& stamps, uint32_t& epoch) {
        if (++epoch == 0) {
            std::ranges::fill(stamps, 0);
            epoch = 1;
        }
    }

    std::vector<uint32_t> peel(std::span<const uint32_t> representative,
                               std::span<const uint32_t> nextMember) const {
        auto parent = [&](uint32_t index) {
            return !representative.empty() && representative[index] ? representative[index] : index;
        };
        auto incoming = incoming_;
        if (!representative.empty()) {
            for (auto value : values_) {
                const auto index = value.index;
                if (const auto rep = representative[index]) {
                    incoming[rep] += incoming[index];
                }
            }
        }
        std::vector<uint32_t> rank(incoming.size(), 0);
        std::vector<uint32_t> queue;
        queue.reserve(values_.size());
        for (auto value : values_) {
            if (parent(value.index) == value.index && incoming[value.index] == 0) {
                queue.push_back(value.index);
            }
        }
        for (std::size_t i = 0; i < queue.size(); ++i) {
            const auto index = queue[i];
            for (auto member = index; member; member = nextMember.empty() ? 0 : nextMember[member]) {
                for (std::size_t edge = heads_[member]; edge < heads_[member + std::size_t{1}]; ++edge) {
                    const auto user = parent(edges_[edge]);
                    rank[user] = std::max(rank[user], rank[index] + 1);
                    if (--incoming[user] == 0) {
                        queue.push_back(user);
                    }
                }
            }
        }
        for (auto value : values_) {
            if (incoming[value.index] > 0) {
                rank[value.index] = unpeeled;
            }
        }
        return rank;
    }

    const Graph& graph_;
    std::span<const ValueId> values_;
    std::vector<std::size_t> heads_;
    std::vector<uint32_t> edges_;
    std::vector<uint32_t> incoming_;
    std::vector<uint32_t> rank_;
    std::vector<uint32_t> rootStamp_;
    std::vector<uint32_t> visitStamp_;
    uint32_t rootEpoch_ = 0;
    uint32_t visitEpoch_ = 0;
    std::vector<ValueId> pending_;
};

struct PackingCounts {
    std::size_t groups = 0;
    std::size_t roots = 0;
    std::size_t bits = 0;
};

struct AnalysisCounts {
    std::size_t protectedRoots = 0;
    std::size_t unsupportedRoots = 0;
    std::size_t widthRejected = 0;
    std::size_t treeRejected = 0;
    std::size_t candidates = 0;
    std::size_t crossRootAttempts = 0;
    PackingCounts cyclic;
};

std::optional<std::size_t> storageDataIndex(const Graph& graph, OperationId writer) {
    const auto kind = graph.opKind(writer);
    if (!grh::isRegisterWritePortKind(kind)) {
        return std::nullopt;
    }
    const auto targetAttr = graph.opAttrRange(writer).find("regSymbol");
    const auto name = targetAttr ? targetAttr->value().get<std::string>() : std::nullopt;
    const auto target = name ? graph.findOperation(*name) : OperationId{};
    if (!target || graph.opKind(target) != op::registerDecl) {
        return std::nullopt;
    }

    const auto type = grh::stateLogicalType(graph, target);
    if (type.kind != ValueType::Logic) {
        return std::nullopt;
    }
    switch (kind) {
    case op::registerWritePort:
    case op::registerWriteMaskPort:
        return type.shape.empty() ? std::optional<std::size_t>{1} : std::nullopt;
    case op::registerWriteArrayPort:
    case op::registerWriteArrayMaskPort:
        if (const auto count = grh::arrayPortIndexCount(graph, writer);
            count && *count == type.shape.size()) {
            return 1 + *count;
        }
        return std::nullopt;
    case op::registerFillPort:
        return 1;
    default:
        return std::nullopt;
    }
}

std::vector<Group> collectGroups(const Graph& graph, const CombLanePackOptions& options,
                                 Analysis& analysis, std::span<const ValueId> values,
                                 std::size_t valueSlots, AnalysisCounts& counts) {
    std::unordered_set<ValueId, ValueIdHash> protectedRoots;
    if (options.skipAccumulateSinks) {
        protectedRoots = detail::findAccumulateDataRoots(graph);
        counts.protectedRoots += protectedRoots.size();
    }

    const auto operations = graph.operations();
    std::unordered_map<uint32_t, Group> buckets;
    std::vector<uint8_t> seen(valueSlots);
    const auto addRoot = [&](ValueId value, OperationId anchor, std::size_t order, bool storage) {
        if (!value || seen[value.index] || graph.valueIsInput(value) || graph.valueIsInout(value) ||
            protectedRoots.contains(value)) {
            return;
        }
        if (!storage && options.requireDeclaredRoots && !graph.valueIsOutput(value) &&
            !graph.isDeclaredSymbol(graph.valueSymbol(value))) {
            return;
        }
        seen[value.index] = 1;
        const auto producer = graph.valueDef(value);
        if (!producer || !scalarLogic(graph, value)) {
            ++counts.unsupportedRoots;
            return;
        }
        const auto width = static_cast<std::size_t>(graph.valueWidth(value));
        if (width > options.maxPackedWidth / options.minGroupSize ||
            width * options.minGroupSize < options.minPackedWidth) {
            ++counts.widthRejected;
            return;
        }
        const auto analyzed = analysis.analyze(value);
        if (analyzed.state != NodeState::Internal) {
            if (analyzed.state == NodeState::Invalid) {
                ++counts.treeRejected;
            } else {
                ++counts.unsupportedRoots;
            }
            return;
        }
        ++counts.candidates;
        buckets[analyzed.signature].push_back({value, producer, anchor, order,
                                              static_cast<int32_t>(width), analyzed.nodes, storage});
    };

    for (std::size_t order = 0; order < operations.size(); ++order) {
        const auto operation = operations[order];
        if (options.enableDeclaredRoots) {
            const auto results = graph.opResults(operation);
            if (results.size() == 1) {
                addRoot(results.front(), operation, order, false);
            }
        }
        if (options.enableStorageDataRoots) {
            const auto dataIndex = storageDataIndex(graph, operation);
            const auto operands = graph.opOperands(operation);
            if (dataIndex && *dataIndex < operands.size()) {
                addRoot(operands[*dataIndex], operation, order, true);
            }
        }
    }

    std::vector<Group> groups;
    if (std::ranges::none_of(buckets, [&](const auto& entry) {
            return entry.second.size() >= options.minGroupSize;
        })) {
        return groups;
    }

    Dependencies dependencies(graph, values, valueSlots);
    for (const auto& [signature, candidates] : buckets) {
        for (std::size_t begin = 0; begin < candidates.size();) {
            std::size_t end = begin + 1;
            while (end < candidates.size() &&
                   candidates[end].anchorOrder - candidates[end - 1].anchorOrder <= options.maxRootGap) {
                ++end;
            }

            const auto limit = std::min(options.maxGroupSize,
                options.maxPackedWidth / static_cast<std::size_t>(candidates[begin].width));
            while (end - begin >= options.minGroupSize) {
                auto count = std::min(limit, end - begin);
                for (; count >= options.minGroupSize; --count) {
                    const auto possible = std::span(candidates).subspan(begin, count);
                    if (!dependencies.hasCrossRootDependency(possible)) {
                        groups.emplace_back(possible.begin(), possible.end());
                        break;
                    }
                    ++counts.crossRootAttempts;
                }
                begin += count >= options.minGroupSize ? count : 1;
            }
            begin = end;
        }
    }

    std::size_t rootCount = 0;
    std::size_t bitCount = 0;
    for (const auto& group : groups) {
        rootCount += group.size();
        bitCount += group.size() * static_cast<std::size_t>(group.front().width);
    }
    counts.cyclic.groups += dependencies.removeCyclicGroups(groups);
    for (const auto& group : groups) {
        rootCount -= group.size();
        bitCount -= group.size() * static_cast<std::size_t>(group.front().width);
    }
    counts.cyclic.roots += rootCount;
    counts.cyclic.bits += bitCount;

    // Buckets are hashed, but each anchor contributes at most one root.
    // Allocate graph IDs and publish reports in the original anchor order.
    std::ranges::sort(groups, {}, [](const Group& group) { return group.front().anchorOrder; });
    return groups;
}

class PackedBuilder {
public:
    PackedBuilder(Graph& graph, const Analysis& analysis) : graph_(graph), analysis_(analysis) {}

    ValueId build(std::span<const ValueId> lanes) {
        const auto first = lanes.front();
        auto type = graph_.valueLogicalType(first);
        const auto width = type.width;
        type.width *= static_cast<int32_t>(lanes.size());
        if (analysis_[first].state == NodeState::Leaf) {
            return concat(lanes, type, "pack-leaf");
        }

        const auto producer = graph_.valueDef(first);
        const auto kind = graph_.opKind(producer);
        const auto arity = graph_.opOperands(producer).size();
        auto attributes = readAttributes(graph_, producer);
        std::vector<ValueId> column;
        column.reserve(lanes.size());
        std::array<ValueId, 3> children{};
        for (std::size_t i = 0; i < arity; ++i) {
            if (kind == op::mux && i == 0) {
                continue;
            }
            column.clear();
            for (auto lane : lanes) {
                column.push_back(graph_.opOperands(graph_.valueDef(lane))[i]);
            }
            children[i] = build(column);
        }

        if (kind != op::mux) {
            return create(kind, type, std::span(children).first(arity), "pack-pointwise", attributes);
        }

        column.clear();
        for (auto lane : lanes) {
            const auto condition = graph_.opOperands(graph_.valueDef(lane))[0];
            if (width == 1) {
                column.push_back(condition);
            } else {
                auto maskType = graph_.valueLogicalType(condition);
                maskType.width = width;
                column.push_back(create(op::replicate, maskType, {condition}, "pack-mux-mask",
                                        {{"rep", int64_t{width}}}));
            }
        }
        const auto mask = concat(column, graph_.valueLogicalType(column.front()), "pack-mux-mask-concat");
        auto maskType = graph_.valueLogicalType(mask);
        maskType.isSigned = false;
        const auto inverse = create(op::bitNot, maskType, {mask}, "pack-mux-not");
        const auto yes = create(op::bitAnd, type, {children[1], mask}, "pack-mux-true");
        const auto no = create(op::bitAnd, type, {children[2], inverse}, "pack-mux-false");
        return create(op::bitOr, type, {yes, no}, "pack-mux-or", attributes);
    }

private:
    ValueId concat(std::span<const ValueId> lanes, LogicalType type, std::string_view note) {
        type.width = graph_.valueWidth(lanes.front()) * static_cast<int32_t>(lanes.size());
        std::vector<ValueId> reversed(lanes.rbegin(), lanes.rend());
        return create(op::concat, type, reversed, note);
    }

    ValueId create(OperationKind kind, const LogicalType& type, std::span<const ValueId> operands,
                   std::string_view note, const Attributes& attributes = {}) {
        const auto result = graph_.createValue(type);
        const auto operation = graph_.createOperation(kind);
        graph_.reserveOpOperandCapacity(operation, operands.size());
        for (auto operand : operands) {
            graph_.addOperand(operation, operand);
        }
        graph_.addResult(operation, result);
        for (const auto& [name, value] : attributes) {
            graph_.setAttr(operation, name, value);
        }
        const auto location = core::detail::makeTransformSrcLoc("comb-lane-pack", note);
        graph_.setOpSrcLoc(operation, location);
        graph_.setValueSrcLoc(result, location);
        return result;
    }

    ValueId create(OperationKind kind, const LogicalType& type, std::initializer_list<ValueId> operands,
                   std::string_view note, const Attributes& attributes = {}) {
        return create(kind, type, std::span(operands.begin(), operands.size()), note, attributes);
    }

    Graph& graph_;
    const Analysis& analysis_;
};

CombLanePackReport makeReport(const Graph& graph, const Analysis& analysis, const Group& group,
                              ValueId packed) {
    const auto& first = group.front();
    CombLanePackReport report;
    report.graphName = graph.symbol();
    report.rootSource = first.storageData ? "storage-data" : "declared";
    report.groupSize = group.size();
    report.laneWidth = static_cast<std::size_t>(first.width);
    report.packedWidth = report.laneWidth * group.size();
    report.treeNodes = first.treeNodes;
    report.rootKind = core::toString(graph.opKind(first.producer));
    report.anchorKind = core::toString(graph.opKind(first.anchor));
    std::ostringstream signature;
    analysis.format(signature, first.value);
    report.signature = std::move(signature).str();
    report.packedRootValueId = packed.index;
    for (const auto& root : group) {
        const auto symbol = graph.valueSymbol(root.value);
        report.rootSymbols.push_back(symbol.valid() ? std::string(graph.symbolText(symbol)) :
                                             "value#" + std::to_string(root.value.index));
        const auto anchor = graph.operationSymbol(root.anchor);
        report.anchorSymbols.push_back(anchor.valid() && !graph.symbolText(anchor).empty()
            ? std::string(graph.symbolText(anchor)) : "op#" + std::to_string(root.anchor.index));
        const auto target = graph.opAttrRange(root.anchor).find("regSymbol");
        report.storageTargetSymbols.emplace_back(root.storageData && target
            ? target->value().get<std::string>().value_or("") : std::string_view{});
    }
    std::ostringstream description;
    description << "comb-lane-pack merged graph=" << report.graphName
                << " source=" << report.rootSource << " roots=" << report.groupSize
                << " lane-width=" << report.laneWidth << " packed-width=" << report.packedWidth
                << " root-kind=" << report.rootKind << " anchor-kind=" << report.anchorKind;
    report.description = std::move(description).str();
    return report;
}

void rewriteRoots(Graph& graph, const Group& group, ValueId packed) {
    for (std::size_t lane = 0; lane < group.size(); ++lane) {
        const auto& root = group[lane];
        const int64_t low = static_cast<int64_t>(lane) * root.width;
        const auto slice = graph.createOperation(op::sliceStatic);
        graph.addOperand(slice, packed);
        graph.setAttr(slice, "sliceStart", low);
        graph.setAttr(slice, "sliceEnd", low + root.width - 1);
        graph.setOpSrcLoc(slice, core::detail::makeTransformSrcLoc("comb-lane-pack", "pack-result-slice"));

        // Keeping the original value ID preserves its type, symbol, source
        // location and output bindings, as well as all of its uses.
        const auto dead = graph.createValue(graph.valueLogicalType(root.value));
        graph.replaceImplementationResult(root.producer, 0, dead);
        graph.addResult(slice, root.value);
    }
}

} // namespace

CombLanePackPass::CombLanePackPass() : CombLanePackPass(CombLanePackOptions{}) {}

CombLanePackPass::CombLanePackPass(CombLanePackOptions options)
    : Pass("comb-lane-pack", "comb-lane-pack",
           "Pack repeated combinational sibling lanes into wider pointwise logic"),
      options_(std::move(options)) {}

PassResult CombLanePackPass::run() {
    PassResult result;
    if (options_.minGroupSize < 2 || options_.maxGroupSize < options_.minGroupSize ||
        options_.maxPackedWidth < options_.minPackedWidth ||
        options_.maxPackedWidth > static_cast<std::size_t>(std::numeric_limits<int32_t>::max()) ||
        options_.maxTreeNodes == 0 || options_.maxTreeNodes > std::numeric_limits<uint32_t>::max() ||
        (!options_.enableDeclaredRoots && !options_.enableStorageDataRoots)) {
        error("comb-lane-pack needs valid group, width and tree limits and at least one root source");
        result.failed = true;
        return result;
    }
    for (const auto& [id, graph] : design().graphs()) {
        if (const auto problem = detail::validateRtlInputWithoutSemanticPartitions(*graph); !problem.empty()) {
            error(*graph, problem);
            result.failed = true;
            return result;
        }
    }

    PackingCounts totals;
    AnalysisCounts counts;
    std::map<std::pair<OperationKind, OperationKind>, PackingCounts> breakdown;
    std::vector<CombLanePackReport> reports;
    for (const auto& [id, graphPtr] : design().graphs()) {
        auto& graph = *graphPtr;
        const auto values = graph.values();
        std::size_t slots = 1;
        for (auto value : values) {
            slots = std::max(slots, static_cast<std::size_t>(value.index) + 1);
        }
        Analysis analysis(graph, options_, slots);
        const auto groups = collectGroups(graph, options_, analysis, values, slots, counts);
        PackedBuilder builder(graph, analysis);
        std::vector<ValueId> packed;
        packed.reserve(groups.size());
        std::vector<ValueId> lanes;
        for (const auto& group : groups) {
            lanes.clear();
            for (const auto& root : group) {
                lanes.push_back(root.value);
            }
            packed.push_back(builder.build(lanes));
            if (!options_.outputKey.empty()) {
                reports.push_back(makeReport(graph, analysis, group, packed.back()));
            }
        }

        // Every packed cone uses the same original graph and signatures.
        // Repoint roots only after building all cones, including shared inputs.
        for (std::size_t i = 0; i < groups.size(); ++i) {
            const auto& group = groups[i];
            rewriteRoots(graph, group, packed[i]);
            ++totals.groups;
            totals.roots += group.size();
            totals.bits += group.size() * static_cast<std::size_t>(group.front().width);
            for (const auto& root : group) {
                auto& row = breakdown[{graph.opKind(root.anchor), graph.opKind(root.producer)}];
                ++row.roots;
                row.bits += static_cast<std::size_t>(root.width);
            }
            ++breakdown[{graph.opKind(group.front().anchor), graph.opKind(group.front().producer)}].groups;
        }
        if (!groups.empty()) {
            info(graph, "comb-lane-pack packed groups=" + std::to_string(groups.size()));
        }
    }

    result.changed = totals.groups != 0;
    if (result.changed && options_.runDce) {
        PassManagerOptions cleanupOptions;
        cleanupOptions.emitTiming = false;
        cleanupOptions.keepDeclaredSymbols = keepDeclaredSymbols();
        cleanupOptions.logLevel = LogLevel::Warn;
        PassManager cleanup(cleanupOptions);
        cleanup.addPass(std::make_unique<DeadCodeElimPass>());
        if (!cleanup.run(design(), diags()).success) {
            result.failed = true;
            return result;
        }
    }

    logInfo("comb-lane-pack summary groups=" + std::to_string(totals.groups) +
            " roots=" + std::to_string(totals.roots) + " packed-width=" + std::to_string(totals.bits));
    logInfo("comb-lane-pack analysis candidates=" + std::to_string(counts.candidates) +
            " protected-roots=" + std::to_string(counts.protectedRoots) +
            " unsupported-roots=" + std::to_string(counts.unsupportedRoots) +
            " width-rejected=" + std::to_string(counts.widthRejected) +
            " tree-rejected=" + std::to_string(counts.treeRejected) +
            " cross-root-attempts=" + std::to_string(counts.crossRootAttempts) +
            " cyclic-groups=" + std::to_string(counts.cyclic.groups) +
            " cyclic-roots=" + std::to_string(counts.cyclic.roots) +
            " cyclic-bits=" + std::to_string(counts.cyclic.bits));
    for (const auto& [kinds, count] : breakdown) {
        logInfo("comb-lane-pack packed anchor=" + std::string(core::toString(kinds.first)) +
                " producer=" + std::string(core::toString(kinds.second)) +
                " groups=" + std::to_string(count.groups) + " roots=" + std::to_string(count.roots) +
                " packed-width=" + std::to_string(count.bits));
    }
    if (!options_.outputKey.empty()) {
        setSessionValue(options_.outputKey, std::move(reports), "comb-lane-pack.reports");
    }
    return result;
}

} // namespace wolvrix::lib::transform
