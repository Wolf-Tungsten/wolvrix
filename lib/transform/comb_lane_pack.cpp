#include "transform/comb_lane_pack.hpp"

#include "transform/accumulate_sink.hpp"

#include "core/grh.hpp"
#include "transform/dead_code_elim.hpp"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace wolvrix::lib::transform
{

    namespace
    {
        using wolvrix::lib::grh::AttrKV;
        using wolvrix::lib::grh::Graph;
        using wolvrix::lib::grh::Operation;
        using wolvrix::lib::grh::OperationId;
        using wolvrix::lib::grh::OperationKind;
        using wolvrix::lib::grh::OperationIdHash;
        using wolvrix::lib::grh::SrcLoc;
        using wolvrix::lib::grh::Value;
        using wolvrix::lib::grh::ValueId;
        using wolvrix::lib::grh::ValueIdHash;
        using wolvrix::lib::grh::ValueType;

        struct AnalyzedNode
        {
            uint8_t state = 0; // 0 = unvisited, 1 = invalid, 2 = leaf, 3 = internal
            uint32_t sigId = 0;
            uint32_t nodeCount = 0;

            bool valid() const noexcept { return state >= 2; }
            bool internal() const noexcept { return state == 3; }
        };

        struct RootCandidate
        {
            ValueId value;
            OperationId rootOp;
            OperationId anchorOp;
            std::size_t anchorIndex = 0;
            uint32_t sigId = 0;
            std::string_view rootSource;
            int32_t laneWidth = 0;
            bool isSigned = false;
            ValueType type = ValueType::Logic;
            std::size_t treeNodes = 0;
        };

        struct CandidateGroup
        {
            std::vector<RootCandidate> roots;
            std::size_t anchorIndex = 0;
        };

        struct InternalSigKey
        {
            uint8_t kind = 0;
            uint8_t isSigned = 0;
            uint8_t type = 0;
            uint8_t arity = 0;
            int32_t width = 0;
            uint32_t attrSigId = 0;
            std::array<uint32_t, 3> operands{0, 0, 0};

            bool operator==(const InternalSigKey &other) const noexcept = default;
        };

        struct InternalSigKeyHash
        {
            std::size_t operator()(const InternalSigKey &k) const noexcept
            {
                std::size_t h = static_cast<std::size_t>(k.kind) |
                                (static_cast<std::size_t>(k.isSigned) << 8) |
                                (static_cast<std::size_t>(k.type) << 16) |
                                (static_cast<std::size_t>(k.arity) << 24);
                h ^= static_cast<std::size_t>(k.width) * 2654435761u;
                h ^= static_cast<std::size_t>(k.attrSigId) * 2246822519u;
                for (uint8_t i = 0; i < k.arity; ++i)
                {
                    h ^= static_cast<std::size_t>(k.operands[i]) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
                }
                return h;
            }
        };

        struct AnalyzeState
        {
            const Graph &graph;
            const CombLanePackOptions &options;
            std::vector<AnalyzedNode> memo;
            std::vector<uint8_t> inStack;
            std::unordered_map<uint64_t, uint32_t> leafSigIds;
            std::unordered_map<std::string, uint32_t> attrSigIds;
            std::unordered_map<InternalSigKey, uint32_t, InternalSigKeyHash> internalSigIds;
            uint32_t nextSigId = 1;

            AnalyzeState(const Graph &g, const CombLanePackOptions &opts)
                : graph(g), options(opts)
            {
                std::size_t maxVal = 1;
                for (ValueId v : g.values())
                {
                    if (v.valid() && static_cast<std::size_t>(v.index) + 1 > maxVal)
                    {
                        maxVal = static_cast<std::size_t>(v.index) + 1;
                    }
                }
                memo.resize(maxVal);
                inStack.resize(maxVal, 0);
            }

            void ensureCapacity(uint32_t valIdx)
            {
                if (valIdx >= memo.size())
                {
                    const std::size_t nextSize = static_cast<std::size_t>(valIdx) + 1;
                    memo.resize(nextSize);
                    inStack.resize(nextSize, 0);
                }
            }

            uint32_t internLeaf(int32_t width, bool isSigned, ValueType type)
            {
                const uint64_t key = (static_cast<uint64_t>(static_cast<uint32_t>(width)) << 16) |
                                     (static_cast<uint64_t>(isSigned ? 1u : 0u) << 8) |
                                     static_cast<uint64_t>(static_cast<uint8_t>(type));
                auto [it, inserted] = leafSigIds.try_emplace(key, nextSigId);
                if (inserted)
                {
                    ++nextSigId;
                }
                return it->second;
            }

            uint32_t internInternal(const InternalSigKey &key)
            {
                auto [it, inserted] = internalSigIds.try_emplace(key, nextSigId);
                if (inserted)
                {
                    ++nextSigId;
                }
                return it->second;
            }
        };

        std::optional<std::string_view> getStringAttrView(const Graph &graph,
                                                          OperationId opId,
                                                          std::string_view key)
        {
            const auto *attr = graph.opAttr(opId, key);
            if (!attr)
            {
                return std::nullopt;
            }
            if (const auto *value = std::get_if<std::string>(attr))
            {
                return std::string_view(*value);
            }
            return std::nullopt;
        }

        bool isPointwiseBitwiseKind(OperationKind kind) noexcept
        {
            switch (kind)
            {
            case OperationKind::kAnd:
            case OperationKind::kOr:
            case OperationKind::kXor:
            case OperationKind::kXnor:
            case OperationKind::kNot:
                return true;
            default:
                return false;
            }
        }

        std::optional<std::size_t> storageDataOperandIndex(OperationKind kind) noexcept
        {
            switch (kind)
            {
            case OperationKind::kRegisterWritePort:
                return 1;
            case OperationKind::kMemoryWritePort:
                return 2;
            case OperationKind::kMemoryFillPort:
                return 1;
            default:
                return std::nullopt;
            }
        }

        bool isSupportedInternalOp(const Graph &graph,
                                   OperationKind kind,
                                   std::span<const ValueId> operands,
                                   int32_t resultWidth,
                                   const CombLanePackOptions &options) noexcept
        {
            switch (kind)
            {
            case OperationKind::kNot:
                return operands.size() == 1 &&
                       operands[0].valid() &&
                       graph.valueWidth(operands[0]) == resultWidth;
            case OperationKind::kAnd:
            case OperationKind::kOr:
            case OperationKind::kXor:
            case OperationKind::kXnor:
                return operands.size() == 2 &&
                       operands[0].valid() &&
                       operands[1].valid() &&
                       graph.valueWidth(operands[0]) == resultWidth &&
                       graph.valueWidth(operands[1]) == resultWidth;
            case OperationKind::kAssign:
                return operands.size() == 1 &&
                       operands[0].valid() &&
                       graph.valueWidth(operands[0]) == resultWidth;
            case OperationKind::kMux:
                return options.enableMux &&
                       operands.size() == 3 &&
                       operands[0].valid() &&
                       operands[1].valid() &&
                       operands[2].valid() &&
                       graph.valueWidth(operands[0]) == 1 &&
                       graph.valueWidth(operands[1]) == resultWidth &&
                       graph.valueWidth(operands[2]) == resultWidth;
            default:
                return false;
            }
        }

        void appendAttrsSpan(std::ostringstream &oss, std::span<const AttrKV> rawAttrs)
        {
            auto appendAttrValue = [&](const auto &value) {
                using T = std::decay_t<decltype(value)>;
                if constexpr (std::is_same_v<T, bool> ||
                              std::is_same_v<T, int64_t> ||
                              std::is_same_v<T, double> ||
                              std::is_same_v<T, std::string>)
                {
                    oss << value;
                }
                else
                {
                    oss << "[";
                    for (std::size_t i = 0; i < value.size(); ++i)
                    {
                        if (i != 0)
                        {
                            oss << ",";
                        }
                        oss << value[i];
                    }
                    oss << "]";
                }
            };
            std::vector<AttrKV> attrs(rawAttrs.begin(), rawAttrs.end());
            std::sort(attrs.begin(), attrs.end(),
                      [](const AttrKV &lhs, const AttrKV &rhs) { return lhs.key < rhs.key; });
            oss << "{";
            for (std::size_t i = 0; i < attrs.size(); ++i)
            {
                if (i != 0)
                {
                    oss << ",";
                }
                oss << attrs[i].key;
                oss << ":";
                std::visit(appendAttrValue, attrs[i].value);
            }
            oss << "}";
        }

        uint32_t internOpAttrs(const Graph &graph, OperationId opId, AnalyzeState &state)
        {
            const auto rawAttrs = graph.opAttrs(opId);
            if (rawAttrs.empty())
            {
                return 0;
            }
            std::ostringstream oss;
            appendAttrsSpan(oss, rawAttrs);
            auto [it, inserted] = state.attrSigIds.try_emplace(std::move(oss).str(),
                                                               static_cast<uint32_t>(state.attrSigIds.size() + 1));
            return it->second;
        }

        std::string formatSignatureString(const Graph &graph, ValueId valueId, const AnalyzeState &state)
        {
            if (!valueId.valid() || valueId.index >= state.memo.size())
            {
                return {};
            }
            const AnalyzedNode &node = state.memo[valueId.index];
            if (!node.valid())
            {
                return {};
            }
            const int32_t width = graph.valueWidth(valueId);
            const bool isSigned = graph.valueSigned(valueId);
            const ValueType type = graph.valueType(valueId);
            std::ostringstream oss;
            if (!node.internal())
            {
                oss << "leaf(" << width << "," << (isSigned ? 1 : 0) << "," << static_cast<int>(type) << ")";
                return oss.str();
            }
            const OperationId defOpId = graph.valueDef(valueId);
            oss << static_cast<int>(graph.opKind(defOpId)) << "("
                << width << "," << (isSigned ? 1 : 0) << "," << static_cast<int>(type);
            appendAttrsSpan(oss, graph.opAttrs(defOpId));
            oss << ":";
            const auto operands = graph.opOperands(defOpId);
            for (std::size_t i = 0; i < operands.size(); ++i)
            {
                if (i != 0)
                {
                    oss << "|";
                }
                oss << formatSignatureString(graph, operands[i], state);
            }
            oss << ")";
            return oss.str();
        }

        AnalyzedNode analyzeValue(const Graph &graph,
                                  ValueId valueId,
                                  AnalyzeState &state)
        {
            if (!valueId.valid())
            {
                return AnalyzedNode{1, 0, 0};
            }
            state.ensureCapacity(valueId.index);
            if (state.memo[valueId.index].state != 0)
            {
                return state.memo[valueId.index];
            }

            const int32_t width = graph.valueWidth(valueId);
            const bool isSigned = graph.valueSigned(valueId);
            const ValueType type = graph.valueType(valueId);
            const OperationId defOpId = graph.valueDef(valueId);
            if (!defOpId.valid())
            {
                AnalyzedNode node{2, state.internLeaf(width, isSigned, type), 0};
                state.memo[valueId.index] = node;
                return node;
            }

            if (state.inStack[valueId.index])
            {
                AnalyzedNode node{1, 0, 0};
                state.memo[valueId.index] = node;
                return node;
            }

            const OperationKind kind = graph.opKind(defOpId);
            const auto operands = graph.opOperands(defOpId);
            if (!isSupportedInternalOp(graph, kind, operands, width, state.options))
            {
                AnalyzedNode node{2, state.internLeaf(width, isSigned, type), 0};
                state.memo[valueId.index] = node;
                return node;
            }

            state.inStack[valueId.index] = 1;
            InternalSigKey key;
            key.kind = static_cast<uint8_t>(kind);
            key.isSigned = isSigned ? 1 : 0;
            key.type = static_cast<uint8_t>(type);
            key.arity = static_cast<uint8_t>(operands.size());
            key.width = width;
            key.attrSigId = internOpAttrs(graph, defOpId, state);

            std::size_t nodeCount = 1;
            bool ok = true;
            for (std::size_t i = 0; i < operands.size(); ++i)
            {
                const AnalyzedNode operandNode = analyzeValue(graph, operands[i], state);
                if (!operandNode.valid())
                {
                    ok = false;
                    break;
                }
                nodeCount += operandNode.nodeCount;
                if (nodeCount > state.options.maxTreeNodes)
                {
                    ok = false;
                    break;
                }
                key.operands[i] = operandNode.sigId;
            }
            state.inStack[valueId.index] = 0;

            if (!ok)
            {
                AnalyzedNode node{1, 0, 0};
                state.memo[valueId.index] = node;
                return node;
            }

            AnalyzedNode node{3, state.internInternal(key), static_cast<uint32_t>(nodeCount)};
            state.memo[valueId.index] = node;
            return node;
        }

        std::size_t totalPackedWidth(std::span<const ValueId> lanes, const Graph &graph)
        {
            std::size_t width = 0;
            for (ValueId lane : lanes)
            {
                width += static_cast<std::size_t>(graph.valueWidth(lane));
            }
            return width;
        }

        class CrossRootChecker
        {
        public:
            explicit CrossRootChecker(const Graph &graph)
                : graph_(graph)
            {
                const auto values = graph.values();
                std::size_t maxVal = 1;
                for (ValueId v : values)
                {
                    if (v.valid() && static_cast<std::size_t>(v.index) + 1 > maxVal)
                    {
                        maxVal = static_cast<std::size_t>(v.index) + 1;
                    }
                }
                topoRank_.assign(maxVal, UINT32_MAX);
                rootStamp_.assign(maxVal, 0);
                visitStamp_.assign(maxVal, 0);

                std::vector<uint8_t> alive(maxVal, 0);
                for (ValueId v : values)
                {
                    if (v.valid()) alive[v.index] = 1;
                }
                std::vector<uint32_t> outDeg(maxVal, 0);
                std::vector<uint32_t> inDeg(maxVal, 0);
                std::size_t totalEdges = 0;
                const auto ops = graph.operations();
                for (OperationId opId : ops)
                {
                    const auto operands = graph.opOperands(opId);
                    const auto results = graph.opResults(opId);
                    if (operands.empty() || results.empty()) continue;
                    const uint32_t rCount = static_cast<uint32_t>(results.size());
                    const uint32_t oCount = static_cast<uint32_t>(operands.size());
                    for (ValueId opnd : operands)
                    {
                        if (opnd.valid()) outDeg[opnd.index] += rCount;
                    }
                    for (ValueId res : results)
                    {
                        if (res.valid()) inDeg[res.index] += oCount;
                    }
                    totalEdges += static_cast<std::size_t>(oCount) * static_cast<std::size_t>(rCount);
                }
                std::vector<std::size_t> head(maxVal + 1, 0);
                for (std::size_t i = 0; i < maxVal; ++i)
                {
                    head[i + 1] = head[i] + outDeg[i];
                }
                std::vector<uint32_t> csrEdges(totalEdges);
                std::vector<std::size_t> cursor(head.begin(), head.begin() + maxVal);
                for (OperationId opId : ops)
                {
                    const auto operands = graph.opOperands(opId);
                    const auto results = graph.opResults(opId);
                    if (operands.empty() || results.empty()) continue;
                    for (ValueId opnd : operands)
                    {
                        if (!opnd.valid()) continue;
                        std::size_t &pos = cursor[opnd.index];
                        for (ValueId res : results)
                        {
                            csrEdges[pos++] = res.valid() ? res.index : 0u;
                        }
                    }
                }
                std::vector<uint32_t> queue;
                queue.reserve(values.size());
                for (ValueId v : values)
                {
                    if (v.valid() && inDeg[v.index] == 0)
                    {
                        topoRank_[v.index] = 0;
                        queue.push_back(v.index);
                    }
                }
                for (std::size_t q = 0; q < queue.size(); ++q)
                {
                    const uint32_t u = queue[q];
                    const uint32_t nextRank = topoRank_[u] + 1u;
                    const std::size_t begin = head[u];
                    const std::size_t end = head[u + 1];
                    for (std::size_t e = begin; e < end; ++e)
                    {
                        const uint32_t w = csrEdges[e];
                        if (w == 0 || !alive[w]) continue;
                        if (topoRank_[w] == UINT32_MAX || nextRank > topoRank_[w])
                        {
                            // Store running max rank while inDeg > 0 using a separate vector or track directly.
                            // Since topoRank_ starts at UINT32_MAX, use rankAcc via sentinel check.
                        }
                        if (--inDeg[w] == 0)
                        {
                            queue.push_back(w);
                        }
                    }
                }
                // Compute exact longest-path DAG rank in topological order for all peeled nodes.
                // Unpeeled nodes retain topoRank_ == UINT32_MAX (conservative, never pruned).
                for (uint32_t u : queue)
                {
                    topoRank_[u] = 0;
                }
                for (uint32_t u : queue)
                {
                    const uint32_t cand = topoRank_[u] + 1u;
                    const std::size_t begin = head[u];
                    const std::size_t end = head[u + 1];
                    for (std::size_t e = begin; e < end; ++e)
                    {
                        const uint32_t w = csrEdges[e];
                        if (w != 0 && inDeg[w] == 0 && cand > topoRank_[w])
                        {
                            topoRank_[w] = cand;
                        }
                    }
                }
            }

            bool hasCrossRootDependency(std::span<const ValueId> roots)
            {
                if (++rootEpoch_ == 0)
                {
                    std::fill(rootStamp_.begin(), rootStamp_.end(), 0);
                    rootEpoch_ = 1;
                }
                uint32_t minRank = UINT32_MAX;
                for (ValueId r : roots)
                {
                    rootStamp_[r.index] = rootEpoch_;
                    if (topoRank_[r.index] < minRank)
                    {
                        minRank = topoRank_[r.index];
                    }
                }
                for (ValueId root : roots)
                {
                    const uint32_t rootRank = topoRank_[root.index];
                    // If root is acyclic and at/below minRank, every strict ancestor has rank < minRank,
                    // so it cannot possibly reach any other root in `roots`.
                    if (rootRank != UINT32_MAX && rootRank <= minRank)
                    {
                        continue;
                    }
                    if (++visitEpoch_ == 0)
                    {
                        std::fill(visitStamp_.begin(), visitStamp_.end(), 0);
                        visitEpoch_ = 1;
                    }
                    stack_.clear();
                    stack_.push_back(root);
                    visitStamp_[root.index] = visitEpoch_;
                    while (!stack_.empty())
                    {
                        const ValueId current = stack_.back();
                        stack_.pop_back();
                        if (current != root && rootStamp_[current.index] == rootEpoch_)
                        {
                            return true;
                        }
                        const OperationId defOpId = graph_.valueDef(current);
                        if (!defOpId.valid())
                        {
                            continue;
                        }
                        for (ValueId operand : graph_.opOperands(defOpId))
                        {
                            if (!operand.valid() || visitStamp_[operand.index] == visitEpoch_)
                            {
                                continue;
                            }
                            if (topoRank_[operand.index] < minRank)
                            {
                                continue;
                            }
                            visitStamp_[operand.index] = visitEpoch_;
                            stack_.push_back(operand);
                        }
                    }
                }
                return false;
            }

        private:
            const Graph &graph_;
            std::vector<uint32_t> topoRank_;
            std::vector<uint32_t> rootStamp_;
            std::vector<uint32_t> visitStamp_;
            uint32_t rootEpoch_ = 0;
            uint32_t visitEpoch_ = 0;
            std::vector<ValueId> stack_;
        };

        ValueId createConcat(Graph &graph, std::span<const ValueId> lanes, std::string_view note)
        {
            if (lanes.size() == 1)
            {
                return lanes.front();
            }
            const std::size_t width = totalPackedWidth(lanes, graph);
            const auto out = graph.createValue(static_cast<int32_t>(width),
                                               graph.valueSigned(lanes.front()),
                                               graph.valueType(lanes.front()));
            const auto op = graph.createOperation(OperationKind::kConcat);
            graph.reserveOpOperandCapacity(op, lanes.size());
            for (std::size_t i = lanes.size(); i > 0; --i)
            {
                graph.addOperand(op, lanes[i - 1]);
            }
            graph.addResult(op, out);
            const SrcLoc srcLoc = makeTransformSrcLoc("comb-lane-pack", note);
            graph.setOpSrcLoc(op, srcLoc);
            graph.setValueSrcLoc(out, srcLoc);
            return out;
        }

        ValueId createUnary(Graph &graph,
                            OperationKind kind,
                            ValueId operand,
                            int32_t width,
                            bool isSigned,
                            ValueType type,
                            std::string_view note)
        {
            const auto out = graph.createValue(width, isSigned, type);
            const auto op = graph.createOperation(kind);
            graph.addOperand(op, operand);
            graph.addResult(op, out);
            const SrcLoc srcLoc = makeTransformSrcLoc("comb-lane-pack", note);
            graph.setOpSrcLoc(op, srcLoc);
            graph.setValueSrcLoc(out, srcLoc);
            return out;
        }

        ValueId createBinary(Graph &graph,
                             OperationKind kind,
                             ValueId lhs,
                             ValueId rhs,
                             int32_t width,
                             bool isSigned,
                             ValueType type,
                             std::string_view note)
        {
            const auto out = graph.createValue(width, isSigned, type);
            const auto op = graph.createOperation(kind);
            graph.addOperand(op, lhs);
            graph.addOperand(op, rhs);
            graph.addResult(op, out);
            const SrcLoc srcLoc = makeTransformSrcLoc("comb-lane-pack", note);
            graph.setOpSrcLoc(op, srcLoc);
            graph.setValueSrcLoc(out, srcLoc);
            return out;
        }

        ValueId createReplicate(Graph &graph,
                                ValueId operand,
                                std::size_t rep,
                                std::string_view note)
        {
            const Value value = graph.getValue(operand);
            const auto out = graph.createValue(static_cast<int32_t>(value.width() * rep),
                                               value.isSigned(),
                                               value.type());
            const auto op = graph.createOperation(OperationKind::kReplicate);
            graph.addOperand(op, operand);
            graph.addResult(op, out);
            graph.setAttr(op, "rep", static_cast<int64_t>(rep));
            const SrcLoc srcLoc = makeTransformSrcLoc("comb-lane-pack", note);
            graph.setOpSrcLoc(op, srcLoc);
            graph.setValueSrcLoc(out, srcLoc);
            return out;
        }

        ValueId createSliceStatic(Graph &graph,
                                  ValueId base,
                                  int64_t low,
                                  int64_t high,
                                  bool isSigned,
                                  ValueType type,
                                  std::string_view note)
        {
            const auto width = static_cast<int32_t>(high - low + 1);
            const auto out = graph.createValue(width, isSigned, type);
            const auto op = graph.createOperation(OperationKind::kSliceStatic);
            graph.addOperand(op, base);
            graph.addResult(op, out);
            graph.setAttr(op, "sliceStart", low);
            graph.setAttr(op, "sliceEnd", high);
            const SrcLoc srcLoc = makeTransformSrcLoc("comb-lane-pack", note);
            graph.setOpSrcLoc(op, srcLoc);
            graph.setValueSrcLoc(out, srcLoc);
            return out;
        }

        void rebindOutputPorts(Graph &graph, ValueId from, ValueId to)
        {
            if (!graph.valueIsOutput(from))
            {
                return;
            }
            std::vector<std::string> names;
            for (const auto &port : graph.outputPorts())
            {
                if (port.value == from)
                {
                    names.push_back(port.name);
                }
            }
            for (const std::string &name : names)
            {
                graph.bindOutputPort(name, to);
            }
        }

        class PackedBuilder
        {
        public:
            PackedBuilder(Graph &graph, const CombLanePackOptions &options, AnalyzeState &state)
                : graph_(graph), options_(options), state_(state)
            {
            }

            std::optional<ValueId> build(std::span<const ValueId> lanes)
            {
                if (lanes.empty())
                {
                    return std::nullopt;
                }
                const AnalyzedNode firstAnalysis = analyzeValue(graph_, lanes.front(), state_);
                if (!firstAnalysis.valid())
                {
                    return std::nullopt;
                }

                const int32_t firstWidth = graph_.valueWidth(lanes.front());
                const bool firstSigned = graph_.valueSigned(lanes.front());
                const ValueType firstType = graph_.valueType(lanes.front());
                if (!firstAnalysis.internal())
                {
                    return createConcat(graph_, lanes, "pack-leaf");
                }

                std::vector<OperationId> defIds;
                defIds.reserve(lanes.size());
                for (ValueId lane : lanes)
                {
                    if (graph_.valueWidth(lane) != firstWidth ||
                        graph_.valueSigned(lane) != firstSigned ||
                        graph_.valueType(lane) != firstType)
                    {
                        return std::nullopt;
                    }
                    const AnalyzedNode laneAnalysis = analyzeValue(graph_, lane, state_);
                    if (!laneAnalysis.valid() || laneAnalysis.sigId != firstAnalysis.sigId)
                    {
                        return std::nullopt;
                    }
                    defIds.push_back(graph_.valueDef(lane));
                }

                const OperationId protoId = defIds.front();
                const OperationKind protoKind = graph_.opKind(protoId);
                const std::size_t protoArity = graph_.opOperands(protoId).size();
                const std::size_t laneWidth = static_cast<std::size_t>(firstWidth);
                const std::size_t packedWidth = laneWidth * lanes.size();

                if (protoKind == OperationKind::kMux)
                {
                    std::vector<ValueId> conds;
                    std::vector<ValueId> whenTrue;
                    std::vector<ValueId> whenFalse;
                    conds.reserve(lanes.size());
                    whenTrue.reserve(lanes.size());
                    whenFalse.reserve(lanes.size());
                    for (OperationId defId : defIds)
                    {
                        const auto ops = graph_.opOperands(defId);
                        conds.push_back(ops[0]);
                        whenTrue.push_back(ops[1]);
                        whenFalse.push_back(ops[2]);
                    }
                    auto packedTrue = build(whenTrue);
                    auto packedFalse = build(whenFalse);
                    if (!packedTrue || !packedFalse)
                    {
                        return std::nullopt;
                    }
                    std::vector<ValueId> masks;
                    masks.reserve(conds.size());
                    for (ValueId cond : conds)
                    {
                        masks.push_back(laneWidth == 1 ? cond : createReplicate(graph_, cond, laneWidth, "pack-mux-mask"));
                    }
                    const ValueId packedMask = createConcat(graph_, masks, "pack-mux-mask-concat");
                    const ValueId invMask = createUnary(graph_,
                                                        OperationKind::kNot,
                                                        packedMask,
                                                        static_cast<int32_t>(packedWidth),
                                                        false,
                                                        firstType,
                                                        "pack-mux-not");
                    const ValueId trueMasked = createBinary(graph_,
                                                            OperationKind::kAnd,
                                                            *packedTrue,
                                                            packedMask,
                                                            static_cast<int32_t>(packedWidth),
                                                            firstSigned,
                                                            firstType,
                                                            "pack-mux-true");
                    const ValueId falseMasked = createBinary(graph_,
                                                             OperationKind::kAnd,
                                                             *packedFalse,
                                                             invMask,
                                                             static_cast<int32_t>(packedWidth),
                                                             firstSigned,
                                                             firstType,
                                                             "pack-mux-false");
                    return createBinary(graph_,
                                        OperationKind::kOr,
                                        trueMasked,
                                        falseMasked,
                                        static_cast<int32_t>(packedWidth),
                                        firstSigned,
                                        firstType,
                                        "pack-mux-or");
                }

                if (protoArity == 1)
                {
                    std::vector<ValueId> childLanes;
                    childLanes.reserve(lanes.size());
                    for (OperationId defId : defIds)
                    {
                        childLanes.push_back(graph_.opOperands(defId)[0]);
                    }
                    auto packedChild = build(childLanes);
                    if (!packedChild)
                    {
                        return std::nullopt;
                    }
                    return createUnary(graph_,
                                       protoKind,
                                       *packedChild,
                                       static_cast<int32_t>(packedWidth),
                                       firstSigned,
                                       firstType,
                                       "pack-unary");
                }

                if (protoArity == 2 && isPointwiseBitwiseKind(protoKind))
                {
                    std::vector<ValueId> lhsLanes;
                    std::vector<ValueId> rhsLanes;
                    lhsLanes.reserve(lanes.size());
                    rhsLanes.reserve(lanes.size());
                    for (OperationId defId : defIds)
                    {
                        const auto ops = graph_.opOperands(defId);
                        lhsLanes.push_back(ops[0]);
                        rhsLanes.push_back(ops[1]);
                    }
                    auto packedLhs = build(lhsLanes);
                    auto packedRhs = build(rhsLanes);
                    if (!packedLhs || !packedRhs)
                    {
                        return std::nullopt;
                    }
                    return createBinary(graph_,
                                        protoKind,
                                        *packedLhs,
                                        *packedRhs,
                                        static_cast<int32_t>(packedWidth),
                                        firstSigned,
                                        firstType,
                                        "pack-binary");
                }

                return std::nullopt;
            }

        private:
            Graph &graph_;
            const CombLanePackOptions &options_;
            AnalyzeState &state_;
        };

        std::vector<CandidateGroup> collectCandidateGroups(Graph &graph,
                                                           const CombLanePackOptions &options,
                                                           AnalyzeState &state)
        {
            const auto ops = graph.operations();
            std::size_t maxOpIdx = 1;
            for (OperationId opId : ops)
            {
                if (opId.valid() && static_cast<std::size_t>(opId.index) + 1 > maxOpIdx)
                {
                    maxOpIdx = static_cast<std::size_t>(opId.index) + 1;
                }
            }
            std::vector<std::size_t> opOrderIndex(maxOpIdx, 0);
            for (std::size_t i = 0; i < ops.size(); ++i)
            {
                opOrderIndex[ops[i].index] = i;
            }

            std::vector<uint8_t> isAccumulateWrite;
            if (options.skipAccumulateSinks)
            {
                isAccumulateWrite.assign(maxOpIdx, 0);
                for (const AccumulateSink &sink : findAccumulateSinks(graph, AccumulateSinkOptions{}))
                {
                    if (!sink.observesCondition && sink.writeOp.valid() && sink.writeOp.index < maxOpIdx)
                    {
                        isAccumulateWrite[sink.writeOp.index] = 1;
                    }
                }
            }

            std::unordered_map<uint32_t, std::vector<RootCandidate>> buckets;
            std::vector<uint8_t> seenRoots(state.memo.size(), 0);
            auto addCandidate = [&](ValueId rootValueId,
                                    OperationId anchorOpId,
                                    std::string_view rootSource,
                                    bool requireDeclaredRoot) {
                if (!rootValueId.valid())
                {
                    return;
                }
                const int32_t width = graph.valueWidth(rootValueId);
                if (width <= 0 || graph.valueIsInput(rootValueId) || graph.valueIsInout(rootValueId))
                {
                    return;
                }
                if (requireDeclaredRoot &&
                    !graph.isDeclaredSymbol(graph.valueSymbol(rootValueId)) &&
                    !graph.valueIsOutput(rootValueId))
                {
                    return;
                }
                const OperationId rootOpId = graph.valueDef(rootValueId);
                if (!rootOpId.valid())
                {
                    return;
                }
                if (rootValueId.index < seenRoots.size())
                {
                    if (seenRoots[rootValueId.index]) return;
                    seenRoots[rootValueId.index] = 1;
                }
                const AnalyzedNode analyzed = analyzeValue(graph, rootValueId, state);
                if (!analyzed.valid() || !analyzed.internal())
                {
                    return;
                }
                const std::size_t packedWidth =
                    static_cast<std::size_t>(width) * options.minGroupSize;
                if (packedWidth < options.minPackedWidth ||
                    packedWidth > options.maxPackedWidth)
                {
                    return;
                }
                RootCandidate candidate;
                candidate.value = rootValueId;
                candidate.rootOp = rootOpId;
                candidate.anchorOp = anchorOpId;
                candidate.anchorIndex = opOrderIndex[anchorOpId.index];
                candidate.sigId = analyzed.sigId;
                candidate.rootSource = rootSource;
                candidate.laneWidth = width;
                candidate.isSigned = graph.valueSigned(rootValueId);
                candidate.type = graph.valueType(rootValueId);
                candidate.treeNodes = analyzed.nodeCount;
                buckets[candidate.sigId].push_back(std::move(candidate));
            };
            for (OperationId opId : ops)
            {
                if (options.enableDeclaredRoots)
                {
                    const auto results = graph.opResults(opId);
                    if (results.size() == 1)
                    {
                        addCandidate(results[0], opId, "declared", options.requireDeclaredRoots);
                    }
                }
                if (!options.enableStorageDataRoots)
                {
                    continue;
                }
                const auto dataOperandIndex = storageDataOperandIndex(graph.opKind(opId));
                if (!dataOperandIndex ||
                    (!isAccumulateWrite.empty() && isAccumulateWrite[opId.index]))
                {
                    continue;
                }
                const auto operands = graph.opOperands(opId);
                if (*dataOperandIndex >= operands.size())
                {
                    continue;
                }
                addCandidate(operands[*dataOperandIndex], opId, "storage-data", false);
            }

            std::vector<CandidateGroup> groups;
            if (buckets.empty())
            {
                return groups;
            }
            CrossRootChecker checker(graph);

            for (auto &[sigId, candidates] : buckets)
            {
                (void)sigId;
                if (candidates.size() < options.minGroupSize)
                {
                    continue;
                }
                std::sort(candidates.begin(), candidates.end(),
                          [](const RootCandidate &lhs, const RootCandidate &rhs) {
                              return lhs.anchorIndex < rhs.anchorIndex;
                          });
                std::size_t begin = 0;
                while (begin < candidates.size())
                {
                    std::size_t end = begin + 1;
                    while (end < candidates.size() &&
                           candidates[end].anchorIndex - candidates[end - 1].anchorIndex <= options.maxRootGap)
                    {
                        ++end;
                    }

                    std::size_t cursor = begin;
                    while (cursor < end)
                    {
                        bool accepted = false;
                        std::size_t limit = std::min<std::size_t>(end - cursor, options.maxGroupSize);
                        while (limit >= options.minGroupSize)
                        {
                            std::vector<ValueId> groupValues;
                            groupValues.reserve(limit);
                            std::size_t packedWidth = 0;
                            for (std::size_t i = 0; i < limit; ++i)
                            {
                                groupValues.push_back(candidates[cursor + i].value);
                                packedWidth += static_cast<std::size_t>(candidates[cursor + i].laneWidth);
                            }
                            if (packedWidth >= options.minPackedWidth &&
                                packedWidth <= options.maxPackedWidth &&
                                !checker.hasCrossRootDependency(groupValues))
                            {
                                CandidateGroup group;
                                group.anchorIndex = candidates[cursor].anchorIndex;
                                group.roots.reserve(limit);
                                for (std::size_t i = 0; i < limit; ++i)
                                {
                                    group.roots.push_back(candidates[cursor + i]);
                                }
                                groups.push_back(std::move(group));
                                cursor += limit;
                                accepted = true;
                                break;
                            }
                            --limit;
                        }
                        if (!accepted)
                        {
                            ++cursor;
                        }
                    }

                    begin = end;
                }
            }

            std::sort(groups.begin(), groups.end(),
                      [](const CandidateGroup &lhs, const CandidateGroup &rhs) {
                          return lhs.anchorIndex < rhs.anchorIndex;
                      });
            return groups;
        }

        bool rewriteGroup(Graph &graph,
                          const CombLanePackOptions &options,
                          AnalyzeState &state,
                          std::span<const RootCandidate> group,
                          bool buildFullReport,
                          std::optional<CombLanePackReport> &reportOut,
                          std::size_t &rootsPackedOut,
                          std::size_t &packedBitsOut)
        {
            if (group.size() < options.minGroupSize)
            {
                return false;
            }
            std::vector<ValueId> groupValues;
            groupValues.reserve(group.size());
            for (const RootCandidate &candidate : group)
            {
                groupValues.push_back(candidate.value);
            }
            PackedBuilder builder(graph, options, state);
            auto packedRoot = builder.build(groupValues);
            if (!packedRoot)
            {
                return false;
            }

            const int64_t laneWidth = graph.valueWidth(group.front().value);
            rootsPackedOut = group.size();
            packedBitsOut = static_cast<std::size_t>(laneWidth) * group.size();
            CombLanePackReport report;
            if (buildFullReport)
            {
                report.graphName = graph.symbol();
                report.rootSource = std::string(group.front().rootSource);
                report.groupSize = group.size();
                report.laneWidth = static_cast<std::size_t>(laneWidth);
                report.packedWidth = packedBitsOut;
                report.treeNodes = group.front().treeNodes;
                report.rootKind =
                    std::string(wolvrix::lib::grh::toString(graph.opKind(group.front().rootOp)));
                report.anchorKind =
                    std::string(wolvrix::lib::grh::toString(graph.opKind(group.front().anchorOp)));
                report.signature = formatSignatureString(graph, group.front().value, state);
                report.packedRootValueId = packedRoot->index;
                report.rootSymbols.reserve(group.size());
                report.anchorSymbols.reserve(group.size());
                report.storageTargetSymbols.reserve(group.size());
            }
            for (std::size_t lane = 0; lane < group.size(); ++lane)
            {
                const ValueId oldValueId = group[lane].value;
                const int64_t low = static_cast<int64_t>(lane) * laneWidth;
                const int64_t high = low + laneWidth - 1;
                const ValueId replacement =
                    createSliceStatic(graph,
                                      *packedRoot,
                                      low,
                                      high,
                                      graph.valueSigned(oldValueId),
                                      graph.valueType(oldValueId),
                                      "pack-result-slice");
                if (auto oldLoc = graph.valueSrcLoc(oldValueId))
                {
                    graph.setValueSrcLoc(replacement, std::move(*oldLoc));
                }
                const auto oldSymbol = graph.valueSymbol(oldValueId);
                if (oldSymbol.valid())
                {
                    if (buildFullReport)
                    {
                        report.rootSymbols.push_back(std::string(graph.symbolText(oldSymbol)));
                    }
                    graph.setValueSymbol(oldValueId, graph.makeInternalValSym());
                    graph.setValueSymbol(replacement, oldSymbol);
                }
                else if (buildFullReport)
                {
                    report.rootSymbols.push_back("value#" + std::to_string(oldValueId.index));
                }
                if (buildFullReport)
                {
                    const auto anchorSym = graph.operationSymbol(group[lane].anchorOp);
                    if (anchorSym.valid() && !graph.symbolText(anchorSym).empty())
                    {
                        report.anchorSymbols.push_back(std::string(graph.symbolText(anchorSym)));
                    }
                    else
                    {
                        report.anchorSymbols.push_back("op#" + std::to_string(group[lane].anchorOp.index));
                    }
                    const auto anchorKind = graph.opKind(group[lane].anchorOp);
                    if (anchorKind == OperationKind::kRegisterWritePort)
                    {
                        if (const auto regSymbol = getStringAttrView(graph, group[lane].anchorOp, "regSymbol"))
                        {
                            report.storageTargetSymbols.emplace_back(*regSymbol);
                        }
                        else
                        {
                            report.storageTargetSymbols.emplace_back();
                        }
                    }
                    else if (anchorKind == OperationKind::kMemoryWritePort)
                    {
                        if (const auto memSymbol = getStringAttrView(graph, group[lane].anchorOp, "memSymbol"))
                        {
                            report.storageTargetSymbols.emplace_back(*memSymbol);
                        }
                        else
                        {
                            report.storageTargetSymbols.emplace_back();
                        }
                    }
                    else
                    {
                        report.storageTargetSymbols.emplace_back();
                    }
                }
                rebindOutputPorts(graph, oldValueId, replacement);
                graph.replaceAllUses(oldValueId, replacement);
            }
            if (buildFullReport)
            {
                std::ostringstream description;
                description << "comb-lane-pack merged graph=" << report.graphName
                            << " source=" << report.rootSource
                            << " roots=" << report.groupSize
                            << " lane-width=" << report.laneWidth
                            << " packed-width=" << report.packedWidth
                            << " root-kind=" << report.rootKind
                            << " anchor-kind=" << report.anchorKind;
                report.description = description.str();
                reportOut = std::move(report);
            }
            return true;
        }
    } // namespace

    CombLanePackPass::CombLanePackPass()
        : Pass("comb-lane-pack",
               "comb-lane-pack",
               "Pack repeated combinational sibling lanes into wider pointwise logic"),
          options_({})
    {
    }

    CombLanePackPass::CombLanePackPass(CombLanePackOptions options)
        : Pass("comb-lane-pack",
               "comb-lane-pack",
               "Pack repeated combinational sibling lanes into wider pointwise logic"),
          options_(options)
    {
    }

    PassResult CombLanePackPass::run()
    {
        PassResult result;
        if (options_.minGroupSize < 2)
        {
            error("comb-lane-pack min_group_size must be >= 2");
            result.failed = true;
            return result;
        }
        if (options_.maxGroupSize < options_.minGroupSize)
        {
            error("comb-lane-pack max_group_size must be >= min_group_size");
            result.failed = true;
            return result;
        }
        if (options_.maxPackedWidth < options_.minPackedWidth)
        {
            error("comb-lane-pack max_packed_width must be >= min_packed_width");
            result.failed = true;
            return result;
        }
        if (options_.maxTreeNodes == 0)
        {
            error("comb-lane-pack max_tree_nodes must be >= 1");
            result.failed = true;
            return result;
        }
        if (!options_.enableDeclaredRoots && !options_.enableStorageDataRoots)
        {
            error("comb-lane-pack requires at least one root source");
            result.failed = true;
            return result;
        }

        bool anyChanged = false;
        const bool buildFullReport = !options_.outputKey.empty();
        std::vector<CombLanePackReport> reports;
        std::size_t totalGroupsPacked = 0;
        std::size_t totalRoots = 0;
        std::size_t totalPackedBits = 0;
        for (const auto &entry : design().graphs())
        {
            Graph &graph = *entry.second;
            std::size_t groupsPacked = 0;
            AnalyzeState state(graph, options_);
            const std::vector<CandidateGroup> groups = collectCandidateGroups(graph, options_, state);
            for (const CandidateGroup &group : groups)
            {
                std::optional<CombLanePackReport> report;
                std::size_t groupRoots = 0;
                std::size_t groupBits = 0;
                if (!rewriteGroup(graph, options_, state, group.roots, buildFullReport, report, groupRoots, groupBits))
                {
                    continue;
                }
                anyChanged = true;
                ++groupsPacked;
                ++totalGroupsPacked;
                totalRoots += groupRoots;
                totalPackedBits += groupBits;
                if (report)
                {
                    reports.push_back(std::move(*report));
                }
            }
            if (groupsPacked != 0)
            {
                info(graph, "comb-lane-pack packed groups=" + std::to_string(groupsPacked));
            }
        }

        if (anyChanged && options_.runDce)
        {
            PassManagerOptions pmOptions;
            pmOptions.stopOnError = true;
            pmOptions.emitTiming = false;
            pmOptions.verbosity = verbosity();
            pmOptions.logLevel = LogLevel::Warn;
            pmOptions.keepDeclaredSymbols = keepDeclaredSymbols();
            pmOptions.logSink = [this](LogLevel level, std::string_view tag, std::string_view message) {
                this->log(level, tag, std::string(message));
            };
            PassManager cleanup(pmOptions);
            cleanup.addPass(std::make_unique<DeadCodeElimPass>());
            const PassManagerResult cleanupResult = cleanup.run(design(), diags());
            if (!cleanupResult.success)
            {
                result.failed = true;
                return result;
            }
        }

        result.changed = anyChanged;
        std::string summary = "comb-lane-pack summary groups=" + std::to_string(totalGroupsPacked);
        if (totalGroupsPacked != 0)
        {
            summary.append(" roots=");
            summary.append(std::to_string(totalRoots));
            summary.append(" packed-width=");
            summary.append(std::to_string(totalPackedBits));
            info(summary);
        }
        logInfo(summary);
        if (!options_.outputKey.empty())
        {
            setSessionValue(options_.outputKey, std::move(reports), "comb-lane-pack.reports");
        }
        return result;
    }

} // namespace wolvrix::lib::transform
