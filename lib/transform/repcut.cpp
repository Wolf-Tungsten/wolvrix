#include "transform/repcut.hpp"
#include "transform/repcut_initial_assignment.hpp"
#include "transform/repcut_boundary_bundle.hpp"
#include "transform/repcut_partition_set.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <fstream>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#if WOLVRIX_HAVE_MT_KAHYPAR
#include <mtkahypar.h>
#endif

namespace wolvrix::lib::transform
{

    namespace detail
    {

        RepcutBoundaryBundleResult buildRepcutBoundaryBundles(std::span<const RepcutBoundaryValueDesc> values, uint32_t maxBits)
        {
            struct GroupKey
            {
                uint32_t ownerPart = 0;
                std::string dstSignature;
                bool negedgeMutable = false;

                bool operator==(const GroupKey &other) const
                {
                    return ownerPart == other.ownerPart &&
                           negedgeMutable == other.negedgeMutable &&
                           dstSignature == other.dstSignature;
                }
            };

            struct GroupKeyHash
            {
                std::size_t operator()(const GroupKey &key) const
                {
                    std::size_t seed = std::hash<uint32_t>{}(key.ownerPart);
                    seed ^= std::hash<std::string>{}(key.dstSignature) + 0x9e3779b9u + (seed << 6) + (seed >> 2);
                    seed ^= std::hash<bool>{}(key.negedgeMutable) + 0x9e3779b9u + (seed << 6) + (seed >> 2);
                    return seed;
                }
            };

            auto formatSignature = [](const std::vector<uint32_t> &parts) {
                std::ostringstream oss;
                for (std::size_t i = 0; i < parts.size(); ++i)
                {
                    if (i > 0)
                    {
                        oss << "_";
                    }
                    oss << "p" << parts[i];
                }
                return oss.str();
            };

            std::unordered_map<GroupKey, std::vector<uint64_t>, GroupKeyHash> membersByKey;
            std::unordered_map<GroupKey, std::vector<uint32_t>, GroupKeyHash> dstPartsByKey;
            std::unordered_map<uint64_t, int64_t> widthByValue;
            membersByKey.reserve(values.size());
            dstPartsByKey.reserve(values.size());
            widthByValue.reserve(values.size());

            for (const auto &value : values)
            {
                if (value.width <= 0 || value.dstParts.empty())
                {
                    continue;
                }
                std::vector<uint32_t> dstParts = value.dstParts;
                std::sort(dstParts.begin(), dstParts.end());
                dstParts.erase(std::unique(dstParts.begin(), dstParts.end()), dstParts.end());
                if (dstParts.empty())
                {
                    continue;
                }

                GroupKey key;
                key.ownerPart = value.ownerPart;
                key.negedgeMutable = value.negedgeMutable;
                const std::string baseSig = formatSignature(dstParts);
                key.dstSignature = value.negedgeMutable ? ("neg_" + baseSig) : baseSig;
                membersByKey[key].push_back(value.valueKey);
                dstPartsByKey.emplace(key, dstParts);
                widthByValue.emplace(value.valueKey, value.width);
            }

            RepcutBoundaryBundleResult result;
            result.groups.reserve(membersByKey.size());
            for (auto &[key, members] : membersByKey)
            {
                if (members.size() == 1 && (!maxBits || widthByValue.at(members.front()) <= maxBits))
                {
                    continue;
                }
                std::sort(members.begin(), members.end());
                const auto &destinations = dstPartsByKey.at(key);
                RepcutBoundaryBundle bundle{key.ownerPart, destinations, key.dstSignature, {}, 0};
                auto flush = [&] {
                    if (bundle.members.empty()) return;
                    result.groups.push_back(std::move(bundle));
                    bundle = {key.ownerPart, destinations, key.dstSignature, {}, 0};
                };
                for (uint64_t member : members)
                {
                    const int64_t width = widthByValue.at(member);
                    if (maxBits && bundle.totalWidth + width > maxBits) flush();
                    if (maxBits && width > maxBits)
                    {
                        for (int64_t low = 0; low < width; low += maxBits)
                        {
                            result.groups.push_back({key.ownerPart, destinations, key.dstSignature, {member},
                                                     std::min<int64_t>(maxBits, width - low), low});
                        }
                    }
                    else
                    {
                        bundle.members.push_back(member);
                        bundle.totalWidth += width;
                    }
                }
                flush();
            }

            std::sort(result.groups.begin(),
                      result.groups.end(),
                      [](const RepcutBoundaryBundle &lhs, const RepcutBoundaryBundle &rhs) {
                          if (lhs.ownerPart != rhs.ownerPart)
                          {
                              return lhs.ownerPart < rhs.ownerPart;
                          }
                          if (lhs.dstSignature != rhs.dstSignature)
                          {
                              return lhs.dstSignature < rhs.dstSignature;
                          }
                          const uint64_t lhsFirst =
                              lhs.members.empty() ? std::numeric_limits<uint64_t>::max() : lhs.members.front();
                          const uint64_t rhsFirst =
                              rhs.members.empty() ? std::numeric_limits<uint64_t>::max() : rhs.members.front();
                          return lhsFirst == rhsFirst ? lhs.sourceLowBit < rhs.sourceLowBit : lhsFirst < rhsFirst;
                      });

            result.members.reserve(values.size());
            for (std::size_t groupIndex = 0; groupIndex < result.groups.size(); ++groupIndex)
            {
                const RepcutBoundaryBundle &bundle = result.groups[groupIndex];
                if (bundle.sourceLowBit >= 0) continue;
                int64_t bitCursor = bundle.totalWidth;
                for (const uint64_t member : bundle.members)
                {
                    auto widthIt = widthByValue.find(member);
                    if (widthIt == widthByValue.end() || widthIt->second <= 0 || bitCursor < widthIt->second)
                    {
                        continue;
                    }
                    RepcutBoundaryBundleMember layout;
                    layout.groupIndex = groupIndex;
                    layout.sliceStart = bitCursor - widthIt->second;
                    layout.sliceEnd = bitCursor - 1;
                    result.members.emplace(member, layout);
                    bitCursor -= widthIt->second;
                }
            }

            return result;
        }

    } // namespace detail

    namespace
    {
        using NodeId = uint32_t;
        using AscId = uint32_t;
        using PieceId = uint32_t;
        constexpr NodeId kInvalidNode = std::numeric_limits<NodeId>::max();
        constexpr PieceId kInvalidPiece = std::numeric_limits<PieceId>::max();
        constexpr std::size_t kMaxConeCollectThreads = 32;
        constexpr std::size_t kConeCollectChunkSize = 16;
        constexpr std::size_t kForbiddenCrossDiagLimit = 12;
        constexpr std::size_t kMaxPartitionCount = 4096;

        using PartitionSet = wolvrix::lib::transform::detail::PartitionSet;

        std::string_view repcutWeightModeName(RepcutWeightMode mode)
        {
            switch (mode)
            {
            case RepcutWeightMode::kBaseline:
                return "baseline";
            case RepcutWeightMode::kClosureAware:
                return "closure-aware";
            }
            return "unknown";
        }

        template <typename T>
        std::optional<T> getAttr(const wolvrix::lib::grh::Operation &op, std::string_view key)
        {
            std::optional<wolvrix::lib::grh::AttributeValue> attr = op.attr(key);
            if (!attr)
            {
                return std::nullopt;
            }
            if (auto ptr = std::get_if<T>(&*attr))
            {
                return *ptr;
            }
            return std::nullopt;
        }

        std::optional<std::vector<std::string>> getAttrStrings(const wolvrix::lib::grh::Operation &op,
                                                               std::string_view key)
        {
            return getAttr<std::vector<std::string>>(op, key);
        }

        std::optional<std::string> getAttrString(const wolvrix::lib::grh::Operation &op, std::string_view key)
        {
            return getAttr<std::string>(op, key);
        }

        wolvrix::lib::grh::OperationId findMatchingDpicImport(const wolvrix::lib::grh::Graph &graph,
                                                              const wolvrix::lib::grh::Operation &dpiCall)
        {
            if (dpiCall.kind() != wolvrix::lib::grh::OperationKind::kDpicCall)
            {
                return wolvrix::lib::grh::OperationId::invalid();
            }
            const auto importSym = getAttrString(dpiCall, "targetImportSymbol");
            if (!importSym || importSym->empty())
            {
                return wolvrix::lib::grh::OperationId::invalid();
            }
            const wolvrix::lib::grh::OperationId importOpId = graph.findOperation(*importSym);
            if (!importOpId.valid())
            {
                return wolvrix::lib::grh::OperationId::invalid();
            }
            if (graph.opKind(importOpId) != wolvrix::lib::grh::OperationKind::kDpicImport)
            {
                return wolvrix::lib::grh::OperationId::invalid();
            }
            return importOpId;
        }

        std::optional<bool> getAttrBool(const wolvrix::lib::grh::Operation &op, std::string_view key)
        {
            return getAttr<bool>(op, key);
        }

        bool opHasEvents(const wolvrix::lib::grh::Operation &op)
        {
            auto edges = getAttrStrings(op, "eventEdge");
            return edges && !edges->empty();
        }

        bool opHasEventsFast(const wolvrix::lib::grh::Graph &graph, wolvrix::lib::grh::OperationId opId)
        {
            if (const auto *attr = graph.opAttr(opId, "eventEdge"))
            {
                if (const auto *edges = std::get_if<std::vector<std::string>>(attr))
                {
                    return !edges->empty();
                }
            }
            return false;
        }

        bool isEffectOpKind(wolvrix::lib::grh::OperationKind kind)
        {
            return kind == wolvrix::lib::grh::OperationKind::kDpicCall ||
                   kind == wolvrix::lib::grh::OperationKind::kSystemTask;
        }

        bool opProducesEffectResult(const wolvrix::lib::grh::Operation &op)
        {
            if (!isEffectOpKind(op.kind()))
            {
                return false;
            }

            const auto outArgNames = getAttrStrings(op, "outArgName");
            const auto inoutArgNames = getAttrStrings(op, "inoutArgName");
            return getAttrBool(op, "hasReturn").value_or(false) ||
                   (outArgNames && !outArgNames->empty()) ||
                   (inoutArgNames && !inoutArgNames->empty());
        }

        bool opProducesEffectResultFast(const wolvrix::lib::grh::Graph &graph, wolvrix::lib::grh::OperationId opId)
        {
            if (!isEffectOpKind(graph.opKind(opId)))
            {
                return false;
            }
            if (const auto *hasRet = graph.opAttr(opId, "hasReturn"))
            {
                if (const auto *b = std::get_if<bool>(hasRet); b && *b)
                {
                    return true;
                }
            }
            if (const auto *outArgs = graph.opAttr(opId, "outArgName"))
            {
                if (const auto *vec = std::get_if<std::vector<std::string>>(outArgs); vec && !vec->empty())
                {
                    return true;
                }
            }
            if (const auto *inoutArgs = graph.opAttr(opId, "inoutArgName"))
            {
                if (const auto *vec = std::get_if<std::vector<std::string>>(inoutArgs); vec && !vec->empty())
                {
                    return true;
                }
            }
            return false;
        }

        bool isEffectExecutionAnchorOp(const wolvrix::lib::grh::Operation &op)
        {
            return isEffectOpKind(op.kind());
        }

        bool isSinkOpKind(wolvrix::lib::grh::OperationKind kind)
        {
            switch (kind)
            {
            case wolvrix::lib::grh::OperationKind::kRegisterWritePort:
            case wolvrix::lib::grh::OperationKind::kLatchWritePort:
            case wolvrix::lib::grh::OperationKind::kMemoryWritePort:
                return true;
            default:
                return false;
            }
        }

        bool isSinkOp(const wolvrix::lib::grh::Operation &op)
        {
            return isSinkOpKind(op.kind()) || isEffectExecutionAnchorOp(op);
        }

        bool isSinkOpFast(const wolvrix::lib::grh::Graph &graph, wolvrix::lib::grh::OperationId opId)
        {
            const auto kind = graph.opKind(opId);
            return isSinkOpKind(kind) || isEffectOpKind(kind);
        }

        bool isHierOpKind(wolvrix::lib::grh::OperationKind kind)
        {
            switch (kind)
            {
            case wolvrix::lib::grh::OperationKind::kInstance:
            case wolvrix::lib::grh::OperationKind::kBlackbox:
                return true;
            default:
                return false;
            }
        }

        bool isSourceOpKind(wolvrix::lib::grh::OperationKind kind)
        {
            switch (kind)
            {
            case wolvrix::lib::grh::OperationKind::kConstant:
            case wolvrix::lib::grh::OperationKind::kRegisterReadPort:
            case wolvrix::lib::grh::OperationKind::kLatchReadPort:
                return true;
            default:
                return false;
            }
        }

        bool isCombOp(const wolvrix::lib::grh::Operation &op)
        {
            if (opHasEvents(op))
            {
                return false;
            }

            switch (op.kind())
            {
            case wolvrix::lib::grh::OperationKind::kConstant:
            case wolvrix::lib::grh::OperationKind::kAdd:
            case wolvrix::lib::grh::OperationKind::kSub:
            case wolvrix::lib::grh::OperationKind::kMul:
            case wolvrix::lib::grh::OperationKind::kDiv:
            case wolvrix::lib::grh::OperationKind::kMod:
            case wolvrix::lib::grh::OperationKind::kEq:
            case wolvrix::lib::grh::OperationKind::kNe:
            case wolvrix::lib::grh::OperationKind::kCaseEq:
            case wolvrix::lib::grh::OperationKind::kCaseNe:
            case wolvrix::lib::grh::OperationKind::kWildcardEq:
            case wolvrix::lib::grh::OperationKind::kWildcardNe:
            case wolvrix::lib::grh::OperationKind::kLt:
            case wolvrix::lib::grh::OperationKind::kLe:
            case wolvrix::lib::grh::OperationKind::kGt:
            case wolvrix::lib::grh::OperationKind::kGe:
            case wolvrix::lib::grh::OperationKind::kAnd:
            case wolvrix::lib::grh::OperationKind::kOr:
            case wolvrix::lib::grh::OperationKind::kXor:
            case wolvrix::lib::grh::OperationKind::kXnor:
            case wolvrix::lib::grh::OperationKind::kNot:
            case wolvrix::lib::grh::OperationKind::kLogicAnd:
            case wolvrix::lib::grh::OperationKind::kLogicOr:
            case wolvrix::lib::grh::OperationKind::kLogicNot:
            case wolvrix::lib::grh::OperationKind::kReduceAnd:
            case wolvrix::lib::grh::OperationKind::kReduceOr:
            case wolvrix::lib::grh::OperationKind::kReduceXor:
            case wolvrix::lib::grh::OperationKind::kReduceNor:
            case wolvrix::lib::grh::OperationKind::kReduceNand:
            case wolvrix::lib::grh::OperationKind::kReduceXnor:
            case wolvrix::lib::grh::OperationKind::kShl:
            case wolvrix::lib::grh::OperationKind::kLShr:
            case wolvrix::lib::grh::OperationKind::kAShr:
            case wolvrix::lib::grh::OperationKind::kMux:
            case wolvrix::lib::grh::OperationKind::kAssign:
            case wolvrix::lib::grh::OperationKind::kConcat:
            case wolvrix::lib::grh::OperationKind::kReplicate:
            case wolvrix::lib::grh::OperationKind::kSliceStatic:
            case wolvrix::lib::grh::OperationKind::kSliceDynamic:
            case wolvrix::lib::grh::OperationKind::kSliceArray:
            case wolvrix::lib::grh::OperationKind::kMemoryReadPort:
                return true;
            case wolvrix::lib::grh::OperationKind::kSystemFunction:
            {
                auto sideEffects = getAttrBool(op, "hasSideEffects");
                return !sideEffects || !*sideEffects;
            }
            default:
                return false;
            }
        }

        bool isCombOpFast(const wolvrix::lib::grh::Graph &graph, wolvrix::lib::grh::OperationId opId)
        {
            const auto kind = graph.opKind(opId);
            switch (kind)
            {
            case wolvrix::lib::grh::OperationKind::kConstant:
            case wolvrix::lib::grh::OperationKind::kAdd:
            case wolvrix::lib::grh::OperationKind::kSub:
            case wolvrix::lib::grh::OperationKind::kMul:
            case wolvrix::lib::grh::OperationKind::kDiv:
            case wolvrix::lib::grh::OperationKind::kMod:
            case wolvrix::lib::grh::OperationKind::kEq:
            case wolvrix::lib::grh::OperationKind::kNe:
            case wolvrix::lib::grh::OperationKind::kCaseEq:
            case wolvrix::lib::grh::OperationKind::kCaseNe:
            case wolvrix::lib::grh::OperationKind::kWildcardEq:
            case wolvrix::lib::grh::OperationKind::kWildcardNe:
            case wolvrix::lib::grh::OperationKind::kLt:
            case wolvrix::lib::grh::OperationKind::kLe:
            case wolvrix::lib::grh::OperationKind::kGt:
            case wolvrix::lib::grh::OperationKind::kGe:
            case wolvrix::lib::grh::OperationKind::kAnd:
            case wolvrix::lib::grh::OperationKind::kOr:
            case wolvrix::lib::grh::OperationKind::kXor:
            case wolvrix::lib::grh::OperationKind::kXnor:
            case wolvrix::lib::grh::OperationKind::kNot:
            case wolvrix::lib::grh::OperationKind::kLogicAnd:
            case wolvrix::lib::grh::OperationKind::kLogicOr:
            case wolvrix::lib::grh::OperationKind::kLogicNot:
            case wolvrix::lib::grh::OperationKind::kReduceAnd:
            case wolvrix::lib::grh::OperationKind::kReduceOr:
            case wolvrix::lib::grh::OperationKind::kReduceXor:
            case wolvrix::lib::grh::OperationKind::kReduceNor:
            case wolvrix::lib::grh::OperationKind::kReduceNand:
            case wolvrix::lib::grh::OperationKind::kReduceXnor:
            case wolvrix::lib::grh::OperationKind::kShl:
            case wolvrix::lib::grh::OperationKind::kLShr:
            case wolvrix::lib::grh::OperationKind::kAShr:
            case wolvrix::lib::grh::OperationKind::kMux:
            case wolvrix::lib::grh::OperationKind::kAssign:
            case wolvrix::lib::grh::OperationKind::kConcat:
            case wolvrix::lib::grh::OperationKind::kReplicate:
            case wolvrix::lib::grh::OperationKind::kSliceStatic:
            case wolvrix::lib::grh::OperationKind::kSliceDynamic:
            case wolvrix::lib::grh::OperationKind::kSliceArray:
            case wolvrix::lib::grh::OperationKind::kMemoryReadPort:
                return !opHasEventsFast(graph, opId);
            case wolvrix::lib::grh::OperationKind::kSystemFunction:
            {
                if (opHasEventsFast(graph, opId))
                {
                    return false;
                }
                const auto *attr = graph.opAttr(opId, "hasSideEffects");
                const auto *sideEffects = attr ? std::get_if<bool>(attr) : nullptr;
                return !sideEffects || !*sideEffects;
            }
            default:
                return false;
            }
        }

        bool isAscConeTraversalOp(const wolvrix::lib::grh::Operation &op)
        {
            return isCombOp(op) || opProducesEffectResult(op);
        }

        bool isAscConeTraversalOpFast(const wolvrix::lib::grh::Graph &graph, wolvrix::lib::grh::OperationId opId)
        {
            return isCombOpFast(graph, opId) || opProducesEffectResultFast(graph, opId);
        }

        bool isSourceValue(const wolvrix::lib::grh::Graph &graph,
                           wolvrix::lib::grh::ValueId value,
                           const std::unordered_set<wolvrix::lib::grh::ValueId, wolvrix::lib::grh::ValueIdHash> &inoutInputValues)
        {
            if (graph.valueIsInput(value) ||
                (!inoutInputValues.empty() && inoutInputValues.find(value) != inoutInputValues.end()))
            {
                return true;
            }

            const wolvrix::lib::grh::OperationId defOp = graph.valueDef(value);
            if (!defOp.valid())
            {
                return true;
            }

            return isSourceOpKind(graph.opKind(defOp));
        }

        struct PhaseAData
        {
            std::vector<NodeId> opIndexToNode;
            std::vector<wolvrix::lib::grh::OperationId> nodeToOp;
            std::vector<std::vector<NodeId>> inNeighbors;
            std::vector<std::vector<NodeId>> outNeighbors;

            NodeId findNode(wolvrix::lib::grh::OperationId opId) const noexcept
            {
                if (!opId.valid() || opId.index >= opIndexToNode.size())
                {
                    return kInvalidNode;
                }
                const NodeId node = opIndexToNode[opId.index];
                if (node == kInvalidNode || node >= nodeToOp.size() || nodeToOp[node] != opId)
                {
                    return kInvalidNode;
                }
                return node;
            }

            NodeId requireNode(wolvrix::lib::grh::OperationId opId) const
            {
                const NodeId node = findNode(opId);
                if (node == kInvalidNode)
                {
                    throw std::out_of_range("PhaseAData::requireNode: operation not found");
                }
                return node;
            }
        };

        struct SinkRef
        {
            enum class Kind
            {
                Operation,
                OutputValue
            };

            Kind kind = Kind::Operation;
            wolvrix::lib::grh::OperationId op = wolvrix::lib::grh::OperationId::invalid();
            wolvrix::lib::grh::ValueId value = wolvrix::lib::grh::ValueId::invalid();
        };

        struct AscInfo
        {
            std::vector<size_t> sinks;
            std::vector<NodeId> combOps;
        };

        struct PhaseBData
        {
            std::vector<SinkRef> sinks;
            std::vector<AscInfo> ascs;
            std::vector<AscId> sinkToAsc;
            std::vector<std::vector<AscId>> nodeToAscs;
            std::vector<std::vector<NodeId>> pieces;
            std::vector<PieceId> nodeToPiece;
            std::vector<std::vector<AscId>> pieceToAscs;
            std::unordered_set<wolvrix::lib::grh::OperationId, wolvrix::lib::grh::OperationIdHash> cuttableMemReadOps;
            std::size_t cuttableMemReadConstAddrCount = 0;
            std::size_t cuttableMemReadRegAddrCount = 0;
            std::size_t cuttableMemReadAddrCoLocUnions = 0;
        };

        using ProgressLogger = std::function<void(const std::string &)>;

        struct HyperGraph
        {
            struct HyperEdge
            {
                std::vector<AscId> nodes;
                uint32_t weight = 1;
                PieceId pieceId = kInvalidPiece;
            };

            std::vector<uint32_t> nodeWeights;
            std::vector<HyperEdge> edges;
        };

        std::size_t storageBytesForWidth(int32_t width)
        {
            const int32_t clampedWidth = std::max(1, width);
            if (clampedWidth <= 8)
            {
                return 1;
            }
            if (clampedWidth <= 16)
            {
                return 2;
            }
            if (clampedWidth <= 32)
            {
                return 4;
            }
            if (clampedWidth <= 64)
            {
                return 8;
            }
            return static_cast<std::size_t>((clampedWidth + 63) / 64) * 8u;
        }

        struct ClosureWeightModel
        {
            std::vector<uint64_t> exclusiveWeights;
            std::vector<uint64_t> sharedIncidentWeights;
            std::vector<uint64_t> fullClosureWeights;
            std::vector<uint64_t> fairShareWeights;
            uint64_t referencedUniqueWeight = 0;
            uint64_t unreferencedPieceWeight = 0;
            uint64_t exclusiveUniqueWeight = 0;
            uint64_t sharedUniqueWeight = 0;
            uint64_t fairShareAllocatedWeight = 0;
            uint64_t fairSharePaddingWeight = 0;
            AscId maxFullClosureAscId = 0;
            uint64_t maxFullClosureWeight = 0;
        };

        struct ClosureAssignmentMetrics
        {
            std::vector<uint64_t> partitionLoads;
            std::vector<uint64_t> receiverExposureLoads;
            uint64_t loadSum = 0;
            uint64_t loadMax = 0;
            uint64_t receiverExposureMax = 0;
            uint64_t computeKm1 = 0;
            uint64_t communicationProxyKm1 = 0;
        };

        struct ClosureRefineStats
        {
            bool enabled = false;
            bool applied = false;
            std::string skipReason;
            std::size_t roundCount = 0;
            std::size_t moveCount = 0;
            ClosureAssignmentMetrics before;
            ClosureAssignmentMetrics after;
        };

        bool checkedAdd(uint64_t &value, uint64_t increment)
        {
            if (increment > std::numeric_limits<uint64_t>::max() - value)
            {
                return false;
            }
            value += increment;
            return true;
        }

        bool buildClosureWeightModel(const PhaseBData &phaseB,
                                     const std::vector<uint32_t> &pieceWeights,
                                     ClosureWeightModel &model,
                                     std::string &errorMessage)
        {
            if (pieceWeights.size() != phaseB.pieces.size() ||
                phaseB.pieceToAscs.size() != phaseB.pieces.size())
            {
                errorMessage = "repcut closure model: piece arrays have inconsistent sizes";
                return false;
            }

            model = {};
            model.exclusiveWeights.assign(phaseB.ascs.size(), 0);
            model.sharedIncidentWeights.assign(phaseB.ascs.size(), 0);
            model.fullClosureWeights.assign(phaseB.ascs.size(), 0);
            model.fairShareWeights.assign(phaseB.ascs.size(), 0);

            for (PieceId pid = 0; pid < phaseB.pieces.size(); ++pid)
            {
                if (phaseB.pieces[pid].empty())
                {
                    continue;
                }

                const uint64_t weight = pieceWeights[pid];
                const auto &ascs = phaseB.pieceToAscs[pid];
                if (ascs.empty())
                {
                    if (!checkedAdd(model.unreferencedPieceWeight, weight))
                    {
                        errorMessage = "repcut closure model: unreferenced weight overflow";
                        return false;
                    }
                    continue;
                }
                if (!checkedAdd(model.referencedUniqueWeight, weight))
                {
                    errorMessage = "repcut closure model: referenced weight overflow";
                    return false;
                }

                const bool shared = ascs.size() > 1;
                uint64_t &uniqueClassWeight =
                    shared ? model.sharedUniqueWeight : model.exclusiveUniqueWeight;
                if (!checkedAdd(uniqueClassWeight, weight))
                {
                    errorMessage = "repcut closure model: unique class weight overflow";
                    return false;
                }

                const uint64_t quotient = weight / ascs.size();
                const uint64_t remainder = weight % ascs.size();
                const std::size_t start = pid % ascs.size();
                for (std::size_t index = 0; index < ascs.size(); ++index)
                {
                    const AscId aid = ascs[index];
                    if (aid >= phaseB.ascs.size())
                    {
                        errorMessage = "repcut closure model: piece references invalid asc id";
                        return false;
                    }
                    if (!checkedAdd(model.fullClosureWeights[aid], weight))
                    {
                        errorMessage = "repcut closure model: full closure weight overflow";
                        return false;
                    }
                    uint64_t &classWeight =
                        shared ? model.sharedIncidentWeights[aid] : model.exclusiveWeights[aid];
                    if (!checkedAdd(classWeight, weight))
                    {
                        errorMessage = "repcut closure model: per-asc class weight overflow";
                        return false;
                    }

                    const std::size_t fairPosition = (start + index) % ascs.size();
                    const AscId fairAid = ascs[fairPosition];
                    const uint64_t fairWeight = quotient + (index < remainder ? 1u : 0u);
                    if (!checkedAdd(model.fairShareWeights[fairAid], fairWeight))
                    {
                        errorMessage = "repcut closure model: fair-share weight overflow";
                        return false;
                    }
                }
            }

            for (AscId aid = 0; aid < phaseB.ascs.size(); ++aid)
            {
                if (!checkedAdd(model.fairShareAllocatedWeight, model.fairShareWeights[aid]))
                {
                    errorMessage = "repcut closure model: fair-share total overflow";
                    return false;
                }
                if (model.fairShareWeights[aid] == 0)
                {
                    ++model.fairSharePaddingWeight;
                }
                if (model.fullClosureWeights[aid] > model.maxFullClosureWeight)
                {
                    model.maxFullClosureWeight = model.fullClosureWeights[aid];
                    model.maxFullClosureAscId = aid;
                }
            }

            if (model.exclusiveUniqueWeight + model.sharedUniqueWeight != model.referencedUniqueWeight ||
                model.fairShareAllocatedWeight != model.referencedUniqueWeight)
            {
                errorMessage = "repcut closure model: unique/fair-share conservation check failed";
                return false;
            }
            return true;
        }

        bool evaluateClosureAssignment(const PhaseBData &phaseB,
                                       const std::vector<uint32_t> &pieceWeights,
                                       const std::vector<uint32_t> &edgeProxyWeights,
                                       const std::vector<uint32_t> &ascPartition,
                                       std::size_t partitionCount,
                                       const std::vector<uint64_t> &receiverExposureWeights,
                                       uint32_t receiverExposureScale,
                                       ClosureAssignmentMetrics &metrics,
                                       std::string &errorMessage)
        {
            if (ascPartition.size() != phaseB.ascs.size() ||
                pieceWeights.size() != phaseB.pieces.size() ||
                edgeProxyWeights.size() != phaseB.pieces.size() ||
                partitionCount == 0)
            {
                errorMessage = "repcut closure assignment: inconsistent input sizes";
                return false;
            }
            if (receiverExposureScale > 0 && receiverExposureWeights.size() != phaseB.ascs.size())
            {
                errorMessage = "repcut closure assignment: receiver exposure array has inconsistent size";
                return false;
            }

            metrics = {};
            metrics.partitionLoads.assign(partitionCount, 0);
            if (receiverExposureScale > 0)
            {
                metrics.receiverExposureLoads.assign(partitionCount, 0);
            }
            std::vector<uint32_t> partStamps(partitionCount, 0);
            uint32_t stamp = 0;
            for (PieceId pid = 0; pid < phaseB.pieces.size(); ++pid)
            {
                if (phaseB.pieces[pid].empty() || phaseB.pieceToAscs[pid].empty())
                {
                    continue;
                }
                if (stamp == std::numeric_limits<uint32_t>::max())
                {
                    std::fill(partStamps.begin(), partStamps.end(), 0);
                    stamp = 1;
                }
                else
                {
                    ++stamp;
                }

                std::size_t connectivity = 0;
                for (const AscId aid : phaseB.pieceToAscs[pid])
                {
                    if (aid >= ascPartition.size() || ascPartition[aid] >= partitionCount)
                    {
                        errorMessage = "repcut closure assignment: partition id out of range";
                        return false;
                    }
                    const uint32_t part = ascPartition[aid];
                    if (partStamps[part] == stamp)
                    {
                        continue;
                    }
                    partStamps[part] = stamp;
                    ++connectivity;
                    if (!checkedAdd(metrics.partitionLoads[part], pieceWeights[pid]))
                    {
                        errorMessage = "repcut closure assignment: partition load overflow";
                        return false;
                    }
                }

                if (connectivity > 1)
                {
                    const uint64_t multiplier = connectivity - 1;
                    if (!checkedAdd(metrics.computeKm1, multiplier * pieceWeights[pid]) ||
                        !checkedAdd(metrics.communicationProxyKm1, multiplier * edgeProxyWeights[pid]))
                    {
                        errorMessage = "repcut closure assignment: km1 overflow";
                        return false;
                    }
                }
            }

            for (const uint64_t load : metrics.partitionLoads)
            {
                if (!checkedAdd(metrics.loadSum, load))
                {
                    errorMessage = "repcut closure assignment: load sum overflow";
                    return false;
                }
                metrics.loadMax = std::max(metrics.loadMax, load);
            }
            if (receiverExposureScale > 0)
            {
                for (AscId aid = 0; aid < ascPartition.size(); ++aid)
                {
                    const uint32_t part = ascPartition[aid];
                    const uint64_t exposure = receiverExposureWeights[aid];
                    const uint64_t increment = exposure > std::numeric_limits<uint64_t>::max() /
                                                           receiverExposureScale
                                                       ? std::numeric_limits<uint64_t>::max()
                                                       : exposure * receiverExposureScale;
                    if (increment > std::numeric_limits<uint64_t>::max() -
                                         metrics.receiverExposureLoads[part])
                    {
                        errorMessage = "repcut closure assignment: receiver exposure overflow";
                        return false;
                    }
                    metrics.receiverExposureLoads[part] += increment;
                }
                for (const uint64_t load : metrics.receiverExposureLoads)
                {
                    metrics.receiverExposureMax = std::max(metrics.receiverExposureMax, load);
                }
            }
            return true;
        }

        bool withinOnePercent(uint64_t value, uint64_t baseline)
        {
            return static_cast<unsigned __int128>(value) * 100u <=
                   static_cast<unsigned __int128>(baseline) * 101u;
        }

        bool refineClosureAssignment(const PhaseBData &phaseB,
                                     const std::vector<uint32_t> &pieceWeights,
                                     const std::vector<uint32_t> &edgeProxyWeights,
                                     const ClosureWeightModel &model,
                                     std::size_t partitionCount,
                                     std::vector<uint32_t> &ascPartition,
                                     const std::vector<uint64_t> &receiverExposureWeights,
                                     uint32_t receiverExposureScale,
                                     ClosureRefineStats &stats,
                                     std::string &errorMessage)
        {
            stats = {};
            stats.enabled = true;
            if (!evaluateClosureAssignment(
                    phaseB,
                    pieceWeights,
                    edgeProxyWeights,
                    ascPartition,
                    partitionCount,
                    receiverExposureWeights,
                    receiverExposureScale,
                    stats.before,
                    errorMessage))
            {
                return false;
            }
            stats.after = stats.before;

            if (partitionCount > 64)
            {
                stats.skipReason = "partition_count_exceeds_dense_refiner_limit";
                return true;
            }
            for (const uint32_t part : ascPartition)
            {
                if (part >= partitionCount)
                {
                    errorMessage = "repcut closure refiner: partition id out of range";
                    return false;
                }
            }
            if (phaseB.pieces.size() > std::numeric_limits<std::size_t>::max() / partitionCount)
            {
                stats.skipReason = "occupancy_size_overflow";
                return true;
            }

            const std::size_t occupancySize = phaseB.pieces.size() * partitionCount;
            std::size_t incidenceCount = 0;
            for (PieceId pid = 0; pid < phaseB.pieces.size(); ++pid)
            {
                if (phaseB.pieces[pid].empty())
                {
                    continue;
                }
                if (phaseB.pieceToAscs[pid].size() >
                    std::numeric_limits<std::size_t>::max() - incidenceCount)
                {
                    stats.skipReason = "incidence_size_overflow";
                    return true;
                }
                incidenceCount += phaseB.pieceToAscs[pid].size();
            }
            constexpr uint64_t kDenseRefinerWorkingSetLimitBytes = 512ull * 1024ull * 1024ull;
            const unsigned __int128 estimatedWorkingSetBytes =
                static_cast<unsigned __int128>(occupancySize) * sizeof(uint32_t) +
                static_cast<unsigned __int128>(incidenceCount) * sizeof(PieceId) +
                (static_cast<unsigned __int128>(phaseB.ascs.size()) + 1u) * sizeof(uint64_t) * 2u;
            if (estimatedWorkingSetBytes > kDenseRefinerWorkingSetLimitBytes)
            {
                stats.skipReason = "dense_refiner_working_set_exceeds_512mib";
                return true;
            }

            std::vector<uint32_t> occupancy(occupancySize, 0);
            std::vector<uint64_t> ascPieceOffsets(phaseB.ascs.size() + 1, 0);
            for (PieceId pid = 0; pid < phaseB.pieces.size(); ++pid)
            {
                if (phaseB.pieces[pid].empty())
                {
                    continue;
                }
                for (const AscId aid : phaseB.pieceToAscs[pid])
                {
                    if (aid >= phaseB.ascs.size())
                    {
                        errorMessage = "repcut closure refiner: invalid asc incidence";
                        return false;
                    }
                    ++ascPieceOffsets[aid + 1];
                    ++occupancy[static_cast<std::size_t>(pid) * partitionCount + ascPartition[aid]];
                }
            }
            for (std::size_t aid = 1; aid < ascPieceOffsets.size(); ++aid)
            {
                ascPieceOffsets[aid] += ascPieceOffsets[aid - 1];
            }
            if (ascPieceOffsets.back() > std::numeric_limits<std::size_t>::max())
            {
                errorMessage = "repcut closure refiner: incidence array too large";
                return false;
            }
            std::vector<PieceId> ascPieces(static_cast<std::size_t>(ascPieceOffsets.back()));
            std::vector<uint64_t> cursors = ascPieceOffsets;
            for (PieceId pid = 0; pid < phaseB.pieces.size(); ++pid)
            {
                if (phaseB.pieces[pid].empty())
                {
                    continue;
                }
                for (const AscId aid : phaseB.pieceToAscs[pid])
                {
                    ascPieces[static_cast<std::size_t>(cursors[aid]++)] = pid;
                }
            }

            std::vector<std::size_t> partAscCounts(partitionCount, 0);
            for (const uint32_t part : ascPartition)
            {
                if (part >= partitionCount)
                {
                    errorMessage = "repcut closure refiner: partition id out of range";
                    return false;
                }
                ++partAscCounts[part];
            }

            const uint64_t nominalTarget =
                (model.referencedUniqueWeight + partitionCount - 1) / partitionCount;
            std::vector<bool> overweightAsc(phaseB.ascs.size(), false);
            std::vector<bool> reservedPart(partitionCount, false);
            for (AscId aid = 0; aid < phaseB.ascs.size(); ++aid)
            {
                if (model.fullClosureWeights[aid] > nominalTarget)
                {
                    overweightAsc[aid] = true;
                    reservedPart[ascPartition[aid]] = true;
                }
            }

            struct MoveCandidate
            {
                bool valid = false;
                AscId aid = 0;
                uint32_t source = 0;
                uint32_t destination = 0;
                uint64_t sourceLoss = 0;
                uint64_t destinationGain = 0;
                std::vector<uint64_t> descendingLoads;
                std::vector<uint64_t> receiverLoads;
                std::vector<uint64_t> descendingReceiverLoads;
                uint64_t loadSum = 0;
                uint64_t communicationProxyKm1 = 0;
            };

            const bool receiverTailAware = receiverExposureScale > 0;
            auto candidateIsBetter = [receiverTailAware](const MoveCandidate &lhs, const MoveCandidate &rhs) {
                if (!rhs.valid)
                {
                    return true;
                }
                if (receiverTailAware && lhs.descendingReceiverLoads != rhs.descendingReceiverLoads)
                {
                    return lhs.descendingReceiverLoads < rhs.descendingReceiverLoads;
                }
                if (lhs.descendingLoads != rhs.descendingLoads)
                {
                    return lhs.descendingLoads < rhs.descendingLoads;
                }
                if (lhs.loadSum != rhs.loadSum)
                {
                    return lhs.loadSum < rhs.loadSum;
                }
                if (lhs.communicationProxyKm1 != rhs.communicationProxyKm1)
                {
                    return lhs.communicationProxyKm1 < rhs.communicationProxyKm1;
                }
                return std::tie(lhs.aid, lhs.destination) < std::tie(rhs.aid, rhs.destination);
            };

            std::vector<uint64_t> currentLoads = stats.before.partitionLoads;
            std::vector<uint64_t> currentReceiverLoads = stats.before.receiverExposureLoads;
            uint64_t currentLoadSum = stats.before.loadSum;
            uint64_t currentCommunicationKm1 = stats.before.communicationProxyKm1;
            constexpr std::size_t kMaxRounds = 4;
            constexpr std::size_t kMaxMoves = 64;
            constexpr std::size_t kDrainCandidateLimit = 128;
            for (std::size_t round = 0; round < kMaxRounds && stats.moveCount < kMaxMoves; ++round)
            {
                std::vector<bool> movedThisRound(phaseB.ascs.size(), false);
                std::vector<bool> blockedSources(partitionCount, false);
                bool acceptedInRound = false;
                while (stats.moveCount < kMaxMoves)
                {
                    std::optional<uint32_t> sourceCandidate;
                    for (uint32_t part = 0; part < partitionCount; ++part)
                    {
                        if (blockedSources[part] || partAscCounts[part] <= 1)
                        {
                            continue;
                        }
                        if (!sourceCandidate || currentLoads[part] > currentLoads[*sourceCandidate] ||
                            (currentLoads[part] == currentLoads[*sourceCandidate] && part < *sourceCandidate))
                        {
                            sourceCandidate = part;
                        }
                    }
                    if (!sourceCandidate)
                    {
                        break;
                    }
                    const uint32_t source = *sourceCandidate;
                    std::vector<uint64_t> currentDescendingLoads = currentLoads;
                    std::sort(currentDescendingLoads.begin(), currentDescendingLoads.end(), std::greater<>());
                    std::vector<uint64_t> currentDescendingReceiverLoads = currentReceiverLoads;
                    std::sort(
                        currentDescendingReceiverLoads.begin(),
                        currentDescendingReceiverLoads.end(),
                        std::greater<>());

                    MoveCandidate best;
                    std::vector<std::pair<uint64_t, AscId>> sourceCandidates;
                    for (AscId aid = 0; aid < phaseB.ascs.size(); ++aid)
                    {
                        if (ascPartition[aid] != source || movedThisRound[aid] || overweightAsc[aid])
                        {
                            continue;
                        }

                        const uint64_t begin = ascPieceOffsets[aid];
                        const uint64_t end = ascPieceOffsets[aid + 1];
                        uint64_t sourceLoss = 0;
                        for (uint64_t index = begin; index < end; ++index)
                        {
                            const PieceId pid = ascPieces[static_cast<std::size_t>(index)];
                            if (occupancy[static_cast<std::size_t>(pid) * partitionCount + source] == 1)
                            {
                                if (!checkedAdd(sourceLoss, pieceWeights[pid]))
                                {
                                    errorMessage = "repcut closure refiner: source loss overflow";
                                    return false;
                                }
                            }
                        }
                        if (sourceLoss == 0)
                        {
                            continue;
                        }
                        sourceCandidates.emplace_back(sourceLoss, aid);
                    }
                    std::sort(sourceCandidates.begin(), sourceCandidates.end(), [](const auto &lhs, const auto &rhs) {
                        if (lhs.first != rhs.first)
                        {
                            return lhs.first > rhs.first;
                        }
                        return lhs.second < rhs.second;
                    });
                    if (sourceCandidates.size() > kDrainCandidateLimit)
                    {
                        sourceCandidates.resize(kDrainCandidateLimit);
                    }

                    for (const auto &[sourceLoss, aid] : sourceCandidates)
                    {
                        const uint64_t begin = ascPieceOffsets[aid];
                        const uint64_t end = ascPieceOffsets[aid + 1];
                        uint64_t receiverMoveWeight = 0;
                        if (receiverTailAware)
                        {
                            const uint64_t exposure = receiverExposureWeights[aid];
                            receiverMoveWeight = exposure > std::numeric_limits<uint64_t>::max() /
                                                         receiverExposureScale
                                                     ? std::numeric_limits<uint64_t>::max()
                                                     : exposure * receiverExposureScale;
                        }
                        for (uint32_t destination = 0; destination < partitionCount; ++destination)
                        {
                            if (destination == source)
                            {
                                continue;
                            }
                            uint64_t destinationGain = 0;
                            __int128 communicationDelta = 0;
                            for (uint64_t index = begin; index < end; ++index)
                            {
                                const PieceId pid = ascPieces[static_cast<std::size_t>(index)];
                                const std::size_t base = static_cast<std::size_t>(pid) * partitionCount;
                                if (occupancy[base + destination] == 0)
                                {
                                    if (!checkedAdd(destinationGain, pieceWeights[pid]))
                                    {
                                        errorMessage = "repcut closure refiner: destination gain overflow";
                                        return false;
                                    }
                                    communicationDelta += static_cast<__int128>(edgeProxyWeights[pid]);
                                }
                                if (occupancy[base + source] == 1)
                                {
                                    communicationDelta -= static_cast<__int128>(edgeProxyWeights[pid]);
                                }
                            }
                            if (reservedPart[destination] && destinationGain > 0)
                            {
                                continue;
                            }

                            MoveCandidate candidate;
                            candidate.valid = true;
                            candidate.aid = aid;
                            candidate.source = source;
                            candidate.destination = destination;
                            candidate.sourceLoss = sourceLoss;
                            candidate.destinationGain = destinationGain;
                            std::vector<uint64_t> loads = currentLoads;
                            if (sourceLoss > loads[source] ||
                                !checkedAdd(loads[destination], destinationGain))
                            {
                                errorMessage = "repcut closure refiner: partition load update overflow";
                                return false;
                            }
                            loads[source] -= sourceLoss;
                            candidate.descendingLoads = loads;
                            std::sort(
                                candidate.descendingLoads.begin(), candidate.descendingLoads.end(), std::greater<>());
                            if (receiverTailAware)
                            {
                                candidate.receiverLoads = currentReceiverLoads;
                                if (receiverMoveWeight > candidate.receiverLoads[source])
                                {
                                    errorMessage = "repcut closure refiner: receiver exposure source underflow";
                                    return false;
                                }
                                candidate.receiverLoads[source] -= receiverMoveWeight;
                                if (receiverMoveWeight >
                                    std::numeric_limits<uint64_t>::max() - candidate.receiverLoads[destination])
                                {
                                    errorMessage = "repcut closure refiner: receiver exposure destination overflow";
                                    return false;
                                }
                                candidate.receiverLoads[destination] += receiverMoveWeight;
                                candidate.descendingReceiverLoads = candidate.receiverLoads;
                                std::sort(
                                    candidate.descendingReceiverLoads.begin(),
                                    candidate.descendingReceiverLoads.end(),
                                    std::greater<>());
                            }
                            if (sourceLoss > currentLoadSum)
                            {
                                errorMessage = "repcut closure refiner: load sum underflow";
                                return false;
                            }
                            candidate.loadSum = currentLoadSum - sourceLoss;
                            if (!checkedAdd(candidate.loadSum, destinationGain))
                            {
                                errorMessage = "repcut closure refiner: load sum overflow";
                                return false;
                            }
                            const __int128 updatedCommunicationKm1 =
                                static_cast<__int128>(currentCommunicationKm1) + communicationDelta;
                            if (updatedCommunicationKm1 < 0 ||
                                static_cast<unsigned __int128>(updatedCommunicationKm1) >
                                    std::numeric_limits<uint64_t>::max())
                            {
                                errorMessage = "repcut closure refiner: communication km1 update overflow";
                                return false;
                            }
                            candidate.communicationProxyKm1 = static_cast<uint64_t>(updatedCommunicationKm1);
                            if (!withinOnePercent(candidate.loadSum, stats.before.loadSum) ||
                                !withinOnePercent(
                                    candidate.communicationProxyKm1, stats.before.communicationProxyKm1))
                            {
                                continue;
                            }
                            if (receiverTailAware &&
                                (candidate.descendingReceiverLoads > currentDescendingReceiverLoads ||
                                 (candidate.descendingReceiverLoads == currentDescendingReceiverLoads &&
                                  candidate.descendingLoads > currentDescendingLoads)))
                            {
                                continue;
                            }
                            if ((!receiverTailAware && candidate.descendingLoads > currentDescendingLoads) ||
                                ((receiverTailAware
                                      ? candidate.descendingReceiverLoads == currentDescendingReceiverLoads &&
                                            candidate.descendingLoads == currentDescendingLoads
                                      : candidate.descendingLoads == currentDescendingLoads) &&
                                 std::tie(candidate.loadSum, candidate.communicationProxyKm1) >=
                                     std::tie(currentLoadSum, currentCommunicationKm1)))
                            {
                                continue;
                            }
                            if (candidateIsBetter(candidate, best))
                            {
                                best = std::move(candidate);
                            }
                        }
                    }

                    if (!best.valid)
                    {
                        blockedSources[source] = true;
                        continue;
                    }
                    const uint64_t begin = ascPieceOffsets[best.aid];
                    const uint64_t end = ascPieceOffsets[best.aid + 1];
                    for (uint64_t index = begin; index < end; ++index)
                    {
                        const PieceId pid = ascPieces[static_cast<std::size_t>(index)];
                        const std::size_t base = static_cast<std::size_t>(pid) * partitionCount;
                        --occupancy[base + best.source];
                        ++occupancy[base + best.destination];
                    }
                    currentLoads[best.source] -= best.sourceLoss;
                    currentLoads[best.destination] += best.destinationGain;
                    if (receiverTailAware)
                    {
                        currentReceiverLoads = best.receiverLoads;
                    }
                    currentLoadSum = best.loadSum;
                    currentCommunicationKm1 = best.communicationProxyKm1;
                    --partAscCounts[best.source];
                    ++partAscCounts[best.destination];
                    ascPartition[best.aid] = best.destination;
                    movedThisRound[best.aid] = true;
                    std::fill(blockedSources.begin(), blockedSources.end(), false);
                    ++stats.moveCount;
                    acceptedInRound = true;
                }
                ++stats.roundCount;
                if (!acceptedInRound)
                {
                    break;
                }
            }

            ClosureAssignmentMetrics recomputed;
            if (!evaluateClosureAssignment(
                    phaseB,
                    pieceWeights,
                    edgeProxyWeights,
                    ascPartition,
                    partitionCount,
                    receiverExposureWeights,
                    receiverExposureScale,
                    recomputed,
                    errorMessage))
            {
                return false;
            }
            if (recomputed.partitionLoads != currentLoads ||
                recomputed.loadSum != currentLoadSum ||
                recomputed.communicationProxyKm1 != currentCommunicationKm1)
            {
                errorMessage = "repcut closure refiner: incremental occupancy differs from full recomputation";
                return false;
            }
            stats.after = std::move(recomputed);
            stats.applied = stats.moveCount > 0;
            if (!stats.applied)
            {
                stats.skipReason = "no_budgeted_lexicographic_improvement";
            }
            return true;
        }

        struct StorageInfo
        {
            wolvrix::lib::grh::OperationId declOp = wolvrix::lib::grh::OperationId::invalid();
            std::vector<wolvrix::lib::grh::OperationId> readPorts;
            std::vector<wolvrix::lib::grh::OperationId> writePorts;
        };

        struct ValueInfo
        {
            std::string symbol;
            int32_t width = 0;
            bool isSigned = false;
            wolvrix::lib::grh::ValueType type = wolvrix::lib::grh::ValueType::Logic;
            std::optional<wolvrix::lib::grh::SrcLoc> srcLoc;
        };

        struct BoundaryPortGroup
        {
            uint32_t ownerPart = 0;
            std::vector<uint32_t> dstParts;
            std::string dstSignature;
            std::vector<wolvrix::lib::grh::ValueId> members;
            int64_t totalWidth = 0;
            int64_t sourceLowBit = -1;
        };

        struct BoundaryPortGroupMemberInfo
        {
            std::size_t groupIndex = 0;
            int64_t sliceStart = 0;
            int64_t sliceEnd = 0;
        };

        struct CrossPartitionValue
        {
            wolvrix::lib::grh::ValueId value = wolvrix::lib::grh::ValueId::invalid();
            uint32_t srcPart = 0;
            uint32_t dstPart = 0;
            bool requiresPort = false;
            bool allowed = true;
        };

        struct ForbiddenCrossSample
        {
            wolvrix::lib::grh::ValueId value = wolvrix::lib::grh::ValueId::invalid();
            wolvrix::lib::grh::OperationId defOp = wolvrix::lib::grh::OperationId::invalid();
            wolvrix::lib::grh::OperationKind defKind = wolvrix::lib::grh::OperationKind::kConstant;
            bool defKindKnown = false;
            wolvrix::lib::grh::OperationId useOp = wolvrix::lib::grh::OperationId::invalid();
            uint32_t srcPart = 0;
            uint32_t dstPart = 0;
        };

        std::string jsonEscape(std::string_view text)
        {
            std::string out;
            out.reserve(text.size() + 8);
            for (const char ch : text)
            {
                switch (ch)
                {
                case '\\':
                    out += "\\\\";
                    break;
                case '"':
                    out += "\\\"";
                    break;
                case '\n':
                    out += "\\n";
                    break;
                case '\r':
                    out += "\\r";
                    break;
                case '\t':
                    out += "\\t";
                    break;
                default:
                    out.push_back(ch);
                    break;
                }
            }
            return out;
        }

        std::string formatValueId(wolvrix::lib::grh::ValueId id)
        {
            std::ostringstream oss;
            oss << "v" << id.index << "g" << id.generation;
            return oss.str();
        }

        std::string formatOperationRef(const wolvrix::lib::grh::Graph &graph, wolvrix::lib::grh::OperationId opId)
        {
            if (!opId.valid())
            {
                return "<invalid>";
            }
            const auto op = graph.getOperation(opId);
            std::ostringstream oss;
            oss << "o" << opId.index << "g" << opId.generation
                << ":" << wolvrix::lib::grh::toString(op.kind())
                << ":" << op.symbolText();
            return oss.str();
        }

        ValueInfo captureValueInfo(const wolvrix::lib::grh::Graph &graph, wolvrix::lib::grh::ValueId valueId)
        {
            const auto value = graph.getValue(valueId);
            ValueInfo info;
            info.symbol = std::string(value.symbolText());
            info.width = value.width();
            info.isSigned = value.isSigned();
            info.type = value.type();
            info.srcLoc = value.srcLoc();
            return info;
        }

        std::string normalizePortBase(std::string_view text, std::string_view fallback)
        {
            std::string normalized = wolvrix::lib::grh::Graph::normalizeComponent(text);
            if (normalized.empty())
            {
                normalized = std::string(fallback);
            }
            if (!normalized.empty() && normalized.front() >= '0' && normalized.front() <= '9')
            {
                normalized.insert(normalized.begin(), '_');
            }
            return normalized;
        }

        std::vector<uint32_t> collectPartitionSetParts(const PartitionSet &set)
        {
            std::vector<uint32_t> parts;
            set.forEach([&](uint32_t partId) { parts.push_back(partId); });
            return parts;
        }


        std::string uniquePortName(std::unordered_set<std::string> &used, std::string base)
        {
            std::string candidate = std::move(base);
            if (used.insert(candidate).second)
            {
                return candidate;
            }
            const std::string root = candidate;
            int suffix = 0;
            while (true)
            {
                candidate = root + "_" + std::to_string(++suffix);
                if (used.insert(candidate).second)
                {
                    return candidate;
                }
            }
        }

        std::string uniqueGraphName(wolvrix::lib::grh::Design &design, std::string base)
        {
            std::string candidate = std::move(base);
            const std::string root = candidate;
            int suffix = 0;
            while (design.findGraph(candidate) != nullptr)
            {
                candidate = root + "_" + std::to_string(++suffix);
            }
            return candidate;
        }

        std::vector<std::string> splitPath(std::string_view path)
        {
            std::vector<std::string> out;
            std::string current;
            for (const char ch : path)
            {
                if (ch == '.')
                {
                    if (!current.empty())
                    {
                        out.push_back(current);
                        current.clear();
                    }
                    continue;
                }
                current.push_back(ch);
            }
            if (!current.empty())
            {
                out.push_back(current);
            }
            return out;
        }

        wolvrix::lib::grh::OperationId findUniqueInstance(const wolvrix::lib::grh::Graph &graph,
                                                          std::string_view instanceName)
        {
            wolvrix::lib::grh::OperationId found = wolvrix::lib::grh::OperationId::invalid();
            for (const auto opId : graph.operations())
            {
                if (!opId.valid())
                {
                    continue;
                }
                const auto op = graph.getOperation(opId);
                if (op.kind() != wolvrix::lib::grh::OperationKind::kInstance)
                {
                    continue;
                }
                const auto name = getAttrString(op, "instanceName");
                if (!name || *name != instanceName)
                {
                    continue;
                }
                if (found.valid())
                {
                    return wolvrix::lib::grh::OperationId::invalid();
                }
                found = opId;
            }
            return found;
        }

        std::optional<std::string> resolveTargetGraphName(wolvrix::lib::grh::Design &design,
                                                          std::string_view path,
                                                          std::string &error)
        {
            const std::vector<std::string> segments = splitPath(path);
            if (segments.empty())
            {
                error = "repcut path must not be empty";
                return std::nullopt;
            }
            if (segments.size() == 1)
            {
                if (design.findGraph(segments.front()) == nullptr)
                {
                    error = "repcut graph not found: " + segments.front();
                    return std::nullopt;
                }
                return segments.front();
            }

            auto *current = design.findGraph(segments.front());
            if (current == nullptr)
            {
                error = "repcut root graph not found: " + segments.front();
                return std::nullopt;
            }
            for (std::size_t i = 1; i < segments.size(); ++i)
            {
                const auto instOp = findUniqueInstance(*current, segments[i]);
                if (!instOp.valid())
                {
                    error = "repcut instance not found or not unique: " + segments[i];
                    return std::nullopt;
                }
                const auto op = current->getOperation(instOp);
                const auto moduleName = getAttrString(op, "moduleName");
                if (!moduleName || moduleName->empty())
                {
                    error = "repcut instance missing moduleName: " + segments[i];
                    return std::nullopt;
                }
                current = design.findGraph(*moduleName);
                if (current == nullptr)
                {
                    error = "repcut target module graph not found: " + *moduleName;
                    return std::nullopt;
                }
            }
            return current->symbol();
        }

        wolvrix::lib::grh::SymbolId internUniqueSymbol(wolvrix::lib::grh::Graph &graph, std::string base)
        {
            if (base.empty())
            {
                base = "value";
            }
            std::string candidate = std::move(base);
            const std::string root = candidate;
            int suffix = 0;
            while (true)
            {
                const wolvrix::lib::grh::SymbolId sym = graph.internSymbol(candidate);
                if (sym.valid() && !graph.findValue(sym).valid() && !graph.findOperation(sym).valid())
                {
                    return sym;
                }
                candidate = root + "_" + std::to_string(++suffix);
            }
        }

        wolvrix::lib::grh::OperationId buildInstance(
            wolvrix::lib::grh::Graph &parent,
            std::string_view moduleName,
            std::string_view instanceBase,
            const wolvrix::lib::grh::Graph &target,
            const std::unordered_map<std::string, wolvrix::lib::grh::ValueId> &inputMapping,
            const std::unordered_map<std::string, wolvrix::lib::grh::ValueId> &outputMapping)
        {
            const std::string opBase = std::string("inst_") + std::string(instanceBase);
            const wolvrix::lib::grh::SymbolId opSym = internUniqueSymbol(parent, opBase);
            const wolvrix::lib::grh::OperationId inst = parent.createOperation(wolvrix::lib::grh::OperationKind::kInstance, opSym);
            parent.setAttr(inst, "moduleName", std::string(moduleName));

            std::vector<std::string> inputNames;
            inputNames.reserve(target.inputPorts().size());
            for (const auto &port : target.inputPorts())
            {
                inputNames.push_back(port.name);
            }
            std::vector<std::string> outputNames;
            outputNames.reserve(target.outputPorts().size());
            for (const auto &port : target.outputPorts())
            {
                outputNames.push_back(port.name);
            }
            parent.setAttr(inst, "inputPortName", inputNames);
            parent.setAttr(inst, "outputPortName", outputNames);
            parent.setAttr(inst, "instanceName", std::string(instanceBase));

            for (const auto &portName : inputNames)
            {
                auto it = inputMapping.find(portName);
                if (it != inputMapping.end())
                {
                    parent.addOperand(inst, it->second);
                }
            }
            for (const auto &portName : outputNames)
            {
                auto it = outputMapping.find(portName);
                if (it != outputMapping.end())
                {
                    parent.addResult(inst, it->second);
                }
            }
            return inst;
        }

        class DisjointSet
        {
        public:
            explicit DisjointSet(size_t count)
                : parent_(count), rank_(count, 0)
            {
                for (size_t i = 0; i < count; ++i)
                {
                    parent_[i] = i;
                }
            }

            size_t find(size_t value)
            {
                size_t root = value;
                while (parent_[root] != root)
                {
                    root = parent_[root];
                }
                while (parent_[value] != value)
                {
                    const size_t next = parent_[value];
                    parent_[value] = root;
                    value = next;
                }
                return root;
            }

            void unite(size_t lhs, size_t rhs)
            {
                lhs = find(lhs);
                rhs = find(rhs);
                if (lhs == rhs)
                {
                    return;
                }
                if (rank_[lhs] < rank_[rhs])
                {
                    parent_[lhs] = rhs;
                }
                else if (rank_[lhs] > rank_[rhs])
                {
                    parent_[rhs] = lhs;
                }
                else
                {
                    parent_[rhs] = lhs;
                    ++rank_[lhs];
                }
            }

        private:
            std::vector<size_t> parent_;
            std::vector<uint32_t> rank_;
        };

        PhaseAData buildPhaseAData(const wolvrix::lib::grh::Graph &graph)
        {
            PhaseAData data;

            const std::span<const wolvrix::lib::grh::OperationId> ops = graph.operations();
            data.nodeToOp.reserve(ops.size());

            uint32_t maxOpIndex = 0;
            for (const auto opId : ops)
            {
                if (opId.index > maxOpIndex)
                {
                    maxOpIndex = opId.index;
                }
            }
            if (!ops.empty())
            {
                data.opIndexToNode.assign(static_cast<std::size_t>(maxOpIndex) + 1u, kInvalidNode);
            }

            for (const auto opId : ops)
            {
                const NodeId node = static_cast<NodeId>(data.nodeToOp.size());
                data.nodeToOp.push_back(opId);
                data.opIndexToNode[opId.index] = node;
            }

            const std::size_t nodeCount = data.nodeToOp.size();
            data.inNeighbors.resize(nodeCount);
            data.outNeighbors.resize(nodeCount);

            for (NodeId node = 0; node < nodeCount; ++node)
            {
                auto &inList = data.inNeighbors[node];
                const auto operands = graph.opOperands(data.nodeToOp[node]);
                if (operands.size() > 1)
                {
                    inList.reserve(operands.size());
                }
                for (const auto operand : operands)
                {
                    const wolvrix::lib::grh::OperationId predOp = graph.valueDef(operand);
                    const NodeId pred = data.findNode(predOp);
                    if (pred == kInvalidNode || pred == node)
                    {
                        continue;
                    }
                    inList.push_back(pred);
                }
                if (inList.size() > 1)
                {
                    std::sort(inList.begin(), inList.end());
                    inList.erase(std::unique(inList.begin(), inList.end()), inList.end());
                }
                for (const NodeId pred : inList)
                {
                    data.outNeighbors[pred].push_back(node);
                }
            }

            return data;
        }

        std::vector<SinkRef> collectSinks(const wolvrix::lib::grh::Graph &graph)
        {
            std::vector<SinkRef> sinks;
            sinks.reserve(graph.operations().size() + graph.outputPorts().size() + graph.inoutPorts().size() * 2);

            for (const auto opId : graph.operations())
            {
                if (!isSinkOpFast(graph, opId))
                {
                    continue;
                }
                SinkRef sink;
                sink.kind = SinkRef::Kind::Operation;
                sink.op = opId;
                sinks.push_back(sink);
            }
            for (const auto &port : graph.outputPorts())
            {
                SinkRef sink;
                sink.kind = SinkRef::Kind::OutputValue;
                sink.value = port.value;
                sinks.push_back(sink);
            }
            for (const auto &port : graph.inoutPorts())
            {
                SinkRef outSink;
                outSink.kind = SinkRef::Kind::OutputValue;
                outSink.value = port.out;
                sinks.push_back(outSink);

                SinkRef oeSink;
                oeSink.kind = SinkRef::Kind::OutputValue;
                oeSink.value = port.oe;
                sinks.push_back(oeSink);
            }

            return sinks;
        }

        struct MemSymbolCollectStats
        {
            uint64_t visitedNodes = 0;
            uint64_t memSymbolHits = 0;
        };

        struct MemSymbolIntern
        {
            uint32_t intern(const std::string &symbol)
            {
                auto it = symbolToId.find(symbol);
                if (it != symbolToId.end())
                {
                    return it->second;
                }
                const uint32_t id = static_cast<uint32_t>(idToSymbol.size());
                idToSymbol.push_back(symbol);
                symbolToId.emplace(idToSymbol.back(), id);
                return id;
            }

            std::unordered_map<std::string, uint32_t> symbolToId;
            std::vector<std::string> idToSymbol;
        };

        struct MemSymbolMemo
        {
            std::vector<std::vector<uint32_t>> nodeToMemSymbolIds;
            std::vector<uint8_t> nodeState;
        };

        const std::vector<uint32_t> &collectNodeMemSymbolIds(const wolvrix::lib::grh::Graph &graph,
                                                              const PhaseAData &phaseA,
                                                              NodeId node,
                                                              const std::unordered_set<wolvrix::lib::grh::ValueId, wolvrix::lib::grh::ValueIdHash> &inoutInputValues,
                                                              MemSymbolIntern &intern,
                                                              MemSymbolMemo &memo,
                                                              MemSymbolCollectStats &stats,
                                                              const std::vector<uint8_t> *cuttableMemReadNodes = nullptr)
        {
            static const std::vector<uint32_t> kEmpty;
            if (node >= memo.nodeToMemSymbolIds.size() || node >= memo.nodeState.size())
            {
                return kEmpty;
            }

            uint8_t &state = memo.nodeState[node];
            if (state == 2)
            {
                return memo.nodeToMemSymbolIds[node];
            }
            if (state == 1)
            {
                return kEmpty;
            }

            state = 1;
            ++stats.visitedNodes;
            std::vector<uint32_t> &result = memo.nodeToMemSymbolIds[node];
            result.clear();

            if (cuttableMemReadNodes != nullptr && node < cuttableMemReadNodes->size() &&
                (*cuttableMemReadNodes)[node] != 0u)
            {
                state = 2;
                return result;
            }

            const wolvrix::lib::grh::OperationId opId = phaseA.nodeToOp[node];
            if (graph.opKind(opId) == wolvrix::lib::grh::OperationKind::kMemoryReadPort)
            {
                if (const auto *attr = graph.opAttr(opId, "memSymbol"))
                {
                    if (const auto *sym = std::get_if<std::string>(attr))
                    {
                        ++stats.memSymbolHits;
                        result.push_back(intern.intern(*sym));
                    }
                }
            }

            if (isAscConeTraversalOpFast(graph, opId))
            {
                for (const auto operand : graph.opOperands(opId))
                {
                    if (isSourceValue(graph, operand, inoutInputValues))
                    {
                        continue;
                    }
                    const wolvrix::lib::grh::OperationId predOp = graph.valueDef(operand);
                    const NodeId predNode = phaseA.findNode(predOp);
                    if (predNode == kInvalidNode)
                    {
                        continue;
                    }
                    const std::vector<uint32_t> &childIds = collectNodeMemSymbolIds(graph,
                                                                                    phaseA,
                                                                                    predNode,
                                                                                    inoutInputValues,
                                                                                    intern,
                                                                                    memo,
                                                                                    stats,
                                                                                    cuttableMemReadNodes);
                    result.insert(result.end(), childIds.begin(), childIds.end());
                }
            }

            if (result.size() > 1)
            {
                std::sort(result.begin(), result.end());
                result.erase(std::unique(result.begin(), result.end()), result.end());
            }

            state = 2;
            return result;
        }

        void collectConeMemSymbolIds(const wolvrix::lib::grh::Graph &graph,
                                     const PhaseAData &phaseA,
                                     const SinkRef &sink,
                                     const std::unordered_set<wolvrix::lib::grh::ValueId, wolvrix::lib::grh::ValueIdHash> &inoutInputValues,
                                     MemSymbolIntern &intern,
                                     MemSymbolMemo &memo,
                                     std::unordered_set<uint32_t> &memSymbolIds,
                                     MemSymbolCollectStats &stats,
                                     const std::vector<uint8_t> *cuttableMemReadNodes = nullptr)
        {
            auto collectFromValue = [&](wolvrix::lib::grh::ValueId value) {
                if (isSourceValue(graph, value, inoutInputValues))
                {
                    return;
                }

                const wolvrix::lib::grh::OperationId defOp = graph.valueDef(value);
                const NodeId defNode = phaseA.findNode(defOp);
                if (defNode == kInvalidNode)
                {
                    return;
                }

                const std::vector<uint32_t> &ids = collectNodeMemSymbolIds(graph,
                                                                            phaseA,
                                                                            defNode,
                                                                            inoutInputValues,
                                                                            intern,
                                                                            memo,
                                                                            stats,
                                                                            cuttableMemReadNodes);
                memSymbolIds.insert(ids.begin(), ids.end());
            };

            if (sink.kind == SinkRef::Kind::Operation)
            {
                for (const auto operand : graph.opOperands(sink.op))
                {
                    collectFromValue(operand);
                }
            }
            else
            {
                collectFromValue(sink.value);
            }
        }

        struct EffectResultCollectStats
        {
            uint64_t visitedNodes = 0;
            uint64_t effectResultHits = 0;
        };

        struct EffectResultMemo
        {
            std::vector<std::vector<wolvrix::lib::grh::OperationId>> nodeToEffectResultOps;
            std::vector<uint8_t> nodeState;
        };

        const std::vector<wolvrix::lib::grh::OperationId> &
        collectNodeEffectResultOps(
            const wolvrix::lib::grh::Graph &graph,
            const PhaseAData &phaseA,
            NodeId node,
            const std::unordered_set<wolvrix::lib::grh::ValueId, wolvrix::lib::grh::ValueIdHash> &inoutInputValues,
            EffectResultMemo &memo,
            EffectResultCollectStats &stats,
            const std::vector<uint8_t> *cuttableMemReadNodes = nullptr)
        {
            static const std::vector<wolvrix::lib::grh::OperationId> kEmpty;
            if (node >= memo.nodeToEffectResultOps.size() || node >= memo.nodeState.size())
            {
                return kEmpty;
            }

            uint8_t &state = memo.nodeState[node];
            if (state == 2)
            {
                return memo.nodeToEffectResultOps[node];
            }
            if (state == 1)
            {
                return kEmpty;
            }

            state = 1;
            ++stats.visitedNodes;
            std::vector<wolvrix::lib::grh::OperationId> &result = memo.nodeToEffectResultOps[node];
            result.clear();

            if (cuttableMemReadNodes != nullptr && node < cuttableMemReadNodes->size() &&
                (*cuttableMemReadNodes)[node] != 0u)
            {
                state = 2;
                return result;
            }

            const wolvrix::lib::grh::OperationId opId = phaseA.nodeToOp[node];
            if (opProducesEffectResultFast(graph, opId))
            {
                ++stats.effectResultHits;
                result.push_back(opId);
            }

            if (isAscConeTraversalOpFast(graph, opId))
            {
                for (const auto operand : graph.opOperands(opId))
                {
                    if (isSourceValue(graph, operand, inoutInputValues))
                    {
                        continue;
                    }
                    const wolvrix::lib::grh::OperationId predOp = graph.valueDef(operand);
                    const NodeId predNode = phaseA.findNode(predOp);
                    if (predNode == kInvalidNode)
                    {
                        continue;
                    }
                    const auto &childOps =
                        collectNodeEffectResultOps(graph, phaseA, predNode, inoutInputValues, memo, stats, cuttableMemReadNodes);
                    result.insert(result.end(), childOps.begin(), childOps.end());
                }
            }

            if (result.size() > 1)
            {
                std::sort(result.begin(),
                          result.end(),
                          [](wolvrix::lib::grh::OperationId lhs, wolvrix::lib::grh::OperationId rhs) {
                              if (lhs.index != rhs.index)
                              {
                                  return lhs.index < rhs.index;
                              }
                              return lhs.generation < rhs.generation;
                          });
                result.erase(std::unique(result.begin(), result.end()), result.end());
            }

            state = 2;
            return result;
        }

        void collectConeEffectResultOps(
            const wolvrix::lib::grh::Graph &graph,
            const PhaseAData &phaseA,
            const SinkRef &sink,
            const std::unordered_set<wolvrix::lib::grh::ValueId, wolvrix::lib::grh::ValueIdHash> &inoutInputValues,
            EffectResultMemo &memo,
            std::unordered_set<wolvrix::lib::grh::OperationId, wolvrix::lib::grh::OperationIdHash> &effectResultOps,
            EffectResultCollectStats &stats,
            const std::vector<uint8_t> *cuttableMemReadNodes = nullptr)
        {
            auto collectFromValue = [&](wolvrix::lib::grh::ValueId value) {
                if (isSourceValue(graph, value, inoutInputValues))
                {
                    return;
                }

                const wolvrix::lib::grh::OperationId defOp = graph.valueDef(value);
                const NodeId defNode = phaseA.findNode(defOp);
                if (defNode == kInvalidNode)
                {
                    return;
                }

                const auto &ops =
                    collectNodeEffectResultOps(graph, phaseA, defNode, inoutInputValues, memo, stats, cuttableMemReadNodes);
                effectResultOps.insert(ops.begin(), ops.end());
            };

            if (sink.kind == SinkRef::Kind::Operation)
            {
                if (opProducesEffectResultFast(graph, sink.op))
                {
                    effectResultOps.insert(sink.op);
                }
                for (const auto operand : graph.opOperands(sink.op))
                {
                    collectFromValue(operand);
                }
            }
            else
            {
                collectFromValue(sink.value);
            }
        }

        void collectAscCone(const wolvrix::lib::grh::Graph &graph,
                            const PhaseAData &phaseA,
                            const std::vector<SinkRef> &sinks,
                            const std::unordered_set<wolvrix::lib::grh::ValueId, wolvrix::lib::grh::ValueIdHash> &inoutInputValues,
                            std::vector<uint32_t> &visitStamp,
                            const uint32_t visitEpoch,
                            AscInfo &asc,
                            const std::vector<uint8_t> *nodeAscTraversal = nullptr)
        {
            asc.combOps.clear();

            auto pushFromValue = [&](std::vector<NodeId> &stack, wolvrix::lib::grh::ValueId value) {
                if (isSourceValue(graph, value, inoutInputValues))
                {
                    return;
                }

                const wolvrix::lib::grh::OperationId defOp = graph.valueDef(value);
                const NodeId node = phaseA.findNode(defOp);
                if (node == kInvalidNode || node >= visitStamp.size() || visitStamp[node] == visitEpoch)
                {
                    return;
                }
                if (nodeAscTraversal != nullptr && !(*nodeAscTraversal)[node])
                {
                    return;
                }
                visitStamp[node] = visitEpoch;
                stack.push_back(node);
            };

            if (asc.sinks.size() >= 32)
            {
                const size_t reserveHint = std::min<size_t>(phaseA.nodeToOp.size(), asc.sinks.size() * 8);
                asc.combOps.reserve(reserveHint);
            }

            std::vector<NodeId> stack;
            stack.reserve(asc.sinks.size() * 2 + 4);
            for (const size_t sinkIndex : asc.sinks)
            {
                const SinkRef &sink = sinks[sinkIndex];
                if (sink.kind == SinkRef::Kind::Operation)
                {
                    for (const auto operand : graph.opOperands(sink.op))
                    {
                        pushFromValue(stack, operand);
                    }
                }
                else
                {
                    pushFromValue(stack, sink.value);
                }
            }

            while (!stack.empty())
            {
                const NodeId node = stack.back();
                stack.pop_back();

                if (nodeAscTraversal == nullptr)
                {
                    const auto opId = phaseA.nodeToOp[node];
                    if (isSourceOpKind(graph.opKind(opId)) || !isAscConeTraversalOpFast(graph, opId))
                    {
                        continue;
                    }
                }

                asc.combOps.push_back(node);
                for (const NodeId pred : phaseA.inNeighbors[node])
                {
                    if (pred >= visitStamp.size() || visitStamp[pred] == visitEpoch)
                    {
                        continue;
                    }
                    if (nodeAscTraversal != nullptr && !(*nodeAscTraversal)[pred])
                    {
                        continue;
                    }
                    visitStamp[pred] = visitEpoch;
                    stack.push_back(pred);
                }
            }
        }

        PhaseBData buildAscs(const wolvrix::lib::grh::Graph &graph,
                             const PhaseAData &phaseA,
                             const std::unordered_set<wolvrix::lib::grh::ValueId, wolvrix::lib::grh::ValueIdHash> &inoutInputValues,
                             const ProgressLogger &progressLogger,
                             bool cutRegisteredMemoryReads = false)
        {
            const auto phaseStart = std::chrono::steady_clock::now();
            auto msSince = [&](const std::chrono::steady_clock::time_point &start) -> uint64_t {
                return static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start)
                        .count());
            };

            PhaseBData data;
            data.sinks = collectSinks(graph);
            data.sinkToAsc.assign(data.sinks.size(), 0);

            if (progressLogger)
            {
                progressLogger("repcut phase-b/ascs: sinks_collected=" + std::to_string(data.sinks.size()));
            }

            if (data.sinks.empty())
            {
                return data;
            }

            DisjointSet dsu(data.sinks.size());

            std::unordered_map<std::string, std::vector<size_t>> regWriteSinks;
            std::unordered_map<std::string, std::vector<size_t>> latchWriteSinks;
            std::unordered_map<uint32_t, std::vector<size_t>> memWriteSinks;
            MemSymbolIntern memSymbolIntern;

            const auto indexStart = std::chrono::steady_clock::now();
            const size_t sinkCount = data.sinks.size();
            const size_t indexProgressEvery = sinkCount < 50000 ? 10000 : 50000;
            for (size_t i = 0; i < data.sinks.size(); ++i)
            {
                const SinkRef &sink = data.sinks[i];
                if (sink.kind != SinkRef::Kind::Operation)
                {
                    if (progressLogger && i > 0 && (i % indexProgressEvery) == 0)
                    {
                        progressLogger("repcut phase-b/ascs: index_sink_progress=" + std::to_string(i) +
                                       "/" + std::to_string(sinkCount) +
                                       " elapsed_ms=" + std::to_string(msSince(indexStart)));
                    }
                    continue;
                }
                if (const auto *attr = graph.opAttr(sink.op, "regSymbol"))
                {
                    if (const auto *sym = std::get_if<std::string>(attr))
                    {
                        regWriteSinks[*sym].push_back(i);
                    }
                }
                else if (const auto *attrLatch = graph.opAttr(sink.op, "latchSymbol"))
                {
                    if (const auto *sym = std::get_if<std::string>(attrLatch))
                    {
                        latchWriteSinks[*sym].push_back(i);
                    }
                }
                else if (const auto *attrMem = graph.opAttr(sink.op, "memSymbol"))
                {
                    if (const auto *sym = std::get_if<std::string>(attrMem))
                    {
                        const uint32_t symbolId = memSymbolIntern.intern(*sym);
                        memWriteSinks[symbolId].push_back(i);
                    }
                }

                if (progressLogger && i > 0 && (i % indexProgressEvery) == 0)
                {
                    progressLogger("repcut phase-b/ascs: index_sink_progress=" + std::to_string(i) +
                                   "/" + std::to_string(sinkCount) +
                                   " elapsed_ms=" + std::to_string(msSince(indexStart)));
                }
            }
            if (progressLogger)
            {
                progressLogger("repcut phase-b/ascs: index_sink_done reg_groups=" +
                               std::to_string(regWriteSinks.size()) + " latch_groups=" +
                               std::to_string(latchWriteSinks.size()) + " mem_groups=" +
                               std::to_string(memWriteSinks.size()) +
                               " elapsed_ms=" + std::to_string(msSince(indexStart)));
            }

            auto unionGroup = [&](const auto &groups) {
                for (const auto &[symbol, indices] : groups)
                {
                    (void)symbol;
                    if (indices.size() < 2)
                    {
                        continue;
                    }
                    const size_t root = indices[0];
                    for (size_t i = 1; i < indices.size(); ++i)
                    {
                        dsu.unite(root, indices[i]);
                    }
                }
            };
            const auto unionStart = std::chrono::steady_clock::now();
            unionGroup(regWriteSinks);
            unionGroup(latchWriteSinks);
            unionGroup(memWriteSinks);
            if (progressLogger)
            {
                progressLogger("repcut phase-b/ascs: union_symbol_groups_done elapsed_ms=" +
                               std::to_string(msSince(unionStart)));
            }

            std::vector<uint8_t> cuttableMemReadNode(phaseA.nodeToOp.size(), 0);
            std::vector<std::pair<NodeId, size_t>> cuttableMemReadOwnerSink;
            if (cutRegisteredMemoryReads)
            {
                std::unordered_set<std::string> memsWithFillPorts;
                for (const auto opId : graph.operations())
                {
                    if (graph.opKind(opId) == wolvrix::lib::grh::OperationKind::kMemoryFillPort)
                    {
                        if (const auto *attr = graph.opAttr(opId, "memSymbol"))
                        {
                            if (const auto *sym = std::get_if<std::string>(attr))
                            {
                                memsWithFillPorts.insert(*sym);
                            }
                        }
                    }
                }
                // Avoid cutting full-array constant-index read dumps (e.g. reg-to-mem banks with
                // dozens/hundreds of simultaneous constant-row reads): only allow const_addr cuts
                // on memories with at most a small number of constant-index read ports.
                constexpr std::size_t kMaxCuttableConstAddrReadsPerMem = 4;
                std::unordered_map<uint32_t, std::size_t> constAddrReadCountByMem;
                for (const auto opId : graph.operations())
                {
                    if (graph.opKind(opId) != wolvrix::lib::grh::OperationKind::kMemoryReadPort ||
                        opHasEventsFast(graph, opId))
                    {
                        continue;
                    }
                    const auto operands = graph.opOperands(opId);
                    if (operands.size() != 1u || !operands.front().valid() ||
                        graph.valueIsInput(operands.front()) || inoutInputValues.contains(operands.front()))
                    {
                        continue;
                    }
                    const auto addrDef = graph.valueDef(operands.front());
                    if (!addrDef.valid() || graph.opKind(addrDef) != wolvrix::lib::grh::OperationKind::kConstant)
                    {
                        continue;
                    }
                    const auto *memAttr = graph.opAttr(opId, "memSymbol");
                    const auto *memSym = memAttr ? std::get_if<std::string>(memAttr) : nullptr;
                    if (memSym == nullptr)
                    {
                        continue;
                    }
                    const auto memIdIt = memSymbolIntern.symbolToId.find(*memSym);
                    if (memIdIt != memSymbolIntern.symbolToId.end())
                    {
                        ++constAddrReadCountByMem[memIdIt->second];
                    }
                }
                std::size_t skippedFullArrayConstReads = 0;
                for (const auto opId : graph.operations())
                {
                    if (graph.opKind(opId) != wolvrix::lib::grh::OperationKind::kMemoryReadPort ||
                        opHasEventsFast(graph, opId))
                    {
                        continue;
                    }
                    const auto results = graph.opResults(opId);
                    const auto operands = graph.opOperands(opId);
                    if (results.size() != 1u || !results.front().valid() ||
                        operands.size() != 1u || !operands.front().valid())
                    {
                        continue;
                    }
                    const auto *memAttr = graph.opAttr(opId, "memSymbol");
                    const auto *memSym = memAttr ? std::get_if<std::string>(memAttr) : nullptr;
                    if (memSym == nullptr || memsWithFillPorts.contains(*memSym))
                    {
                        continue;
                    }
                    const auto memIdIt = memSymbolIntern.symbolToId.find(*memSym);
                    if (memIdIt == memSymbolIntern.symbolToId.end())
                    {
                        continue;
                    }
                    const auto memWrIt = memWriteSinks.find(memIdIt->second);
                    if (memWrIt == memWriteSinks.end() || memWrIt->second.empty())
                    {
                        continue;
                    }
                    const auto addrVal = operands.front();
                    if (graph.valueIsInput(addrVal) || inoutInputValues.contains(addrVal))
                    {
                        continue;
                    }
                    const auto addrDef = graph.valueDef(addrVal);
                    if (!addrDef.valid())
                    {
                        continue;
                    }
                    const auto addrKind = graph.opKind(addrDef);
                    const size_t memWriteSinkIdx = memWrIt->second.front();
                    bool eligible = false;
                    if (addrKind == wolvrix::lib::grh::OperationKind::kConstant)
                    {
                        const auto cIt = constAddrReadCountByMem.find(memIdIt->second);
                        if (cIt != constAddrReadCountByMem.end() &&
                            cIt->second <= kMaxCuttableConstAddrReadsPerMem)
                        {
                            eligible = true;
                            ++data.cuttableMemReadConstAddrCount;
                        }
                        else
                        {
                            ++skippedFullArrayConstReads;
                        }
                    }
                    else if (addrKind == wolvrix::lib::grh::OperationKind::kRegisterReadPort)
                    {
                        const auto *regAttr = graph.opAttr(addrDef, "regSymbol");
                        const auto *regSym = regAttr ? std::get_if<std::string>(regAttr) : nullptr;
                        if (regSym != nullptr)
                        {
                            const auto regWrIt = regWriteSinks.find(*regSym);
                            if (regWrIt != regWriteSinks.end() && !regWrIt->second.empty())
                            {
                                eligible = true;
                                ++data.cuttableMemReadRegAddrCount;
                                const size_t regRoot = dsu.find(regWrIt->second.front());
                                const size_t memRoot = dsu.find(memWriteSinkIdx);
                                if (regRoot != memRoot)
                                {
                                    dsu.unite(regRoot, memRoot);
                                    ++data.cuttableMemReadAddrCoLocUnions;
                                }
                            }
                        }
                    }
                    if (!eligible)
                    {
                        continue;
                    }
                    const NodeId rNode = phaseA.findNode(opId);
                    if (rNode == kInvalidNode)
                    {
                        continue;
                    }
                    cuttableMemReadNode[rNode] = 1u;
                    data.cuttableMemReadOps.insert(opId);
                    cuttableMemReadOwnerSink.emplace_back(rNode, memWriteSinkIdx);
                }
                if (progressLogger)
                {
                    progressLogger("repcut phase-b/ascs: cuttable_mem_reads total=" +
                                   std::to_string(data.cuttableMemReadOps.size()) +
                                   " const_addr=" + std::to_string(data.cuttableMemReadConstAddrCount) +
                                   " const_addr_skipped_full_array=" + std::to_string(skippedFullArrayConstReads) +
                                   " reg_addr=" + std::to_string(data.cuttableMemReadRegAddrCount) +
                                   " addr_coloc_unions=" + std::to_string(data.cuttableMemReadAddrCoLocUnions));
                }
            }
            const std::vector<uint8_t> *cuttableMemReadNodesPtr =
                data.cuttableMemReadOps.empty() ? nullptr : &cuttableMemReadNode;

            const auto memConeStart = std::chrono::steady_clock::now();
            const size_t memProgressEvery = sinkCount < 20000 ? 5000 : 20000;
            MemSymbolMemo memMemo;
            memMemo.nodeToMemSymbolIds.resize(phaseA.nodeToOp.size());
            memMemo.nodeState.resize(phaseA.nodeToOp.size(), 0);
            if (progressLogger)
            {
                progressLogger("repcut phase-b/ascs: collect_mem_symbols_begin mem_cone_union=enabled");
            }
            size_t batchStartIndex = 0;
            auto batchStart = memConeStart;
            uint64_t batchVisitedNodes = 0;
            uint64_t batchMemSymbolHits = 0;
            uint64_t batchDsuUnions = 0;
            std::unordered_set<uint32_t> batchUniqueMemSymbols;
            for (size_t i = 0; i < data.sinks.size(); ++i)
            {
                MemSymbolCollectStats sinkStats;
                std::unordered_set<uint32_t> sinkMemSymbolIds;
                collectConeMemSymbolIds(graph,
                                        phaseA,
                                        data.sinks[i],
                                        inoutInputValues,
                                        memSymbolIntern,
                                        memMemo,
                                        sinkMemSymbolIds,
                                        sinkStats,
                                        cuttableMemReadNodesPtr);
                batchVisitedNodes += sinkStats.visitedNodes;
                batchMemSymbolHits += sinkStats.memSymbolHits;
                for (const uint32_t memSymbolId : sinkMemSymbolIds)
                {
                    batchUniqueMemSymbols.insert(memSymbolId);
                    auto it = memWriteSinks.find(memSymbolId);
                    if (it == memWriteSinks.end())
                    {
                        continue;
                    }
                    for (const size_t writeSinkIndex : it->second)
                    {
                        const size_t sinkRoot = dsu.find(i);
                        const size_t writeRoot = dsu.find(writeSinkIndex);
                        if (sinkRoot != writeRoot)
                        {
                            ++batchDsuUnions;
                            dsu.unite(sinkRoot, writeRoot);
                        }
                    }
                }

                if (progressLogger && ((i + 1) % memProgressEvery) == 0)
                {
                    const size_t processed = i + 1;
                    progressLogger("repcut phase-b/ascs: collect_mem_symbols_progress=" + std::to_string(processed) +
                                   "/" + std::to_string(sinkCount) +
                                   " elapsed_ms=" + std::to_string(msSince(memConeStart)) +
                                   " batch_elapsed_ms=" + std::to_string(msSince(batchStart)) +
                                   " visited_nodes=" + std::to_string(batchVisitedNodes) +
                                   " mem_symbol_hits=" + std::to_string(batchMemSymbolHits) +
                                   " unique_mem_symbols=" + std::to_string(batchUniqueMemSymbols.size()) +
                                   " dsu_unions=" + std::to_string(batchDsuUnions));
                    batchStartIndex = processed;
                    batchStart = std::chrono::steady_clock::now();
                    batchVisitedNodes = 0;
                    batchMemSymbolHits = 0;
                    batchDsuUnions = 0;
                    batchUniqueMemSymbols.clear();
                }
            }
            if (progressLogger && batchStartIndex < sinkCount)
            {
                progressLogger("repcut phase-b/ascs: collect_mem_symbols_progress=" + std::to_string(sinkCount) +
                               "/" + std::to_string(sinkCount) +
                               " elapsed_ms=" + std::to_string(msSince(memConeStart)) +
                               " batch_elapsed_ms=" + std::to_string(msSince(batchStart)) +
                               " visited_nodes=" + std::to_string(batchVisitedNodes) +
                               " mem_symbol_hits=" + std::to_string(batchMemSymbolHits) +
                               " unique_mem_symbols=" + std::to_string(batchUniqueMemSymbols.size()) +
                               " dsu_unions=" + std::to_string(batchDsuUnions));
            }
            if (progressLogger)
            {
                progressLogger("repcut phase-b/ascs: collect_mem_symbols_done elapsed_ms=" +
                               std::to_string(msSince(memConeStart)));
            }

            const auto effectConeStart = std::chrono::steady_clock::now();
            const size_t effectProgressEvery = sinkCount < 20000 ? 5000 : 20000;
            EffectResultMemo effectMemo;
            effectMemo.nodeToEffectResultOps.resize(phaseA.nodeToOp.size());
            effectMemo.nodeState.resize(phaseA.nodeToOp.size(), 0);
            std::unordered_map<wolvrix::lib::grh::OperationId, size_t, wolvrix::lib::grh::OperationIdHash>
                firstSinkByEffectResult;
            if (progressLogger)
            {
                progressLogger("repcut phase-b/ascs: collect_effect_result_begin");
            }
            batchStartIndex = 0;
            batchStart = effectConeStart;
            uint64_t batchEffectVisitedNodes = 0;
            uint64_t batchEffectResultHits = 0;
            uint64_t batchEffectDsuUnions = 0;
            std::unordered_set<wolvrix::lib::grh::OperationId, wolvrix::lib::grh::OperationIdHash>
                batchUniqueEffectResults;
            for (size_t i = 0; i < data.sinks.size(); ++i)
            {
                EffectResultCollectStats sinkStats;
                std::unordered_set<wolvrix::lib::grh::OperationId, wolvrix::lib::grh::OperationIdHash>
                    sinkEffectResults;
                collectConeEffectResultOps(graph,
                                           phaseA,
                                           data.sinks[i],
                                           inoutInputValues,
                                           effectMemo,
                                           sinkEffectResults,
                                           sinkStats,
                                           cuttableMemReadNodesPtr);
                batchEffectVisitedNodes += sinkStats.visitedNodes;
                batchEffectResultHits += sinkStats.effectResultHits;
                for (const auto effectResultOp : sinkEffectResults)
                {
                    batchUniqueEffectResults.insert(effectResultOp);
                    const auto [it, inserted] = firstSinkByEffectResult.emplace(effectResultOp, i);
                    if (inserted)
                    {
                        continue;
                    }
                    const size_t sinkRoot = dsu.find(i);
                    const size_t firstRoot = dsu.find(it->second);
                    if (sinkRoot != firstRoot)
                    {
                        ++batchEffectDsuUnions;
                        dsu.unite(sinkRoot, firstRoot);
                    }
                }

                if (progressLogger && ((i + 1) % effectProgressEvery) == 0)
                {
                    const size_t processed = i + 1;
                    progressLogger("repcut phase-b/ascs: collect_effect_result_progress=" +
                                   std::to_string(processed) + "/" + std::to_string(sinkCount) +
                                   " elapsed_ms=" + std::to_string(msSince(effectConeStart)) +
                                   " batch_elapsed_ms=" + std::to_string(msSince(batchStart)) +
                                   " visited_nodes=" + std::to_string(batchEffectVisitedNodes) +
                                   " effect_result_hits=" + std::to_string(batchEffectResultHits) +
                                   " unique_effect_results=" + std::to_string(batchUniqueEffectResults.size()) +
                                   " dsu_unions=" + std::to_string(batchEffectDsuUnions));
                    batchStartIndex = processed;
                    batchStart = std::chrono::steady_clock::now();
                    batchEffectVisitedNodes = 0;
                    batchEffectResultHits = 0;
                    batchEffectDsuUnions = 0;
                    batchUniqueEffectResults.clear();
                }
            }
            if (progressLogger && batchStartIndex < sinkCount)
            {
                progressLogger("repcut phase-b/ascs: collect_effect_result_progress=" +
                               std::to_string(sinkCount) + "/" + std::to_string(sinkCount) +
                               " elapsed_ms=" + std::to_string(msSince(effectConeStart)) +
                               " batch_elapsed_ms=" + std::to_string(msSince(batchStart)) +
                               " visited_nodes=" + std::to_string(batchEffectVisitedNodes) +
                               " effect_result_hits=" + std::to_string(batchEffectResultHits) +
                               " unique_effect_results=" + std::to_string(batchUniqueEffectResults.size()) +
                               " dsu_unions=" + std::to_string(batchEffectDsuUnions));
            }
            if (progressLogger)
            {
                progressLogger("repcut phase-b/ascs: collect_effect_result_done elapsed_ms=" +
                               std::to_string(msSince(effectConeStart)));
            }

            std::unordered_map<size_t, AscId> ascByRoot;
            const auto rootBuildStart = std::chrono::steady_clock::now();
            for (size_t i = 0; i < data.sinks.size(); ++i)
            {
                const size_t root = dsu.find(i);
                auto [it, inserted] = ascByRoot.emplace(root, static_cast<AscId>(data.ascs.size()));
                if (inserted)
                {
                    data.ascs.emplace_back();
                }
                const AscId aid = it->second;
                data.ascs[aid].sinks.push_back(i);
                data.sinkToAsc[i] = aid;
            }
            if (progressLogger)
            {
                progressLogger("repcut phase-b/ascs: build_asc_roots_done ascs=" +
                               std::to_string(data.ascs.size()) +
                               " elapsed_ms=" + std::to_string(msSince(rootBuildStart)));
            }

            const auto collectConeStart = std::chrono::steady_clock::now();
            const size_t ascProgressEvery = data.ascs.size() < 2000 ? 200 : 1000;
            const size_t totalAscs = data.ascs.size();
            const size_t hwThreads =
                std::max<size_t>(1, static_cast<size_t>(std::thread::hardware_concurrency()));
            const size_t threadCount = std::min<size_t>(
                totalAscs,
                std::min<size_t>(kMaxConeCollectThreads, hwThreads));

            std::vector<uint8_t> nodeAscTraversal(phaseA.nodeToOp.size(), 0);
            for (NodeId node = 0; node < phaseA.nodeToOp.size(); ++node)
            {
                if (cuttableMemReadNode[node] != 0u)
                {
                    continue;
                }
                const auto opId = phaseA.nodeToOp[node];
                if (!isSourceOpKind(graph.opKind(opId)) && isAscConeTraversalOpFast(graph, opId))
                {
                    nodeAscTraversal[node] = 1;
                }
            }

            if (threadCount <= 1 || totalAscs < kConeCollectChunkSize * 2)
            {
                std::vector<uint32_t> coneVisitStamp(phaseA.nodeToOp.size(), 0);
                uint32_t coneVisitEpoch = 1;
                for (AscId aid = 0; aid < totalAscs; ++aid)
                {
                    collectAscCone(graph,
                                   phaseA,
                                   data.sinks,
                                   inoutInputValues,
                                   coneVisitStamp,
                                   coneVisitEpoch,
                                   data.ascs[aid],
                                   &nodeAscTraversal);
                    ++coneVisitEpoch;
                    if (coneVisitEpoch == 0)
                    {
                        std::fill(coneVisitStamp.begin(), coneVisitStamp.end(), 0);
                        coneVisitEpoch = 1;
                    }

                    if (progressLogger && aid > 0 && (aid % ascProgressEvery) == 0)
                    {
                        progressLogger("repcut phase-b/ascs: collect_cones_progress=" +
                                       std::to_string(aid) + "/" + std::to_string(totalAscs) +
                                       " elapsed_ms=" + std::to_string(msSince(collectConeStart)));
                    }
                }
            }
            else
            {
                if (progressLogger)
                {
                    progressLogger("repcut phase-b/ascs: collect_cones_parallel threads=" +
                                   std::to_string(threadCount) +
                                   " chunk=" + std::to_string(kConeCollectChunkSize));
                }

                std::atomic<size_t> nextAsc{0};
                std::atomic<size_t> processedAscs{0};
                std::vector<std::thread> workers;
                workers.reserve(threadCount);

                for (size_t t = 0; t < threadCount; ++t)
                {
                    workers.emplace_back([&, t]() {
                        (void)t;
                        std::vector<uint32_t> visitStamp(phaseA.nodeToOp.size(), 0);
                        uint32_t visitEpoch = 1;
                        while (true)
                        {
                            const size_t begin = nextAsc.fetch_add(kConeCollectChunkSize, std::memory_order_relaxed);
                            if (begin >= totalAscs)
                            {
                                break;
                            }
                            const size_t end = std::min(totalAscs, begin + kConeCollectChunkSize);
                            for (size_t aid = begin; aid < end; ++aid)
                            {
                                collectAscCone(graph,
                                               phaseA,
                                               data.sinks,
                                               inoutInputValues,
                                               visitStamp,
                                               visitEpoch,
                                               data.ascs[aid],
                                               &nodeAscTraversal);
                                ++visitEpoch;
                                if (visitEpoch == 0)
                                {
                                    std::fill(visitStamp.begin(), visitStamp.end(), 0);
                                    visitEpoch = 1;
                                }
                            }
                            processedAscs.fetch_add(end - begin, std::memory_order_relaxed);
                        }
                    });
                }

                if (progressLogger)
                {
                    size_t nextProgress = ascProgressEvery;
                    while (nextProgress < totalAscs)
                    {
                        const size_t done = processedAscs.load(std::memory_order_relaxed);
                        if (done >= nextProgress)
                        {
                            progressLogger("repcut phase-b/ascs: collect_cones_progress=" +
                                           std::to_string(nextProgress) + "/" + std::to_string(totalAscs) +
                                           " elapsed_ms=" + std::to_string(msSince(collectConeStart)));
                            nextProgress += ascProgressEvery;
                            continue;
                        }
                        std::this_thread::sleep_for(std::chrono::milliseconds(5));
                    }
                }

                for (auto &worker : workers)
                {
                    worker.join();
                }
            }

            if (progressLogger)
            {
                progressLogger("repcut phase-b/ascs: collect_cones_done elapsed_ms=" +
                               std::to_string(msSince(collectConeStart)) +
                               " total_elapsed_ms=" + std::to_string(msSince(phaseStart)));
            }

            // Attach each cuttable kMemoryReadPort exclusively to its memory's writer ASC
            // so the read executes once in the memory's owner partition and its cost/PGO
            // work is attributed to that ASC (never duplicated into consumer ASCs).
            for (const auto &[rNode, ownerWriteSink] : cuttableMemReadOwnerSink)
            {
                const AscId ownerAsc = data.sinkToAsc[ownerWriteSink];
                data.ascs[ownerAsc].combOps.push_back(rNode);
            }

            if (progressLogger && !data.ascs.empty())
            {
                std::vector<AscId> orderedAscs;
                orderedAscs.reserve(data.ascs.size());
                for (AscId aid = 0; aid < data.ascs.size(); ++aid)
                {
                    orderedAscs.push_back(aid);
                }
                std::sort(orderedAscs.begin(),
                          orderedAscs.end(),
                          [&](AscId lhs, AscId rhs) {
                              const std::size_t lhsSize = data.ascs[lhs].combOps.size();
                              const std::size_t rhsSize = data.ascs[rhs].combOps.size();
                              if (lhsSize != rhsSize)
                              {
                                  return lhsSize > rhsSize;
                              }
                              return lhs < rhs;
                          });

                const std::size_t limit = std::min<std::size_t>(5, orderedAscs.size());
                constexpr std::size_t kTopAscSymbolLogLimit = 64;
                for (std::size_t rank = 0; rank < limit; ++rank)
                {
                    const AscId aid = orderedAscs[rank];
                    const AscInfo &asc = data.ascs[aid];
                    std::vector<std::string_view> opSymbols;
                    std::vector<std::string> ownedFallbacks;
                    opSymbols.reserve(asc.combOps.size());
                    for (const NodeId node : asc.combOps)
                    {
                        if (node >= phaseA.nodeToOp.size())
                        {
                            continue;
                        }
                        const auto opId = phaseA.nodeToOp[node];
                        if (!opId.valid())
                        {
                            continue;
                        }
                        const std::string_view symText = graph.symbolText(graph.operationSymbol(opId));
                        if (!symText.empty())
                        {
                            opSymbols.push_back(symText);
                        }
                        else
                        {
                            ownedFallbacks.push_back(formatOperationRef(graph, opId));
                            opSymbols.push_back(ownedFallbacks.back());
                        }
                    }
                    const std::size_t emittedCount = std::min<std::size_t>(kTopAscSymbolLogLimit, opSymbols.size());
                    std::partial_sort(opSymbols.begin(), opSymbols.begin() + static_cast<std::ptrdiff_t>(emittedCount),
                                      opSymbols.end());

                    std::ostringstream ascLog;
                    ascLog << "repcut phase-b/ascs: top_asc rank=" << (rank + 1)
                           << " aid=" << aid
                           << " comb_ops=" << asc.combOps.size()
                           << " sinks=" << asc.sinks.size()
                           << " op_symbols=[";
                    for (std::size_t i = 0; i < emittedCount; ++i)
                    {
                        if (i > 0)
                        {
                            ascLog << ", ";
                        }
                        ascLog << opSymbols[i];
                    }
                    if (opSymbols.size() > emittedCount)
                    {
                        if (emittedCount > 0)
                        {
                            ascLog << ", ";
                        }
                        ascLog << "... +" << (opSymbols.size() - emittedCount) << " more";
                    }
                    ascLog << "]";
                    progressLogger(ascLog.str());
                }
            }

            return data;
        }

        void normalizeNodeToAscs(std::vector<std::vector<AscId>> &nodeToAscs)
        {
            for (auto &ascs : nodeToAscs)
            {
                std::sort(ascs.begin(), ascs.end());
                ascs.erase(std::unique(ascs.begin(), ascs.end()), ascs.end());
            }
        }

        NodeId chooseAscSeedNode(const AscInfo &asc,
                                 const std::vector<SinkRef> &sinks,
                                 const PhaseAData &phaseA)
        {
            for (const size_t sinkIndex : asc.sinks)
            {
                const SinkRef &sink = sinks[sinkIndex];
                if (sink.kind != SinkRef::Kind::Operation)
                {
                    continue;
                }
                const NodeId node = phaseA.findNode(sink.op);
                if (node != kInvalidNode)
                {
                    return node;
                }
            }
            if (!asc.combOps.empty())
            {
                return *asc.combOps.begin();
            }
            return kInvalidNode;
        }

        void findPiece(NodeId seed,
                       PieceId pid,
                       const PhaseAData &phaseA,
                       const std::vector<std::vector<AscId>> &nodeToAscs,
                       const std::vector<uint32_t> &nodeAscSetId,
                       std::vector<std::vector<NodeId>> &pieces,
                       std::vector<PieceId> &nodeToPiece,
                       std::vector<std::vector<AscId>> &pieceToAscs,
                       std::vector<NodeId> &stack)
        {
            if (seed == kInvalidNode || seed >= nodeToPiece.size() || nodeToPiece[seed] != kInvalidPiece)
            {
                return;
            }

            const uint32_t targetSetId = nodeAscSetId[seed];
            stack.clear();
            stack.push_back(seed);
            auto &piece = pieces[pid];

            while (!stack.empty())
            {
                const NodeId node = stack.back();
                stack.pop_back();

                if (nodeToPiece[node] != kInvalidPiece)
                {
                    continue;
                }
                if (nodeAscSetId[node] != targetSetId)
                {
                    continue;
                }

                nodeToPiece[node] = pid;
                piece.push_back(node);

                for (const NodeId pred : phaseA.inNeighbors[node])
                {
                    if (nodeToPiece[pred] == kInvalidPiece && nodeAscSetId[pred] == targetSetId)
                    {
                        stack.push_back(pred);
                    }
                }
                for (const NodeId succ : phaseA.outNeighbors[node])
                {
                    if (nodeToPiece[succ] == kInvalidPiece && nodeAscSetId[succ] == targetSetId)
                    {
                        stack.push_back(succ);
                    }
                }
            }

            pieceToAscs[pid] = nodeToAscs[seed];
        }

        void buildPieces(PhaseBData &phaseB, const PhaseAData &phaseA, const ProgressLogger &progressLogger)
        {
            const auto phaseStart = std::chrono::steady_clock::now();
            auto msSince = [&](const std::chrono::steady_clock::time_point &start) -> uint64_t {
                return static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start)
                        .count());
            };

            const std::size_t nodeCount = phaseA.nodeToOp.size();
            phaseB.nodeToAscs.clear();
            phaseB.nodeToAscs.resize(nodeCount);

            const auto nodeToAscsStart = std::chrono::steady_clock::now();
            const size_t ascProgressEvery = phaseB.ascs.size() < 2000 ? 200 : 1000;
            for (AscId aid = 0; aid < phaseB.ascs.size(); ++aid)
            {
                const AscInfo &asc = phaseB.ascs[aid];

                for (const size_t sinkIndex : asc.sinks)
                {
                    const SinkRef &sink = phaseB.sinks[sinkIndex];
                    if (sink.kind != SinkRef::Kind::Operation)
                    {
                        continue;
                    }
                    const NodeId node = phaseA.findNode(sink.op);
                    if (node != kInvalidNode)
                    {
                        auto &list = phaseB.nodeToAscs[node];
                        if (list.empty() || list.back() != aid)
                        {
                            list.push_back(aid);
                        }
                    }
                }
                for (const NodeId node : asc.combOps)
                {
                    auto &list = phaseB.nodeToAscs[node];
                    if (list.empty() || list.back() != aid)
                    {
                        list.push_back(aid);
                    }
                }

                if (progressLogger && aid > 0 && (aid % ascProgressEvery) == 0)
                {
                    progressLogger("repcut phase-b/pieces: build_node_to_ascs_progress=" +
                                   std::to_string(aid) + "/" + std::to_string(phaseB.ascs.size()) +
                                   " elapsed_ms=" + std::to_string(msSince(nodeToAscsStart)));
                }
            }
            if (progressLogger)
            {
                progressLogger("repcut phase-b/pieces: build_node_to_ascs_done elapsed_ms=" +
                               std::to_string(msSince(nodeToAscsStart)));
            }

            const auto normalizeStart = std::chrono::steady_clock::now();
            std::vector<uint32_t> nodeAscSetId(nodeCount, 0);
            {
                const uint32_t numAscs = static_cast<uint32_t>(phaseB.ascs.size());
                const uint32_t emptySetId = numAscs;
                uint32_t nextMultiSetId = numAscs + 1u;
                struct AscListHash
                {
                    const std::vector<std::vector<AscId>> *table = nullptr;
                    std::size_t operator()(NodeId repNode) const noexcept
                    {
                        const auto &v = (*table)[repNode];
                        std::size_t h = 1469598103934665603ULL ^ v.size();
                        for (const AscId a : v)
                        {
                            h ^= static_cast<std::size_t>(a) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
                        }
                        return h;
                    }
                };
                struct AscListEq
                {
                    const std::vector<std::vector<AscId>> *table = nullptr;
                    bool operator()(NodeId lhs, NodeId rhs) const noexcept
                    {
                        return (*table)[lhs] == (*table)[rhs];
                    }
                };
                std::unordered_map<NodeId, uint32_t, AscListHash, AscListEq> multiAscSetMap(
                    0, AscListHash{&phaseB.nodeToAscs}, AscListEq{&phaseB.nodeToAscs});
                for (NodeId node = 0; node < nodeCount; ++node)
                {
                    const auto &list = phaseB.nodeToAscs[node];
                    if (list.empty())
                    {
                        nodeAscSetId[node] = emptySetId;
                    }
                    else if (list.size() == 1)
                    {
                        nodeAscSetId[node] = list[0];
                    }
                    else
                    {
                        auto [it, inserted] = multiAscSetMap.emplace(node, nextMultiSetId);
                        if (inserted)
                        {
                            ++nextMultiSetId;
                        }
                        nodeAscSetId[node] = it->second;
                    }
                }
            }
            if (progressLogger)
            {
                progressLogger("repcut phase-b/pieces: normalize_node_to_ascs_done elapsed_ms=" +
                               std::to_string(msSince(normalizeStart)));
            }

            phaseB.pieces.clear();
            phaseB.pieceToAscs.clear();
            phaseB.nodeToPiece.assign(nodeCount, kInvalidPiece);
            std::vector<NodeId> dfsStack;
            dfsStack.reserve(1024);

            const auto ascPieceStart = std::chrono::steady_clock::now();
            for (AscId aid = 0; aid < phaseB.ascs.size(); ++aid)
            {
                const PieceId pid = static_cast<PieceId>(phaseB.pieces.size());
                phaseB.pieces.emplace_back();
                phaseB.pieceToAscs.emplace_back(std::vector<AscId>{aid});

                const NodeId seed = chooseAscSeedNode(phaseB.ascs[aid], phaseB.sinks, phaseA);
                findPiece(seed, pid, phaseA, phaseB.nodeToAscs, nodeAscSetId, phaseB.pieces, phaseB.nodeToPiece, phaseB.pieceToAscs, dfsStack);

                if (progressLogger && aid > 0 && (aid % ascProgressEvery) == 0)
                {
                    progressLogger("repcut phase-b/pieces: asc_piece_progress=" +
                                   std::to_string(aid) + "/" + std::to_string(phaseB.ascs.size()) +
                                   " elapsed_ms=" + std::to_string(msSince(ascPieceStart)));
                }
            }
            if (progressLogger)
            {
                progressLogger("repcut phase-b/pieces: asc_piece_done elapsed_ms=" +
                               std::to_string(msSince(ascPieceStart)) +
                               " pieces_now=" + std::to_string(phaseB.pieces.size()));
            }

            const auto residualStart = std::chrono::steady_clock::now();
            const size_t nodeProgressEvery = nodeCount < 200000 ? 50000 : 200000;
            for (NodeId node = 0; node < phaseB.nodeToPiece.size(); ++node)
            {
                if (phaseB.nodeToPiece[node] != kInvalidPiece)
                {
                    if (progressLogger && node > 0 && (node % nodeProgressEvery) == 0)
                    {
                        progressLogger("repcut phase-b/pieces: residual_scan_progress=" +
                                       std::to_string(node) + "/" + std::to_string(nodeCount) +
                                       " elapsed_ms=" + std::to_string(msSince(residualStart)));
                    }
                    continue;
                }
                const PieceId pid = static_cast<PieceId>(phaseB.pieces.size());
                phaseB.pieces.emplace_back();
                phaseB.pieceToAscs.emplace_back();
                findPiece(node, pid, phaseA, phaseB.nodeToAscs, nodeAscSetId, phaseB.pieces, phaseB.nodeToPiece, phaseB.pieceToAscs, dfsStack);

                if (progressLogger && node > 0 && (node % nodeProgressEvery) == 0)
                {
                    progressLogger("repcut phase-b/pieces: residual_scan_progress=" +
                                   std::to_string(node) + "/" + std::to_string(nodeCount) +
                                   " elapsed_ms=" + std::to_string(msSince(residualStart)));
                }
            }

            if (progressLogger)
            {
                progressLogger("repcut phase-b/pieces: residual_scan_done elapsed_ms=" +
                               std::to_string(msSince(residualStart)) +
                               " total_elapsed_ms=" + std::to_string(msSince(phaseStart)) +
                               " pieces_total=" + std::to_string(phaseB.pieces.size()));
            }
        }

        bool validatePhaseB(const PhaseAData &phaseA,
                            const PhaseBData &phaseB,
                            std::string &errorMessage)
        {
            for (size_t sinkIndex = 0; sinkIndex < phaseB.sinks.size(); ++sinkIndex)
            {
                const AscId aid = phaseB.sinkToAsc[sinkIndex];
                if (aid >= phaseB.ascs.size())
                {
                    errorMessage = "repcut phase-b: sink->asc mapping out of range";
                    return false;
                }
            }

            for (NodeId node = 0; node < phaseA.nodeToOp.size(); ++node)
            {
                if (phaseB.nodeToPiece[node] == kInvalidPiece)
                {
                    errorMessage = "repcut phase-b: node without piece assignment";
                    return false;
                }
                if (phaseB.nodeToPiece[node] >= phaseB.pieces.size())
                {
                    errorMessage = "repcut phase-b: node->piece mapping out of range";
                    return false;
                }
            }

            for (PieceId pid = 0; pid < phaseB.pieces.size(); ++pid)
            {
                const auto &piece = phaseB.pieces[pid];
                const auto &pieceAscs = phaseB.pieceToAscs[pid];
                for (const NodeId node : piece)
                {
                    if (node >= phaseB.nodeToAscs.size())
                    {
                        errorMessage = "repcut phase-b: piece contains invalid node";
                        return false;
                    }
                    if (phaseB.nodeToAscs[node] != pieceAscs)
                    {
                        errorMessage = "repcut phase-b: pieceToAscs mismatch with nodeToAscs";
                        return false;
                    }
                }
            }

            return true;
        }

        bool validateHyperNodeAndHyperSinkTypes(
            const wolvrix::lib::grh::Graph &graph,
            const PhaseAData &phaseA,
            const PhaseBData &phaseB,
            const std::unordered_set<wolvrix::lib::grh::ValueId, wolvrix::lib::grh::ValueIdHash> &inoutOutputValues,
            std::string &errorMessage)
        {
            constexpr std::size_t kGuardDiagLimit = 24;
            std::size_t issueCount = 0;
            std::vector<std::string> samples;
            samples.reserve(kGuardDiagLimit);

            auto addIssue = [&](std::string msg) {
                ++issueCount;
                if (samples.size() < kGuardDiagLimit)
                {
                    samples.push_back(std::move(msg));
                }
            };

            for (AscId aid = 0; aid < phaseB.ascs.size(); ++aid)
            {
                const AscInfo &asc = phaseB.ascs[aid];
                if (asc.sinks.empty())
                {
                    addIssue("hypernode without sinks: asc=" + std::to_string(aid));
                }

                for (std::size_t sinkPos = 0; sinkPos < asc.sinks.size(); ++sinkPos)
                {
                    const std::size_t sinkIndex = asc.sinks[sinkPos];
                    if (sinkIndex >= phaseB.sinks.size())
                    {
                        addIssue("hypersink index out of range: asc=" + std::to_string(aid) +
                                 " sink_pos=" + std::to_string(sinkPos) +
                                 " sink_index=" + std::to_string(sinkIndex) +
                                 " sinks_size=" + std::to_string(phaseB.sinks.size()));
                        continue;
                    }
                    const SinkRef &sink = phaseB.sinks[sinkIndex];
                    if (sink.kind == SinkRef::Kind::Operation)
                    {
                        if (!sink.op.valid())
                        {
                            addIssue("hypersink operation id invalid: asc=" + std::to_string(aid) +
                                     " sink_pos=" + std::to_string(sinkPos) +
                                     " sink_index=" + std::to_string(sinkIndex));
                            continue;
                        }
                        if (phaseA.findNode(sink.op) == kInvalidNode)
                        {
                            addIssue("hypersink operation missing node index: asc=" + std::to_string(aid) +
                                     " sink_pos=" + std::to_string(sinkPos) +
                                     " sink_index=" + std::to_string(sinkIndex) +
                                     " op=" + formatOperationRef(graph, sink.op));
                            continue;
                        }
                        const wolvrix::lib::grh::Operation op = graph.getOperation(sink.op);
                        if (!isSinkOp(op))
                        {
                            addIssue("hypersink operation kind invalid: asc=" + std::to_string(aid) +
                                     " sink_pos=" + std::to_string(sinkPos) +
                                     " sink_index=" + std::to_string(sinkIndex) +
                                     " op=" + formatOperationRef(graph, sink.op) +
                                     " expected_sink_kind={kRegisterWritePort|kLatchWritePort|kMemoryWritePort|effect-op}");
                        }
                    }
                    else
                    {
                        if (!sink.value.valid())
                        {
                            addIssue("hypersink output value invalid: asc=" + std::to_string(aid) +
                                     " sink_pos=" + std::to_string(sinkPos) +
                                     " sink_index=" + std::to_string(sinkIndex));
                            continue;
                        }
                        const bool isOutput = graph.valueIsOutput(sink.value);
                        const bool isInoutOut = inoutOutputValues.find(sink.value) != inoutOutputValues.end();
                        if (!isOutput && !isInoutOut)
                        {
                            const wolvrix::lib::grh::Value value = graph.getValue(sink.value);
                            addIssue("hypersink output value kind invalid: asc=" + std::to_string(aid) +
                                     " sink_pos=" + std::to_string(sinkPos) +
                                     " sink_index=" + std::to_string(sinkIndex) +
                                     " value=" + formatValueId(sink.value) +
                                     " symbol=" + std::string(value.symbolText()) +
                                     " is_output=" + std::string(isOutput ? "true" : "false") +
                                     " is_inout_output=" + std::string(isInoutOut ? "true" : "false"));
                        }
                    }
                }

                for (const NodeId node : asc.combOps)
                {
                    if (node >= phaseA.nodeToOp.size())
                    {
                        addIssue("hypernode comb node out of range: asc=" + std::to_string(aid) +
                                 " node=" + std::to_string(node) +
                                 " node_count=" + std::to_string(phaseA.nodeToOp.size()));
                        continue;
                    }
                    const wolvrix::lib::grh::OperationId opId = phaseA.nodeToOp[node];
                    if (!opId.valid())
                    {
                        addIssue("hypernode comb node has invalid op id: asc=" + std::to_string(aid) +
                                 " node=" + std::to_string(node));
                        continue;
                    }
                    const wolvrix::lib::grh::Operation op = graph.getOperation(opId);
                    if (!isAscConeTraversalOp(op))
                    {
                        addIssue("hypernode comb node kind invalid: asc=" + std::to_string(aid) +
                                 " node=" + std::to_string(node) +
                                 " op=" + formatOperationRef(graph, opId) +
                                 " expected=isAscConeTraversalOp(op)==true");
                    }
                }
            }
            if (issueCount > 0)
            {
                std::ostringstream oss;
                oss << "repcut phase-b guard: invalid hypernode/hypersink node types"
                    << " total_issues=" << issueCount
                    << " sample_count=" << samples.size();
                for (std::size_t i = 0; i < samples.size(); ++i)
                {
                    oss << " | sample[" << i << "] " << samples[i];
                }
                errorMessage = oss.str();
                return false;
            }
            return true;
        }

        int32_t safeValueWidth(const wolvrix::lib::grh::Graph &graph, wolvrix::lib::grh::ValueId value)
        {
            if (!value.valid())
            {
                return 1;
            }
            const int32_t width = graph.valueWidth(value);
            return width > 0 ? width : 1;
        }

        int32_t getResultWidth(const wolvrix::lib::grh::Graph &graph, const wolvrix::lib::grh::Operation &op)
        {
            if (op.results().empty())
            {
                return 1;
            }
            int32_t maxWidth = 1;
            for (const auto value : op.results())
            {
                maxWidth = std::max(maxWidth, safeValueWidth(graph, value));
            }
            return maxWidth;
        }

        int32_t getMaxOperandWidth(const wolvrix::lib::grh::Graph &graph, const wolvrix::lib::grh::Operation &op)
        {
            int32_t maxWidth = 1;
            for (const auto operand : op.operands())
            {
                maxWidth = std::max(maxWidth, safeValueWidth(graph, operand));
            }
            return maxWidth;
        }

        uint32_t calculateNodeWeight(const wolvrix::lib::grh::Graph &graph,
                                     const PhaseAData &phaseA,
                                     NodeId node,
                                     std::vector<uint32_t> &nodeWeights,
                                     RepcutCostModel costModel)
        {
            if (node >= phaseA.nodeToOp.size())
                return 1;
            if (nodeWeights[node] == std::numeric_limits<uint32_t>::max())
                nodeWeights[node] = estimateRepcutOperationCost(
                    graph, phaseA.nodeToOp[node], costModel).weight;
            return nodeWeights[node];
        }

        uint32_t calculatePieceWeightFast(const PhaseAData &phaseA,
                                          const PhaseBData &phaseB,
                                          PieceId pid,
                                          const std::vector<uint32_t> &nodeWeights,
                                          RepcutCostModel costModel,
                                          std::vector<uint32_t> &visitStamp,
                                          uint32_t &visitEpoch,
                                          std::vector<NodeId> &stack)
        {
            if (pid >= phaseB.pieces.size())
            {
                return 1;
            }
            const auto &piece = phaseB.pieces[pid];
            if (piece.empty())
            {
                return 1;
            }
            if (piece.size() == 1)
            {
                const NodeId only = piece[0];
                const uint32_t w = only < nodeWeights.size() ? nodeWeights[only] : 1u;
                return std::max(1u, w);
            }

            ++visitEpoch;
            if (visitEpoch == 0)
            {
                std::fill(visitStamp.begin(), visitStamp.end(), 0);
                visitEpoch = 1;
            }

            stack.clear();
            for (const NodeId node : piece)
            {
                bool hasOutEdgeInPiece = false;
                for (const NodeId succ : phaseA.outNeighbors[node])
                {
                    if (phaseB.nodeToPiece[succ] == pid)
                    {
                        hasOutEdgeInPiece = true;
                        break;
                    }
                }
                if (!hasOutEdgeInPiece)
                {
                    if (visitStamp[node] != visitEpoch)
                    {
                        visitStamp[node] = visitEpoch;
                        stack.push_back(node);
                    }
                }
            }
            if (stack.empty())
            {
                for (const NodeId node : piece)
                {
                    if (visitStamp[node] != visitEpoch)
                    {
                        visitStamp[node] = visitEpoch;
                        stack.push_back(node);
                    }
                }
            }

            uint64_t totalWeight = 0;
            while (!stack.empty())
            {
                const NodeId node = stack.back();
                stack.pop_back();
                totalWeight += (node < nodeWeights.size() ? nodeWeights[node] : 1u);
                for (const NodeId pred : phaseA.inNeighbors[node])
                {
                    if (phaseB.nodeToPiece[pred] == pid && visitStamp[pred] != visitEpoch)
                    {
                        visitStamp[pred] = visitEpoch;
                        stack.push_back(pred);
                    }
                }
            }

            if (costModel == RepcutCostModel::kLegacy)
            {
                return std::max(1u, static_cast<uint32_t>(totalWeight));
            }
            if (totalWeight >= std::numeric_limits<uint32_t>::max())
                throw std::overflow_error("repcut piece cost exceeds uint32 cache range");
            return static_cast<uint32_t>(std::max<uint64_t>(1u, totalWeight));
        }

        uint32_t calculatePieceWeight(const wolvrix::lib::grh::Graph &graph,
                                      const PhaseAData &phaseA,
                                      const PhaseBData &phaseB,
                                      PieceId pid,
                                      std::vector<uint32_t> &nodeWeights,
                                      std::vector<uint32_t> &pieceWeights,
                                      RepcutCostModel costModel)
        {
            if (pid >= phaseB.pieces.size())
            {
                return 1;
            }
            if (pieceWeights[pid] != std::numeric_limits<uint32_t>::max())
            {
                return pieceWeights[pid];
            }

            const auto &piece = phaseB.pieces[pid];
            if (piece.empty())
            {
                pieceWeights[pid] = 1;
                return pieceWeights[pid];
            }
            for (const NodeId node : piece)
            {
                (void)calculateNodeWeight(graph, phaseA, node, nodeWeights, costModel);
            }
            std::vector<uint32_t> visitStamp(phaseA.nodeToOp.size(), 0);
            uint32_t visitEpoch = 0;
            std::vector<NodeId> stack;
            pieceWeights[pid] = calculatePieceWeightFast(
                phaseA, phaseB, pid, nodeWeights, costModel, visitStamp, visitEpoch, stack);
            return pieceWeights[pid];
        }

        uint32_t clampToUint32(std::size_t value)
        {
            return value > static_cast<std::size_t>(std::numeric_limits<uint32_t>::max())
                       ? std::numeric_limits<uint32_t>::max()
                       : static_cast<uint32_t>(value);
        }

        std::size_t compressWeightMetric(std::size_t value,
                                         std::size_t linearLimit,
                                         double tailDivisor,
                                         double tailScale)
        {
            if (value <= linearLimit)
            {
                return value;
            }
            const double safeTailDivisor = std::max(1.0, tailDivisor);
            const double tail = static_cast<double>(value - linearLimit) / safeTailDivisor;
            const double compressed =
                static_cast<double>(linearLimit) + std::max(0.0, tailScale) * std::log2(1.0 + tail);
            return std::max<std::size_t>(
                linearLimit,
                static_cast<std::size_t>(std::llround(std::max<double>(static_cast<double>(linearLimit), compressed))));
        }

        struct PieceCommStats
        {
            std::size_t outSignalCount = 0;
            std::size_t outWords = 0;
            std::size_t wide64Words = 0;
            std::size_t wide256Words = 0;
            std::size_t fanoutExcess = 0;
            std::size_t stateBoundaryWords = 0;
        };

        bool isStateBoundaryDefKind(wolvrix::lib::grh::OperationKind kind) noexcept
        {
            switch (kind)
            {
            case wolvrix::lib::grh::OperationKind::kRegisterReadPort:
            case wolvrix::lib::grh::OperationKind::kLatchReadPort:
            case wolvrix::lib::grh::OperationKind::kMemoryReadPort:
                return true;
            default:
                return false;
            }
        }

        bool isStateBoundaryUserKind(wolvrix::lib::grh::OperationKind kind) noexcept
        {
            switch (kind)
            {
            case wolvrix::lib::grh::OperationKind::kRegisterWritePort:
            case wolvrix::lib::grh::OperationKind::kLatchWritePort:
            case wolvrix::lib::grh::OperationKind::kMemoryWritePort:
                return true;
            default:
                return false;
            }
        }

        std::size_t percentileThreshold(std::vector<std::size_t> values, double quantile)
        {
            if (values.empty())
            {
                return 0;
            }
            std::sort(values.begin(), values.end());
            const double clampedQuantile = std::clamp(quantile, 0.0, 1.0);
            if (clampedQuantile <= 0.0)
            {
                return values.front();
            }
            const std::size_t index = std::min<std::size_t>(
                values.size() - 1,
                static_cast<std::size_t>(std::ceil(clampedQuantile * static_cast<double>(values.size()))) - 1u);
            return values[index];
        }

        PieceCommStats calculatePieceCommStatsFast(const wolvrix::lib::grh::Graph &graph,
                                                   const PhaseAData &phaseA,
                                                   const PhaseBData &phaseB,
                                                   PieceId pid,
                                                   std::vector<uint64_t> *receiverExposureWeights,
                                                   std::vector<uint32_t> &pidStamp,
                                                   uint32_t &pidEpoch,
                                                   std::vector<uint32_t> &ascStamp,
                                                   uint32_t &ascEpoch,
                                                   std::vector<AscId> &userAscsBuf)
        {
            PieceCommStats stats;
            if (pid >= phaseB.pieces.size())
            {
                return stats;
            }

            const auto &piece = phaseB.pieces[pid];
            if (piece.empty())
            {
                return stats;
            }

            const std::size_t numPieces = phaseB.pieceToAscs.size();
            const std::size_t numNodes = phaseB.nodeToPiece.size();

            for (const NodeId node : piece)
            {
                if (node >= phaseA.nodeToOp.size())
                {
                    continue;
                }
                const auto opId = phaseA.nodeToOp[node];
                const auto results = graph.opResults(opId);
                if (results.empty())
                {
                    continue;
                }
                const bool defTouchesState = isStateBoundaryDefKind(graph.opKind(opId));
                for (const auto valueId : results)
                {
                    if (!valueId.valid())
                    {
                        continue;
                    }
                    const auto users = graph.valueUsers(valueId);
                    if (users.empty())
                    {
                        continue;
                    }

                    bool touchesStateBoundary = defTouchesState;
                    PieceId firstUserPid = kInvalidPiece;
                    bool multiplePids = false;

                    for (const auto &user : users)
                    {
                        if (!user.operation.valid())
                        {
                            continue;
                        }
                        if (!touchesStateBoundary && isStateBoundaryUserKind(graph.opKind(user.operation)))
                        {
                            touchesStateBoundary = true;
                        }
                        const NodeId userNode = phaseA.findNode(user.operation);
                        if (userNode == kInvalidNode || userNode >= numNodes)
                        {
                            continue;
                        }
                        const PieceId userPid = phaseB.nodeToPiece[userNode];
                        if (userPid == kInvalidPiece || userPid >= numPieces)
                        {
                            continue;
                        }
                        if (firstUserPid == kInvalidPiece)
                        {
                            firstUserPid = userPid;
                        }
                        else if (userPid != firstUserPid)
                        {
                            multiplePids = true;
                        }
                    }

                    if (firstUserPid == kInvalidPiece)
                    {
                        continue;
                    }

                    const std::vector<AscId> *finalAscs = nullptr;
                    if (!multiplePids)
                    {
                        finalAscs = &phaseB.pieceToAscs[firstUserPid];
                    }
                    else
                    {
                        ++pidEpoch;
                        if (pidEpoch == 0)
                        {
                            std::fill(pidStamp.begin(), pidStamp.end(), 0);
                            pidEpoch = 1;
                        }
                        ++ascEpoch;
                        if (ascEpoch == 0)
                        {
                            std::fill(ascStamp.begin(), ascStamp.end(), 0);
                            ascEpoch = 1;
                        }
                        userAscsBuf.clear();
                        for (const auto &user : users)
                        {
                            if (!user.operation.valid())
                            {
                                continue;
                            }
                            const NodeId userNode = phaseA.findNode(user.operation);
                            if (userNode == kInvalidNode || userNode >= numNodes)
                            {
                                continue;
                            }
                            const PieceId userPid = phaseB.nodeToPiece[userNode];
                            if (userPid == kInvalidPiece || userPid >= numPieces)
                            {
                                continue;
                            }
                            if (pidStamp[userPid] == pidEpoch)
                            {
                                continue;
                            }
                            pidStamp[userPid] = pidEpoch;
                            for (const AscId aid : phaseB.pieceToAscs[userPid])
                            {
                                if (aid < ascStamp.size() && ascStamp[aid] != ascEpoch)
                                {
                                    ascStamp[aid] = ascEpoch;
                                    userAscsBuf.push_back(aid);
                                }
                            }
                        }
                        finalAscs = &userAscsBuf;
                    }

                    if (finalAscs->size() < 2)
                    {
                        continue;
                    }

                    const int32_t width = std::max(1, safeValueWidth(graph, valueId));
                    const std::size_t words = static_cast<std::size_t>((width + 63) / 64);
                    if (receiverExposureWeights != nullptr)
                    {
                        const uint64_t increment = static_cast<uint64_t>(storageBytesForWidth(width));
                        const std::size_t expSize = receiverExposureWeights->size();
                        for (const AscId aid : *finalAscs)
                        {
                            if (aid >= expSize)
                            {
                                continue;
                            }
                            uint64_t &exposure = (*receiverExposureWeights)[aid];
                            exposure = increment > std::numeric_limits<uint64_t>::max() - exposure
                                           ? std::numeric_limits<uint64_t>::max()
                                           : exposure + increment;
                        }
                    }
                    const std::size_t fanoutFactor = std::max<std::size_t>(1, finalAscs->size() - 1);
                    stats.outSignalCount += 1;
                    stats.outWords += words;
                    stats.fanoutExcess += fanoutFactor;
                    if (width > 64)
                    {
                        stats.wide64Words += words;
                    }
                    if (width > 256)
                    {
                        stats.wide256Words += words;
                    }
                    if (touchesStateBoundary)
                    {
                        stats.stateBoundaryWords += words;
                    }
                }
            }

            return stats;
        }

        PieceCommStats calculatePieceCommStats(const wolvrix::lib::grh::Graph &graph,
                                               const PhaseAData &phaseA,
                                               const PhaseBData &phaseB,
                                               PieceId pid,
                                               std::vector<uint64_t> *receiverExposureWeights = nullptr)
        {
            std::vector<uint32_t> pidStamp(phaseB.pieceToAscs.size(), 0);
            std::vector<uint32_t> ascStamp(phaseB.ascs.size(), 0);
            uint32_t pidEpoch = 0;
            uint32_t ascEpoch = 0;
            std::vector<AscId> userAscsBuf;
            return calculatePieceCommStatsFast(
                graph, phaseA, phaseB, pid, receiverExposureWeights,
                pidStamp, pidEpoch, ascStamp, ascEpoch, userAscsBuf);
        }

        std::size_t widthToWordCount(int32_t width)
        {
            const int32_t clampedWidth = std::max(1, width);
            return static_cast<std::size_t>((clampedWidth + 63) / 64);
        }

        std::size_t widthBucketIndex(int32_t width)
        {
            if (width <= 1)
            {
                return 0;
            }
            if (width <= 8)
            {
                return 1;
            }
            if (width <= 16)
            {
                return 2;
            }
            if (width <= 32)
            {
                return 3;
            }
            if (width <= 64)
            {
                return 4;
            }
            if (width <= 128)
            {
                return 5;
            }
            if (width <= 256)
            {
                return 6;
            }
            return 7;
        }

        const char *widthBucketName(std::size_t index)
        {
            static constexpr std::array<const char *, 8> kNames = {
                "w1",
                "w2_8",
                "w9_16",
                "w17_32",
                "w33_64",
                "w65_128",
                "w129_256",
                "w257_plus",
            };
            return index < kNames.size() ? kNames[index] : "unknown";
        }

        struct PartitionStaticFeatureRecord
        {
            std::size_t opCount = 0;
            std::size_t combOpCount = 0;
            std::size_t sinkOpCount = 0;
            std::size_t sourceOpCount = 0;
            std::size_t phaseANodeCount = 0;
            std::size_t nonPhaseAOpCount = 0;
            std::size_t operandCount = 0;
            std::size_t resultCount = 0;
            std::size_t operandWordCount = 0;
            std::size_t resultWordCount = 0;
            std::size_t fanoutCount = 0;
            std::size_t estimatedNodeWeightSum = 0;
            std::size_t legacyFallbackOpCount = 0;
            std::size_t hyperNodeWeight = 0;
            uint64_t exactReferencedClosureWeight = 0;
            std::size_t crossInValueCount = 0;
            std::size_t crossOutValueCount = 0;
            std::size_t crossInWordCount = 0;
            std::size_t crossOutWordCount = 0;
            int32_t maxOpWidth = 1;
            std::unordered_map<std::string, std::size_t> opKindCounts;
            std::array<std::size_t, 8> widthBucketCounts{};
        };

        bool belongsToGraph(const wolvrix::lib::grh::Graph &graph, wolvrix::lib::grh::OperationId opId) noexcept
        {
            return opId.valid() && opId.graph == graph.id();
        }

        bool belongsToGraph(const wolvrix::lib::grh::Graph &graph, wolvrix::lib::grh::ValueId valueId) noexcept
        {
            return valueId.valid() && valueId.graph == graph.id();
        }

        std::vector<PartitionStaticFeatureRecord> buildPartitionStaticFeatureRecords(
            const wolvrix::lib::grh::Graph &graph,
            const PhaseAData &phaseA,
            const std::vector<std::unordered_set<wolvrix::lib::grh::OperationId, wolvrix::lib::grh::OperationIdHash>> &partitionOps,
            const std::vector<CrossPartitionValue> &crossValues,
            const std::vector<std::size_t> &partitionWeights,
            const std::vector<uint64_t> &exactReferencedClosureWeights,
            RepcutCostModel costModel)
        {
            std::vector<PartitionStaticFeatureRecord> records(partitionOps.size());
            std::vector<uint32_t> nodeWeights(phaseA.nodeToOp.size(), std::numeric_limits<uint32_t>::max());
            std::vector<bool> legacyFallback(phaseA.nodeToOp.size(), false);

            for (std::size_t partId = 0; partId < partitionOps.size(); ++partId)
            {
                auto &record = records[partId];
                if (partId < partitionWeights.size())
                {
                    record.hyperNodeWeight = partitionWeights[partId];
                }
                if (partId < exactReferencedClosureWeights.size())
                {
                    record.exactReferencedClosureWeight = exactReferencedClosureWeights[partId];
                }
                for (const auto opId : partitionOps[partId])
                {
                    if (!belongsToGraph(graph, opId))
                    {
                        continue;
                    }
                    const auto op = graph.getOperation(opId);
                    ++record.opCount;
                    record.operandCount += op.operands().size();
                    record.resultCount += op.results().size();
                    record.opKindCounts[std::string(wolvrix::lib::grh::toString(op.kind()))] += 1;
                    if (isCombOp(op))
                    {
                        ++record.combOpCount;
                    }
                    if (isSinkOp(op))
                    {
                        ++record.sinkOpCount;
                    }
                    if (isSourceOpKind(op.kind()))
                    {
                        ++record.sourceOpCount;
                    }

                    int32_t opWidth = 1;
                    opWidth = std::max(opWidth, getResultWidth(graph, op));
                    opWidth = std::max(opWidth, getMaxOperandWidth(graph, op));
                    record.maxOpWidth = std::max(record.maxOpWidth, opWidth);
                    record.widthBucketCounts[widthBucketIndex(opWidth)] += 1;

                    for (const auto operand : op.operands())
                    {
                        if (!belongsToGraph(graph, operand))
                        {
                            continue;
                        }
                        record.operandWordCount += widthToWordCount(safeValueWidth(graph, operand));
                    }
                    for (const auto resultValue : op.results())
                    {
                        if (!belongsToGraph(graph, resultValue))
                        {
                            continue;
                        }
                        record.resultWordCount += widthToWordCount(safeValueWidth(graph, resultValue));
                        record.fanoutCount += graph.getValue(resultValue).users().size();
                    }

                    const NodeId node = phaseA.findNode(opId);
                    if (node != kInvalidNode)
                    {
                        ++record.phaseANodeCount;
                        if (nodeWeights[node] == std::numeric_limits<uint32_t>::max())
                        {
                            const auto cost = estimateRepcutOperationCost(graph, opId, costModel);
                            nodeWeights[node] = cost.weight;
                            legacyFallback[node] = cost.usedLegacyFallback;
                        }
                        record.estimatedNodeWeightSum += nodeWeights[node];
                        record.legacyFallbackOpCount += legacyFallback[node] ? 1u : 0u;
                    }
                    else
                    {
                        ++record.nonPhaseAOpCount;
                    }
                }
            }

            for (const auto &cv : crossValues)
            {
                if (!cv.allowed || !cv.requiresPort)
                {
                    continue;
                }
                if (!belongsToGraph(graph, cv.value))
                {
                    continue;
                }
                const std::size_t wordCount = widthToWordCount(safeValueWidth(graph, cv.value));
                if (cv.srcPart < records.size())
                {
                    records[cv.srcPart].crossOutValueCount += 1;
                    records[cv.srcPart].crossOutWordCount += wordCount;
                }
                if (cv.dstPart < records.size())
                {
                    records[cv.dstPart].crossInValueCount += 1;
                    records[cv.dstPart].crossInWordCount += wordCount;
                }
            }

            return records;
        }

        HyperGraph buildHyperGraph(const wolvrix::lib::grh::Graph &graph,
                                   const PhaseAData &phaseA,
                                   const PhaseBData &phaseB,
                                   RepcutWeightMode weightMode,
                                   RepcutCostModel costModel,
                                   uint32_t communicationWeightScale,
                                   uint32_t communicationValueEdgeWeightScale,
                                   std::vector<uint32_t> &nodeWeights,
                                   std::vector<uint32_t> &pieceWeights,
                                   std::vector<uint32_t> &edgeProxyWeights,
                                   std::vector<uint32_t> &edgeHypergraphWeights,
                                   std::vector<uint64_t> &receiverExposureWeights,
                                   std::vector<HyperGraph::HyperEdge> &communicationValueEdges,
                                   std::size_t &mtWeightClampCount)
        {
            HyperGraph hg;
            mtWeightClampCount = 0;

            const std::size_t totalNodes = phaseA.nodeToOp.size();
            const std::size_t totalPieces = phaseB.pieces.size();
            nodeWeights.assign(totalNodes, std::numeric_limits<uint32_t>::max());
            pieceWeights.assign(totalPieces, std::numeric_limits<uint32_t>::max());

            const std::size_t hwThreads =
                std::max<std::size_t>(1u, static_cast<std::size_t>(std::thread::hardware_concurrency()));
            const std::size_t workerCount = std::min<std::size_t>(32u, hwThreads);

            // Pass 1: Parallel node weight calculation (zero-copy).
            if (workerCount <= 1 || totalNodes < 4096)
            {
                for (NodeId node = 0; node < totalNodes; ++node)
                {
                    nodeWeights[node] = estimateRepcutOperationCost(
                        graph, phaseA.nodeToOp[node], costModel).weight;
                }
            }
            else
            {
                const std::size_t threads = std::min<std::size_t>(workerCount, (totalNodes + 2047u) / 2048u);
                std::vector<std::thread> workers;
                workers.reserve(threads);
                for (std::size_t t = 0; t < threads; ++t)
                {
                    const std::size_t begin = (totalNodes * t) / threads;
                    const std::size_t end = (totalNodes * (t + 1)) / threads;
                    workers.emplace_back([&, begin, end]() {
                        for (std::size_t node = begin; node < end; ++node)
                        {
                            nodeWeights[node] = estimateRepcutOperationCost(
                                graph, phaseA.nodeToOp[node], costModel).weight;
                        }
                    });
                }
                for (auto &w : workers) w.join();
            }

            // Pass 2: Parallel piece weight calculation (iterative stamp-based DFS).
            if (workerCount <= 1 || totalPieces < 1024)
            {
                std::vector<uint32_t> visitStamp(totalNodes, 0);
                uint32_t visitEpoch = 0;
                std::vector<NodeId> stack;
                for (PieceId pid = 0; pid < totalPieces; ++pid)
                {
                    pieceWeights[pid] = calculatePieceWeightFast(
                        phaseA, phaseB, pid, nodeWeights, costModel, visitStamp, visitEpoch, stack);
                }
            }
            else
            {
                const std::size_t threads = std::min<std::size_t>(workerCount, (totalPieces + 255u) / 256u);
                std::atomic<std::size_t> nextPid{0};
                std::exception_ptr firstErr;
                std::mutex errMu;
                std::vector<std::thread> workers;
                workers.reserve(threads);
                for (std::size_t t = 0; t < threads; ++t)
                {
                    workers.emplace_back([&]() {
                        try
                        {
                            std::vector<uint32_t> visitStamp(totalNodes, 0);
                            uint32_t visitEpoch = 0;
                            std::vector<NodeId> stack;
                            constexpr std::size_t kChunk = 256;
                            while (true)
                            {
                                const std::size_t begin = nextPid.fetch_add(kChunk, std::memory_order_relaxed);
                                if (begin >= totalPieces) break;
                                const std::size_t end = std::min(totalPieces, begin + kChunk);
                                for (std::size_t pid = begin; pid < end; ++pid)
                                {
                                    pieceWeights[pid] = calculatePieceWeightFast(
                                        phaseA, phaseB, static_cast<PieceId>(pid), nodeWeights,
                                        costModel, visitStamp, visitEpoch, stack);
                                }
                            }
                        }
                        catch (...)
                        {
                            std::lock_guard<std::mutex> lock(errMu);
                            if (!firstErr) firstErr = std::current_exception();
                        }
                    });
                }
                for (auto &w : workers) w.join();
                if (firstErr) std::rethrow_exception(firstErr);
            }

            // Pass 3: Parallel piece communication stats & receiver exposure accumulation.
            std::vector<PieceCommStats> pieceCommStats(totalPieces);
            receiverExposureWeights.assign(phaseB.ascs.size(), 0);
            if (workerCount <= 1 || totalPieces < 1024)
            {
                std::vector<uint32_t> pidStamp(phaseB.pieceToAscs.size(), 0);
                std::vector<uint32_t> ascStamp(phaseB.ascs.size(), 0);
                uint32_t pidEpoch = 0;
                uint32_t ascEpoch = 0;
                std::vector<AscId> userAscsBuf;
                for (PieceId pid = 0; pid < totalPieces; ++pid)
                {
                    pieceCommStats[pid] = calculatePieceCommStatsFast(
                        graph, phaseA, phaseB, pid, &receiverExposureWeights,
                        pidStamp, pidEpoch, ascStamp, ascEpoch, userAscsBuf);
                }
            }
            else
            {
                const std::size_t threads = std::min<std::size_t>(workerCount, (totalPieces + 255u) / 256u);
                std::atomic<std::size_t> nextPid{0};
                std::vector<std::vector<uint64_t>> localExposures(threads);
                std::vector<std::thread> workers;
                workers.reserve(threads);
                for (std::size_t t = 0; t < threads; ++t)
                {
                    workers.emplace_back([&, t]() {
                        localExposures[t].assign(phaseB.ascs.size(), 0);
                        std::vector<uint32_t> pidStamp(phaseB.pieceToAscs.size(), 0);
                        std::vector<uint32_t> ascStamp(phaseB.ascs.size(), 0);
                        uint32_t pidEpoch = 0;
                        uint32_t ascEpoch = 0;
                        std::vector<AscId> userAscsBuf;
                        constexpr std::size_t kChunk = 256;
                        while (true)
                        {
                            const std::size_t begin = nextPid.fetch_add(kChunk, std::memory_order_relaxed);
                            if (begin >= totalPieces) break;
                            const std::size_t end = std::min(totalPieces, begin + kChunk);
                            for (std::size_t pid = begin; pid < end; ++pid)
                            {
                                pieceCommStats[pid] = calculatePieceCommStatsFast(
                                    graph, phaseA, phaseB, static_cast<PieceId>(pid), &localExposures[t],
                                    pidStamp, pidEpoch, ascStamp, ascEpoch, userAscsBuf);
                            }
                        }
                    });
                }
                for (auto &w : workers) w.join();
                for (std::size_t t = 0; t < threads; ++t)
                {
                    const auto &local = localExposures[t];
                    for (std::size_t aid = 0; aid < receiverExposureWeights.size(); ++aid)
                    {
                        const uint64_t inc = local[aid];
                        uint64_t &exp = receiverExposureWeights[aid];
                        exp = inc > std::numeric_limits<uint64_t>::max() - exp
                                  ? std::numeric_limits<uint64_t>::max()
                                  : exp + inc;
                    }
                }
            }

            constexpr std::size_t kMaxCutEdgeWeight = 65535;
            communicationValueEdges.clear();
            if (communicationValueEdgeWeightScale > 0)
            {
                communicationValueEdges.reserve(graph.values().size() / 4u);
                for (const auto valueId : graph.values())
                {
                    const int32_t width = safeValueWidth(graph, valueId);
                    // Small values are normally handled by scalar helpers;
                    // adding reader edges for every one of them can trade a
                    // byte reduction for a larger call-count tail. Keep this
                    // experimental relation focused on wide transfers, where
                    // the backend exposes a distinct copy/compare mechanism.
                    if (width <= 64)
                    {
                        continue;
                    }
                    std::vector<AscId> nodes;
                    std::unordered_set<AscId> seen;
                    const auto addOperationAscs = [&](const wolvrix::lib::grh::OperationId opId) {
                        const NodeId node = phaseA.findNode(opId);
                        if (node == kInvalidNode || node >= phaseB.nodeToPiece.size())
                        {
                            return;
                        }
                        const PieceId pid = phaseB.nodeToPiece[node];
                        if (pid == kInvalidPiece || pid >= phaseB.pieceToAscs.size())
                        {
                            return;
                        }
                        for (const AscId aid : phaseB.pieceToAscs[pid])
                        {
                            if (seen.insert(aid).second)
                            {
                                nodes.push_back(aid);
                            }
                        }
                    };

                    addOperationAscs(graph.valueDef(valueId));
                    for (const auto &user : graph.valueUsers(valueId))
                    {
                        addOperationAscs(user.operation);
                    }
                    if (nodes.size() < 2)
                    {
                        continue;
                    }
                    std::sort(nodes.begin(), nodes.end());
                    const uint64_t scaledWeight =
                        static_cast<uint64_t>(storageBytesForWidth(width)) *
                        communicationValueEdgeWeightScale;
                    const uint32_t weight = static_cast<uint32_t>(std::max<uint64_t>(
                        1u, std::min<uint64_t>(kMaxCutEdgeWeight, scaledWeight)));
                    communicationValueEdges.push_back({std::move(nodes), weight, kInvalidPiece});
                }
            }

            std::vector<std::size_t> edgeSignalCounts;
            std::vector<std::size_t> edgeFanoutExcesses;
            std::vector<std::size_t> edgeWide64Words;
            for (PieceId pid = 0; pid < phaseB.pieces.size(); ++pid)
            {
                const bool baselineEdge =
                    pid >= phaseB.ascs.size() && !phaseB.pieceToAscs[pid].empty();
                const bool closureAwareEdge =
                    !phaseB.pieces[pid].empty() && phaseB.pieceToAscs[pid].size() > 1;
                if ((weightMode == RepcutWeightMode::kBaseline && !baselineEdge) ||
                    (weightMode == RepcutWeightMode::kClosureAware && !closureAwareEdge))
                {
                    continue;
                }
                edgeSignalCounts.push_back(pieceCommStats[pid].outSignalCount);
                edgeFanoutExcesses.push_back(pieceCommStats[pid].fanoutExcess);
                edgeWide64Words.push_back(pieceCommStats[pid].wide64Words);
            }

            const std::size_t p90SignalCount = percentileThreshold(std::move(edgeSignalCounts), 0.90);
            const std::size_t p90FanoutExcess = percentileThreshold(std::move(edgeFanoutExcesses), 0.90);
            const std::size_t p90Wide64Words = percentileThreshold(std::move(edgeWide64Words), 0.90);
            std::vector<uint32_t> balanceWeights(phaseB.pieces.size(), 1u);
            edgeProxyWeights.assign(phaseB.pieces.size(), 1u);
            for (PieceId pid = 0; pid < phaseB.pieces.size(); ++pid)
            {
                const PieceCommStats &stats = pieceCommStats[pid];
                const double sourceUpdateWeight =
                    static_cast<double>(stats.outWords) + 0.5 * static_cast<double>(stats.fanoutExcess) +
                    2.0 * static_cast<double>(stats.stateBoundaryWords);
                const double balanced =
                    static_cast<double>((pid < pieceWeights.size()) ? pieceWeights[pid] : 1u) + 0.35 * sourceUpdateWeight;
                balanceWeights[pid] =
                    std::max<uint32_t>(1u, clampToUint32(static_cast<std::size_t>(std::llround(std::max(1.0, balanced)))));

                const bool hubBonus =
                    (p90SignalCount > 0 && stats.outSignalCount >= p90SignalCount) ||
                    (p90FanoutExcess > 0 && stats.fanoutExcess >= p90FanoutExcess) ||
                    (p90Wide64Words > 0 && stats.wide64Words >= p90Wide64Words);
                const std::size_t outWordScore = compressWeightMetric(stats.outWords, 128, 128.0, 32.0);
                const std::size_t wide64Score = compressWeightMetric(stats.wide64Words, 64, 64.0, 24.0);
                const std::size_t wide256Score = compressWeightMetric(stats.wide256Words, 32, 32.0, 24.0);
                const std::size_t fanoutScore = compressWeightMetric(stats.fanoutExcess, 64, 64.0, 24.0);
                const std::size_t stateBoundaryScore =
                    compressWeightMetric(stats.stateBoundaryWords, 64, 64.0, 24.0);
                const std::size_t edgeWeight =
                    1u + outWordScore + 2u * wide64Score + 4u * wide256Score + 2u * fanoutScore +
                    3u * stateBoundaryScore + (hubBonus ? 32u : 0u);
                edgeProxyWeights[pid] = std::max<uint32_t>(
                    1u,
                    clampToUint32(std::min<std::size_t>(kMaxCutEdgeWeight, edgeWeight)));
            }

            if (communicationWeightScale > 1u)
            {
                for (uint32_t &weight : edgeProxyWeights)
                {
                    const uint64_t scaled = static_cast<uint64_t>(weight) * communicationWeightScale;
                    weight = std::max<uint32_t>(
                        1u,
                        clampToUint32(std::min<std::size_t>(kMaxCutEdgeWeight, static_cast<std::size_t>(scaled))));
                }
            }

            edgeHypergraphWeights = edgeProxyWeights;
            if (weightMode == RepcutWeightMode::kBaseline)
            {
                hg.nodeWeights.reserve(phaseB.ascs.size());
                for (AscId aid = 0; aid < phaseB.ascs.size(); ++aid)
                {
                    uint64_t weight = (aid < balanceWeights.size()) ? balanceWeights[aid] : 1u;
                    hg.nodeWeights.push_back(static_cast<uint32_t>(std::max<uint64_t>(1u, std::min<uint64_t>(
                                                                                  weight,
                                                                                  std::numeric_limits<uint32_t>::max()))));
                }
            }
            else
            {
                std::vector<uint64_t> allocatedWeights(phaseB.ascs.size(), 0);
                for (PieceId pid = 0; pid < phaseB.pieces.size(); ++pid)
                {
                    if (phaseB.pieces[pid].empty() || phaseB.pieceToAscs[pid].empty())
                    {
                        continue;
                    }
                    const auto &ascs = phaseB.pieceToAscs[pid];
                    const uint64_t pieceWeight = pieceWeights[pid];
                    const uint64_t quotient = pieceWeight / ascs.size();
                    const uint64_t remainder = pieceWeight % ascs.size();
                    const std::size_t start = pid % ascs.size();
                    for (std::size_t i = 0; i < ascs.size(); ++i)
                    {
                        const std::size_t position = (start + i) % ascs.size();
                        allocatedWeights[ascs[position]] += quotient + (i < remainder ? 1u : 0u);
                    }
                }

                constexpr uint64_t kMaxMtKaHyParWeight =
                    static_cast<uint64_t>(std::numeric_limits<int32_t>::max());
                hg.nodeWeights.reserve(phaseB.ascs.size());
                for (AscId aid = 0; aid < allocatedWeights.size(); ++aid)
                {
                    uint64_t balancedWeight = allocatedWeights[aid];
                    if (balancedWeight > kMaxMtKaHyParWeight)
                    {
                        ++mtWeightClampCount;
                    }
                    hg.nodeWeights.push_back(static_cast<uint32_t>(
                        std::max<uint64_t>(1u, std::min(balancedWeight, kMaxMtKaHyParWeight))));
                }

                for (PieceId pid = 0; pid < phaseB.pieces.size(); ++pid)
                {
                    if (phaseB.pieces[pid].empty() || phaseB.pieceToAscs[pid].size() <= 1)
                    {
                        continue;
                    }
                    const uint64_t combinedWeight =
                        static_cast<uint64_t>(pieceWeights[pid]) + edgeProxyWeights[pid];
                    if (combinedWeight > kMaxMtKaHyParWeight)
                    {
                        ++mtWeightClampCount;
                    }
                    edgeHypergraphWeights[pid] = static_cast<uint32_t>(
                        std::min(combinedWeight, kMaxMtKaHyParWeight));
                }
            }

            const PieceId firstPiece =
                weightMode == RepcutWeightMode::kBaseline ? static_cast<PieceId>(phaseB.ascs.size()) : 0u;
            for (PieceId pid = firstPiece; pid < phaseB.pieces.size(); ++pid)
            {
                const bool include =
                    weightMode == RepcutWeightMode::kBaseline
                        ? !phaseB.pieceToAscs[pid].empty()
                        : (!phaseB.pieces[pid].empty() && phaseB.pieceToAscs[pid].size() > 1);
                if (!include)
                {
                    continue;
                }
                HyperGraph::HyperEdge edge;
                edge.weight = std::max(1u, edgeHypergraphWeights[pid]);
                edge.nodes = phaseB.pieceToAscs[pid];
                edge.pieceId = pid;
                hg.edges.push_back(std::move(edge));
            }

            hg.edges.insert(hg.edges.end(), communicationValueEdges.begin(), communicationValueEdges.end());

            return hg;
        }

        bool validateHyperGraph(const PhaseBData &phaseB,
                                const HyperGraph &hg,
                                std::string &errorMessage)
        {
            if (hg.nodeWeights.size() != phaseB.ascs.size())
            {
                errorMessage = "repcut phase-c: hypergraph node count must match asc count";
                return false;
            }

            for (const uint32_t weight : hg.nodeWeights)
            {
                if (weight == 0)
                {
                    errorMessage = "repcut phase-c: hypergraph node weight must be >= 1";
                    return false;
                }
            }

            for (const auto &edge : hg.edges)
            {
                if (edge.weight == 0)
                {
                    errorMessage = "repcut phase-c: hyperedge weight must be >= 1";
                    return false;
                }
                if (edge.nodes.empty())
                {
                    errorMessage = "repcut phase-c: hyperedge must connect at least one asc";
                    return false;
                }
                for (const AscId aid : edge.nodes)
                {
                    if (aid >= phaseB.ascs.size())
                    {
                        errorMessage = "repcut phase-c: hyperedge references invalid asc id";
                        return false;
                    }
                }
            }

            return true;
        }

        bool validateHyperEdgeContentGuard(const PhaseBData &phaseB,
                                           const HyperGraph &hg,
                                           RepcutWeightMode weightMode,
                                           const std::vector<uint32_t> &expectedEdgeWeights,
                                           const std::vector<HyperGraph::HyperEdge> &expectedCommunicationEdges,
                                           std::string &errorMessage)
        {
            constexpr std::size_t kGuardDiagLimit = 24;
            std::size_t issueCount = 0;
            std::vector<std::string> samples;
            samples.reserve(kGuardDiagLimit);

            auto addIssue = [&](std::string msg) {
                ++issueCount;
                if (samples.size() < kGuardDiagLimit)
                {
                    samples.push_back(std::move(msg));
                }
            };

            const std::size_t ascCount = phaseB.ascs.size();
            auto pieceHasEdge = [&](PieceId pid) {
                if (pid >= phaseB.pieces.size() || phaseB.pieceToAscs[pid].empty())
                {
                    return false;
                }
                if (weightMode == RepcutWeightMode::kBaseline)
                {
                    return pid >= ascCount;
                }
                return !phaseB.pieces[pid].empty() && phaseB.pieceToAscs[pid].size() > 1;
            };

            std::size_t expectedPieceEdgeCount = 0;
            for (PieceId pid = 0; pid < phaseB.pieces.size(); ++pid)
            {
                if (pieceHasEdge(pid))
                {
                    ++expectedPieceEdgeCount;
                }
            }
            const std::size_t expectedEdgeCount = expectedPieceEdgeCount + expectedCommunicationEdges.size();

            if (hg.edges.size() != expectedEdgeCount)
            {
                addIssue("hyperedge count mismatch: expected=" + std::to_string(expectedEdgeCount) +
                         " actual=" + std::to_string(hg.edges.size()));
            }

            std::size_t edgeIndex = 0;
            for (PieceId pid = 0; pid < phaseB.pieces.size(); ++pid)
            {
                const auto &expectedNodesRaw = phaseB.pieceToAscs[pid];
                if (!pieceHasEdge(pid))
                {
                    continue;
                }

                if (edgeIndex >= hg.edges.size())
                {
                    addIssue("missing hyperedge for non-empty piece: piece=" + std::to_string(pid) +
                             " expected_nodes=" + std::to_string(expectedNodesRaw.size()));
                    continue;
                }

                const HyperGraph::HyperEdge &edge = hg.edges[edgeIndex];
                if (edge.pieceId != pid)
                {
                    addIssue("hyperedge piece id mismatch: edge_index=" + std::to_string(edgeIndex) +
                             " expected_piece=" + std::to_string(pid) +
                             " actual_piece=" + std::to_string(edge.pieceId));
                }
                if (edge.weight == 0)
                {
                    addIssue("hyperedge weight is zero: edge_index=" + std::to_string(edgeIndex) +
                             " piece=" + std::to_string(pid));
                }

                const uint32_t expectedWeight =
                    (pid < expectedEdgeWeights.size()) ? std::max<uint32_t>(1u, expectedEdgeWeights[pid]) : 1u;
                if (edge.weight != expectedWeight)
                {
                    addIssue("hyperedge weight mismatch: edge_index=" + std::to_string(edgeIndex) +
                             " piece=" + std::to_string(pid) +
                             " expected_weight=" + std::to_string(expectedWeight) +
                             " actual_weight=" + std::to_string(edge.weight));
                }

                if (edge.nodes.empty())
                {
                    addIssue("hyperedge has empty nodes: edge_index=" + std::to_string(edgeIndex) +
                             " piece=" + std::to_string(pid));
                }

                const bool hasDuplicateAsc =
                    std::adjacent_find(edge.nodes.begin(), edge.nodes.end()) != edge.nodes.end();
                if (hasDuplicateAsc)
                {
                    addIssue("hyperedge contains duplicate asc ids: edge_index=" + std::to_string(edgeIndex) +
                             " piece=" + std::to_string(pid));
                }

                bool hasOutOfRangeAsc = false;
                AscId firstOutOfRangeAsc = 0;
                for (const AscId aid : edge.nodes)
                {
                    if (aid >= ascCount)
                    {
                        hasOutOfRangeAsc = true;
                        firstOutOfRangeAsc = aid;
                        break;
                    }
                }
                if (hasOutOfRangeAsc)
                {
                    addIssue("hyperedge asc id out of range: edge_index=" + std::to_string(edgeIndex) +
                             " piece=" + std::to_string(pid) +
                             " asc_id=" + std::to_string(firstOutOfRangeAsc) +
                             " asc_count=" + std::to_string(ascCount));
                }

                const bool pieceHasDuplicateAsc =
                    std::adjacent_find(expectedNodesRaw.begin(), expectedNodesRaw.end()) != expectedNodesRaw.end();
                if (pieceHasDuplicateAsc)
                {
                    addIssue("pieceToAscs contains duplicate asc ids: piece=" + std::to_string(pid));
                }

                if (edge.nodes != expectedNodesRaw)
                {
                    addIssue("hyperedge nodes mismatch pieceToAscs: edge_index=" + std::to_string(edgeIndex) +
                             " piece=" + std::to_string(pid) +
                             " expected_nodes=" + std::to_string(expectedNodesRaw.size()) +
                             " actual_nodes=" + std::to_string(edge.nodes.size()));
                }

                ++edgeIndex;
            }

            if (edgeIndex < hg.edges.size())
            {
                const std::size_t communicationStart = edgeIndex;
                for (std::size_t i = 0; i < expectedCommunicationEdges.size() && edgeIndex < hg.edges.size(); ++i)
                {
                    const auto &expected = expectedCommunicationEdges[i];
                    const auto &actual = hg.edges[edgeIndex];
                    const std::string context = "communication edge=" + std::to_string(i) +
                                                " edge_index=" + std::to_string(edgeIndex);
                    if (actual.pieceId != kInvalidPiece)
                    {
                        addIssue("communication hyperedge has a piece id: " + context);
                    }
                    if (actual.weight != expected.weight)
                    {
                        addIssue("communication hyperedge weight mismatch: " + context +
                                 " expected=" + std::to_string(expected.weight) +
                                 " actual=" + std::to_string(actual.weight));
                    }
                    if (actual.nodes != expected.nodes)
                    {
                        addIssue("communication hyperedge nodes mismatch: " + context);
                    }
                    if (actual.nodes.size() < 2)
                    {
                        addIssue("communication hyperedge has fewer than two nodes: " + context);
                    }
                    if (std::adjacent_find(actual.nodes.begin(), actual.nodes.end()) != actual.nodes.end())
                    {
                        addIssue("communication hyperedge contains duplicate nodes: " + context);
                    }
                    for (const AscId aid : actual.nodes)
                    {
                        if (aid >= ascCount)
                        {
                            addIssue("communication hyperedge node out of range: " + context);
                            break;
                        }
                    }
                    ++edgeIndex;
                }
                if (edgeIndex < hg.edges.size())
                {
                    addIssue("unexpected extra hyperedges: matched=" + std::to_string(edgeIndex) +
                             " actual=" + std::to_string(hg.edges.size()) +
                             " communication_start=" + std::to_string(communicationStart));
                }
            }

            if (issueCount > 0)
            {
                std::ostringstream oss;
                oss << "repcut phase-c guard: invalid hyperedge content"
                    << " total_issues=" << issueCount
                    << " sample_count=" << samples.size();
                for (std::size_t i = 0; i < samples.size(); ++i)
                {
                    oss << " | sample[" << i << "] " << samples[i];
                }
                errorMessage = oss.str();
                return false;
            }
            return true;
        }

        std::string toFixedString(double value, int precision = 6)
        {
            std::ostringstream oss;
            oss.setf(std::ios::fixed);
            oss.precision(precision);
            oss << value;
            return oss.str();
        }

        bool writeTextFile(const std::filesystem::path &path,
                           const std::string &content,
                           std::string &errorMessage)
        {
            std::ofstream out(path);
            if (!out)
            {
                errorMessage = "cannot open file for writing: " + path.string();
                return false;
            }
            out << content;
            out.flush();
            if (!out.good())
            {
                errorMessage = "failed writing file: " + path.string();
                return false;
            }
            return true;
        }

        bool writeHyperGraphToHmetis(const HyperGraph &hg,
                                     const std::filesystem::path &path,
                                     std::string &errorMessage)
        {
            std::ofstream out(path);
            if (!out)
            {
                errorMessage = "cannot open hMETIS file for writing: " + path.string();
                return false;
            }

            out << hg.edges.size() << " " << hg.nodeWeights.size() << " 11\n";
            for (const auto &edge : hg.edges)
            {
                out << edge.weight;
                for (const AscId aid : edge.nodes)
                {
                    out << " " << (aid + 1);
                }
                out << "\n";
            }
            for (const uint32_t weight : hg.nodeWeights)
            {
                out << weight << "\n";
            }
            out.flush();
            if (!out.good())
            {
                errorMessage = "failed writing hMETIS file: " + path.string();
                return false;
            }
            return true;
        }

        std::string escapeJson(std::string_view value)
        {
            std::string out;
            out.reserve(value.size() + 8);
            for (const char ch : value)
            {
                switch (ch)
                {
                case '"':
                    out += "\\\"";
                    break;
                case '\\':
                    out += "\\\\";
                    break;
                case '\n':
                    out += "\\n";
                    break;
                case '\r':
                    out += "\\r";
                    break;
                case '\t':
                    out += "\\t";
                    break;
                default:
                    out.push_back(ch);
                    break;
                }
            }
            return out;
        }

        std::string normalizeBackendToken(std::string_view value)
        {
            std::string out(value);
            for (char &ch : out)
            {
                if (ch >= 'A' && ch <= 'Z')
                {
                    ch = static_cast<char>(ch - 'A' + 'a');
                }
                else if (ch == '_')
                {
                    ch = '-';
                }
            }
            return out;
        }

#if WOLVRIX_HAVE_MT_KAHYPAR
        struct ResolvedMtKaHyParPreset
        {
            mt_kahypar_preset_type_t preset = DETERMINISTIC_QUALITY;
            std::string requestedToken;
            std::string effectiveToken;
            bool overridden = false;
        };

        std::optional<ResolvedMtKaHyParPreset> resolveMtKaHyParPreset(std::string_view presetText)
        {
            const std::string normalized = normalizeBackendToken(presetText);

            if (normalized.empty() || normalized == "quality" || normalized == "highest-quality")
            {
                return ResolvedMtKaHyParPreset{
                    DETERMINISTIC_QUALITY,
                    normalized,
                    "deterministic-quality",
                    normalized != "deterministic-quality"};
            }
            if (normalized == "default" || normalized == "deterministic")
            {
                return ResolvedMtKaHyParPreset{
                    DETERMINISTIC,
                    normalized,
                    "deterministic",
                    normalized != "deterministic"};
            }
            if (normalized == "deterministic-quality")
            {
                return ResolvedMtKaHyParPreset{
                    DETERMINISTIC_QUALITY,
                    normalized,
                    "deterministic-quality",
                    false};
            }

            return std::nullopt;
        }

        std::string takeMtKaHyParError(mt_kahypar_error_t &error)
        {
            std::string message;
            if (error.msg != nullptr && error.msg_len > 0)
            {
                message.assign(error.msg, error.msg_len);
            }
            if (error.msg != nullptr)
            {
                mt_kahypar_free_error_content(&error);
            }
            return message;
        }
#endif

        enum class PartitionBackendErrorKind
        {
            kNone,
            kUnavailable,
            kInvalidConfig,
            kExecutionFailed,
        };

        struct PartitionBackendRequest
        {
            std::filesystem::path hmetisPath;
            std::filesystem::path partitionPath;
            std::size_t partitionCount = 0;
            double imbalanceFactor = 0.0;
            std::size_t ascCount = 0;
            std::string preset;
            std::size_t threadCount = 0;
        };

        struct PartitionBackendResponse
        {
            PartitionBackendErrorKind errorKind = PartitionBackendErrorKind::kNone;
            std::string errorMessage;
            std::vector<std::string> backendLogs;
            uint64_t solverRunMs = 0;
            uint64_t parsePartitionMs = 0;
            std::filesystem::path partitionPath;
            bool partitionComplete = true;
            std::string partitionWarning;
            std::vector<uint32_t> partition;
        };

        class PartitionBackend
        {
        public:
            virtual ~PartitionBackend() = default;
            virtual std::string_view name() const = 0;
            virtual bool run(const PartitionBackendRequest &request,
                             PartitionBackendResponse &response) const = 0;
        };

        class MtKaHyParBackend final : public PartitionBackend
        {
        public:
            std::string_view name() const override
            {
                return "mt-kahypar";
            }

            bool run(const PartitionBackendRequest &request,
                     PartitionBackendResponse &response) const override
            {
                response = {};
                auto addBackendLog = [&](std::string message) {
                    response.backendLogs.push_back(std::move(message));
                };
#if !WOLVRIX_HAVE_MT_KAHYPAR
                (void)request;
                response.errorKind = PartitionBackendErrorKind::kUnavailable;
                response.errorMessage = "repcut was built without mt-kahypar support";
                return false;
#else
                {
                    std::ostringstream oss;
                    oss << "invoke hgr_path=" << request.hmetisPath.string()
                        << " partition_path=" << request.partitionPath.string()
                        << " k=" << request.partitionCount
                        << " imbalance_factor=" << toFixedString(request.imbalanceFactor, 6)
                        << " asc_count=" << request.ascCount
                        << " requested_preset_token=" << request.preset
                        << " requested_threads=" << request.threadCount;
                    addBackendLog(oss.str());
                }
                const std::optional<ResolvedMtKaHyParPreset> resolvedPreset = resolveMtKaHyParPreset(request.preset);
                if (!resolvedPreset)
                {
                    response.errorKind = PartitionBackendErrorKind::kInvalidConfig;
                    response.errorMessage =
                        "unsupported mt-kahypar preset for deterministic repcut: " + std::string(request.preset);
                    return false;
                }
                {
                    std::ostringstream oss;
                    oss << "resolved_preset requested_token="
                        << (resolvedPreset->requestedToken.empty() ? std::string("<empty>") : resolvedPreset->requestedToken)
                        << " effective_preset_token=" << resolvedPreset->effectiveToken
                        << " overridden=" << (resolvedPreset->overridden ? "true" : "false");
                    addBackendLog(oss.str());
                }
                addBackendLog("context_from_preset preset_enum=" +
                              std::to_string(static_cast<int>(resolvedPreset->preset)));

                static std::once_flag initOnce;
                static std::size_t initializedThreadCount = 0;
                std::size_t threadCount = request.threadCount;
                if (threadCount == 0)
                {
                    threadCount = std::thread::hardware_concurrency();
                    if (threadCount == 0)
                    {
                        threadCount = 1;
                    }
                }
                bool initializedThisRun = false;
                std::call_once(initOnce, [&]() {
                    mt_kahypar_initialize(threadCount, false);
                    initializedThreadCount = threadCount;
                    initializedThisRun = true;
                });
                const std::size_t activeThreadCount = initializedThreadCount == 0 ? threadCount : initializedThreadCount;
                {
                    std::ostringstream oss;
                    oss << "initialize requested_threads=" << threadCount
                        << " active_threads=" << activeThreadCount
                        << " interleaved_numa=false"
                        << " initialized_this_run=" << (initializedThisRun ? "true" : "false");
                    addBackendLog(oss.str());
                }
                if (!initializedThisRun && threadCount != activeThreadCount)
                {
                    addBackendLog("thread_pool_reuse requested_threads=" + std::to_string(threadCount) +
                                  " active_threads=" + std::to_string(activeThreadCount));
                }

                mt_kahypar_context_t *context = nullptr;
                mt_kahypar_hypergraph_t hypergraph{nullptr, NULLPTR_HYPERGRAPH};
                mt_kahypar_partitioned_hypergraph_t partitionedHg{nullptr, NULLPTR_PARTITION};
                auto cleanup = [&]() {
                    if (partitionedHg.partitioned_hg != nullptr)
                    {
                        mt_kahypar_free_partitioned_hypergraph(partitionedHg);
                        partitionedHg = {nullptr, NULLPTR_PARTITION};
                    }
                    if (hypergraph.hypergraph != nullptr)
                    {
                        mt_kahypar_free_hypergraph(hypergraph);
                        hypergraph = {nullptr, NULLPTR_HYPERGRAPH};
                    }
                    if (context != nullptr)
                    {
                        mt_kahypar_free_context(context);
                        context = nullptr;
                    }
                };

                mt_kahypar_error_t mtError{};
                context = mt_kahypar_context_from_preset(resolvedPreset->preset);
                if (context == nullptr)
                {
                    response.errorKind = PartitionBackendErrorKind::kExecutionFailed;
                    response.errorMessage = "mt-kahypar failed to create partition context";
                    cleanup();
                    return false;
                }

                constexpr int kMtKaHyParSeed = 0;
                mt_kahypar_set_seed(kMtKaHyParSeed);
                addBackendLog("set_seed seed=" + std::to_string(kMtKaHyParSeed));
                mt_kahypar_set_partitioning_parameters(
                    context,
                    static_cast<mt_kahypar_partition_id_t>(request.partitionCount),
                    request.imbalanceFactor,
                    KM1);
                {
                    std::ostringstream oss;
                    oss << "set_partitioning_parameters k=" << request.partitionCount
                        << " imbalance_factor=" << toFixedString(request.imbalanceFactor, 6)
                        << " objective=KM1";
                    addBackendLog(oss.str());
                }

                const std::string hgrPath = request.hmetisPath.string();
                addBackendLog("read_hypergraph_from_file path=" + hgrPath + " format=HMETIS");
                hypergraph = mt_kahypar_read_hypergraph_from_file(
                    hgrPath.c_str(), context, HMETIS, &mtError);
                if (hypergraph.hypergraph == nullptr)
                {
                    response.errorKind = PartitionBackendErrorKind::kExecutionFailed;
                    response.errorMessage = "mt-kahypar failed to load hMETIS file: " + takeMtKaHyParError(mtError);
                    cleanup();
                    return false;
                }
                addBackendLog("read_hypergraph_done node_count=" +
                              std::to_string(static_cast<std::size_t>(mt_kahypar_num_hypernodes(hypergraph))));

                addBackendLog("partition begin");
                const auto solverStart = std::chrono::steady_clock::now();
                partitionedHg = mt_kahypar_partition(hypergraph, context, &mtError);
                response.solverRunMs = static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - solverStart)
                        .count());
                if (partitionedHg.partitioned_hg == nullptr)
                {
                    response.errorKind = PartitionBackendErrorKind::kExecutionFailed;
                    response.errorMessage = "mt-kahypar partition failed: " + takeMtKaHyParError(mtError);
                    cleanup();
                    return false;
                }
                addBackendLog("partition done run_ms=" + std::to_string(response.solverRunMs));

                response.partitionPath = request.partitionPath;
                if (!request.partitionPath.empty())
                {
                    const std::string partPath = request.partitionPath.string();
                    addBackendLog("write_partition_to_file path=" + partPath);
                    const mt_kahypar_status_t writeStatus =
                        mt_kahypar_write_partition_to_file(partitionedHg, partPath.c_str(), &mtError);
                    if (writeStatus != SUCCESS)
                    {
                        response.errorKind = PartitionBackendErrorKind::kExecutionFailed;
                        response.errorMessage = "mt-kahypar failed to write partition file: " +
                                                takeMtKaHyParError(mtError);
                        cleanup();
                        return false;
                    }
                }

                const auto parseStart = std::chrono::steady_clock::now();
                const std::size_t nodeCount = static_cast<std::size_t>(mt_kahypar_num_hypernodes(hypergraph));
                std::vector<mt_kahypar_partition_id_t> rawPartition(nodeCount, 0);
                if (!rawPartition.empty())
                {
                    mt_kahypar_get_partition(partitionedHg, rawPartition.data());
                }
                addBackendLog("get_partition entries=" + std::to_string(rawPartition.size()));

                response.partition.assign(request.ascCount, 0);
                std::size_t negativeCount = 0;
                std::size_t outOfRangeCount = 0;
                const std::size_t limit = std::min(request.ascCount, rawPartition.size());
                for (std::size_t i = 0; i < limit; ++i)
                {
                    int64_t part = static_cast<int64_t>(rawPartition[i]);
                    if (part < 0)
                    {
                        ++negativeCount;
                        part = 0;
                    }
                    if (part >= static_cast<int64_t>(request.partitionCount))
                    {
                        ++outOfRangeCount;
                        part = static_cast<int64_t>(request.partitionCount - 1);
                    }
                    response.partition[i] = static_cast<uint32_t>(part);
                }

                std::ostringstream warning;
                if (rawPartition.size() < request.ascCount)
                {
                    response.partitionComplete = false;
                    warning << "fewer entries than ASC count (" << rawPartition.size()
                            << " < " << request.ascCount
                            << "), missing entries default to 0";
                }
                else if (rawPartition.size() > request.ascCount)
                {
                    response.partitionComplete = false;
                    warning << "extra entries in partition result (" << rawPartition.size()
                            << " > " << request.ascCount
                            << "), extras ignored";
                }
                if (negativeCount > 0)
                {
                    if (warning.tellp() > 0)
                    {
                        warning << "; ";
                    }
                    response.partitionComplete = false;
                    warning << "negative ids clamped=" << negativeCount;
                }
                if (outOfRangeCount > 0)
                {
                    if (warning.tellp() > 0)
                    {
                        warning << "; ";
                    }
                    response.partitionComplete = false;
                    warning << "ids >= max-part-count clamped=" << outOfRangeCount;
                }
                response.partitionWarning = warning.str();
                response.parsePartitionMs = static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - parseStart)
                        .count());

                cleanup();
                return true;
#endif
            }
        };

        class AssignmentReplayBackend final : public PartitionBackend
        {
        public:
            explicit AssignmentReplayBackend(const RepcutReplayAssignment &assignment)
                : assignment_(assignment) {}
            std::string_view name() const override { return "assignment-replay"; }
            bool run(const PartitionBackendRequest &request, PartitionBackendResponse &response) const override
            {
                response = {};
                if (assignment_.atomPartitions.size() != request.ascCount ||
                    std::any_of(assignment_.atomPartitions.begin(), assignment_.atomPartitions.end(),
                                [&](uint32_t part) { return part >= request.partitionCount; }))
                {
                    response.errorKind = PartitionBackendErrorKind::kInvalidConfig;
                    response.errorMessage = "replay requires exactly one in-range partition per ASC";
                    return false;
                }
                response.partition = assignment_.atomPartitions;
                return true;
            }
        private:
            const RepcutReplayAssignment &assignment_;
        };

        std::unique_ptr<PartitionBackend> createPartitionBackend(
            const RepcutOptions &options, const RepcutReplayAssignment *replay = nullptr)
        {
            const std::string normalized = normalizeBackendToken(options.partitioner);
            if (normalized == "mt-kahypar" || normalized == "mtkahypar")
            {
                return std::make_unique<MtKaHyParBackend>();
            }
            if (normalized == "assignment-replay" && replay != nullptr)
                return std::make_unique<AssignmentReplayBackend>(*replay);
            return nullptr;
        }

        void collectStorageInfos(const wolvrix::lib::grh::Graph &graph,
                                 std::unordered_map<std::string, StorageInfo> &regInfos,
                                 std::unordered_map<std::string, StorageInfo> &latchInfos,
                                 std::unordered_map<std::string, StorageInfo> &memInfos)
        {
            for (const auto opId : graph.operations())
            {
                switch (graph.opKind(opId))
                {
                case wolvrix::lib::grh::OperationKind::kRegister:
                {
                    const std::string_view symText = graph.symbolText(graph.operationSymbol(opId));
                    if (!symText.empty())
                    {
                        regInfos[std::string(symText)].declOp = opId;
                    }
                    break;
                }
                case wolvrix::lib::grh::OperationKind::kRegisterReadPort:
                    if (const auto *attr = graph.opAttr(opId, "regSymbol"))
                    {
                        if (const auto *sym = std::get_if<std::string>(attr))
                        {
                            regInfos[*sym].readPorts.push_back(opId);
                        }
                    }
                    break;
                case wolvrix::lib::grh::OperationKind::kRegisterWritePort:
                    if (const auto *attr = graph.opAttr(opId, "regSymbol"))
                    {
                        if (const auto *sym = std::get_if<std::string>(attr))
                        {
                            regInfos[*sym].writePorts.push_back(opId);
                        }
                    }
                    break;
                case wolvrix::lib::grh::OperationKind::kLatch:
                {
                    const std::string_view symText = graph.symbolText(graph.operationSymbol(opId));
                    if (!symText.empty())
                    {
                        latchInfos[std::string(symText)].declOp = opId;
                    }
                    break;
                }
                case wolvrix::lib::grh::OperationKind::kLatchReadPort:
                    if (const auto *attr = graph.opAttr(opId, "latchSymbol"))
                    {
                        if (const auto *sym = std::get_if<std::string>(attr))
                        {
                            latchInfos[*sym].readPorts.push_back(opId);
                        }
                    }
                    break;
                case wolvrix::lib::grh::OperationKind::kLatchWritePort:
                    if (const auto *attr = graph.opAttr(opId, "latchSymbol"))
                    {
                        if (const auto *sym = std::get_if<std::string>(attr))
                        {
                            latchInfos[*sym].writePorts.push_back(opId);
                        }
                    }
                    break;
                case wolvrix::lib::grh::OperationKind::kMemory:
                {
                    const std::string_view symText = graph.symbolText(graph.operationSymbol(opId));
                    if (!symText.empty())
                    {
                        memInfos[std::string(symText)].declOp = opId;
                    }
                    break;
                }
                case wolvrix::lib::grh::OperationKind::kMemoryReadPort:
                    if (const auto *attr = graph.opAttr(opId, "memSymbol"))
                    {
                        if (const auto *sym = std::get_if<std::string>(attr))
                        {
                            memInfos[*sym].readPorts.push_back(opId);
                        }
                    }
                    break;
                case wolvrix::lib::grh::OperationKind::kMemoryWritePort:
                    if (const auto *attr = graph.opAttr(opId, "memSymbol"))
                    {
                        if (const auto *sym = std::get_if<std::string>(attr))
                        {
                            memInfos[*sym].writePorts.push_back(opId);
                        }
                    }
                    break;
                default:
                    break;
                }
            }
        }

        void assignStorageOpsToPartition(
            const std::unordered_map<std::string, StorageInfo> &infos,
            const std::unordered_map<std::string, uint32_t> &partitionBySymbol,
            std::unordered_map<wolvrix::lib::grh::OperationId, uint32_t, wolvrix::lib::grh::OperationIdHash> &opPartition,
            std::unordered_map<wolvrix::lib::grh::OperationId, PartitionSet, wolvrix::lib::grh::OperationIdHash> &opPartitionSet)
        {
            for (const auto &[symbol, partId] : partitionBySymbol)
            {
                auto it = infos.find(symbol);
                if (it == infos.end())
                {
                    continue;
                }
                const StorageInfo &info = it->second;
                if (info.declOp.valid())
                {
                    opPartition.emplace(info.declOp, partId);
                    opPartitionSet[info.declOp].add(partId);
                }
                for (const auto opId : info.readPorts)
                {
                    opPartition.emplace(opId, partId);
                    opPartitionSet[opId].add(partId);
                }
                for (const auto opId : info.writePorts)
                {
                    opPartition.emplace(opId, partId);
                    opPartitionSet[opId].add(partId);
                }
            }
        }

        std::optional<uint32_t> inferStoragePartitionFromReadUsers(
            const wolvrix::lib::grh::Graph &graph,
            const StorageInfo &info,
            const std::unordered_map<wolvrix::lib::grh::OperationId, PartitionSet, wolvrix::lib::grh::OperationIdHash>
                &opPartitionSet)
        {
            std::unordered_map<uint32_t, std::size_t> scoreByPart;
            for (const auto readOpId : info.readPorts)
            {
                if (!readOpId.valid())
                {
                    continue;
                }
                const wolvrix::lib::grh::Operation readOp = graph.getOperation(readOpId);
                for (const auto resultValue : readOp.results())
                {
                    if (!resultValue.valid())
                    {
                        continue;
                    }
                    const wolvrix::lib::grh::Value value = graph.getValue(resultValue);
                    for (const auto &user : value.users())
                    {
                        auto it = opPartitionSet.find(user.operation);
                        if (it == opPartitionSet.end() || it->second.empty())
                        {
                            continue;
                        }
                        it->second.forEach([&](uint32_t partId) {
                            scoreByPart[partId] += 1;
                        });
                    }
                }
            }
            if (scoreByPart.empty())
            {
                return std::nullopt;
            }

            std::optional<uint32_t> bestPart;
            std::size_t bestScore = 0;
            for (const auto &[partId, score] : scoreByPart)
            {
                if (!bestPart || score > bestScore || (score == bestScore && partId < *bestPart))
                {
                    bestPart = partId;
                    bestScore = score;
                }
            }
            return bestPart;
        }

        std::size_t inferMissingStoragePartitions(
            const wolvrix::lib::grh::Graph &graph,
            const std::unordered_map<std::string, StorageInfo> &infos,
            std::unordered_map<std::string, uint32_t> &partitionBySymbol,
            const std::unordered_map<wolvrix::lib::grh::OperationId, PartitionSet, wolvrix::lib::grh::OperationIdHash>
                &opPartitionSet)
        {
            std::size_t assignedCount = 0;
            for (const auto &[symbol, info] : infos)
            {
                if (partitionBySymbol.find(symbol) != partitionBySymbol.end() || info.readPorts.empty())
                {
                    continue;
                }
                std::optional<uint32_t> owner = inferStoragePartitionFromReadUsers(graph, info, opPartitionSet);
                if (!owner)
                {
                    continue;
                }
                partitionBySymbol.emplace(symbol, *owner);
                assignedCount += 1;
            }
            return assignedCount;
        }

        RepcutAssignmentModel buildGrhsimInitialModel(
            const wolvrix::lib::grh::Graph &graph, const PhaseAData &phaseA,
            const PhaseBData &phaseB, const std::vector<uint32_t> &pieceWeights)
        {
            using Kind = wolvrix::lib::grh::OperationKind;
            RepcutAssignmentModel model;
            model.adapter = "grhsim-raw-structure-v2";
            model.atomCount = static_cast<uint32_t>(phaseB.ascs.size());
            model.featureNames = {"grhsim_v1_closure_work", "grhsim_v1_recurring_work",
                                  "raw_operation_count", "state_write_count"};
            model.atomStateFlags.assign(model.atomCount, 0);
            const auto recurring = [](Kind kind) {
                return kind != Kind::kConstant && kind != Kind::kRegister && kind != Kind::kMemory &&
                       kind != Kind::kLatch && kind != Kind::kDpicImport && kind != Kind::kAssign &&
                       kind != Kind::kRegisterReadPort && kind != Kind::kLatchReadPort;
            };
            const auto stateWrite = [](Kind kind) {
                return kind == Kind::kRegisterWritePort || kind == Kind::kMemoryWritePort ||
                       kind == Kind::kLatchWritePort || kind == Kind::kMemoryFillPort;
            };
            // The directed model below includes storage reads and effect
            // results. Annotate sinks so its SCC classifier can distinguish
            // downstream register chains from feedback, memory and latch state.
            for (uint32_t atom = 0; atom < model.atomCount; ++atom)
            {
                auto &flags = model.atomStateFlags.at(atom);
                for (const auto sinkIndex : phaseB.ascs[atom].sinks)
                {
                    const auto &sink = phaseB.sinks.at(sinkIndex);
                    if (sink.kind == SinkRef::Kind::OutputValue)
                    {
                        flags |= kRepcutStateOutput;
                        continue;
                    }
                    const auto kind = graph.opKind(sink.op);
                    if (kind == Kind::kRegisterWritePort)
                        flags |= kRepcutStateWriteRegister;
                    else if (kind == Kind::kLatchWritePort)
                        flags |= kRepcutStateWriteLatch;
                    else if (kind == Kind::kMemoryWritePort || kind == Kind::kMemoryFillPort)
                        flags |= kRepcutStateWriteMemory;
                    else if (isEffectOpKind(kind))
                        flags |= kRepcutStateEffect;
                    else
                        flags |= kRepcutStateUnsupported;
                }
            }
            model.pieces.reserve(phaseB.pieces.size());
            for (std::size_t pid = 0; pid < phaseB.pieces.size(); ++pid)
            {
                uint64_t work = 0, writes = 0;
                for (const auto node : phaseB.pieces[pid])
                {
                    const auto opId = phaseA.nodeToOp[node];
                    const auto kind = graph.opKind(opId);
                    const auto cost = recurring(kind) ?
                        estimateRepcutOperationCost(graph, opId, RepcutCostModel::kGrhsimV1).weight : 0;
                    if (cost > std::numeric_limits<uint64_t>::max() - work)
                        throw std::overflow_error("initial model recurring cost overflow");
                    work += cost;
                    writes += stateWrite(kind);
                }
                const bool empty = phaseB.pieces[pid].empty();
                model.pieces.push_back({empty ? std::vector<uint32_t>{} : phaseB.pieceToAscs[pid],
                    {empty ? 0 : pieceWeights[pid], work, phaseB.pieces[pid].size(), writes}});
            }
            const auto readers = [&](wolvrix::lib::grh::ValueId value) {
                std::vector<uint32_t> atoms;
                for (const auto &user : graph.valueUsers(value))
                {
                    const auto &owners = phaseB.nodeToAscs.at(phaseA.requireNode(user.operation));
                    atoms.insert(atoms.end(), owners.begin(), owners.end());
                }
                std::sort(atoms.begin(), atoms.end());
                atoms.erase(std::unique(atoms.begin(), atoms.end()), atoms.end());
                return atoms;
            };
            std::unordered_map<std::string, StorageInfo> registers, latches, memories;
            collectStorageInfos(graph, registers, latches, memories);
            const auto storage = [&](const auto &infos, bool memory) {
                for (const auto &[symbol, info] : infos)
                {
                    (void)symbol;
                    std::set<uint32_t> owners;
                    for (const auto write : info.writePorts)
                        for (const auto atom : phaseB.nodeToAscs.at(phaseA.requireNode(write))) owners.insert(atom);
                    if (owners.size() > 1) throw std::logic_error("initial model has split storage writers");
                    uint32_t inferred = kRepcutNoAtom;
                    if (owners.empty() && !memory)
                    {
                        RepcutInferredOwner owner;
                        for (const auto read : info.readPorts)
                        {
                            for (const auto value : graph.opResults(read))
                            {
                                for (const auto &user : graph.valueUsers(value))
                                    owner.userAtoms.push_back(phaseB.nodeToAscs.at(phaseA.requireNode(user.operation)));
                            }
                        }
                        inferred = static_cast<uint32_t>(model.inferredOwners.size());
                        model.inferredOwners.push_back(std::move(owner));
                    }
                    for (const auto read : info.readPorts)
                    {
                        for (const auto value : graph.opResults(read))
                        {
                            auto consumers = readers(value);
                            if (owners.empty() && memory)
                            {
                                if (!consumers.empty())
                                    throw std::invalid_argument("initial model cannot infer read-only memory ownership");
                                continue;
                            }
                            if (memory && !phaseB.cuttableMemReadOps.contains(read))
                                for (const auto atom : consumers)
                                    if (atom != *owners.begin())
                                        throw std::logic_error("initial model violates memory co-location");
                            model.values.push_back({value.index, owners.empty() ? kRepcutNoAtom : *owners.begin(),
                                static_cast<uint64_t>(graph.valueWidth(value)), std::move(consumers), inferred});
                        }
                    }
                }
            };
            storage(registers, false);
            storage(latches, false);
            storage(memories, true);
            for (const auto id : graph.operations())
            {
                if (!opProducesEffectResultFast(graph, id)) continue;
                const auto &owners = phaseB.nodeToAscs.at(phaseA.requireNode(id));
                if (owners.empty()) continue;
                if (owners.size() != 1) throw std::logic_error("initial model has split effect owners");
                for (const auto value : graph.opResults(id))
                    model.values.push_back({value.index, owners.front(),
                        static_cast<uint64_t>(graph.valueWidth(value)), readers(value)});
            }

            // Build the state-region graph at value/def-use granularity. The
            // ordinary model.values edges intentionally point to direct ASC
            // readers for communication accounting; using those edges for
            // feedback classification would merge unrelated results whenever
            // one operation is shared by several sink cones. For each complete
            // ASC, walk every sink operand backwards until the actual storage
            // read that feeds that sink. This keeps the ASC indivisible while
            // avoiding operation-level projection edges.
            std::unordered_map<std::string, uint32_t> stateOwners;
            const auto collectStateOwners = [&](const auto &infos) {
                for (const auto &[symbol, info] : infos)
                {
                    std::set<uint32_t> owners;
                    for (const auto write : info.writePorts)
                    {
                        const NodeId node = phaseA.findNode(write);
                        if (node == kInvalidNode) continue;
                        for (const auto owner : phaseB.nodeToAscs.at(node)) owners.insert(owner);
                    }
                    if (owners.size() > 1)
                        throw std::logic_error("exact state dependency has split storage writers");
                    stateOwners[symbol] = owners.empty() ? kRepcutNoAtom : *owners.begin();
                }
            };
            collectStateOwners(registers);
            collectStateOwners(latches);
            collectStateOwners(memories);

            std::unordered_map<wolvrix::lib::grh::OperationId, std::string,
                wolvrix::lib::grh::OperationIdHash> stateReadSymbols;
            const auto collectStateReads = [&](const auto &infos) {
                for (const auto &[symbol, info] : infos)
                    for (const auto read : info.readPorts) stateReadSymbols.emplace(read, symbol);
            };
            collectStateReads(registers);
            collectStateReads(latches);
            collectStateReads(memories);

            std::set<std::pair<uint32_t, uint32_t>> exactEdges;
            std::set<uint32_t> exactCoreSources;
            for (uint32_t sinkAtom = 0; sinkAtom < phaseB.ascs.size(); ++sinkAtom)
            {
                const uint8_t sinkFlags = model.atomStateFlags.at(sinkAtom);
                std::vector<wolvrix::lib::grh::ValueId> pending;
                for (const auto sinkIndex : phaseB.ascs[sinkAtom].sinks)
                {
                    const auto &sink = phaseB.sinks.at(sinkIndex);
                    if (sink.kind != SinkRef::Kind::Operation) continue;
                    const auto op = graph.getOperation(sink.op);
                    for (const auto value : op.operands())
                        if (value.valid()) pending.push_back(value);
                }
                std::unordered_set<wolvrix::lib::grh::ValueId,
                    wolvrix::lib::grh::ValueIdHash> seen;
                while (!pending.empty())
                {
                    const auto value = pending.back();
                    pending.pop_back();
                    if (!value.valid() || !seen.insert(value).second) continue;
                    const auto defining = graph.valueDef(value);
                    if (!defining.valid()) continue;
                    const auto defIt = stateReadSymbols.find(defining);
                    if (defIt != stateReadSymbols.end())
                    {
                        const auto ownerIt = stateOwners.find(defIt->second);
                        if (ownerIt != stateOwners.end() && ownerIt->second != kRepcutNoAtom)
                        {
                            exactEdges.emplace(ownerIt->second, sinkAtom);
                            if (sinkFlags & (kRepcutStateEffect | kRepcutStateUnsupported))
                                exactCoreSources.insert(ownerIt->second);
                        }
                        continue;
                    }
                    const auto defOp = graph.getOperation(defining);
                    for (const auto operand : defOp.operands())
                        if (operand.valid()) pending.push_back(operand);
                }
            }
            model.stateDependencies.reserve(exactEdges.size());
            for (const auto &[source, sink] : exactEdges)
                model.stateDependencies.push_back({source, sink});
            model.stateCoreSources.assign(exactCoreSources.begin(), exactCoreSources.end());
            model.hasExactStateDependencies = true;
            return model;
        }

    } // namespace

    RepcutPass::RepcutPass()
        : Pass("repcut", "repcut", "Partition a single graph via RepCut hypergraph partitioning"),
          options_({})
    {
    }

    RepcutPass::RepcutPass(RepcutOptions options)
        : Pass("repcut", "repcut", "Partition a single graph via RepCut hypergraph partitioning"),
          options_(std::move(options))
    {
    }

    PassResult RepcutPass::run()
    {
        PassResult result;
        const auto totalStart = std::chrono::steady_clock::now();
        const auto msSince = [&](const std::chrono::steady_clock::time_point &start) -> uint64_t {
            return static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start)
                    .count());
        };

        if (options_.path.empty())
        {
            error("repcut requires -path");
            result.failed = true;
            return result;
        }
        if (options_.partitionCount < 2)
        {
            error("repcut partition_count must be >= 2");
            result.failed = true;
            return result;
        }
        if (options_.partitionCount > kMaxPartitionCount)
        {
            error("repcut partition_count must be <= " + std::to_string(kMaxPartitionCount));
            result.failed = true;
            return result;
        }
        if (options_.imbalanceFactor < 0.0)
        {
            error("repcut imbalance_factor must be >= 0");
            result.failed = true;
            return result;
        }
        if (options_.communicationWeightScale == 0)
        {
            error("repcut communication_weight_scale must be >= 1");
            result.failed = true;
            return result;
        }
        if (repcutCostModelName(options_.costModel) == "unknown")
        {
            error("repcut has an unknown cost model");
            result.failed = true;
            return result;
        }
        const bool initialGrhsim = options_.initialAssignment == "grhsim-terminal-v1" ||
            options_.initialAssignment == "grhsim-terminal-state-v1";
        if (options_.initialAssignment != "solver" && !initialGrhsim)
        {
            error("repcut initial_assignment must be solver, grhsim-terminal-v1 or grhsim-terminal-state-v1");
            result.failed = true;
            return result;
        }
        if (initialGrhsim && (options_.costModel != RepcutCostModel::kGrhsimV1 ||
            options_.weightMode != RepcutWeightMode::kClosureAware ||
            normalizeBackendToken(options_.partitioner) == "assignment-replay"))
        {
            error("repcut GrhSIM initial assignment requires grhsim-v1, closure-aware and a solver backend");
            result.failed = true;
            return result;
        }
        if (!std::isfinite(options_.initialCoreImbalanceFactor) || options_.initialCoreImbalanceFactor < 0.0)
        {
            error("repcut initial_core_imbalance_factor must be finite and >= 0");
            result.failed = true;
            return result;
        }
        std::string resolveError;
        const std::optional<std::string> targetGraphName = resolveTargetGraphName(design(), options_.path, resolveError);
        if (!targetGraphName)
        {
            error(resolveError);
            result.failed = true;
            return result;
        }

        wolvrix::lib::grh::Graph *graph = design().findGraph(*targetGraphName);
        if (!graph)
        {
            error("repcut target graph not found: " + *targetGraphName);
            result.failed = true;
            return result;
        }

        const auto envCutRegisteredMemoryReads = []() -> bool {
            const char *v = std::getenv("WOLVRIX_REPCUT_CUT_REGISTERED_MEMORY_READS");
            return v != nullptr &&
                   (std::string_view(v) == "1" || std::string_view(v) == "true" ||
                    std::string_view(v) == "yes" || std::string_view(v) == "on");
        };
        const bool cutRegisteredMemoryReads =
            options_.cutRegisteredMemoryReads || envCutRegisteredMemoryReads();

        {
            std::ostringstream boot;
            boot << "repcut start: path=" << options_.path
                 << " graph=" << graph->symbol()
                 << " partition_count=" << options_.partitionCount
                 << " imbalance_factor=" << toFixedString(options_.imbalanceFactor, 6)
                 << " work_dir=" << (options_.workDir.empty() ? std::string(".") : options_.workDir)
                 << " partitioner=" << options_.partitioner
                 << " mtkahypar_preset=" << options_.mtKaHyParPreset
                 << " mtkahypar_threads=" << options_.mtKaHyParThreads
                 << " weight_mode=" << repcutWeightModeName(options_.weightMode)
                 << " cost_model=" << repcutCostModelName(options_.costModel)
                 << " communication_weight_scale=" << options_.communicationWeightScale
                 << " communication_receiver_weight_scale=" << options_.communicationReceiverWeightScale
                 << " communication_value_edge_weight_scale=" << options_.communicationValueEdgeWeightScale
                 << " mem_cone_union=true"
                 << " cut_registered_memory_reads=" << (cutRegisteredMemoryReads ? "true" : "false")
                 << " keep_intermediate=" << (options_.keepIntermediateFiles ? "true" : "false");
            logInfo(boot.str());
        }

        for (const auto opId : graph->operations())
        {
            const wolvrix::lib::grh::Operation op = graph->getOperation(opId);
            if (isHierOpKind(op.kind()))
            {
                error(*graph,
                      op,
                      "repcut guard: target graph must not contain hierarchical ops before partition kind=" +
                          std::string(wolvrix::lib::grh::toString(op.kind())));
                result.failed = true;
            }
        }
        if (result.failed)
        {
            return result;
        }

        const auto phaseAStart = std::chrono::steady_clock::now();
        const PhaseAData data = buildPhaseAData(*graph);

        std::unordered_set<wolvrix::lib::grh::ValueId, wolvrix::lib::grh::ValueIdHash> inoutInputValues;
        std::unordered_set<wolvrix::lib::grh::ValueId, wolvrix::lib::grh::ValueIdHash> inoutOutputValues;
        for (const auto &port : graph->inoutPorts())
        {
            inoutInputValues.insert(port.in);
            inoutOutputValues.insert(port.out);
            inoutOutputValues.insert(port.oe);
        }

        std::size_t sinkOpCount = 0;
        std::size_t sinkOutputValueCount = 0;
        std::size_t sourceValueCount = 0;
        std::size_t combOpCount = 0;

        for (const auto opId : graph->operations())
        {
            const wolvrix::lib::grh::Operation op = graph->getOperation(opId);
            if (isSinkOp(op))
            {
                ++sinkOpCount;
            }
            if (isCombOp(op))
            {
                ++combOpCount;
            }
        }
        for (const auto valueId : graph->values())
        {
            if (graph->valueIsOutput(valueId) || inoutOutputValues.find(valueId) != inoutOutputValues.end())
            {
                ++sinkOutputValueCount;
            }
            if (isSourceValue(*graph, valueId, inoutInputValues))
            {
                ++sourceValueCount;
            }
        }

        std::size_t edgeCount = 0;
        std::size_t maxInDegree = 0;
        std::size_t maxOutDegree = 0;
        for (NodeId node = 0; node < data.nodeToOp.size(); ++node)
        {
            edgeCount += data.inNeighbors[node].size();
            maxInDegree = std::max(maxInDegree, data.inNeighbors[node].size());
            maxOutDegree = std::max(maxOutDegree, data.outNeighbors[node].size());
        }

        std::ostringstream summary;
        summary << "repcut phase-a: graph=" << graph->symbol()
                << " nodes=" << data.nodeToOp.size()
                << " edges=" << edgeCount
                << " sink_ops=" << sinkOpCount
                << " sink_values=" << sinkOutputValueCount
                << " source_values=" << sourceValueCount
                << " comb_ops=" << combOpCount
                << " max_in_degree=" << maxInDegree
                << " max_out_degree=" << maxOutDegree;
            const uint64_t phaseAMs = msSince(phaseAStart);
            summary << " elapsed_ms=" << phaseAMs;
            logInfo(summary.str());

            const auto phaseBStart = std::chrono::steady_clock::now();
            logInfo("repcut phase-b: begin build_ascs");
            const auto buildAscsStart = std::chrono::steady_clock::now();
            PhaseBData phaseB = buildAscs(
                *graph,
                data,
                inoutInputValues,
                [&](const std::string &message) {
                    logInfo(message);
                },
                cutRegisteredMemoryReads);
            const uint64_t buildAscsMs = msSince(buildAscsStart);
            logInfo("repcut phase-b: build_ascs done elapsed_ms=" + std::to_string(buildAscsMs));

            const bool replayAssignment = normalizeBackendToken(options_.partitioner) == "assignment-replay";
            const bool fastReplayMaterialize = replayAssignment && options_.fastReplayMaterializeOnly;

            uint64_t buildPiecesMs = 0;
            if (!fastReplayMaterialize)
            {
                logInfo("repcut phase-b: begin build_pieces");
                const auto buildPiecesStart = std::chrono::steady_clock::now();
                buildPieces(
                    phaseB,
                    data,
                    [&](const std::string &message) {
                        logInfo(message);
                    });
                buildPiecesMs = msSince(buildPiecesStart);
                logInfo("repcut phase-b: build_pieces done elapsed_ms=" + std::to_string(buildPiecesMs));

                std::string phaseBError;
                if (!validatePhaseB(data, phaseB, phaseBError))
                {
                    error(phaseBError);
                    result.failed = true;
                    return result;
                }

                const auto phaseBGuardStart = std::chrono::steady_clock::now();
                std::string phaseBGuardError;
                if (!validateHyperNodeAndHyperSinkTypes(*graph, data, phaseB, inoutOutputValues, phaseBGuardError))
                {
                    error(phaseBGuardError);
                    result.failed = true;
                    return result;
                }
                logInfo("repcut phase-b guard: hypernode/hypersink node types validated elapsed_ms=" +
                        std::to_string(msSince(phaseBGuardStart)));
            }

        std::size_t opSinkCountInAsc = 0;
        std::size_t valueSinkCountInAsc = 0;
        std::size_t totalCombOpsInAsc = 0;
        std::size_t maxAscSinkCount = 0;
        std::size_t maxAscCombOpCount = 0;
        for (const auto &asc : phaseB.ascs)
        {
            maxAscSinkCount = std::max(maxAscSinkCount, asc.sinks.size());
            maxAscCombOpCount = std::max(maxAscCombOpCount, asc.combOps.size());
            totalCombOpsInAsc += asc.combOps.size();
            for (const size_t sinkIndex : asc.sinks)
            {
                if (phaseB.sinks[sinkIndex].kind == SinkRef::Kind::Operation)
                {
                    ++opSinkCountInAsc;
                }
                else
                {
                    ++valueSinkCountInAsc;
                }
            }
        }

        std::size_t nonAscPieceCount = 0;
        std::size_t maxPieceSize = 0;
        std::size_t emptyPieceCount = 0;
        for (PieceId pid = 0; pid < phaseB.pieces.size(); ++pid)
        {
            const auto &piece = phaseB.pieces[pid];
            if (piece.empty())
            {
                ++emptyPieceCount;
            }
            maxPieceSize = std::max(maxPieceSize, piece.size());
            if (pid >= phaseB.ascs.size())
            {
                ++nonAscPieceCount;
            }
        }

        std::ostringstream phaseBSummary;
        phaseBSummary << "repcut phase-b: graph=" << graph->symbol()
                      << " sinks=" << phaseB.sinks.size()
                      << " sink_ops=" << opSinkCountInAsc
                      << " sink_values=" << valueSinkCountInAsc
                      << " ascs=" << phaseB.ascs.size()
                      << " total_asc_comb_ops=" << totalCombOpsInAsc
                      << " max_asc_sinks=" << maxAscSinkCount
                      << " max_asc_comb_ops=" << maxAscCombOpCount
                      << " pieces=" << phaseB.pieces.size()
                      << " non_asc_pieces=" << nonAscPieceCount
                      << " empty_pieces=" << emptyPieceCount
                          << " max_piece_size=" << maxPieceSize;
                const uint64_t phaseBMs = msSince(phaseBStart);
                phaseBSummary << " build_ascs_ms=" << buildAscsMs
                          << " build_pieces_ms=" << buildPiecesMs
                          << " elapsed_ms=" << phaseBMs;
                logInfo(phaseBSummary.str());

        const auto phaseCStart = std::chrono::steady_clock::now();
        std::vector<uint32_t> nodeWeights;
        std::vector<uint32_t> pieceWeights;
        std::vector<uint32_t> edgeProxyWeights;
        std::vector<uint32_t> edgeHypergraphWeights;
        std::vector<uint64_t> receiverExposureWeights;
        std::vector<HyperGraph::HyperEdge> communicationValueEdges;
        std::size_t mtWeightClampCount = 0;
        HyperGraph hg;
        ClosureWeightModel closureModel;
        uint64_t nominalUniqueTargetWeight = 0;
        std::size_t overweightFullClosureAscCount = 0;
        uint64_t phaseCMs = 0;

        if (!fastReplayMaterialize)
        {
            const auto hyperBuildStart = std::chrono::steady_clock::now();
            hg = buildHyperGraph(
                *graph,
                data,
                phaseB,
                options_.weightMode,
                options_.costModel,
                options_.communicationWeightScale,
                options_.communicationValueEdgeWeightScale,
                nodeWeights,
                pieceWeights,
                edgeProxyWeights,
                edgeHypergraphWeights,
                receiverExposureWeights,
                communicationValueEdges,
                mtWeightClampCount);
            const uint64_t hyperBuildMs = msSince(hyperBuildStart);

            std::string closureModelError;
            if (!buildClosureWeightModel(phaseB, pieceWeights, closureModel, closureModelError))
            {
                error(closureModelError);
                result.failed = true;
                return result;
            }

            if (mtWeightClampCount > 0)
            {
                error("repcut phase-c: closure-aware weights exceed mt-kahypar int32 range; clamped_count=" +
                      std::to_string(mtWeightClampCount));
                result.failed = true;
                return result;
            }
            if (options_.weightMode == RepcutWeightMode::kClosureAware)
            {
                constexpr uint64_t kMaxMtKaHyParWeight =
                    static_cast<uint64_t>(std::numeric_limits<int32_t>::max());
                for (AscId aid = 0; aid < phaseB.ascs.size(); ++aid)
                {
                    const uint32_t expected = static_cast<uint32_t>(std::max<uint64_t>(
                        1u, std::min(closureModel.fairShareWeights[aid], kMaxMtKaHyParWeight)));
                    if (hg.nodeWeights[aid] != expected)
                    {
                        error("repcut phase-c: closure-aware fair-share HGR guard failed for asc=" +
                              std::to_string(aid));
                        result.failed = true;
                        return result;
                    }
                }
            }

            const auto phaseCGuardStart = std::chrono::steady_clock::now();
            std::string phaseCGuardError;
            if (!validateHyperEdgeContentGuard(
                    phaseB, hg, options_.weightMode, edgeHypergraphWeights, communicationValueEdges, phaseCGuardError))
            {
                error(phaseCGuardError);
                result.failed = true;
                return result;
            }
            logInfo("repcut phase-c guard: hyperedge content validated elapsed_ms=" +
                    std::to_string(msSince(phaseCGuardStart)));

            std::string phaseCError;
            if (!validateHyperGraph(phaseB, hg, phaseCError))
            {
                error(phaseCError);
                result.failed = true;
                return result;
            }

            std::size_t totalPieceWeight = 0;
            std::size_t maxPieceWeight = 0;
            for (const uint32_t pieceWeight : pieceWeights)
            {
                totalPieceWeight += pieceWeight;
                maxPieceWeight = std::max(maxPieceWeight, static_cast<std::size_t>(pieceWeight));
            }

            std::size_t totalNodeWeight = 0;
            std::size_t weightedNodeCount = 0;
            std::size_t maxNodeWeight = 0;
            for (const uint32_t nodeWeight : nodeWeights)
            {
                if (nodeWeight == std::numeric_limits<uint32_t>::max())
                {
                    continue;
                }
                totalNodeWeight += nodeWeight;
                weightedNodeCount += 1;
                maxNodeWeight = std::max(maxNodeWeight, static_cast<std::size_t>(nodeWeight));
            }

            std::size_t maxHyperNodeWeight = 0;
            std::size_t maxHyperEdgeWeight = 0;
            for (const uint32_t w : hg.nodeWeights)
            {
                maxHyperNodeWeight = std::max(maxHyperNodeWeight, static_cast<std::size_t>(w));
            }
            for (const auto &edge : hg.edges)
            {
                maxHyperEdgeWeight = std::max(maxHyperEdgeWeight, static_cast<std::size_t>(edge.weight));
            }
            nominalUniqueTargetWeight =
                (closureModel.referencedUniqueWeight + options_.partitionCount - 1) / options_.partitionCount;
            for (const uint64_t weight : closureModel.fullClosureWeights)
            {
                if (weight > nominalUniqueTargetWeight)
                {
                    ++overweightFullClosureAscCount;
                }
            }

            std::ostringstream phaseCSummary;
            phaseCSummary << "repcut phase-c: graph=" << graph->symbol()
                          << " weight_mode=" << repcutWeightModeName(options_.weightMode)
                          << " cost_model=" << repcutCostModelName(options_.costModel)
                          << " weighted_nodes=" << weightedNodeCount
                          << " total_node_weight=" << totalNodeWeight
                          << " max_node_weight=" << maxNodeWeight
                          << " total_piece_weight=" << totalPieceWeight
                          << " max_piece_weight=" << maxPieceWeight
                          << " hyper_nodes=" << hg.nodeWeights.size()
                          << " hyper_edges=" << hg.edges.size()
                          << " communication_value_edges=" << communicationValueEdges.size()
                          << " communication_value_edge_weight_scale=" << options_.communicationValueEdgeWeightScale
                          << " mt_weight_clamp_count=" << mtWeightClampCount
                          << " referenced_unique_weight=" << closureModel.referencedUniqueWeight
                          << " unreferenced_piece_weight=" << closureModel.unreferencedPieceWeight
                          << " fair_share_allocated_weight=" << closureModel.fairShareAllocatedWeight
                          << " fair_share_padding_weight=" << closureModel.fairSharePaddingWeight
                          << " nominal_unique_target_weight=" << nominalUniqueTargetWeight
                          << " overweight_full_closure_ascs=" << overweightFullClosureAscCount
                          << " max_full_closure_asc_id=" << closureModel.maxFullClosureAscId
                          << " max_full_closure_weight=" << closureModel.maxFullClosureWeight
                          << " max_hyper_node_weight=" << maxHyperNodeWeight
                          << " max_hyper_edge_weight=" << maxHyperEdgeWeight;
            phaseCMs = msSince(phaseCStart);
            phaseCSummary << " hyper_build_ms=" << hyperBuildMs
                          << " elapsed_ms=" << phaseCMs;
            logInfo(phaseCSummary.str());
        }
        else
        {
            logInfo("repcut phase-c: skipped for fastReplayMaterializeOnly");
        }

        if (phaseB.ascs.empty())
        {
            warning("repcut phase-d: hypergraph has no nodes, skipping partitioning");
            return result;
        }

        const auto phaseDStart = std::chrono::steady_clock::now();
        std::filesystem::path outputDir = options_.workDir.empty() ? std::filesystem::path(".")
                                        : std::filesystem::path(options_.workDir);
        const std::string graphBase = wolvrix::lib::grh::Graph::normalizeComponent(graph->symbol());
        const std::string stem = graphBase + "_repcut_k" + std::to_string(options_.partitionCount);
        const std::filesystem::path hmetisPath = outputDir / (stem + ".hgr");
        const std::filesystem::path partitionPath = std::filesystem::path(hmetisPath.string() + ".part" +
                                                                           std::to_string(options_.partitionCount));

        std::string ioError;
        if (!fastReplayMaterialize)
        {
            std::error_code fsError;
            std::filesystem::create_directories(outputDir, fsError);
            if (fsError)
            {
                error("repcut phase-d: cannot create output directory: " + outputDir.string());
                result.failed = true;
                return result;
            }
            const auto writeHgrStart = std::chrono::steady_clock::now();
            if (!writeHyperGraphToHmetis(hg, hmetisPath, ioError))
            {
                error("repcut phase-d: " + ioError);
                result.failed = true;
                return result;
            }
            const uint64_t writeHgrMs = msSince(writeHgrStart);
            result.artifacts.push_back(hmetisPath.string());

            std::error_code sizeEc;
            const uintmax_t hgrBytes = std::filesystem::file_size(hmetisPath, sizeEc);

            std::ostringstream dprep;
            dprep << "repcut phase-d prep: hgr_path=" << hmetisPath.string()
                  << " hgr_bytes=" << hgrBytes
                  << " write_hgr_ms=" << writeHgrMs;
            logInfo(dprep.str());
        }

        const auto *replay = replayAssignment ? getSessionValue<RepcutReplayAssignment>(
            options_.path + ".repcut.replay_assignment") : nullptr;
        if (replayAssignment && replay == nullptr)
        {
            error("repcut assignment-replay requires a typed replay assignment in the session");
            result.failed = true;
            return result;
        }
        const std::unique_ptr<PartitionBackend> partitionBackend = createPartitionBackend(options_, replay);
        if (!partitionBackend)
        {
            error("repcut phase-d: unsupported partitioner: " + options_.partitioner);
            result.failed = true;
            return result;
        }

        PartitionBackendRequest backendRequest;
        backendRequest.hmetisPath = hmetisPath;
        backendRequest.partitionPath = partitionPath;
        backendRequest.partitionCount = options_.partitionCount;
        backendRequest.imbalanceFactor = options_.imbalanceFactor;
        backendRequest.ascCount = phaseB.ascs.size();
        backendRequest.preset = options_.mtKaHyParPreset;
        backendRequest.threadCount = options_.mtKaHyParThreads;

        PartitionBackendResponse backendResponse;
        const bool backendOk = partitionBackend->run(backendRequest, backendResponse);
        for (const auto &backendLog : backendResponse.backendLogs)
        {
            logInfo("repcut phase-d " + std::string(partitionBackend->name()) + " call: " + backendLog);
        }
        if (!backendOk)
        {
            std::ostringstream diag;
            diag << "repcut phase-d: " << partitionBackend->name() << " backend failed";
            if (!backendResponse.errorMessage.empty())
            {
                diag << ": " << backendResponse.errorMessage;
            }
            diag << "; graph=" << graph->symbol()
                 << "; hyper_nodes=" << hg.nodeWeights.size()
                 << "; hyper_edges=" << hg.edges.size()
                 << "; hmetis=" << hmetisPath.string();
            if (!backendResponse.partitionPath.empty())
            {
                diag << "; partition_file=" << backendResponse.partitionPath.string();
            }
            if (hg.edges.empty())
            {
                diag << "; hint=hypergraph has zero hyper-edges (degenerate partitioning input)";
            }
            error(diag.str());
            result.failed = true;
            return result;
        }

        const uint64_t partitionRunMs = backendResponse.solverRunMs;
        const uint64_t parsePartMs = backendResponse.parsePartitionMs;
        const std::filesystem::path &partitionOutPath = backendResponse.partitionPath;
        const std::vector<uint32_t> &rawAscPartition = backendResponse.partition;
        std::vector<uint32_t> ascPartition = rawAscPartition;
        const bool partitionComplete = backendResponse.partitionComplete;
        const std::string &partitionWarning = backendResponse.partitionWarning;

        logInfo("repcut phase-d " + std::string(partitionBackend->name()) + ": run_ms=" +
                std::to_string(partitionRunMs));

        if (!partitionOutPath.empty())
        {
            result.artifacts.push_back(partitionOutPath.string());
        }

        if (!partitionComplete && !partitionWarning.empty())
        {
            warning("repcut phase-d: " + partitionWarning);
        }

        ClosureRefineStats closureRefineStats;
        std::string refineError;
        if (options_.weightMode == RepcutWeightMode::kClosureAware && !replayAssignment)
        {
            if (!refineClosureAssignment(
                    phaseB,
                    pieceWeights,
                    edgeProxyWeights,
                    closureModel,
                    options_.partitionCount,
                    ascPartition,
                    receiverExposureWeights,
                    options_.communicationReceiverWeightScale,
                    closureRefineStats,
                    refineError))
            {
                error(refineError);
                result.failed = true;
                return result;
            }
        }
        else if (fastReplayMaterialize)
        {
            closureRefineStats.enabled = false;
            closureRefineStats.skipReason = "fast_replay_materialize_only";
            closureRefineStats.before.partitionLoads.assign(options_.partitionCount, 0u);
            closureRefineStats.before.receiverExposureLoads.assign(options_.partitionCount, 0u);
            closureRefineStats.after = closureRefineStats.before;
        }
        else
        {
            closureRefineStats.enabled = false;
            closureRefineStats.skipReason = replayAssignment ? "assignment_replay" : "weight_mode_baseline";
            if (!evaluateClosureAssignment(
                    phaseB,
                    pieceWeights,
                    edgeProxyWeights,
                    ascPartition,
                    options_.partitionCount,
                    receiverExposureWeights,
                    options_.communicationReceiverWeightScale,
                    closureRefineStats.before,
                    refineError))
            {
                error(refineError);
                result.failed = true;
                return result;
            }
            closureRefineStats.after = closureRefineStats.before;
        }
        auto validateClosureMetricIdentity = [&](const ClosureAssignmentMetrics &metrics,
                                                 std::string_view label) -> bool {
            if (metrics.computeKm1 > std::numeric_limits<uint64_t>::max() -
                                         closureModel.referencedUniqueWeight ||
                metrics.loadSum != closureModel.referencedUniqueWeight + metrics.computeKm1)
            {
                error("repcut phase-d: exact closure load identity failed for " + std::string(label));
                return false;
            }
            return true;
        };
        if (!fastReplayMaterialize &&
            (!validateClosureMetricIdentity(closureRefineStats.before, "before") ||
             !validateClosureMetricIdentity(closureRefineStats.after, "after")))
        {
            result.failed = true;
            return result;
        }

        RepcutInitialAssignment initialResult;
        initialResult.reason = "disabled";
        ClosureAssignmentMetrics finalClosureMetrics = closureRefineStats.after;
        std::size_t initialDeferredCount = 0;
        uint64_t initialCoreRunMs = 0;
        std::string initialReferencePath;
        std::vector<std::filesystem::path> initialIntermediatePaths;
        if (initialGrhsim)
        {
            initialResult.reason = "partition_count_above_64";
            if (options_.partitionCount <= 64)
            {
                try
                {
                    RepcutAssignmentEvaluator evaluator(buildGrhsimInitialModel(*graph, data, phaseB, pieceWeights));
                    const auto core = prepareGrhsimInitialCore(evaluator.model(),
                        options_.initialAssignment == "grhsim-terminal-state-v1");
                    initialDeferredCount = core.terminalOrder.size();
                    logInfo("repcut initial-assignment: state_terminal_work_sum=" +
                        std::to_string(core.stateTerminalWorkSum) +
                        " state_terminal_work_max=" + std::to_string(core.stateTerminalWorkMax));
                    if (!core.stateRegions.component.empty())
                    {
                        const auto &regions = core.stateRegions;
                        logInfo("repcut state-regions: components=" + std::to_string(regions.componentSizes.size()) +
                            " dependency_edges=" + std::to_string(regions.dependencyEdges) +
                            " cyclic_components=" + std::to_string(std::count(regions.cyclicComponents.begin(),
                                regions.cyclicComponents.end(), true)) +
                            " reaches_core=" + std::to_string(std::count(regions.reachesCore.begin(), regions.reachesCore.end(), true)) +
                            " terminal_state_atoms=" + std::to_string(std::count(regions.terminalState.begin(),
                                regions.terminalState.end(), true)));
                        if (options_.keepIntermediateFiles)
                        {
                            const auto ledgerPath = std::filesystem::path(hmetisPath.string() + ".state-regions.csv");
                            std::ostringstream ledger;
                            ledger << "asc,component,component_size,cyclic,reaches_core,sink_flags,terminal_state,deferred\n";
                            for (uint32_t atom = 0; atom < evaluator.model().atomCount; ++atom)
                            {
                                const auto component = regions.component[atom];
                                ledger << atom << ',' << component << ',' << regions.componentSizes[component] << ','
                                       << regions.cyclicComponents[component] << ',' << regions.reachesCore[atom] << ','
                                       << static_cast<unsigned>(evaluator.model().atomStateFlags[atom]) << ','
                                       << regions.terminalState[atom] << ',' << (core.atomToCore[atom] == kRepcutNoAtom) << '\n';
                            }
                            if (!writeTextFile(ledgerPath, ledger.str(), ioError)) throw std::runtime_error(ioError);
                            result.artifacts.push_back(ledgerPath.string());
                        }
                    }
                    initialResult.reason = "no_terminal_readers";
                    if (!core.terminalOrder.empty())
                    {
                        initialResult.reason = "insufficient_core_atoms";
                        if (core.coreToAtom.size() >= options_.partitionCount)
                        {
                            const auto reference = evaluator.evaluate(ascPartition, options_.partitionCount);
                            const auto budget = repcutInitialBudgetFromReference(reference);
                            const auto referencePath = std::filesystem::path(hmetisPath.string() + ".reference.part" +
                                std::to_string(options_.partitionCount));
                            std::ostringstream referenceContent;
                            for (const auto part : ascPartition) referenceContent << part << '\n';
                            if (!writeTextFile(referencePath, referenceContent.str(), ioError))
                                throw std::runtime_error(ioError);
                            result.artifacts.push_back(referencePath.string());
                            initialReferencePath = referencePath.string();
                            initialIntermediatePaths.push_back(referencePath);
                            HyperGraph coreGraph;
                            coreGraph.nodeWeights = core.nodeWeights;
                            for (const auto &edge : hg.edges)
                            {
                                auto projected = edge;
                                projected.nodes.clear();
                                for (const auto atom : edge.nodes)
                                    if (core.atomToCore[atom] != kRepcutNoAtom)
                                        projected.nodes.push_back(core.atomToCore[atom]);
                                if (projected.nodes.size() > 1) coreGraph.edges.push_back(std::move(projected));
                            }
                            auto coreRequest = backendRequest;
                            coreRequest.hmetisPath = std::filesystem::path(hmetisPath.string() + ".initial-core.hgr");
                            coreRequest.partitionPath = std::filesystem::path(coreRequest.hmetisPath.string() + ".part" +
                                std::to_string(options_.partitionCount));
                            coreRequest.ascCount = core.coreToAtom.size();
                            coreRequest.imbalanceFactor = options_.initialCoreImbalanceFactor;
                            if (!writeHyperGraphToHmetis(coreGraph, coreRequest.hmetisPath, ioError))
                                throw std::runtime_error(ioError);
                            result.artifacts.push_back(coreRequest.hmetisPath.string());
                            initialIntermediatePaths.push_back(coreRequest.hmetisPath);
                            PartitionBackendResponse coreResponse;
                            if (!partitionBackend->run(coreRequest, coreResponse))
                                throw std::runtime_error("initial core solver: " + coreResponse.errorMessage);
                            initialCoreRunMs = coreResponse.solverRunMs;
                            result.artifacts.push_back(coreRequest.partitionPath.string());
                            initialIntermediatePaths.push_back(coreRequest.partitionPath);
                            std::vector<uint32_t> partial(phaseB.ascs.size(), kRepcutNoAtom);
                            for (std::size_t i = 0; i < core.coreToAtom.size(); ++i)
                                partial[core.coreToAtom[i]] = coreResponse.partition.at(i);
                            auto candidate = completeGrhsimInitialAssignment(evaluator, core, std::move(partial),
                                options_.partitionCount, budget);
                            if (candidate.accepted)
                            {
                                ClosureAssignmentMetrics metrics;
                                if (!evaluateClosureAssignment(phaseB, pieceWeights, edgeProxyWeights,
                                        candidate.atomPartitions, options_.partitionCount, receiverExposureWeights,
                                        options_.communicationReceiverWeightScale, metrics, refineError))
                                    throw std::runtime_error(refineError);
                                if (metrics.computeKm1 > std::numeric_limits<uint64_t>::max() -
                                        closureModel.referencedUniqueWeight ||
                                    metrics.loadSum != closureModel.referencedUniqueWeight + metrics.computeKm1)
                                    throw std::logic_error("initial assignment closure identity failed");
                                ascPartition = candidate.atomPartitions;
                                finalClosureMetrics = std::move(metrics);
                            }
                            initialResult = std::move(candidate);
                        }
                    }
                }
                catch (const std::exception &exception)
                {
                    initialResult.reason = std::string("fallback: ") + exception.what();
                    warning("repcut initial assignment retained solver reference: " + std::string(exception.what()));
                }
            }
            logInfo("repcut initial-assignment: strategy=" + options_.initialAssignment +
                " applied=" + (initialResult.accepted ? std::string("true") : std::string("false")) +
                " deferred_atoms=" + std::to_string(initialDeferredCount) +
                " attempts=" + std::to_string(initialResult.attempts) +
                " receiver_cap=" + std::to_string(initialResult.receiverCap) +
                " core_solver_ms=" + std::to_string(initialCoreRunMs) +
                " reason=" + initialResult.reason);
        }

        const std::string rawPartitionPath = partitionOutPath.string();
        std::string effectivePartitionPath = rawPartitionPath;
        if (!fastReplayMaterialize && options_.weightMode == RepcutWeightMode::kClosureAware)
        {
            const std::filesystem::path refinedPath =
                std::filesystem::path(hmetisPath.string() + ".closure-aware.part" +
                                      std::to_string(options_.partitionCount));
            std::ostringstream refinedContent;
            for (const uint32_t part : ascPartition)
            {
                refinedContent << part << "\n";
            }
            if (!writeTextFile(refinedPath, refinedContent.str(), ioError))
            {
                error("repcut phase-d: " + ioError);
                result.failed = true;
                return result;
            }
            effectivePartitionPath = refinedPath.string();
            result.artifacts.push_back(effectivePartitionPath);
        }

        logInfo("repcut phase-d closure-refine: enabled=" +
                std::string(closureRefineStats.enabled ? "true" : "false") +
                " assignment_scope=" + (initialResult.accepted ? std::string("solver_reference") : std::string("final")) +
                " applied=" + std::string(closureRefineStats.applied ? "true" : "false") +
                " rounds=" + std::to_string(closureRefineStats.roundCount) +
                " moves=" + std::to_string(closureRefineStats.moveCount) +
                " before_max=" + std::to_string(closureRefineStats.before.loadMax) +
                " after_max=" + std::to_string(closureRefineStats.after.loadMax) +
                " before_sum=" + std::to_string(closureRefineStats.before.loadSum) +
                " after_sum=" + std::to_string(closureRefineStats.after.loadSum) +
                " before_receiver_max=" + std::to_string(closureRefineStats.before.receiverExposureMax) +
                " after_receiver_max=" + std::to_string(closureRefineStats.after.receiverExposureMax) +
                " skip_reason=" +
                (closureRefineStats.skipReason.empty() ? std::string("<none>") : closureRefineStats.skipReason));

        uint32_t maxPartId = 0;
        std::unordered_map<uint32_t, size_t> partSizes;
        for (const uint32_t part : ascPartition)
        {
            maxPartId = std::max(maxPartId, part);
            partSizes[part] += 1;
        }

        std::ostringstream phaseDSummary;
        phaseDSummary << "repcut phase-d: graph=" << graph->symbol()
                      << " backend=" << partitionBackend->name()
                      << " hmetis=" << hmetisPath.string()
                      << " partition_file=" << (partitionOutPath.empty() ? "<none>" : partitionOutPath.string())
                      << " effective_partition_file=" <<
                             (effectivePartitionPath.empty() ? "<none>" : effectivePartitionPath)
                      << " asc_count=" << ascPartition.size()
                      << " part_count_observed=" << (partSizes.empty() ? 0 : (maxPartId + 1))
                      << " partition_complete=" << (partitionComplete ? "true" : "false");
        const uint64_t phaseDMs = msSince(phaseDStart);
        phaseDSummary << " parse_partition_ms=" << parsePartMs
                      << " partition_run_ms=" << partitionRunMs
                      << " elapsed_ms=" << phaseDMs;
        logInfo(phaseDSummary.str());

        const auto phaseEStart = std::chrono::steady_clock::now();
        const auto phaseEMapStart = std::chrono::steady_clock::now();
        std::unordered_map<wolvrix::lib::grh::OperationId, uint32_t, wolvrix::lib::grh::OperationIdHash> opPartition;
        std::unordered_map<wolvrix::lib::grh::OperationId, PartitionSet, wolvrix::lib::grh::OperationIdHash>
            opPartitionSet;
        opPartition.reserve(data.nodeToOp.size());
        opPartitionSet.reserve(data.nodeToOp.size());

        auto assignOpPartition = [&](wolvrix::lib::grh::OperationId opId, uint32_t partId) {
            if (!opId.valid())
            {
                return;
            }
            opPartition.emplace(opId, partId);
            opPartitionSet[opId].add(partId);
        };

        for (AscId aid = 0; aid < phaseB.ascs.size(); ++aid)
        {
            uint32_t partId = 0;
            if (aid < ascPartition.size())
            {
                partId = ascPartition[aid];
            }

            for (const size_t sinkIndex : phaseB.ascs[aid].sinks)
            {
                const SinkRef &sink = phaseB.sinks[sinkIndex];
                if (sink.kind == SinkRef::Kind::Operation && sink.op.valid())
                {
                    assignOpPartition(sink.op, partId);
                }
            }
            for (const NodeId node : phaseB.ascs[aid].combOps)
            {
                if (node < data.nodeToOp.size())
                {
                    assignOpPartition(data.nodeToOp[node], partId);
                }
            }
        }

        std::unordered_map<std::string, uint32_t> regPartition;
        std::unordered_map<std::string, uint32_t> latchPartition;
        std::unordered_map<std::string, uint32_t> memPartition;
        for (AscId aid = 0; aid < phaseB.ascs.size(); ++aid)
        {
            const uint32_t partId = (aid < ascPartition.size()) ? ascPartition[aid] : 0u;
            for (const size_t sinkIndex : phaseB.ascs[aid].sinks)
            {
                const SinkRef &sink = phaseB.sinks[sinkIndex];
                if (sink.kind != SinkRef::Kind::Operation)
                {
                    continue;
                }
                const wolvrix::lib::grh::Operation op = graph->getOperation(sink.op);
                if (auto sym = getAttrString(op, "regSymbol"))
                {
                    regPartition[*sym] = partId;
                }
                else if (auto sym = getAttrString(op, "latchSymbol"))
                {
                    latchPartition[*sym] = partId;
                }
                else if (auto sym = getAttrString(op, "memSymbol"))
                {
                    memPartition[*sym] = partId;
                }
            }
        }

        std::unordered_map<std::string, StorageInfo> regInfos;
        std::unordered_map<std::string, StorageInfo> latchInfos;
        std::unordered_map<std::string, StorageInfo> memInfos;
        collectStorageInfos(*graph, regInfos, latchInfos, memInfos);

        const std::size_t inferredRegPartitionCount =
            inferMissingStoragePartitions(*graph, regInfos, regPartition, opPartitionSet);
        const std::size_t inferredLatchPartitionCount =
            inferMissingStoragePartitions(*graph, latchInfos, latchPartition, opPartitionSet);
        if (inferredRegPartitionCount > 0 || inferredLatchPartitionCount > 0)
        {
            logInfo("repcut phase-e: inferred storage partitions from read users regs=" +
                    std::to_string(inferredRegPartitionCount) +
                    " latches=" + std::to_string(inferredLatchPartitionCount));
        }

        assignStorageOpsToPartition(regInfos, regPartition, opPartition, opPartitionSet);
        assignStorageOpsToPartition(latchInfos, latchPartition, opPartition, opPartitionSet);
        assignStorageOpsToPartition(memInfos, memPartition, opPartition, opPartitionSet);

        std::unordered_set<std::string> negedgeRegSymbols;
        for (const auto &[regSym, rInfo] : regInfos)
        {
            for (const auto wOpId : rInfo.writePorts)
            {
                const wolvrix::lib::grh::Operation wOp = graph->getOperation(wOpId);
                if (const auto edges = getAttrStrings(wOp, "eventEdge"))
                {
                    for (const auto &e : *edges)
                    {
                        if (e.find("negedge") != std::string::npos)
                        {
                            negedgeRegSymbols.insert(regSym);
                            break;
                        }
                    }
                }
            }
        }
        std::unordered_set<std::string> negedgeMemSymbols;
        for (const auto &[memSym, mInfo] : memInfos)
        {
            for (const auto wOpId : mInfo.writePorts)
            {
                const wolvrix::lib::grh::Operation wOp = graph->getOperation(wOpId);
                if (const auto edges = getAttrStrings(wOp, "eventEdge"))
                {
                    for (const auto &e : *edges)
                    {
                        if (e.find("negedge") != std::string::npos)
                        {
                            negedgeMemSymbols.insert(memSym);
                            break;
                        }
                    }
                }
            }
        }

        const auto envReplicateClockGate = []() -> bool {
            const char *v = std::getenv("WOLVRIX_REPCUT_REPLICATE_CLOCK_GATE");
            return v != nullptr &&
                   (std::string_view(v) == "1" || std::string_view(v) == "true" ||
                    std::string_view(v) == "yes" || std::string_view(v) == "on");
        };
        const bool replicateClockGateLatches = options_.replicateClockGateLatches || envReplicateClockGate();
        if (replicateClockGateLatches && !latchInfos.empty())
        {
            std::unordered_set<wolvrix::lib::grh::ValueId, wolvrix::lib::grh::ValueIdHash> topInputVals =
                inoutInputValues;
            for (const auto &port : graph->inputPorts())
            {
                topInputVals.insert(port.value);
            }
            std::unordered_set<wolvrix::lib::grh::ValueId, wolvrix::lib::grh::ValueIdHash> topOutputVals;
            for (const auto &port : graph->outputPorts())
            {
                topOutputVals.insert(port.value);
            }
            for (const auto &port : graph->inoutPorts())
            {
                topOutputVals.insert(port.out);
                topOutputVals.insert(port.oe);
            }

            std::unordered_set<std::string> candLatches;
            for (const auto &[latchSym, lInfo] : latchInfos)
            {
                if (!lInfo.declOp.valid() ||
                    graph->opKind(lInfo.declOp) != wolvrix::lib::grh::OperationKind::kLatch)
                {
                    continue;
                }
                const wolvrix::lib::grh::Operation declOp = graph->getOperation(lInfo.declOp);
                if (getAttr<int64_t>(declOp, "width").value_or(0) != 1 ||
                    lInfo.writePorts.size() != 1 || lInfo.readPorts.empty())
                {
                    continue;
                }
                if (opHasEvents(graph->getOperation(lInfo.writePorts[0])))
                {
                    continue;
                }
                bool feedsTopOutput = false;
                for (const auto rOpId : lInfo.readPorts)
                {
                    const auto rOp = graph->getOperation(rOpId);
                    for (const auto rVal : rOp.results())
                    {
                        if (topOutputVals.contains(rVal))
                        {
                            feedsTopOutput = true;
                            break;
                        }
                    }
                    if (feedsTopOutput) break;
                }
                if (!feedsTopOutput)
                {
                    candLatches.insert(latchSym);
                }
            }

            std::unordered_map<std::string, std::vector<wolvrix::lib::grh::OperationId>> latchCombOpsBySym;
            std::unordered_map<std::string, std::unordered_set<std::string>> latchDepsBySym;
            for (auto it = candLatches.begin(); it != candLatches.end();)
            {
                const std::string &latchSym = *it;
                const StorageInfo &lInfo = latchInfos.at(latchSym);
                const wolvrix::lib::grh::Operation wOp = graph->getOperation(lInfo.writePorts[0]);
                std::vector<wolvrix::lib::grh::ValueId> worklist(wOp.operands().begin(), wOp.operands().end());
                std::unordered_set<wolvrix::lib::grh::ValueId, wolvrix::lib::grh::ValueIdHash> visitedVals;
                std::unordered_set<wolvrix::lib::grh::OperationId, wolvrix::lib::grh::OperationIdHash> seenOps;
                std::vector<wolvrix::lib::grh::OperationId> coneOps;
                std::unordered_set<std::string> depLatches;
                bool ok = true;
                while (!worklist.empty())
                {
                    const auto v = worklist.back();
                    worklist.pop_back();
                    if (!v.valid() || !visitedVals.insert(v).second || topInputVals.contains(v))
                    {
                        continue;
                    }
                    const auto defOpId = graph->valueDef(v);
                    if (!defOpId.valid())
                    {
                        ok = false;
                        break;
                    }
                    const auto defOp = graph->getOperation(defOpId);
                    const auto defKind = defOp.kind();
                    if (defKind == wolvrix::lib::grh::OperationKind::kConstant)
                    {
                        continue;
                    }
                    if (defKind == wolvrix::lib::grh::OperationKind::kRegisterReadPort)
                    {
                        const auto rSym = getAttrString(defOp, "regSymbol");
                        if (!rSym || negedgeRegSymbols.contains(*rSym) || !regPartition.contains(*rSym))
                        {
                            ok = false;
                            break;
                        }
                        continue;
                    }
                    if (defKind == wolvrix::lib::grh::OperationKind::kLatchReadPort)
                    {
                        const auto dSym = getAttrString(defOp, "latchSymbol");
                        if (!dSym || *dSym == latchSym || !candLatches.contains(*dSym))
                        {
                            ok = false;
                            break;
                        }
                        depLatches.insert(*dSym);
                        if (seenOps.insert(defOpId).second)
                        {
                            coneOps.push_back(defOpId);
                        }
                        continue;
                    }
                    const bool pureComb =
                        !opHasEvents(defOp) && !opProducesEffectResult(defOp) &&
                        defKind != wolvrix::lib::grh::OperationKind::kMemoryReadPort &&
                        (isCombOp(defOp) ||
                         defKind == wolvrix::lib::grh::OperationKind::kCountOnes ||
                         defKind == wolvrix::lib::grh::OperationKind::kCountTrailingZeros ||
                         defKind == wolvrix::lib::grh::OperationKind::kGrayDecode ||
                         defKind == wolvrix::lib::grh::OperationKind::kDecodeTable);
                    if (!pureComb)
                    {
                        ok = false;
                        break;
                    }
                    if (seenOps.insert(defOpId).second)
                    {
                        coneOps.push_back(defOpId);
                    }
                    for (const auto opnd : defOp.operands())
                    {
                        worklist.push_back(opnd);
                    }
                }
                if (!ok)
                {
                    it = candLatches.erase(it);
                }
                else
                {
                    latchCombOpsBySym.emplace(latchSym, std::move(coneOps));
                    latchDepsBySym.emplace(latchSym, std::move(depLatches));
                    ++it;
                }
            }

            // Finalize acyclic eligible 1-bit latches via iterative dependency resolution.
            std::unordered_set<std::string> resolvedLatches;
            for (bool progress = true; progress;)
            {
                progress = false;
                for (const auto &latchSym : candLatches)
                {
                    if (resolvedLatches.contains(latchSym))
                    {
                        continue;
                    }
                    const auto &deps = latchDepsBySym.at(latchSym);
                    if (std::all_of(deps.begin(), deps.end(), [&](const std::string &d) {
                            return resolvedLatches.contains(d);
                        }))
                    {
                        resolvedLatches.insert(latchSym);
                        progress = true;
                    }
                }
            }

            if (!resolvedLatches.empty())
            {
                std::vector<std::string> sortedLatches(resolvedLatches.begin(), resolvedLatches.end());
                std::sort(sortedLatches.begin(), sortedLatches.end());
                std::unordered_set<std::string> replicatedSyms;
                std::size_t replicatedClones = 0;
                for (bool grew = true; grew;)
                {
                    grew = false;
                    for (const auto &latchSym : sortedLatches)
                    {
                        const StorageInfo &lInfo = latchInfos.at(latchSym);
                        const auto &coneOps = latchCombOpsBySym.at(latchSym);
                        PartitionSet consumerParts;
                        for (const auto rOpId : lInfo.readPorts)
                        {
                            const auto rOp = graph->getOperation(rOpId);
                            for (const auto rVal : rOp.results())
                            {
                                if (!rVal.valid()) continue;
                                const auto rValObj = graph->getValue(rVal);
                                for (const auto &user : rValObj.users())
                                {
                                    if (user.operation == rOpId) continue;
                                    const auto uIt = opPartitionSet.find(user.operation);
                                    if (uIt == opPartitionSet.end()) continue;
                                    uIt->second.forEach([&](uint32_t usePart) {
                                        consumerParts.add(usePart);
                                        if (!opPartitionSet[rOpId].contains(usePart))
                                        {
                                            assignOpPartition(rOpId, usePart);
                                            grew = true;
                                        }
                                    });
                                }
                            }
                        }
                        consumerParts.forEach([&](uint32_t usePart) {
                            if (!opPartitionSet[lInfo.declOp].contains(usePart))
                            {
                                assignOpPartition(lInfo.declOp, usePart);
                                replicatedSyms.insert(latchSym);
                                ++replicatedClones;
                                grew = true;
                            }
                            for (const auto wOpId : lInfo.writePorts)
                            {
                                if (!opPartitionSet[wOpId].contains(usePart))
                                {
                                    assignOpPartition(wOpId, usePart);
                                    grew = true;
                                }
                            }
                            for (const auto cOpId : coneOps)
                            {
                                if (!opPartitionSet[cOpId].contains(usePart))
                                {
                                    assignOpPartition(cOpId, usePart);
                                    grew = true;
                                }
                            }
                        });
                    }
                }
                const std::string cgRepMsg =
                    "repcut phase-e: clock_gate_latch_replication eligible=" +
                    std::to_string(sortedLatches.size()) +
                    " replicated_symbols=" + std::to_string(replicatedSyms.size()) +
                    " consumer_clones=" + std::to_string(replicatedClones);
                logInfo(cgRepMsg);
                info(cgRepMsg);
            }
        }
        const uint64_t phaseEMapMs = msSince(phaseEMapStart);

        std::unordered_map<wolvrix::lib::grh::ValueId, uint32_t, wolvrix::lib::grh::ValueIdHash> valueDefPartition;
        std::unordered_map<wolvrix::lib::grh::ValueId, PartitionSet, wolvrix::lib::grh::ValueIdHash> valueDefPartSet;
        valueDefPartition.reserve(graph->values().size());
        valueDefPartSet.reserve(graph->values().size());
        for (const auto &[opId, pid] : opPartition)
        {
            const wolvrix::lib::grh::Operation op = graph->getOperation(opId);
            for (const auto resultValue : op.results())
            {
                valueDefPartition.emplace(resultValue, pid);
            }
        }
        for (const auto &[opId, partSet] : opPartitionSet)
        {
            const wolvrix::lib::grh::Operation op = graph->getOperation(opId);
            for (const auto resultValue : op.results())
            {
                valueDefPartSet[resultValue].merge(partSet);
                if (valueDefPartition.find(resultValue) == valueDefPartition.end() && !partSet.empty())
                {
                    const std::optional<uint32_t> firstPart = partSet.first();
                    if (firstPart)
                    {
                        valueDefPartition.emplace(resultValue, *firstPart);
                    }
                }
            }
        }

        std::vector<CrossPartitionValue> crossValues;
        bool hasForbiddenCross = false;
        std::size_t forbiddenMemoryReadCrossCount = 0;
        std::size_t forbiddenCrossCount = 0;
        std::unordered_map<wolvrix::lib::grh::OperationKind, std::size_t> forbiddenCrossByDefKind;
        std::vector<ForbiddenCrossSample> forbiddenCrossSamples;
        forbiddenCrossSamples.reserve(kForbiddenCrossDiagLimit);
        const auto phaseECrossStart = std::chrono::steady_clock::now();

        for (const auto &[value, defPartSet] : valueDefPartSet)
        {
            uint32_t defPart = 0;
            auto itDefPart = valueDefPartition.find(value);
            if (itDefPart != valueDefPartition.end())
            {
                defPart = itDefPart->second;
            }
            else if (const std::optional<uint32_t> firstPart = defPartSet.first(); firstPart)
            {
                defPart = *firstPart;
            }

            const wolvrix::lib::grh::Value val = graph->getValue(value);
            const wolvrix::lib::grh::OperationId defOpId = val.definingOp();
            wolvrix::lib::grh::OperationKind defKind = wolvrix::lib::grh::OperationKind::kConstant;
            bool defKindKnown = false;
            bool defIsResultProducingEffect = false;
            if (defOpId.valid())
            {
                const wolvrix::lib::grh::Operation defOp = graph->getOperation(defOpId);
                defKind = defOp.kind();
                defIsResultProducingEffect = opProducesEffectResult(defOp);
                defKindKnown = true;
            }

            for (const auto &user : val.users())
            {
                auto itUserSet = opPartitionSet.find(user.operation);
                if (itUserSet == opPartitionSet.end() || itUserSet->second.empty())
                {
                    continue;
                }
                const PartitionSet &useSet = itUserSet->second;
                useSet.forEach([&](uint32_t usePart) {
                    if (defPartSet.contains(usePart))
                    {
                        return;
                    }

                    bool allowCross = false;
                    bool requiresPort = false;
                    if (defKindKnown)
                    {
                        if (defKind == wolvrix::lib::grh::OperationKind::kRegisterReadPort ||
                            defKind == wolvrix::lib::grh::OperationKind::kLatchReadPort)
                        {
                            allowCross = true;
                            requiresPort = true;
                        }
                        else if (defKind == wolvrix::lib::grh::OperationKind::kMemoryReadPort)
                        {
                            if (phaseB.cuttableMemReadOps.contains(defOpId))
                            {
                                allowCross = true;
                                requiresPort = true;
                            }
                            else
                            {
                                allowCross = false;
                            }
                        }
                        else if (defKind == wolvrix::lib::grh::OperationKind::kConstant)
                        {
                            allowCross = true;
                            requiresPort = false;
                        }
                        else if (defIsResultProducingEffect)
                        {
                            allowCross = true;
                            requiresPort = true;
                        }
                        else
                        {
                            allowCross = false;
                        }
                    }
                    else if (val.isInput() || inoutInputValues.find(value) != inoutInputValues.end())
                    {
                        allowCross = true;
                        requiresPort = true;
                    }

                    if (!allowCross)
                    {
                        hasForbiddenCross = true;
                        ++forbiddenCrossCount;
                        if (defKindKnown)
                        {
                            forbiddenCrossByDefKind[defKind] += 1;
                        }
                        if (defKindKnown && defKind == wolvrix::lib::grh::OperationKind::kMemoryReadPort)
                        {
                            ++forbiddenMemoryReadCrossCount;
                        }
                        if (forbiddenCrossSamples.size() < kForbiddenCrossDiagLimit)
                        {
                            ForbiddenCrossSample sample;
                            sample.value = value;
                            sample.defOp = defOpId;
                            sample.defKind = defKind;
                            sample.defKindKnown = defKindKnown;
                            sample.useOp = user.operation;
                            sample.srcPart = defPart;
                            sample.dstPart = usePart;
                            forbiddenCrossSamples.push_back(sample);
                        }
                    }

                    CrossPartitionValue cv;
                    cv.value = value;
                    cv.srcPart = defPart;
                    cv.dstPart = usePart;
                    cv.allowed = allowCross;
                    cv.requiresPort = requiresPort;
                    crossValues.push_back(cv);
                });
            }
        }
        const uint64_t phaseECrossMs = msSince(phaseECrossStart);

        std::unordered_map<wolvrix::lib::grh::ValueId, uint32_t, wolvrix::lib::grh::ValueIdHash> firstInputOwner;
        std::unordered_set<wolvrix::lib::grh::ValueId, wolvrix::lib::grh::ValueIdHash> sourceInputValues =
            inoutInputValues;
        for (const auto &port : graph->inputPorts())
        {
            sourceInputValues.insert(port.value);
        }
        for (const auto valueId : sourceInputValues)
        {
            const wolvrix::lib::grh::Value val = graph->getValue(valueId);
            for (const auto &user : val.users())
            {
                auto itUserSet = opPartitionSet.find(user.operation);
                if (itUserSet == opPartitionSet.end() || itUserSet->second.empty())
                {
                    continue;
                }
                itUserSet->second.forEach([&](uint32_t usePart) {
                    auto [it, inserted] = firstInputOwner.emplace(valueId, usePart);
                    if (inserted || it->second == usePart)
                    {
                        return;
                    }

                    CrossPartitionValue cv;
                    cv.value = valueId;
                    cv.srcPart = it->second;
                    cv.dstPart = usePart;
                    cv.allowed = true;
                    cv.requiresPort = true;
                    crossValues.push_back(cv);
                });
            }
        }

        std::size_t partitionCount = options_.partitionCount;
        for (const auto &[opId, partSet] : opPartitionSet)
        {
            (void)opId;
            partSet.forEach([&](uint32_t partId) {
                partitionCount = std::max(partitionCount, static_cast<std::size_t>(partId) + 1);
            });
        }

        std::vector<std::unordered_set<wolvrix::lib::grh::OperationId, wolvrix::lib::grh::OperationIdHash>>
            partitionOps(partitionCount);
        for (const auto &[opId, partSet] : opPartitionSet)
        {
            partSet.forEach([&](uint32_t partId) {
                if (partId < partitionOps.size())
                {
                    partitionOps[partId].insert(opId);
                }
            });
        }

        if (hasForbiddenCross)
        {
            {
                std::ostringstream details;
                details << "repcut phase-e: forbidden_cross_total=" << forbiddenCrossCount
                        << " memory_read_forbidden=" << forbiddenMemoryReadCrossCount
                        << " sample_count=" << forbiddenCrossSamples.size();
                logInfo(details.str());
            }

            if (!forbiddenCrossByDefKind.empty())
            {
                std::vector<std::pair<wolvrix::lib::grh::OperationKind, std::size_t>> kindCounts;
                kindCounts.reserve(forbiddenCrossByDefKind.size());
                for (const auto &[kind, count] : forbiddenCrossByDefKind)
                {
                    kindCounts.emplace_back(kind, count);
                }
                std::sort(kindCounts.begin(),
                          kindCounts.end(),
                          [](const auto &lhs, const auto &rhs) {
                              if (lhs.second != rhs.second)
                              {
                                  return lhs.second > rhs.second;
                              }
                              return static_cast<int>(lhs.first) < static_cast<int>(rhs.first);
                          });
                std::ostringstream kinds;
                kinds << "repcut phase-e: forbidden_cross_def_kinds";
                const std::size_t limit = std::min<std::size_t>(5, kindCounts.size());
                for (std::size_t i = 0; i < limit; ++i)
                {
                    kinds << (i == 0 ? " " : ", ")
                          << wolvrix::lib::grh::toString(kindCounts[i].first)
                          << "=" << kindCounts[i].second;
                }
                logInfo(kinds.str());
            }

            for (std::size_t i = 0; i < forbiddenCrossSamples.size(); ++i)
            {
                const ForbiddenCrossSample &sample = forbiddenCrossSamples[i];
                const auto value = graph->getValue(sample.value);
                std::ostringstream detail;
                detail << "repcut phase-e forbidden[" << i << "]"
                       << " value=" << formatValueId(sample.value)
                       << " value_symbol=" << value.symbolText()
                       << " def_kind="
                       << (sample.defKindKnown ? std::string(wolvrix::lib::grh::toString(sample.defKind))
                                               : std::string("<unknown>"))
                       << " src_part=" << sample.srcPart
                       << " dst_part=" << sample.dstPart
                       << " def_op=" << formatOperationRef(*graph, sample.defOp)
                       << " use_op=" << formatOperationRef(*graph, sample.useOp);
                logInfo(detail.str());
            }

            if (forbiddenMemoryReadCrossCount > 0)
            {
                error("repcut phase-e: detected memory-read cross-partition usage (" +
                      std::to_string(forbiddenMemoryReadCrossCount) + ")");
            }
            else
            {
                error("repcut phase-e: detected forbidden cross-partition values");
            }
            result.failed = true;
            return result;
        }

        std::size_t crossAllowedCount = 0;
        std::size_t crossNeedsPortCount = 0;
        for (const auto &cv : crossValues)
        {
            if (cv.allowed)
            {
                ++crossAllowedCount;
            }
            if (cv.allowed && cv.requiresPort)
            {
                ++crossNeedsPortCount;
            }
        }

        std::ostringstream phaseESummary;
        phaseESummary << "repcut phase-e: graph=" << graph->symbol()
                      << " op_partitioned=" << opPartition.size()
                      << " reg_partitions=" << regPartition.size()
                      << " latch_partitions=" << latchPartition.size()
                      << " mem_partitions=" << memPartition.size()
                      << " cross_values_total=" << crossValues.size()
                      << " cross_values_allowed=" << crossAllowedCount
                      << " cross_values_need_ports=" << crossNeedsPortCount
                      << " map_storage_ms=" << phaseEMapMs
                      << " cross_scan_ms=" << phaseECrossMs;
        logInfo(phaseESummary.str());

        std::vector<std::size_t> partitionWeights(options_.partitionCount, 0);
        for (AscId aid = 0; aid < hg.nodeWeights.size(); ++aid)
        {
            const uint32_t partId = (aid < ascPartition.size()) ? ascPartition[aid] : 0u;
            if (partId >= partitionWeights.size())
            {
                partitionWeights.resize(static_cast<std::size_t>(partId) + 1u, 0);
            }
            partitionWeights[partId] += static_cast<std::size_t>(hg.nodeWeights[aid]);
        }
        const std::vector<PartitionStaticFeatureRecord> partitionFeatureRecords =
            fastReplayMaterialize
                ? std::vector<PartitionStaticFeatureRecord>{}
                : buildPartitionStaticFeatureRecords(
                      *graph,
                      data,
                      partitionOps,
                      crossValues,
                      partitionWeights,
                      finalClosureMetrics.partitionLoads,
                      options_.costModel);

        const auto phaseERebuildStart = std::chrono::steady_clock::now();
        logInfo("repcut phase-e rebuild: begin graph=" + graph->symbol() +
                " partition_count=" + std::to_string(partitionOps.size()) +
                " op_partitioned=" + std::to_string(opPartition.size()) +
                " cross_values_need_ports=" + std::to_string(crossNeedsPortCount));
        struct DefInfo
        {
            uint32_t owner = std::numeric_limits<uint32_t>::max();
            uint32_t count = 0;
        };

        const auto values = graph->values();
        std::unordered_map<wolvrix::lib::grh::ValueId, ValueInfo, wolvrix::lib::grh::ValueIdHash> valueInfos;
        valueInfos.reserve(values.size());
        for (const auto valueId : values)
        {
            valueInfos.emplace(valueId, captureValueInfo(*graph, valueId));
        }
        logInfo("repcut phase-e rebuild: captured value metadata values=" +
                std::to_string(valueInfos.size()) +
                " elapsed_ms=" + std::to_string(msSince(phaseERebuildStart)));

        for (const auto opId : graph->operations())
        {
            const wolvrix::lib::grh::Operation op = graph->getOperation(opId);
            if (op.kind() != wolvrix::lib::grh::OperationKind::kConstant)
            {
                continue;
            }
            for (const auto resultValue : op.results())
            {
                const wolvrix::lib::grh::Value value = graph->getValue(resultValue);
                for (const auto &user : value.users())
                {
                    auto itUserSet = opPartitionSet.find(user.operation);
                    if (itUserSet == opPartitionSet.end() || itUserSet->second.empty())
                    {
                        continue;
                    }
                    itUserSet->second.forEach([&](uint32_t partId) {
                        if (partId >= partitionOps.size())
                        {
                            return;
                        }
                        partitionOps[partId].insert(opId);
                        assignOpPartition(opId, partId);
                    });
                }
            }
        }
        logInfo("repcut phase-e rebuild: constant partition propagation done elapsed_ms=" +
                std::to_string(msSince(phaseERebuildStart)));

        std::size_t dpicImportAssignments = 0;
        std::size_t dpicImportMisses = 0;
        for (const auto opId : graph->operations())
        {
            const wolvrix::lib::grh::Operation op = graph->getOperation(opId);
            if (op.kind() != wolvrix::lib::grh::OperationKind::kDpicCall)
            {
                continue;
            }
            auto itSet = opPartitionSet.find(opId);
            if (itSet == opPartitionSet.end() || itSet->second.empty())
            {
                continue;
            }

            const wolvrix::lib::grh::OperationId importOpId = findMatchingDpicImport(*graph, op);
            if (!importOpId.valid())
            {
                ++dpicImportMisses;
                continue;
            }

            itSet->second.forEach([&](uint32_t partId) {
                if (partId >= partitionOps.size())
                {
                    return;
                }
                const auto [_, inserted] = partitionOps[partId].insert(importOpId);
                assignOpPartition(importOpId, partId);
                if (inserted)
                {
                    ++dpicImportAssignments;
                }
            });
        }
        logInfo("repcut phase-e rebuild: dpi import propagation done assigned=" +
                std::to_string(dpicImportAssignments) +
                " missing=" + std::to_string(dpicImportMisses) +
                " elapsed_ms=" + std::to_string(msSince(phaseERebuildStart)));

        std::unordered_map<wolvrix::lib::grh::ValueId, DefInfo, wolvrix::lib::grh::ValueIdHash> defInfo;
        defInfo.reserve(values.size());
        for (std::size_t p = 0; p < partitionOps.size(); ++p)
        {
            for (const auto opId : partitionOps[p])
            {
                const wolvrix::lib::grh::Operation op = graph->getOperation(opId);
                for (const auto resultValue : op.results())
                {
                    if (!resultValue.valid())
                    {
                        continue;
                    }
                    auto &info = defInfo[resultValue];
                    if (info.count == 0)
                    {
                        info.owner = static_cast<uint32_t>(p);
                        info.count = 1;
                    }
                    else if (info.owner != p)
                    {
                        info.owner = std::numeric_limits<uint32_t>::max();
                        info.count += 1;
                    }
                }
            }
        }
        logInfo("repcut phase-e rebuild: def ownership table ready defs=" +
                std::to_string(defInfo.size()) +
                " elapsed_ms=" + std::to_string(msSince(phaseERebuildStart)));

        std::unordered_set<wolvrix::lib::grh::ValueId, wolvrix::lib::grh::ValueIdHash> origInputs;
        std::unordered_set<wolvrix::lib::grh::ValueId, wolvrix::lib::grh::ValueIdHash> origOutputs;
        for (const auto &port : graph->inputPorts())
        {
            origInputs.insert(port.value);
        }
        for (const auto &port : graph->outputPorts())
        {
            origOutputs.insert(port.value);
        }
        for (const auto &port : graph->inoutPorts())
        {
            origInputs.insert(port.in);
            origOutputs.insert(port.out);
            origOutputs.insert(port.oe);
        }

        uint32_t maxValueIndex = 0;
        for (const auto valueId : values)
        {
            maxValueIndex = std::max(maxValueIndex, valueId.index);
        }
        std::vector<uint8_t> origInputFlags(static_cast<std::size_t>(maxValueIndex) + 1u, 0);
        for (const auto valueId : origInputs)
        {
            if (valueId.valid())
            {
                origInputFlags[static_cast<std::size_t>(valueId.index)] = 1u;
            }
        }

        auto isValueDefinedInPartition =
            [&](wolvrix::lib::grh::ValueId valueId, std::size_t partId) -> bool {
                if (!valueId.valid() || partId >= partitionOps.size())
                {
                    return false;
                }
                const wolvrix::lib::grh::OperationId defOp = graph->valueDef(valueId);
                if (!defOp.valid())
                {
                    return false;
                }
                auto itSet = opPartitionSet.find(defOp);
                if (itSet == opPartitionSet.end())
                {
                    return false;
                }
                return itSet->second.contains(static_cast<uint32_t>(partId));
            };

        auto primaryOwnerOfValue =
            [&](wolvrix::lib::grh::ValueId valueId) -> std::optional<uint32_t> {
            auto it = defInfo.find(valueId);
            if (it != defInfo.end() &&
                it->second.owner != std::numeric_limits<uint32_t>::max())
            {
                return it->second.owner;
            }

            const wolvrix::lib::grh::OperationId defOp = graph->valueDef(valueId);
            if (!defOp.valid())
            {
                return std::nullopt;
            }
            auto itSet = opPartitionSet.find(defOp);
            if (itSet == opPartitionSet.end() || itSet->second.empty())
            {
                return std::nullopt;
            }
            return itSet->second.first();
        };

        std::size_t partitionOpMemberships = 0;
        for (const auto &opsInPart : partitionOps)
        {
            partitionOpMemberships += opsInPart.size();
        }

        std::vector<std::vector<wolvrix::lib::grh::ValueId>> partRequiredValueCandidates(partitionOps.size());
        std::vector<std::vector<wolvrix::lib::grh::ValueId>> partInputValueCandidates(partitionOps.size());
        std::vector<std::vector<wolvrix::lib::grh::ValueId>> partOutputValueCandidates(partitionOps.size());
        for (std::size_t p = 0; p < partitionOps.size(); ++p)
        {
            const std::size_t sourceOpCount = partitionOps[p].size();
            partRequiredValueCandidates[p].reserve(sourceOpCount * 2);
            partInputValueCandidates[p].reserve(sourceOpCount / 2 + 64);
            partOutputValueCandidates[p].reserve(sourceOpCount / 4 + 32);
        }
        auto resetStampVector = [](std::vector<uint32_t> &marks, uint32_t &stamp) {
            if (stamp == std::numeric_limits<uint32_t>::max())
            {
                std::fill(marks.begin(), marks.end(), 0u);
                stamp = 1u;
                return;
            }
            ++stamp;
        };
        auto appendUniqueValue = [](std::vector<wolvrix::lib::grh::ValueId> &list,
                                    std::vector<uint32_t> &marks,
                                    uint32_t stamp,
                                    wolvrix::lib::grh::ValueId valueId) {
            if (!valueId.valid())
            {
                return;
            }
            const std::size_t idx = static_cast<std::size_t>(valueId.index);
            if (idx >= marks.size() || marks[idx] == stamp)
            {
                return;
            }
            marks[idx] = stamp;
            list.push_back(valueId);
        };
        const std::size_t phaseEWorkerCount = [&]() -> std::size_t {
            if (partitionOps.size() <= 1) return 1;
            const unsigned hc = std::thread::hardware_concurrency();
            const std::size_t avail = hc == 0 ? 1u : static_cast<std::size_t>(hc);
            return std::max<std::size_t>(1, std::min(partitionOps.size(), avail));
        }();
        std::vector<std::size_t> phaseELptOrder(partitionOps.size());
        for (std::size_t p = 0; p < partitionOps.size(); ++p) phaseELptOrder[p] = p;
        std::sort(phaseELptOrder.begin(), phaseELptOrder.end(), [&](std::size_t lhs, std::size_t rhs) {
            if (partitionOps[lhs].size() != partitionOps[rhs].size())
                return partitionOps[lhs].size() > partitionOps[rhs].size();
            return lhs < rhs;
        });

        std::unordered_set<wolvrix::lib::grh::ValueId, wolvrix::lib::grh::ValueIdHash> usedByOther;
        const auto usedByOtherStart = std::chrono::steady_clock::now();
        {
            std::vector<std::vector<wolvrix::lib::grh::ValueId>> localUsedByOther(partitionOps.size());
            std::atomic<std::size_t> nextScanIdx{0};
            auto scanWorker = [&]() {
                std::vector<uint32_t> localReqMarks(static_cast<std::size_t>(maxValueIndex) + 1u, 0u);
                std::vector<uint32_t> localInMarks(static_cast<std::size_t>(maxValueIndex) + 1u, 0u);
                uint32_t localReqStamp = 0;
                uint32_t localInStamp = 0;
                for (;;)
                {
                    const std::size_t ordIdx = nextScanIdx.fetch_add(1, std::memory_order_relaxed);
                    if (ordIdx >= phaseELptOrder.size()) return;
                    const std::size_t p = phaseELptOrder[ordIdx];
                    resetStampVector(localReqMarks, localReqStamp);
                    resetStampVector(localInMarks, localInStamp);
                    for (const auto opId : partitionOps[p])
                    {
                        const wolvrix::lib::grh::Operation op = graph->getOperation(opId);
                        for (const auto operand : op.operands())
                        {
                            if (!operand.valid()) continue;
                            appendUniqueValue(partRequiredValueCandidates[p], localReqMarks, localReqStamp, operand);
                            const bool isOrigInput =
                                operand.index < origInputFlags.size() &&
                                origInputFlags[static_cast<std::size_t>(operand.index)] != 0u;
                            if (isOrigInput)
                            {
                                appendUniqueValue(partInputValueCandidates[p], localInMarks, localInStamp, operand);
                                continue;
                            }
                            if (!isValueDefinedInPartition(operand, p))
                            {
                                appendUniqueValue(partInputValueCandidates[p], localInMarks, localInStamp, operand);
                                const wolvrix::lib::grh::OperationId operandDef = graph->valueDef(operand);
                                if (operandDef.valid())
                                {
                                    localUsedByOther[p].push_back(operand);
                                }
                            }
                        }
                        for (const auto resultValue : op.results())
                        {
                            if (!resultValue.valid()) continue;
                            appendUniqueValue(partRequiredValueCandidates[p], localReqMarks, localReqStamp, resultValue);
                        }
                    }
                }
            };
            if (phaseEWorkerCount <= 1)
            {
                scanWorker();
            }
            else
            {
                std::vector<std::thread> scanThreads;
                scanThreads.reserve(phaseEWorkerCount - 1);
                for (std::size_t t = 1; t < phaseEWorkerCount; ++t) scanThreads.emplace_back(scanWorker);
                scanWorker();
                for (auto &w : scanThreads) w.join();
            }
            for (std::size_t p = 0; p < partitionOps.size(); ++p)
            {
                usedByOther.insert(localUsedByOther[p].begin(), localUsedByOther[p].end());
            }
        }
        for (const auto valueId : usedByOther)
        {
            const std::optional<uint32_t> owner = primaryOwnerOfValue(valueId);
            if (!owner || *owner >= partOutputValueCandidates.size())
            {
                continue;
            }
            partOutputValueCandidates[*owner].push_back(valueId);
        }
        for (const auto valueId : origOutputs)
        {
            const std::optional<uint32_t> owner = primaryOwnerOfValue(valueId);
            if (!owner || *owner >= partOutputValueCandidates.size())
            {
                continue;
            }
            partOutputValueCandidates[*owner].push_back(valueId);
        }
        logInfo("repcut phase-e rebuild: used_by_other_scan_done used_by_other_values=" +
                std::to_string(usedByOther.size()) +
                " elapsed_ms=" + std::to_string(msSince(usedByOtherStart)) +
                " total_elapsed_ms=" + std::to_string(msSince(phaseERebuildStart)));

        std::unordered_set<wolvrix::lib::grh::ValueId, wolvrix::lib::grh::ValueIdHash> boundaryValues;
        boundaryValues.reserve(usedByOther.size() + origOutputs.size() + 1024);
        for (const auto valueId : usedByOther)
        {
            boundaryValues.insert(valueId);
        }
        for (const auto &valuesInPart : partInputValueCandidates)
        {
            for (const auto valueId : valuesInPart)
            {
                boundaryValues.insert(valueId);
            }
        }
        for (const auto &valuesInPart : partOutputValueCandidates)
        {
            for (const auto valueId : valuesInPart)
            {
                boundaryValues.insert(valueId);
            }
        }

        std::unordered_map<wolvrix::lib::grh::ValueId, uint32_t, wolvrix::lib::grh::ValueIdHash> ownerByValue;
        std::unordered_map<wolvrix::lib::grh::ValueId, wolvrix::lib::grh::OperationId, wolvrix::lib::grh::ValueIdHash>
            defOpByValue;
        std::unordered_map<wolvrix::lib::grh::ValueId, wolvrix::lib::grh::OperationKind, wolvrix::lib::grh::ValueIdHash>
            defKindByValue;
        ownerByValue.reserve(boundaryValues.size());
        defOpByValue.reserve(boundaryValues.size());
        defKindByValue.reserve(boundaryValues.size());
        for (const auto valueId : boundaryValues)
        {
            if (const std::optional<uint32_t> owner = primaryOwnerOfValue(valueId))
            {
                ownerByValue.emplace(valueId, *owner);
            }

            const wolvrix::lib::grh::OperationId defOp = graph->valueDef(valueId);
            if (!defOp.valid())
            {
                continue;
            }
            defOpByValue.emplace(valueId, defOp);
            defKindByValue.emplace(valueId, graph->getOperation(defOp).kind());
        }

        std::unordered_map<wolvrix::lib::grh::ValueId, PartitionSet, wolvrix::lib::grh::ValueIdHash> consumerPartsByValue;
        consumerPartsByValue.reserve(usedByOther.size() + 1024);
        for (std::size_t p = 0; p < partInputValueCandidates.size(); ++p)
        {
            for (const auto valueId : partInputValueCandidates[p])
            {
                if (origInputs.find(valueId) != origInputs.end())
                {
                    continue;
                }
                auto ownerIt = ownerByValue.find(valueId);
                if (ownerIt == ownerByValue.end() || ownerIt->second == p)
                {
                    continue;
                }
                consumerPartsByValue[valueId].add(static_cast<uint32_t>(p));
            }
        }

        std::vector<detail::RepcutBoundaryValueDesc> boundaryDescs;
        std::unordered_map<uint64_t, grh::ValueId> boundaryIds;
        for (const auto &[valueId, destinations] : consumerPartsByValue)
        {
            bool isNegMutableBoundary = false;
            if (replicateClockGateLatches)
            {
                if (const auto dkIt = defKindByValue.find(valueId); dkIt != defKindByValue.end())
                {
                    if (dkIt->second == wolvrix::lib::grh::OperationKind::kLatchReadPort)
                    {
                        isNegMutableBoundary = true;
                    }
                    else if (dkIt->second == wolvrix::lib::grh::OperationKind::kRegisterReadPort)
                    {
                        const auto defOp = graph->getOperation(defOpByValue.at(valueId));
                        if (const auto rSym = getAttrString(defOp, "regSymbol");
                            rSym && negedgeRegSymbols.contains(*rSym))
                        {
                            isNegMutableBoundary = true;
                        }
                    }
                    else if (dkIt->second == wolvrix::lib::grh::OperationKind::kMemoryReadPort)
                    {
                        const auto defOp = graph->getOperation(defOpByValue.at(valueId));
                        if (const auto mSym = getAttrString(defOp, "memSymbol");
                            mSym && negedgeMemSymbols.contains(*mSym))
                        {
                            isNegMutableBoundary = true;
                        }
                        if (!isNegMutableBoundary && !defOp.operands().empty())
                        {
                            const auto addrDef = graph->valueDef(defOp.operands().front());
                            if (addrDef.valid() &&
                                graph->opKind(addrDef) == wolvrix::lib::grh::OperationKind::kRegisterReadPort)
                            {
                                if (const auto rSym = getAttrString(graph->getOperation(addrDef), "regSymbol");
                                    rSym && negedgeRegSymbols.contains(*rSym))
                                {
                                    isNegMutableBoundary = true;
                                }
                            }
                        }
                    }
                }
            }
            boundaryDescs.push_back({valueId.index, ownerByValue.at(valueId), valueInfos.at(valueId).width,
                                     collectPartitionSetParts(destinations), isNegMutableBoundary});
            boundaryIds.emplace(valueId.index, valueId);
        }
        const auto layout = detail::buildRepcutBoundaryBundles(boundaryDescs, options_.maxBoundaryBundleBits);
        std::vector<BoundaryPortGroup> boundaryGroups;
        boundaryGroups.reserve(layout.groups.size());
        std::unordered_set<grh::ValueId, grh::ValueIdHash> splitValues;
        for (const auto &group : layout.groups)
        {
            BoundaryPortGroup port{group.ownerPart, group.dstParts, group.dstSignature, {},
                                   group.totalWidth, group.sourceLowBit};
            for (const auto id : group.members) port.members.push_back(boundaryIds.at(id));
            if (group.sourceLowBit >= 0) splitValues.insert(port.members.front());
            boundaryGroups.push_back(std::move(port));
        }

        std::unordered_map<wolvrix::lib::grh::ValueId, BoundaryPortGroupMemberInfo, wolvrix::lib::grh::ValueIdHash>
            groupedValueMembers;
        groupedValueMembers.reserve(boundaryValues.size());
        std::vector<std::vector<std::size_t>> partInputGroups(partitionOps.size());
        std::vector<std::vector<std::size_t>> partOutputGroups(partitionOps.size());
        std::size_t groupedValueCount = 0;
        for (std::size_t groupIndex = 0; groupIndex < boundaryGroups.size(); ++groupIndex)
        {
            const BoundaryPortGroup &group = boundaryGroups[groupIndex];
            if (group.ownerPart < partOutputGroups.size())
            {
                partOutputGroups[group.ownerPart].push_back(groupIndex);
            }
            for (const uint32_t dstPart : group.dstParts)
            {
                if (dstPart < partInputGroups.size())
                {
                    partInputGroups[dstPart].push_back(groupIndex);
                }
            }

            if (group.sourceLowBit >= 0) continue;
            int64_t bitCursor = group.totalWidth;
            for (const auto valueId : group.members)
            {
                auto vinfoIt = valueInfos.find(valueId);
                if (vinfoIt == valueInfos.end())
                {
                    continue;
                }
                const int64_t width = static_cast<int64_t>(vinfoIt->second.width);
                if (width <= 0 || bitCursor < width)
                {
                    continue;
                }
                BoundaryPortGroupMemberInfo info;
                info.groupIndex = groupIndex;
                info.sliceStart = bitCursor - width;
                info.sliceEnd = bitCursor - 1;
                groupedValueMembers.emplace(valueId, info);
                bitCursor -= width;
                ++groupedValueCount;
            }
        }
        logInfo("repcut phase-e rebuild: grouped boundary bundles groups=" +
                std::to_string(boundaryGroups.size()) +
                " values=" + std::to_string(groupedValueCount) +
                " elapsed_ms=" + std::to_string(msSince(phaseERebuildStart)));

        struct PartitionGraphInfo
        {
            wolvrix::lib::grh::Graph *graph = nullptr;
            std::string name;
            std::unordered_map<wolvrix::lib::grh::ValueId, std::string, wolvrix::lib::grh::ValueIdHash> inputPortByValue;
            std::unordered_map<wolvrix::lib::grh::ValueId, std::string, wolvrix::lib::grh::ValueIdHash> outputPortByValue;
            std::unordered_map<std::size_t, std::string> inputPortByGroup;
            std::unordered_map<std::size_t, std::string> outputPortByGroup;
        };

        std::vector<PartitionGraphInfo> partInfos(partitionOps.size());
        logInfo("repcut phase-e rebuild: begin partition graph cloning partition_count=" +
                std::to_string(partitionOps.size()) +
                " workers=" + std::to_string(phaseEWorkerCount));
        std::unordered_set<uint32_t> sourceDeclaredSymbols;
        sourceDeclaredSymbols.reserve(graph->declaredSymbols().size());
        for (const auto sym : graph->declaredSymbols())
        {
            sourceDeclaredSymbols.insert(sym.value);
        }

        // Pre-allocate empty partition graphs sequentially on design() to preserve deterministic graph table order.
        std::vector<wolvrix::lib::grh::Graph *> preallocatedPartGraphs(partitionOps.size(), nullptr);
        std::vector<std::string> preallocatedPartNames(partitionOps.size());
        for (std::size_t p = 0; p < partitionOps.size(); ++p)
        {
            preallocatedPartNames[p] =
                uniqueGraphName(design(), graph->symbol() + "_repcut_part" + std::to_string(p));
            preallocatedPartGraphs[p] = &design().createGraph(preallocatedPartNames[p]);
        }

        std::vector<std::string> cloneErrors(partitionOps.size());
        std::atomic<bool> cloneFailed{false};
        std::atomic<std::size_t> nextCloneIdx{0};
        auto clonePartWorker = [&]() {
            std::vector<uint32_t> requiredValueMarks(static_cast<std::size_t>(maxValueIndex) + 1u, 0u);
            std::vector<uint32_t> inputValueMarks(static_cast<std::size_t>(maxValueIndex) + 1u, 0u);
            std::vector<uint32_t> outputValueMarks(static_cast<std::size_t>(maxValueIndex) + 1u, 0u);
            uint32_t requiredValueStamp = 0;
            uint32_t inputValueStamp = 0;
            uint32_t outputValueStamp = 0;

            for (;;)
            {
                if (cloneFailed.load(std::memory_order_relaxed)) return;
                const std::size_t ordIdx = nextCloneIdx.fetch_add(1, std::memory_order_relaxed);
                if (ordIdx >= phaseELptOrder.size()) return;
                const std::size_t p = phaseELptOrder[ordIdx];
                try
                {
                    const auto &sourceOpsInPart = partitionOps[p];
                    std::vector<wolvrix::lib::grh::OperationId> sourceOps;
                    sourceOps.reserve(sourceOpsInPart.size());
                    for (const auto opId : sourceOpsInPart)
                    {
                        sourceOps.push_back(opId);
                    }
                    std::sort(sourceOps.begin(), sourceOps.end(),
                              [](wolvrix::lib::grh::OperationId lhs, wolvrix::lib::grh::OperationId rhs) {
                                  return lhs.index < rhs.index;
                              });

                    resetStampVector(requiredValueMarks, requiredValueStamp);
                    resetStampVector(inputValueMarks, inputValueStamp);
                    resetStampVector(outputValueMarks, outputValueStamp);

                    std::vector<wolvrix::lib::grh::ValueId> sourceValues;
                    sourceValues.reserve(partRequiredValueCandidates[p].size() +
                                         partInputValueCandidates[p].size() +
                                         partOutputValueCandidates[p].size());
                    std::vector<wolvrix::lib::grh::ValueId> inputList;
                    inputList.reserve(partInputValueCandidates[p].size());
                    std::vector<wolvrix::lib::grh::ValueId> outputList;
                    outputList.reserve(partOutputValueCandidates[p].size());
                    std::vector<std::size_t> inputGroupIds = partInputGroups[p];
                    std::vector<std::size_t> outputGroupIds = partOutputGroups[p];
                    std::unordered_set<wolvrix::lib::grh::ValueId, wolvrix::lib::grh::ValueIdHash> groupedInputValues;
                    std::unordered_set<wolvrix::lib::grh::ValueId, wolvrix::lib::grh::ValueIdHash> groupedOutputValues;
                    for (const std::size_t groupId : inputGroupIds)
                    {
                        if (groupId >= boundaryGroups.size()) continue;
                        for (const auto valueId : boundaryGroups[groupId].members)
                        {
                            groupedInputValues.insert(valueId);
                        }
                    }
                    for (const std::size_t groupId : outputGroupIds)
                    {
                        if (groupId >= boundaryGroups.size()) continue;
                        for (const auto valueId : boundaryGroups[groupId].members)
                        {
                            // An architectural top output also needs its original full-width driver.
                            if (!splitValues.contains(valueId) || !origOutputs.contains(valueId))
                                groupedOutputValues.insert(valueId);
                        }
                    }

                    for (const auto valueId : partRequiredValueCandidates[p])
                    {
                        if (groupedInputValues.find(valueId) != groupedInputValues.end()) continue;
                        appendUniqueValue(sourceValues, requiredValueMarks, requiredValueStamp, valueId);
                    }
                    for (const auto valueId : partInputValueCandidates[p])
                    {
                        if (groupedInputValues.find(valueId) == groupedInputValues.end())
                        {
                            appendUniqueValue(inputList, inputValueMarks, inputValueStamp, valueId);
                            appendUniqueValue(sourceValues, requiredValueMarks, requiredValueStamp, valueId);
                        }
                    }
                    for (const auto valueId : partOutputValueCandidates[p])
                    {
                        if (groupedOutputValues.find(valueId) == groupedOutputValues.end())
                        {
                            appendUniqueValue(outputList, outputValueMarks, outputValueStamp, valueId);
                        }
                        appendUniqueValue(sourceValues, requiredValueMarks, requiredValueStamp, valueId);
                    }

                    std::sort(sourceValues.begin(), sourceValues.end(),
                              [](wolvrix::lib::grh::ValueId lhs, wolvrix::lib::grh::ValueId rhs) {
                                  return lhs.index < rhs.index;
                              });
                    std::sort(inputList.begin(), inputList.end(),
                              [](wolvrix::lib::grh::ValueId lhs, wolvrix::lib::grh::ValueId rhs) {
                                  return lhs.index < rhs.index;
                              });
                    std::sort(outputList.begin(), outputList.end(),
                              [](wolvrix::lib::grh::ValueId lhs, wolvrix::lib::grh::ValueId rhs) {
                                  return lhs.index < rhs.index;
                              });

                    const std::string &partName = preallocatedPartNames[p];
                    wolvrix::lib::grh::Graph &partGraph = *preallocatedPartGraphs[p];
                    const std::size_t symbolReserveCount = sourceValues.size() + sourceOps.size() + 32;
                    partGraph.reserveSymbolCapacity(symbolReserveCount);
                    partGraph.reserveDeclaredSymbolCapacity(symbolReserveCount);
                    partGraph.reserveValueCapacity(sourceValues.size());
                    partGraph.reserveOperationCapacity(sourceOps.size());

                    std::unordered_map<wolvrix::lib::grh::ValueId, wolvrix::lib::grh::ValueId, wolvrix::lib::grh::ValueIdHash>
                        valueMap;
                    valueMap.reserve(sourceValues.size());
                    std::unordered_map<uint32_t, wolvrix::lib::grh::SymbolId> symbolMap;
                    symbolMap.reserve(symbolReserveCount);

                    auto mapSymbol = [&](wolvrix::lib::grh::SymbolId srcSym) -> wolvrix::lib::grh::SymbolId {
                        if (!srcSym.valid()) return wolvrix::lib::grh::SymbolId::invalid();
                        auto it = symbolMap.find(srcSym.value);
                        if (it != symbolMap.end()) return it->second;
                        const std::string_view text = graph->symbolText(srcSym);
                        if (text.empty()) throw std::runtime_error("repcut phase-e rebuild: source symbol text is empty");
                        wolvrix::lib::grh::SymbolId dstSym = partGraph.lookupSymbol(text);
                        if (!dstSym.valid()) dstSym = partGraph.internSymbol(text);
                        if (!dstSym.valid()) throw std::runtime_error("repcut phase-e rebuild: failed to intern symbol " + std::string(text));
                        if (sourceDeclaredSymbols.find(srcSym.value) != sourceDeclaredSymbols.end())
                        {
                            partGraph.addDeclaredSymbol(dstSym);
                        }
                        symbolMap.emplace(srcSym.value, dstSym);
                        return dstSym;
                    };

                    for (const auto sourceValueId : sourceValues)
                    {
                        const wolvrix::lib::grh::Value srcValue = graph->getValue(sourceValueId);
                        const wolvrix::lib::grh::SymbolId dstSym = mapSymbol(srcValue.symbol());
                        const wolvrix::lib::grh::ValueId dstValue =
                            partGraph.createValue(dstSym, srcValue.width(), srcValue.isSigned(), srcValue.type());
                        if (srcValue.srcLoc()) partGraph.setValueSrcLoc(dstValue, *srcValue.srcLoc());
                        valueMap.emplace(sourceValueId, dstValue);
                    }

                    PartitionGraphInfo info;
                    info.graph = &partGraph;
                    info.name = partName;

                    std::unordered_set<std::string> usedPortNames;
                    std::map<uint32_t, std::vector<grh::ValueId>> incomingFragments;
                    for (const std::size_t groupId : inputGroupIds)
                    {
                        if (groupId >= boundaryGroups.size()) continue;
                        const BoundaryPortGroup &group = boundaryGroups[groupId];
                        if (group.totalWidth <= 0 || group.totalWidth > std::numeric_limits<int32_t>::max())
                        {
                            throw std::runtime_error("repcut phase-e rebuild: invalid grouped input width group=" +
                                                     std::to_string(groupId) + " width=" + std::to_string(group.totalWidth));
                        }

                        wolvrix::lib::grh::ValueId bundleValue = wolvrix::lib::grh::ValueId::invalid();
                        if (group.members.size() == 1)
                        {
                            const auto valueId = group.members.front();
                            const auto vinfoIt = valueInfos.find(valueId);
                            if (vinfoIt == valueInfos.end()) continue;
                            const ValueInfo &vinfo = vinfoIt->second;
                            const std::string bundleBase = "repcut_in_bundle_" + std::to_string(group.ownerPart) +
                                                           "_to_" + group.dstSignature;
                            const auto sym = internUniqueSymbol(partGraph, bundleBase);
                            bundleValue = partGraph.createValue(sym, static_cast<int32_t>(group.totalWidth),
                                                                group.sourceLowBit < 0 && vinfo.isSigned, vinfo.type);
                            if (vinfo.srcLoc) partGraph.setValueSrcLoc(bundleValue, *vinfo.srcLoc);
                            if (group.sourceLowBit >= 0)
                                incomingFragments[valueId.index].push_back(bundleValue);
                            else
                                valueMap[valueId] = bundleValue;
                        }
                        else
                        {
                            const std::string bundleBase = "repcut_in_bundle_" + std::to_string(group.ownerPart) +
                                                           "_to_" + group.dstSignature;
                            const auto sym = internUniqueSymbol(partGraph, bundleBase);
                            bundleValue = partGraph.createValue(sym,
                                                                static_cast<int32_t>(group.totalWidth),
                                                                false,
                                                                wolvrix::lib::grh::ValueType::Logic);
                            for (const auto valueId : group.members)
                            {
                                auto memberIt = groupedValueMembers.find(valueId);
                                auto vinfoIt = valueInfos.find(valueId);
                                if (memberIt == groupedValueMembers.end() || vinfoIt == valueInfos.end()) continue;
                                const BoundaryPortGroupMemberInfo &memberInfo = memberIt->second;
                                const ValueInfo &vinfo = vinfoIt->second;
                                const auto sliceSym = internUniqueSymbol(
                                    partGraph,
                                    "repcut_in_slice_" + normalizePortBase(vinfo.symbol,
                                                                           std::string("value") + std::to_string(valueId.index)));
                                const auto sliceOp =
                                    partGraph.createOperation(wolvrix::lib::grh::OperationKind::kSliceStatic, sliceSym);
                                partGraph.addOperand(sliceOp, bundleValue);
                                partGraph.setAttr(sliceOp, "sliceStart", memberInfo.sliceStart);
                                partGraph.setAttr(sliceOp, "sliceEnd", memberInfo.sliceEnd);
                                const auto memberSym = mapSymbol(graph->getValue(valueId).symbol());
                                const auto memberValue =
                                    partGraph.createValue(memberSym, vinfo.width, vinfo.isSigned, vinfo.type);
                                if (vinfo.srcLoc) partGraph.setValueSrcLoc(memberValue, *vinfo.srcLoc);
                                partGraph.addResult(sliceOp, memberValue);
                                valueMap[valueId] = memberValue;
                            }
                        }

                        const std::string portName =
                            uniquePortName(usedPortNames,
                                           "in_bundle_from_p" + std::to_string(group.ownerPart) + "_to_" + group.dstSignature);
                        partGraph.bindInputPort(portName, bundleValue);
                        info.inputPortByGroup.emplace(groupId, portName);
                    }

                    for (const auto &[index, fragments] : incomingFragments)
                    {
                        const auto valueId = boundaryIds.at(index);
                        const auto &vinfo = valueInfos.at(valueId);
                        const auto join = partGraph.createOperation(grh::OperationKind::kConcat,
                            internUniqueSymbol(partGraph, "repcut_join_" + std::to_string(valueId.index)));
                        for (auto it = fragments.rbegin(); it != fragments.rend(); ++it) partGraph.addOperand(join, *it);
                        const auto value = partGraph.createValue(mapSymbol(graph->getValue(valueId).symbol()),
                                                                 vinfo.width, vinfo.isSigned, vinfo.type);
                        if (vinfo.srcLoc) partGraph.setValueSrcLoc(value, *vinfo.srcLoc);
                        partGraph.addResult(join, value);
                        valueMap.emplace(valueId, value);
                    }

                    for (const auto sourceOpId : sourceOps)
                    {
                        const wolvrix::lib::grh::Operation srcOp = graph->getOperation(sourceOpId);
                        const wolvrix::lib::grh::SymbolId dstSym = mapSymbol(srcOp.symbol());
                        const wolvrix::lib::grh::OperationId dstOp = partGraph.createOperation(srcOp.kind(), dstSym);
                        partGraph.reserveOpOperandCapacity(dstOp, srcOp.operands().size());
                        partGraph.reserveOpResultCapacity(dstOp, srcOp.results().size());
                        partGraph.reserveOpAttrCapacity(dstOp, srcOp.attrs().size());
                        for (const auto &attr : srcOp.attrs()) partGraph.setAttr(dstOp, attr.key, attr.value);
                        for (const auto operand : srcOp.operands())
                        {
                            auto it = valueMap.find(operand);
                            if (it == valueMap.end())
                            {
                                throw std::runtime_error("repcut phase-e rebuild: missing operand clone for op " +
                                                         formatOperationRef(*graph, sourceOpId) +
                                                         " operand_value=" + std::to_string(operand.index));
                            }
                            partGraph.addOperand(dstOp, it->second);
                        }
                        for (const auto resultValue : srcOp.results())
                        {
                            auto it = valueMap.find(resultValue);
                            if (it == valueMap.end())
                            {
                                throw std::runtime_error("repcut phase-e rebuild: missing result clone for op " +
                                                         formatOperationRef(*graph, sourceOpId) +
                                                         " result_value=" + std::to_string(resultValue.index));
                            }
                            partGraph.addResult(dstOp, it->second);
                        }
                        if (srcOp.srcLoc()) partGraph.setOpSrcLoc(dstOp, *srcOp.srcLoc());
                    }

                    for (const auto valueId : inputList)
                    {
                        auto it = valueMap.find(valueId);
                        if (it == valueMap.end())
                        {
                            throw std::runtime_error("repcut phase-e rebuild: missing input-port clone value=" +
                                                     std::to_string(valueId.index));
                        }
                        const auto vinfoIt = valueInfos.find(valueId);
                        if (vinfoIt == valueInfos.end()) continue;
                        const ValueInfo &vinfo = vinfoIt->second;
                        const std::string fallback = std::string("value") + std::to_string(valueId.index);
                        const std::string base = normalizePortBase(vinfo.symbol, fallback);
                        const std::string portName = uniquePortName(usedPortNames, "in_" + base);
                        partGraph.bindInputPort(portName, it->second);
                        info.inputPortByValue.emplace(valueId, portName);
                    }

                    for (const auto valueId : outputList)
                    {
                        auto it = valueMap.find(valueId);
                        if (it == valueMap.end())
                        {
                            throw std::runtime_error("repcut phase-e rebuild: missing output-port clone value=" +
                                                     std::to_string(valueId.index));
                        }
                        const auto vinfoIt = valueInfos.find(valueId);
                        if (vinfoIt == valueInfos.end()) continue;
                        const ValueInfo &vinfo = vinfoIt->second;
                        const std::string fallback = std::string("value") + std::to_string(valueId.index);
                        const std::string base = normalizePortBase(vinfo.symbol, fallback);
                        const std::string portName = uniquePortName(usedPortNames, "out_" + base);
                        partGraph.bindOutputPort(portName, it->second);
                        info.outputPortByValue.emplace(valueId, portName);
                    }

                    for (const std::size_t groupId : outputGroupIds)
                    {
                        if (groupId >= boundaryGroups.size()) continue;
                        const BoundaryPortGroup &group = boundaryGroups[groupId];
                        if (group.totalWidth <= 0 || group.totalWidth > std::numeric_limits<int32_t>::max())
                        {
                            throw std::runtime_error("repcut phase-e rebuild: invalid grouped output width group=" +
                                                     std::to_string(groupId) + " width=" + std::to_string(group.totalWidth));
                        }

                        wolvrix::lib::grh::ValueId bundleValue = wolvrix::lib::grh::ValueId::invalid();
                        if (group.members.size() == 1)
                        {
                            auto it = valueMap.find(group.members.front());
                            if (it == valueMap.end())
                            {
                                throw std::runtime_error("repcut phase-e rebuild: missing grouped output member clone value=" +
                                                         std::to_string(group.members.front().index));
                            }
                            bundleValue = it->second;
                            if (group.sourceLowBit >= 0)
                            {
                                const std::string suffix = std::to_string(groupId);
                                const auto slice = partGraph.createOperation(grh::OperationKind::kSliceStatic,
                                    internUniqueSymbol(partGraph, "repcut_out_slice_" + suffix));
                                partGraph.addOperand(slice, bundleValue);
                                partGraph.setAttr(slice, "sliceStart", group.sourceLowBit);
                                partGraph.setAttr(slice, "sliceEnd", group.sourceLowBit + group.totalWidth - 1);
                                bundleValue = partGraph.createValue(internUniqueSymbol(partGraph, "repcut_out_slice_val_" + suffix),
                                                                    static_cast<int32_t>(group.totalWidth), false, grh::ValueType::Logic);
                                partGraph.addResult(slice, bundleValue);
                            }
                        }
                        else
                        {
                            const auto concatSym =
                                internUniqueSymbol(partGraph,
                                                   "repcut_out_bundle_" + std::to_string(group.ownerPart) +
                                                       "_to_" + group.dstSignature);
                            const auto concatOp =
                                partGraph.createOperation(wolvrix::lib::grh::OperationKind::kConcat, concatSym);
                            for (const auto valueId : group.members)
                            {
                                auto it = valueMap.find(valueId);
                                if (it == valueMap.end())
                                {
                                    throw std::runtime_error("repcut phase-e rebuild: missing grouped output member clone value=" +
                                                             std::to_string(valueId.index));
                                }
                                partGraph.addOperand(concatOp, it->second);
                            }
                            const auto bundleSym = internUniqueSymbol(partGraph,
                                                                      "repcut_out_bundle_val_" + std::to_string(group.ownerPart) +
                                                                          "_to_" + group.dstSignature);
                            bundleValue = partGraph.createValue(bundleSym,
                                                                static_cast<int32_t>(group.totalWidth),
                                                                false,
                                                                wolvrix::lib::grh::ValueType::Logic);
                            partGraph.addResult(concatOp, bundleValue);
                        }

                        const std::string portName =
                            uniquePortName(usedPortNames, "out_bundle_to_" + group.dstSignature);
                        partGraph.bindOutputPort(portName, bundleValue);
                        info.outputPortByGroup.emplace(groupId, portName);
                    }

                    partInfos[p] = std::move(info);
                }
                catch (const std::exception &ex)
                {
                    cloneErrors[p] = ex.what();
                    cloneFailed.store(true, std::memory_order_relaxed);
                    return;
                }
            }
        };
        if (phaseEWorkerCount <= 1)
        {
            clonePartWorker();
        }
        else
        {
            std::vector<std::thread> cloneThreads;
            cloneThreads.reserve(phaseEWorkerCount - 1);
            for (std::size_t t = 1; t < phaseEWorkerCount; ++t) cloneThreads.emplace_back(clonePartWorker);
            clonePartWorker();
            for (auto &w : cloneThreads) w.join();
        }
        for (std::size_t p = 0; p < partitionOps.size(); ++p)
        {
            if (!cloneErrors[p].empty())
            {
                error(cloneErrors[p]);
                result.failed = true;
                return result;
            }
        }
        logInfo("repcut phase-e rebuild: partition graph cloning done part_graphs=" +
                std::to_string(partInfos.size()) +
                " elapsed_ms=" + std::to_string(msSince(phaseERebuildStart)));
        logInfo("repcut phase-e rebuild: boundary metadata captured values=" +
                std::to_string(boundaryValues.size()) +
                " owner_values=" + std::to_string(ownerByValue.size()) +
                " elapsed_ms=" + std::to_string(msSince(phaseERebuildStart)));

        struct PortSnapshot
        {
            std::string name;
            wolvrix::lib::grh::ValueId value;
            ValueInfo info;
        };
        struct InoutSnapshot
        {
            std::string name;
            wolvrix::lib::grh::ValueId in;
            wolvrix::lib::grh::ValueId out;
            wolvrix::lib::grh::ValueId oe;
            ValueInfo infoIn;
            ValueInfo infoOut;
            ValueInfo infoOe;
        };

        std::vector<PortSnapshot> inputSnapshot;
        std::vector<PortSnapshot> outputSnapshot;
        std::vector<InoutSnapshot> inoutSnapshot;
        inputSnapshot.reserve(graph->inputPorts().size());
        outputSnapshot.reserve(graph->outputPorts().size());
        inoutSnapshot.reserve(graph->inoutPorts().size());

        for (const auto &port : graph->inputPorts())
        {
            inputSnapshot.push_back(PortSnapshot{port.name, port.value, captureValueInfo(*graph, port.value)});
        }
        for (const auto &port : graph->outputPorts())
        {
            outputSnapshot.push_back(PortSnapshot{port.name, port.value, captureValueInfo(*graph, port.value)});
        }
        for (const auto &port : graph->inoutPorts())
        {
            InoutSnapshot snap;
            snap.name = port.name;
            snap.in = port.in;
            snap.out = port.out;
            snap.oe = port.oe;
            snap.infoIn = captureValueInfo(*graph, port.in);
            snap.infoOut = captureValueInfo(*graph, port.out);
            snap.infoOe = captureValueInfo(*graph, port.oe);
            inoutSnapshot.push_back(std::move(snap));
        }
        logInfo("repcut phase-e rebuild: top port snapshot captured inputs=" +
                std::to_string(inputSnapshot.size()) +
                " outputs=" + std::to_string(outputSnapshot.size()) +
                " inouts=" + std::to_string(inoutSnapshot.size()) +
                " elapsed_ms=" + std::to_string(msSince(phaseERebuildStart)));
        const std::size_t origTopOpsCount = graph->operations().size();
        const std::size_t origTopValuesCount = graph->values().size();
        const std::size_t origTopInputsCount = inputSnapshot.size();
        const std::size_t origTopOutputsCount = outputSnapshot.size();
        const std::size_t origTopInoutsCount = inoutSnapshot.size();

        std::vector<std::string> topAliases = design().aliasesForGraph(graph->symbol());
        bool wasTop = false;
        for (const auto &topName : design().topGraphs())
        {
            if (topName == graph->symbol())
            {
                wasTop = true;
                break;
            }
        }

        const std::string topName = graph->symbol();
        logInfo("repcut phase-e rebuild: rebuilding top graph graph=" + topName +
                " aliases=" + std::to_string(topAliases.size()) +
                " was_top=" + std::string(wasTop ? "true" : "false"));
        design().deleteGraph(topName);
        wolvrix::lib::grh::Graph &newTop = design().createGraph(topName);

        std::unordered_map<wolvrix::lib::grh::ValueId, wolvrix::lib::grh::ValueId, wolvrix::lib::grh::ValueIdHash>
            topValueBySource;

        for (const auto &port : inputSnapshot)
        {
            const std::string base = normalizePortBase(port.info.symbol, "in");
            const wolvrix::lib::grh::SymbolId sym = internUniqueSymbol(newTop, base);
            const wolvrix::lib::grh::ValueId value =
                newTop.createValue(sym, port.info.width, port.info.isSigned, port.info.type);
            if (port.info.srcLoc)
            {
                newTop.setValueSrcLoc(value, *port.info.srcLoc);
            }
            newTop.bindInputPort(port.name, value);
            topValueBySource.emplace(port.value, value);
        }

        std::unordered_map<wolvrix::lib::grh::ValueId, wolvrix::lib::grh::ValueId, wolvrix::lib::grh::ValueIdHash>
            linkValues;
        std::unordered_map<std::size_t, wolvrix::lib::grh::ValueId> groupLinkValues;
        groupLinkValues.reserve(boundaryGroups.size());
        for (std::size_t groupId = 0; groupId < boundaryGroups.size(); ++groupId)
        {
            const BoundaryPortGroup &group = boundaryGroups[groupId];
            if (group.members.empty() || group.totalWidth <= 0 || group.totalWidth > std::numeric_limits<int32_t>::max())
            {
                error("repcut phase-e rebuild: invalid grouped top link width group=" + std::to_string(groupId) +
                      " width=" + std::to_string(group.totalWidth));
                result.failed = true;
                return result;
            }

            wolvrix::lib::grh::ValueId linkVal = wolvrix::lib::grh::ValueId::invalid();
            if (group.members.size() == 1)
            {
                const auto valueId = group.members.front();
                auto vinfoIt = valueInfos.find(valueId);
                if (vinfoIt == valueInfos.end())
                {
                    continue;
                }
                const ValueInfo &vinfo = vinfoIt->second;
                const auto sym =
                    internUniqueSymbol(newTop,
                                       "repcut_link_bundle_p" + std::to_string(group.ownerPart) +
                                           "_to_" + group.dstSignature);
                linkVal = newTop.createValue(sym, static_cast<int32_t>(group.totalWidth),
                                             group.sourceLowBit < 0 && vinfo.isSigned, vinfo.type);
                if (vinfo.srcLoc)
                {
                    newTop.setValueSrcLoc(linkVal, *vinfo.srcLoc);
                }
            }
            else
            {
                const auto sym =
                    internUniqueSymbol(newTop,
                                       "repcut_link_bundle_p" + std::to_string(group.ownerPart) +
                                           "_to_" + group.dstSignature);
                linkVal = newTop.createValue(sym,
                                             static_cast<int32_t>(group.totalWidth),
                                             false,
                                             wolvrix::lib::grh::ValueType::Logic);
            }
            groupLinkValues.emplace(groupId, linkVal);
        }
        for (const auto valueId : usedByOther)
        {
            if (groupedValueMembers.contains(valueId) || (splitValues.contains(valueId) && !origOutputs.contains(valueId)))
            {
                continue;
            }
            if (ownerByValue.find(valueId) == ownerByValue.end())
            {
                continue;
            }
            auto vinfoIt = valueInfos.find(valueId);
            if (vinfoIt == valueInfos.end())
            {
                continue;
            }
            const ValueInfo &vinfo = vinfoIt->second;
            const std::string base = normalizePortBase(vinfo.symbol, "link");
            const wolvrix::lib::grh::SymbolId sym = internUniqueSymbol(newTop, "repcut_link_" + base);
            const wolvrix::lib::grh::ValueId linkVal =
                newTop.createValue(sym, vinfo.width, vinfo.isSigned, vinfo.type);
            if (vinfo.srcLoc)
            {
                newTop.setValueSrcLoc(linkVal, *vinfo.srcLoc);
            }
            linkValues.emplace(valueId, linkVal);
        }
        logInfo("repcut phase-e rebuild: top link values created cross_links=" +
                std::to_string(linkValues.size()) +
                " grouped_links=" + std::to_string(groupLinkValues.size()) +
                " elapsed_ms=" + std::to_string(msSince(phaseERebuildStart)));

        std::unordered_map<wolvrix::lib::grh::ValueId, wolvrix::lib::grh::ValueId, wolvrix::lib::grh::ValueIdHash>
            groupedTopSlices;
        auto getTopValueForSource =
            [&](wolvrix::lib::grh::ValueId sourceValue) -> std::optional<wolvrix::lib::grh::ValueId> {
            if (auto it = topValueBySource.find(sourceValue); it != topValueBySource.end())
            {
                return it->second;
            }
            if (auto it = groupedTopSlices.find(sourceValue); it != groupedTopSlices.end())
            {
                return it->second;
            }
            if (auto memberIt = groupedValueMembers.find(sourceValue); memberIt != groupedValueMembers.end())
            {
                const BoundaryPortGroupMemberInfo &memberInfo = memberIt->second;
                if (memberInfo.groupIndex >= boundaryGroups.size())
                {
                    return std::nullopt;
                }
                auto linkIt = groupLinkValues.find(memberInfo.groupIndex);
                if (linkIt == groupLinkValues.end())
                {
                    return std::nullopt;
                }
                const BoundaryPortGroup &group = boundaryGroups[memberInfo.groupIndex];
                wolvrix::lib::grh::ValueId value = wolvrix::lib::grh::ValueId::invalid();
                if (group.members.size() == 1)
                {
                    value = linkIt->second;
                }
                else
                {
                    auto vinfoIt = valueInfos.find(sourceValue);
                    if (vinfoIt == valueInfos.end())
                    {
                        return std::nullopt;
                    }
                    const ValueInfo &vinfo = vinfoIt->second;
                    const auto sliceSym = internUniqueSymbol(
                        newTop,
                        "repcut_link_slice_" +
                            normalizePortBase(vinfo.symbol, std::string("value") + std::to_string(sourceValue.index)));
                    const auto sliceOp =
                        newTop.createOperation(wolvrix::lib::grh::OperationKind::kSliceStatic, sliceSym);
                    newTop.addOperand(sliceOp, linkIt->second);
                    newTop.setAttr(sliceOp, "sliceStart", memberInfo.sliceStart);
                    newTop.setAttr(sliceOp, "sliceEnd", memberInfo.sliceEnd);
                    const auto resultSym = internUniqueSymbol(
                        newTop,
                        "repcut_link_value_" +
                            normalizePortBase(vinfo.symbol, std::string("value") + std::to_string(sourceValue.index)));
                    value = newTop.createValue(resultSym, vinfo.width, vinfo.isSigned, vinfo.type);
                    if (vinfo.srcLoc)
                    {
                        newTop.setValueSrcLoc(value, *vinfo.srcLoc);
                    }
                    newTop.addResult(sliceOp, value);
                }
                groupedTopSlices.emplace(sourceValue, value);
                topValueBySource.emplace(sourceValue, value);
                return value;
            }
            if (auto it = linkValues.find(sourceValue); it != linkValues.end())
            {
                return it->second;
            }
            return std::nullopt;
        };

        for (const auto &port : outputSnapshot)
        {
            if (auto mapped = getTopValueForSource(port.value))
            {
                newTop.bindOutputPort(port.name, *mapped);
                topValueBySource.emplace(port.value, *mapped);
                continue;
            }
            auto itTop = topValueBySource.find(port.value);
            if (itTop != topValueBySource.end())
            {
                newTop.bindOutputPort(port.name, itTop->second);
                continue;
            }

            const std::string base = normalizePortBase(port.info.symbol, "out");
            const wolvrix::lib::grh::SymbolId sym = internUniqueSymbol(newTop, base);
            const wolvrix::lib::grh::ValueId value =
                newTop.createValue(sym, port.info.width, port.info.isSigned, port.info.type);
            if (port.info.srcLoc)
            {
                newTop.setValueSrcLoc(value, *port.info.srcLoc);
            }
            newTop.bindOutputPort(port.name, value);
            topValueBySource.emplace(port.value, value);
        }

        for (const auto &port : inoutSnapshot)
        {
            const wolvrix::lib::grh::SymbolId inSym = internUniqueSymbol(newTop, normalizePortBase(port.infoIn.symbol, "in"));
            const wolvrix::lib::grh::ValueId inVal =
                newTop.createValue(inSym, port.infoIn.width, port.infoIn.isSigned, port.infoIn.type);
            if (port.infoIn.srcLoc)
            {
                newTop.setValueSrcLoc(inVal, *port.infoIn.srcLoc);
            }

            wolvrix::lib::grh::ValueId outVal;
            if (auto mapped = getTopValueForSource(port.out))
            {
                outVal = *mapped;
            }
            else
            {
                const wolvrix::lib::grh::SymbolId outSym = internUniqueSymbol(newTop, normalizePortBase(port.infoOut.symbol, "out"));
                outVal = newTop.createValue(outSym, port.infoOut.width, port.infoOut.isSigned, port.infoOut.type);
                if (port.infoOut.srcLoc)
                {
                    newTop.setValueSrcLoc(outVal, *port.infoOut.srcLoc);
                }
            }

            wolvrix::lib::grh::ValueId oeVal;
            if (auto mapped = getTopValueForSource(port.oe))
            {
                oeVal = *mapped;
            }
            else
            {
                const wolvrix::lib::grh::SymbolId oeSym = internUniqueSymbol(newTop, normalizePortBase(port.infoOe.symbol, "oe"));
                oeVal = newTop.createValue(oeSym, port.infoOe.width, port.infoOe.isSigned, port.infoOe.type);
                if (port.infoOe.srcLoc)
                {
                    newTop.setValueSrcLoc(oeVal, *port.infoOe.srcLoc);
                }
            }

            newTop.bindInoutPort(port.name, inVal, outVal, oeVal);
            topValueBySource.emplace(port.in, inVal);
            topValueBySource.emplace(port.out, outVal);
            topValueBySource.emplace(port.oe, oeVal);
        }

        std::unordered_map<wolvrix::lib::grh::ValueId, wolvrix::lib::grh::ValueId, wolvrix::lib::grh::ValueIdHash>
            undrivenTopValues;
        auto mapUndrivenInputToTop =
            [&](wolvrix::lib::grh::ValueId sourceValue) -> std::optional<wolvrix::lib::grh::ValueId> {
            if (auto it = undrivenTopValues.find(sourceValue); it != undrivenTopValues.end())
            {
                return it->second;
            }
            if (defOpByValue.find(sourceValue) != defOpByValue.end())
            {
                return std::nullopt;
            }
            auto infoIt = valueInfos.find(sourceValue);
            if (infoIt == valueInfos.end())
            {
                return std::nullopt;
            }

            const ValueInfo &vinfo = infoIt->second;
            const std::string base = normalizePortBase(vinfo.symbol, "undriven");
            const wolvrix::lib::grh::SymbolId sym = internUniqueSymbol(newTop, "repcut_undriven_" + base);
            const wolvrix::lib::grh::ValueId value = newTop.createValue(sym, vinfo.width, vinfo.isSigned, vinfo.type);
            if (vinfo.srcLoc)
            {
                newTop.setValueSrcLoc(value, *vinfo.srcLoc);
            }
            undrivenTopValues.emplace(sourceValue, value);
            topValueBySource.emplace(sourceValue, value);
            return value;
        };

        for (std::size_t p = 0; p < partInfos.size(); ++p)
        {
            PartitionGraphInfo &part = partInfos[p];
            if (!part.graph)
            {
                continue;
            }

            std::unordered_map<std::string, wolvrix::lib::grh::ValueId> inputMapping;
            std::unordered_map<std::string, wolvrix::lib::grh::ValueId> outputMapping;

            for (const auto &[sourceValue, portName] : part.inputPortByValue)
            {
                if (auto mapped = getTopValueForSource(sourceValue))
                {
                    inputMapping.emplace(portName, *mapped);
                    continue;
                }
                if (auto undrivenTop = mapUndrivenInputToTop(sourceValue))
                {
                    inputMapping.emplace(portName, *undrivenTop);
                }
            }
            for (const auto &[groupId, portName] : part.inputPortByGroup)
            {
                auto it = groupLinkValues.find(groupId);
                if (it != groupLinkValues.end())
                {
                    inputMapping.emplace(portName, it->second);
                }
            }

            for (const auto &[sourceValue, portName] : part.outputPortByValue)
            {
                if (auto mapped = getTopValueForSource(sourceValue))
                {
                    outputMapping.emplace(portName, *mapped);
                }
            }
            for (const auto &[groupId, portName] : part.outputPortByGroup)
            {
                auto it = groupLinkValues.find(groupId);
                if (it != groupLinkValues.end())
                {
                    outputMapping.emplace(portName, it->second);
                }
            }

            if (inputMapping.size() != part.graph->inputPorts().size())
            {
                constexpr std::size_t kMissingPortDiagLimit = 8;
                std::size_t missingInputCount = 0;
                for (const auto &[groupId, portName] : part.inputPortByGroup)
                {
                    if (inputMapping.find(portName) != inputMapping.end())
                    {
                        continue;
                    }
                    ++missingInputCount;
                    if (missingInputCount > kMissingPortDiagLimit)
                    {
                        continue;
                    }
                    if (groupId < boundaryGroups.size())
                    {
                        const BoundaryPortGroup &group = boundaryGroups[groupId];
                        error("repcut phase-e rebuild: missing grouped input port mapping part=" + part.graph->symbol() +
                              " port=" + portName +
                              " owner_part=" + std::to_string(group.ownerPart) +
                              " dsts=" + group.dstSignature);
                    }
                }
                for (const auto &[sourceValue, portName] : part.inputPortByValue)
                {
                    if (inputMapping.find(portName) != inputMapping.end())
                    {
                        continue;
                    }
                    ++missingInputCount;
                    if (missingInputCount > kMissingPortDiagLimit)
                    {
                        continue;
                    }

                    const bool hasTopValue = topValueBySource.find(sourceValue) != topValueBySource.end();
                    const bool hasLinkValue = linkValues.find(sourceValue) != linkValues.end();
                    const bool inUsedByOther = usedByOther.find(sourceValue) != usedByOther.end();
                    const bool isOrigInput = origInputs.find(sourceValue) != origInputs.end();
                    const bool isOrigOutput = origOutputs.find(sourceValue) != origOutputs.end();
                    auto ownerIt = ownerByValue.find(sourceValue);
                    const std::optional<uint32_t> owner =
                        (ownerIt == ownerByValue.end()) ? std::nullopt : std::optional<uint32_t>(ownerIt->second);
                    wolvrix::lib::grh::OperationId defOp = wolvrix::lib::grh::OperationId::invalid();
                    if (auto defOpIt = defOpByValue.find(sourceValue); defOpIt != defOpByValue.end())
                    {
                        defOp = defOpIt->second;
                    }
                    std::string defKindText = "<none>";
                    if (auto defKindIt = defKindByValue.find(sourceValue); defKindIt != defKindByValue.end())
                    {
                        defKindText = std::string(wolvrix::lib::grh::toString(defKindIt->second));
                    }
                    const ValueInfo &vinfo = valueInfos.at(sourceValue);

                    std::ostringstream detail;
                    detail << "repcut phase-e rebuild: missing input port mapping"
                           << " part=" << part.graph->symbol()
                           << " port=" << portName
                           << " source_value=" << formatValueId(sourceValue)
                           << " source_symbol=" << vinfo.symbol
                           << " def_op_id=" << (defOp.valid() ? std::to_string(defOp.index) : std::string("<none>"))
                           << " def_kind=" << defKindText
                           << " owner=" << (owner ? std::to_string(*owner) : std::string("<none>"))
                           << " has_top_value=" << (hasTopValue ? "true" : "false")
                           << " has_link_value=" << (hasLinkValue ? "true" : "false")
                           << " used_by_other=" << (inUsedByOther ? "true" : "false")
                           << " orig_input=" << (isOrigInput ? "true" : "false")
                           << " orig_output=" << (isOrigOutput ? "true" : "false");
                    error(detail.str());
                }
                if (missingInputCount > kMissingPortDiagLimit)
                {
                    warning("repcut phase-e rebuild: additional missing input-port mappings omitted count=" +
                            std::to_string(missingInputCount - kMissingPortDiagLimit));
                }
                error("repcut phase-e: incomplete instance input mapping for " + part.graph->symbol() +
                      " mapped=" + std::to_string(inputMapping.size()) +
                      " expected=" + std::to_string(part.graph->inputPorts().size()));
                result.failed = true;
                return result;
            }
            if (outputMapping.size() != part.graph->outputPorts().size())
            {
                constexpr std::size_t kMissingPortDiagLimit = 8;
                std::size_t missingOutputCount = 0;
                for (const auto &[groupId, portName] : part.outputPortByGroup)
                {
                    if (outputMapping.find(portName) != outputMapping.end())
                    {
                        continue;
                    }
                    ++missingOutputCount;
                    if (missingOutputCount > kMissingPortDiagLimit)
                    {
                        continue;
                    }
                    if (groupId < boundaryGroups.size())
                    {
                        const BoundaryPortGroup &group = boundaryGroups[groupId];
                        error("repcut phase-e rebuild: missing grouped output port mapping part=" + part.graph->symbol() +
                              " port=" + portName +
                              " owner_part=" + std::to_string(group.ownerPart) +
                              " dsts=" + group.dstSignature);
                    }
                }
                for (const auto &[sourceValue, portName] : part.outputPortByValue)
                {
                    if (outputMapping.find(portName) != outputMapping.end())
                    {
                        continue;
                    }
                    ++missingOutputCount;
                    if (missingOutputCount > kMissingPortDiagLimit)
                    {
                        continue;
                    }

                    const bool hasTopValue = topValueBySource.find(sourceValue) != topValueBySource.end();
                    const bool hasLinkValue = linkValues.find(sourceValue) != linkValues.end();
                    const bool inUsedByOther = usedByOther.find(sourceValue) != usedByOther.end();
                    const bool isOrigInput = origInputs.find(sourceValue) != origInputs.end();
                    const bool isOrigOutput = origOutputs.find(sourceValue) != origOutputs.end();
                    auto ownerIt = ownerByValue.find(sourceValue);
                    const std::optional<uint32_t> owner =
                        (ownerIt == ownerByValue.end()) ? std::nullopt : std::optional<uint32_t>(ownerIt->second);
                    wolvrix::lib::grh::OperationId defOp = wolvrix::lib::grh::OperationId::invalid();
                    if (auto defOpIt = defOpByValue.find(sourceValue); defOpIt != defOpByValue.end())
                    {
                        defOp = defOpIt->second;
                    }
                    std::string defKindText = "<none>";
                    if (auto defKindIt = defKindByValue.find(sourceValue); defKindIt != defKindByValue.end())
                    {
                        defKindText = std::string(wolvrix::lib::grh::toString(defKindIt->second));
                    }
                    const ValueInfo &vinfo = valueInfos.at(sourceValue);

                    std::ostringstream detail;
                    detail << "repcut phase-e rebuild: missing output port mapping"
                           << " part=" << part.graph->symbol()
                           << " port=" << portName
                           << " source_value=" << formatValueId(sourceValue)
                           << " source_symbol=" << vinfo.symbol
                           << " def_op_id=" << (defOp.valid() ? std::to_string(defOp.index) : std::string("<none>"))
                           << " def_kind=" << defKindText
                           << " owner=" << (owner ? std::to_string(*owner) : std::string("<none>"))
                           << " has_top_value=" << (hasTopValue ? "true" : "false")
                           << " has_link_value=" << (hasLinkValue ? "true" : "false")
                           << " used_by_other=" << (inUsedByOther ? "true" : "false")
                           << " orig_input=" << (isOrigInput ? "true" : "false")
                           << " orig_output=" << (isOrigOutput ? "true" : "false");
                    error(detail.str());
                }
                if (missingOutputCount > kMissingPortDiagLimit)
                {
                    warning("repcut phase-e rebuild: additional missing output-port mappings omitted count=" +
                            std::to_string(missingOutputCount - kMissingPortDiagLimit));
                }
                error("repcut phase-e: incomplete instance output mapping for " + part.graph->symbol() +
                      " mapped=" + std::to_string(outputMapping.size()) +
                      " expected=" + std::to_string(part.graph->outputPorts().size()));
                result.failed = true;
                return result;
            }

            buildInstance(newTop, part.graph->symbol(), "part_" + std::to_string(p), *part.graph, inputMapping, outputMapping);
            if (((p + 1) % 8) == 0 || (p + 1) == partInfos.size())
            {
                logInfo("repcut phase-e rebuild: instance_wiring_progress done=" +
                        std::to_string(p + 1) + "/" + std::to_string(partInfos.size()) +
                        " elapsed_ms=" + std::to_string(msSince(phaseERebuildStart)));
            }
        }
        if (!undrivenTopValues.empty())
        {
            logInfo("repcut phase-e rebuild: synthesized undriven top values count=" +
                    std::to_string(undrivenTopValues.size()));
        }
        logInfo("repcut phase-e rebuild: instance wiring done instances=" +
                std::to_string(partInfos.size()) +
                " elapsed_ms=" + std::to_string(msSince(phaseERebuildStart)));

        for (const auto &alias : topAliases)
        {
            design().registerGraphAlias(alias, newTop);
        }
        if (wasTop)
        {
            design().markAsTop(topName);
        }

        result.changed = true;

        std::ostringstream phaseEReconstructSummary;
        phaseEReconstructSummary << "repcut phase-e reconstruct: graph=" << topName
                                 << " partition_graphs=" << partInfos.size()
                                 << " cross_links=" << linkValues.size()
                                 << " grouped_links=" << groupLinkValues.size()
                                 << " grouped_values=" << groupedValueCount
                                 << " rebuild_ms=" << msSince(phaseERebuildStart);
        logInfo(phaseEReconstructSummary.str());
        const uint64_t phaseEMs = msSince(phaseEStart);

        if (!options_.keepIntermediateFiles)
        {
            std::error_code cleanupError;
            std::filesystem::remove(hmetisPath, cleanupError);
            cleanupError.clear();
            std::filesystem::remove(partitionPath, cleanupError);
            if (!effectivePartitionPath.empty() && effectivePartitionPath != partitionPath.string())
            {
                cleanupError.clear();
                std::filesystem::remove(effectivePartitionPath, cleanupError);
            }
            for (const auto &path : initialIntermediatePaths)
            {
                cleanupError.clear();
                std::filesystem::remove(path, cleanupError);
            }
        }

        std::size_t partitionWeightSum = 0;
        std::size_t partitionWeightMax = 0;
        std::size_t weightedPartitionCount = 0;
        for (const std::size_t partWeight : partitionWeights)
        {
            partitionWeightSum += partWeight;
            partitionWeightMax = std::max(partitionWeightMax, partWeight);
            weightedPartitionCount += 1;
        }
        const double partitionWeightAvg =
            (weightedPartitionCount == 0)
                ? 0.0
                : static_cast<double>(partitionWeightSum) / static_cast<double>(weightedPartitionCount);
        const double originalOverMaxWeightRatio =
            (partitionWeightMax == 0) ? 0.0 : static_cast<double>(partitionWeightSum) / static_cast<double>(partitionWeightMax);
        const double originalOverAvgWeightRatio =
            (partitionWeightAvg <= 0.0) ? 0.0 : static_cast<double>(partitionWeightSum) / partitionWeightAvg;
        const double maxWeightFractionOfOriginal =
            (partitionWeightSum == 0) ? 0.0 : static_cast<double>(partitionWeightMax) / static_cast<double>(partitionWeightSum);
        const double avgWeightFractionOfOriginal =
            (partitionWeightSum == 0) ? 0.0 : partitionWeightAvg / static_cast<double>(partitionWeightSum);
        std::ostringstream stats;
        std::size_t partitionOpsSum = 0;
        std::size_t partitionOpsMax = 0;
        std::size_t partitionGraphCount = 0;
        for (const auto &part : partInfos)
        {
            if (part.graph == nullptr)
            {
                continue;
            }
            const std::size_t partOps = part.graph->operations().size();
            partitionOpsSum += partOps;
            partitionOpsMax = std::max(partitionOpsMax, partOps);
            partitionGraphCount += 1;
        }
        const double partitionOpsAvg =
            (partitionGraphCount == 0) ? 0.0 : static_cast<double>(partitionOpsSum) / static_cast<double>(partitionGraphCount);
        const int64_t partitionOpsDelta =
            static_cast<int64_t>(partitionOpsSum) - static_cast<int64_t>(origTopOpsCount);
        const double origOverMaxOpsRatio =
            (partitionOpsMax == 0) ? 0.0 : static_cast<double>(origTopOpsCount) / static_cast<double>(partitionOpsMax);
        const double origOverAvgOpsRatio =
            (partitionOpsAvg <= 0.0) ? 0.0 : static_cast<double>(origTopOpsCount) / partitionOpsAvg;
        const double exactPartitionLoadAvg =
            finalClosureMetrics.partitionLoads.empty()
                ? 0.0
                : static_cast<double>(finalClosureMetrics.loadSum) /
                      static_cast<double>(finalClosureMetrics.partitionLoads.size());
        std::vector<AscId> topFullClosureAscs;
        if (!closureModel.fullClosureWeights.empty())
        {
            topFullClosureAscs.reserve(phaseB.ascs.size());
            for (AscId aid = 0; aid < phaseB.ascs.size(); ++aid)
            {
                topFullClosureAscs.push_back(aid);
            }
            std::sort(topFullClosureAscs.begin(), topFullClosureAscs.end(), [&](AscId lhs, AscId rhs) {
                if (closureModel.fullClosureWeights[lhs] != closureModel.fullClosureWeights[rhs])
                {
                    return closureModel.fullClosureWeights[lhs] > closureModel.fullClosureWeights[rhs];
                }
                return lhs < rhs;
            });
            constexpr std::size_t kTopFullClosureAscLimit = 16;
            if (topFullClosureAscs.size() > kTopFullClosureAscLimit)
            {
                topFullClosureAscs.resize(kTopFullClosureAscLimit);
            }
        }

        const auto appendGraphStatsJson = [&](std::ostringstream &oss,
                                              std::string_view key,
                                              std::size_t ops,
                                              std::size_t values,
                                              std::size_t inputs,
                                              std::size_t outputs,
                                              std::size_t inouts) {
            oss << ",\"" << key << "\":{"
                << "\"ops\":" << ops
                << ",\"values\":" << values
                << ",\"inputs\":" << inputs
                << ",\"outputs\":" << outputs
                << ",\"inouts\":" << inouts
                << "}";
        };
        stats << "{"
              << "\"pass\":\"repcut\""
              << ",\"graph\":\"" << escapeJson(topName) << "\""
              << ",\"weight_mode\":\"" << repcutWeightModeName(options_.weightMode) << "\""
              << ",\"cost_model\":\"" << repcutCostModelName(options_.costModel) << "\""
              << ",\"communication_weight_scale\":" << options_.communicationWeightScale
              << ",\"communication_receiver_weight_scale\":" << options_.communicationReceiverWeightScale
              << ",\"communication_value_edge_weight_scale\":" << options_.communicationValueEdgeWeightScale
              << ",\"initial_assignment\":{\"strategy\":\"" << options_.initialAssignment << "\""
              << ",\"applied\":" << (initialResult.accepted ? "true" : "false")
              << ",\"reason\":\"" << escapeJson(initialResult.reason) << "\""
              << ",\"deferred_atoms\":" << initialDeferredCount
              << ",\"core_imbalance_factor\":" << toFixedString(options_.initialCoreImbalanceFactor)
              << ",\"core_solver_ms\":" << initialCoreRunMs
              << ",\"attempts\":" << initialResult.attempts
              << ",\"receiver_cap\":" << initialResult.receiverCap
              << ",\"calls\":" << initialResult.report.totalTransfers.calls
              << ",\"bytes\":" << initialResult.report.totalTransfers.storageBytes << "}"
              << ",\"partition_count_requested\":" << options_.partitionCount
              << ",\"partition_count_observed\":" << partInfos.size()
              << ",\"asc_count\":" << phaseB.ascs.size()
              << ",\"cut_registered_memory_reads\":" << (cutRegisteredMemoryReads ? "true" : "false")
              << ",\"cuttable_mem_read_count\":" << phaseB.cuttableMemReadOps.size()
              << ",\"piece_count\":" << phaseB.pieces.size()
              << ",\"hyper_edge_count\":" << hg.edges.size()
              << ",\"mt_weight_clamp_count\":" << mtWeightClampCount
              << ",\"cross_values_total\":" << crossValues.size()
              << ",\"cross_values_need_ports\":" << crossNeedsPortCount
              << ",\"cross_links\":" << linkValues.size()
              << ",\"time_ms_total\":" << msSince(totalStart)
              << ",\"time_ms_phase_a\":" << phaseAMs
              << ",\"time_ms_phase_b\":" << phaseBMs
              << ",\"time_ms_phase_c\":" << phaseCMs
              << ",\"time_ms_phase_d\":" << phaseDMs
              << ",\"time_ms_phase_e\":" << phaseEMs
              << ",\"op_partition_stats\":{"
              << "\"original_ops\":" << origTopOpsCount
              << ",\"partition_count\":" << partitionGraphCount
              << ",\"max_partition_ops\":" << partitionOpsMax
              << ",\"avg_partition_ops\":" << toFixedString(partitionOpsAvg, 6)
              << ",\"partition_ops_sum\":" << partitionOpsSum
              << ",\"partition_ops_delta\":" << partitionOpsDelta
              << ",\"original_over_max_ops_ratio\":" << toFixedString(origOverMaxOpsRatio, 6)
              << ",\"original_over_avg_ops_ratio\":" << toFixedString(origOverAvgOpsRatio, 6)
              << "}"
              << ",\"weight_partition_stats\":{"
              << "\"original_total_weight\":" << partitionWeightSum
              << ",\"partition_count\":" << weightedPartitionCount
              << ",\"max_partition_weight\":" << partitionWeightMax
              << ",\"avg_partition_weight\":" << toFixedString(partitionWeightAvg, 6)
              << ",\"partition_weight_sum\":" << partitionWeightSum
              << ",\"original_over_max_weight_ratio\":" << toFixedString(originalOverMaxWeightRatio, 6)
              << ",\"original_over_avg_weight_ratio\":" << toFixedString(originalOverAvgWeightRatio, 6)
              << ",\"max_partition_weight_fraction_of_original\":" << toFixedString(maxWeightFractionOfOriginal, 6)
              << ",\"avg_partition_weight_fraction_of_original\":" << toFixedString(avgWeightFractionOfOriginal, 6)
              << "}";
        stats << ",\"closure_weight_stats\":{"
              << "\"referenced_unique_weight\":" << closureModel.referencedUniqueWeight
              << ",\"unreferenced_piece_weight\":" << closureModel.unreferencedPieceWeight
              << ",\"exclusive_unique_weight\":" << closureModel.exclusiveUniqueWeight
              << ",\"shared_unique_weight\":" << closureModel.sharedUniqueWeight
              << ",\"fair_share_allocated_weight\":" << closureModel.fairShareAllocatedWeight
              << ",\"fair_share_padding_weight\":" << closureModel.fairSharePaddingWeight
              << ",\"nominal_unique_target_weight\":" << nominalUniqueTargetWeight
              << ",\"max_full_closure_asc_id\":" << closureModel.maxFullClosureAscId
              << ",\"max_full_closure_weight\":" << closureModel.maxFullClosureWeight
              << ",\"overweight_full_closure_asc_count\":" << overweightFullClosureAscCount
              << ",\"exact_partition_load_sum\":" << finalClosureMetrics.loadSum
              << ",\"exact_partition_load_max\":" << finalClosureMetrics.loadMax
              << ",\"exact_partition_load_avg\":" << toFixedString(exactPartitionLoadAvg, 9)
              << ",\"compute_km1\":" << finalClosureMetrics.computeKm1
              << ",\"communication_proxy_km1\":" << finalClosureMetrics.communicationProxyKm1
              << ",\"top_full_closure_ascs\":[";
        for (std::size_t index = 0; index < topFullClosureAscs.size(); ++index)
        {
            const AscId aid = topFullClosureAscs[index];
            if (index > 0)
            {
                stats << ",";
            }
            stats << "{"
                  << "\"asc_id\":" << aid
                  << ",\"partition_id\":" << (aid < ascPartition.size() ? ascPartition[aid] : 0u)
                  << ",\"exclusive_weight\":" << closureModel.exclusiveWeights[aid]
                  << ",\"shared_incident_weight\":" << closureModel.sharedIncidentWeights[aid]
                  << ",\"full_closure_weight\":" << closureModel.fullClosureWeights[aid]
                  << ",\"fair_share_weight\":" << closureModel.fairShareWeights[aid]
                  << ",\"overweight\":"
                  << (closureModel.fullClosureWeights[aid] > nominalUniqueTargetWeight ? "true" : "false")
                  << "}";
        }
        stats << "]}";
        auto appendRefineMetricsJson = [&](const ClosureAssignmentMetrics &metrics) {
            stats << "{"
                  << "\"load_sum\":" << metrics.loadSum
                  << ",\"load_max\":" << metrics.loadMax
                  << ",\"receiver_exposure_max\":" << metrics.receiverExposureMax
                  << ",\"compute_km1\":" << metrics.computeKm1
                  << ",\"communication_proxy_km1\":" << metrics.communicationProxyKm1
                  << ",\"partition_loads\":[";
            for (std::size_t part = 0; part < metrics.partitionLoads.size(); ++part)
            {
                if (part > 0)
                {
                    stats << ",";
                }
                stats << metrics.partitionLoads[part];
            }
            stats << "],\"receiver_exposure_loads\":[";
            for (std::size_t part = 0; part < metrics.receiverExposureLoads.size(); ++part)
            {
                if (part > 0)
                {
                    stats << ",";
                }
                stats << metrics.receiverExposureLoads[part];
            }
            stats << "]}";
        };
        stats << ",\"final_assignment_metrics\":";
        appendRefineMetricsJson(finalClosureMetrics);
        stats << ",\"partition_refine_stats\":{"
              << "\"enabled\":" << (closureRefineStats.enabled ? "true" : "false")
              << ",\"applied\":" << (closureRefineStats.applied ? "true" : "false")
              << ",\"skip_reason\":\"" << escapeJson(closureRefineStats.skipReason) << "\""
              << ",\"round_count\":" << closureRefineStats.roundCount
              << ",\"move_count\":" << closureRefineStats.moveCount
              << ",\"assignment_scope\":\"" << (initialResult.accepted ? "solver_reference" : "final") << "\""
              << ",\"reference_partition_path\":\"" << escapeJson(initialReferencePath) << "\""
              << ",\"raw_partition_path\":\"" << escapeJson(rawPartitionPath) << "\""
              << ",\"effective_partition_path\":\"" << escapeJson(effectivePartitionPath) << "\""
              << ",\"before\":";
        appendRefineMetricsJson(closureRefineStats.before);
        stats << ",\"after\":";
        appendRefineMetricsJson(closureRefineStats.after);
        stats << "}";
        appendGraphStatsJson(
            stats,
            "original_top_graph_stats",
            origTopOpsCount,
            origTopValuesCount,
            origTopInputsCount,
            origTopOutputsCount,
            origTopInoutsCount);
        stats << ",\"partition_graph_stats\":[";
        bool firstPartitionStats = true;
        for (std::size_t i = 0; i < partInfos.size(); ++i)
        {
            const PartitionGraphInfo &part = partInfos[i];
            if (part.graph == nullptr)
            {
                continue;
            }
            if (!firstPartitionStats)
            {
                stats << ",";
            }
            stats << "{"
                  << "\"index\":" << i
                  << ",\"graph\":\"" << escapeJson(part.graph->symbol()) << "\""
                  << ",\"weight\":" << (i < partitionWeights.size() ? partitionWeights[i] : 0u)
                  << ",\"ops\":" << part.graph->operations().size()
                  << ",\"values\":" << part.graph->values().size()
                  << ",\"inputs\":" << part.graph->inputPorts().size()
                  << ",\"outputs\":" << part.graph->outputPorts().size()
                  << ",\"inouts\":" << part.graph->inoutPorts().size()
                  << "}";
            firstPartitionStats = false;
        }
        stats << "]";
        stats << ",\"partition_static_features\":[";
        bool firstPartitionFeature = true;
        for (std::size_t i = 0; i < partitionFeatureRecords.size(); ++i)
        {
            if (i >= partInfos.size() || partInfos[i].graph == nullptr)
            {
                continue;
            }
            const auto &record = partitionFeatureRecords[i];
            if (!firstPartitionFeature)
            {
                stats << ",";
            }
            stats << "{"
                  << "\"part_id\":" << i
                  << ",\"part_name\":\"part_" << i << "\""
                  << ",\"partition_graph_name\":\"" << escapeJson(partInfos[i].graph->symbol()) << "\""
                  << ",\"op_count\":" << record.opCount
                  << ",\"comb_op_count\":" << record.combOpCount
                  << ",\"sink_op_count\":" << record.sinkOpCount
                  << ",\"source_op_count\":" << record.sourceOpCount
                  << ",\"phase_a_node_count\":" << record.phaseANodeCount
                  << ",\"non_phase_a_op_count\":" << record.nonPhaseAOpCount
                  << ",\"operand_count\":" << record.operandCount
                  << ",\"result_count\":" << record.resultCount
                  << ",\"operand_word_count\":" << record.operandWordCount
                  << ",\"result_word_count\":" << record.resultWordCount
                  << ",\"fanout_count\":" << record.fanoutCount
                  << ",\"estimated_node_weight_sum\":" << record.estimatedNodeWeightSum
                  << ",\"cost_model_legacy_fallback_op_count\":" << record.legacyFallbackOpCount
                  << ",\"hyper_partition_weight\":" << record.hyperNodeWeight
                  << ",\"exact_referenced_closure_weight\":" << record.exactReferencedClosureWeight
                  << ",\"cross_in_value_count\":" << record.crossInValueCount
                  << ",\"cross_out_value_count\":" << record.crossOutValueCount
                  << ",\"cross_in_word_count\":" << record.crossInWordCount
                  << ",\"cross_out_word_count\":" << record.crossOutWordCount
                  << ",\"max_op_width\":" << record.maxOpWidth
                  << ",\"width_bucket_counts\":{";
            for (std::size_t bucket = 0; bucket < record.widthBucketCounts.size(); ++bucket)
            {
                if (bucket != 0)
                {
                    stats << ",";
                }
                stats << "\"" << widthBucketName(bucket) << "\":" << record.widthBucketCounts[bucket];
            }
            stats << "},\"op_kind_counts\":{";
            std::vector<std::pair<std::string, std::size_t>> kindCounts(
                record.opKindCounts.begin(), record.opKindCounts.end());
            std::sort(kindCounts.begin(), kindCounts.end(),
                      [](const auto &lhs, const auto &rhs) { return lhs.first < rhs.first; });
            for (std::size_t k = 0; k < kindCounts.size(); ++k)
            {
                if (k != 0)
                {
                    stats << ",";
                }
                stats << "\"" << escapeJson(kindCounts[k].first) << "\":" << kindCounts[k].second;
            }
            stats << "}}";
            firstPartitionFeature = false;
        }
        stats << "]}";
        const std::string statsMessage = stats.str();
        info(statsMessage);
        result.artifacts.push_back(statsMessage);
        logInfo("repcut: completed in " + std::to_string(msSince(totalStart)) + "ms");
        logInfo("repcut timing breakdown(ms): phase_a=" + std::to_string(phaseAMs) +
            " phase_b=" + std::to_string(phaseBMs) +
            " phase_c=" + std::to_string(phaseCMs) +
            " phase_d=" + std::to_string(phaseDMs) +
            " phase_e=" + std::to_string(phaseEMs));

        if (verbosity() == PassVerbosity::Debug)
        {
            debug("repcut phase-a: M0 index/adjacency ready");
            debug("repcut phase-a: M1 sink/source/comb classification ready");
            debug("repcut phase-b: ASC and piece initialization ready");
            debug("repcut phase-c: node/piece weights and hypergraph ready");
            debug("repcut phase-d: hmetis generation and mt-kahypar partitioning ready");
            debug("repcut phase-e: op partition mapping and cross-partition checks ready");
        }

        return result;
    }

} // namespace wolvrix::lib::transform
