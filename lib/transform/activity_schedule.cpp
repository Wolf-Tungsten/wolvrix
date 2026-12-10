#include "transform/activity_schedule.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "activity_shared_components.hpp"
#include "activity_shared_refinement.hpp"
#include "input_validation.hpp"

#include "core/detail/toposort.hpp"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <iomanip>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <set>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <cstdio>
#include <fstream>
#include <filesystem>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace wolvrix::lib::transform
{

    namespace
    {
        namespace grhOp = wolvrix::lib::dialect::grh::op;

        std::optional<std::string> getAttrString(const wolvrix::lib::core::Operation &op,
                                                 std::string_view key)
        {
            const auto attr = op.attr(key);
            if (!attr)
            {
                return std::nullopt;
            }
            if (const auto *value = std::get_if<std::string>(&*attr))
            {
                return *value;
            }
            return std::nullopt;
        }

        std::string escapeJsonString(std::string_view text)
        {
            std::string out;
            out.reserve(text.size() + 8);
            for (const char ch : text)
            {
                switch (ch)
                {
                case '"': out += "\\\""; break;
                case '\\': out += "\\\\"; break;
                case '\n': out += "\\n"; break;
                case '\r': out += "\\r"; break;
                case '\t': out += "\\t"; break;
                default: out.push_back(ch); break;
                }
            }
            return out;
        }

        template <typename T>
        std::optional<T> getAttrValue(const wolvrix::lib::core::Operation &op, std::string_view key)
        {
            const auto attr = op.attr(key);
            if (!attr)
            {
                return std::nullopt;
            }
            if (const auto *value = std::get_if<T>(&*attr))
            {
                return *value;
            }
            return std::nullopt;
        }

        bool isFirrtlEffect(const core::Graph &graph, core::OperationId id)
        {
            return graph.opKind(id) == grhOp::systemTask &&
                   graph.opAttrRange(id).find("firrtl.effectKind").has_value();
        }

        using ValueCanonicalMap =
            std::unordered_map<wolvrix::lib::core::ValueId, wolvrix::lib::core::ValueId, wolvrix::lib::core::ValueIdHash>;

        wolvrix::lib::core::ValueId canonicalActivityValue(wolvrix::lib::core::ValueId value,
                                                          const ValueCanonicalMap *canonicalValues)
        {
            if (canonicalValues == nullptr)
            {
                return value;
            }
            const auto it = canonicalValues->find(value);
            if (it == canonicalValues->end())
            {
                return value;
            }
            return it->second;
        }

        bool isSinkPartitionOp(const wolvrix::lib::core::Operation &op)
        {
            if (!op.results().empty())
            {
                return false;
            }
            switch (op.kind())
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

        std::string describeOp(const wolvrix::lib::core::Graph &graph,
                               wolvrix::lib::core::OperationId opId)
        {
            const wolvrix::lib::core::Operation op = graph.getOperation(opId);
            if (!op.symbolText().empty())
            {
                return std::string(op.symbolText());
            }
            std::ostringstream oss;
            oss << wolvrix::lib::core::toString(op.kind()) << "#" << opId.index;
            return oss.str();
        }

        std::string describeValue(const wolvrix::lib::core::Graph &graph,
                                  wolvrix::lib::core::ValueId value)
        {
            if (!value.valid())
            {
                return "<invalid>";
            }
            const wolvrix::lib::core::Value valueInfo = graph.getValue(value);
            std::ostringstream oss;
            if (!valueInfo.symbolText().empty())
            {
                oss << valueInfo.symbolText();
            }
            else
            {
                oss << "value#" << value.index;
            }
            oss << "(id=" << value.index << ",width=" << valueInfo.width() << ")";
            return oss.str();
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

        wolvrix::lib::core::OperationId findUniqueInstance(const wolvrix::lib::core::Graph &graph,
                                                          std::string_view instanceName)
        {
            wolvrix::lib::core::OperationId found = wolvrix::lib::core::OperationId::invalid();
            for (const auto opId : graph.operations())
            {
                const auto op = graph.getOperation(opId);
                if (op.kind() != ::wolvrix::lib::dialect::grh::op::instance)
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
                    return wolvrix::lib::core::OperationId::invalid();
                }
                found = opId;
            }
            return found;
        }

        std::optional<std::string> resolveTargetGraphName(wolvrix::lib::core::Design &design,
                                                          std::string_view path,
                                                          std::string &error)
        {
            const std::vector<std::string> segments = splitPath(path);
            if (segments.empty())
            {
                error = "activity-schedule path must not be empty";
                return std::nullopt;
            }
            if (segments.size() == 1)
            {
                if (design.findGraph(segments.front()) == nullptr)
                {
                    error = "activity-schedule graph not found: " + segments.front();
                    return std::nullopt;
                }
                return segments.front();
            }

            auto *current = design.findGraph(segments.front());
            if (current == nullptr)
            {
                error = "activity-schedule root graph not found: " + segments.front();
                return std::nullopt;
            }
            for (std::size_t i = 1; i < segments.size(); ++i)
            {
                const auto instOp = findUniqueInstance(*current, segments[i]);
                if (!instOp.valid())
                {
                    error = "activity-schedule instance not found or not unique: " + segments[i];
                    return std::nullopt;
                }
                const auto op = current->getOperation(instOp);
                const auto moduleName = getAttrString(op, "moduleName");
                if (!moduleName || moduleName->empty())
                {
                    error = "activity-schedule instance missing moduleName: " + segments[i];
                    return std::nullopt;
                }
                current = design.findGraph(*moduleName);
                if (current == nullptr)
                {
                    error = "activity-schedule target module graph not found: " + *moduleName;
                    return std::nullopt;
                }
            }
            return current->symbol();
        }

        bool isHierLikeOpKind(wolvrix::lib::core::OperationKind kind) noexcept
        {
            switch (kind)
            {
            case ::wolvrix::lib::dialect::grh::op::instance:
            case ::wolvrix::lib::dialect::grh::op::blackbox:
            case ::wolvrix::lib::dialect::grh::op::xmrRead:
            case ::wolvrix::lib::dialect::grh::op::xmrWrite:
                return true;
            default:
                return false;
            }
        }

        bool isStorageDeclOpKind(wolvrix::lib::core::OperationKind kind) noexcept
        {
            switch (kind)
            {
            case ::wolvrix::lib::dialect::grh::op::registerDecl:
            case ::wolvrix::lib::dialect::grh::op::latch:
            case ::wolvrix::lib::dialect::grh::op::dpicImport:
                return true;
            default:
                return false;
            }
        }

        bool isPartitionableOpKind(wolvrix::lib::core::OperationKind kind) noexcept
        {
            return !isStorageDeclOpKind(kind) && !isHierLikeOpKind(kind);
        }

        std::optional<std::string> stateSymbolForReadOp(const wolvrix::lib::core::Operation &op)
        {
            switch (op.kind())
            {
            case ::wolvrix::lib::dialect::grh::op::registerReadPort:
            case ::wolvrix::lib::dialect::grh::op::registerReadArrayPort:
                return getAttrString(op, "regSymbol");
            case ::wolvrix::lib::dialect::grh::op::latchReadPort:
                return getAttrString(op, "latchSymbol");
            default:
                return std::nullopt;
            }
        }

        struct ActivityScheduleBuild
        {
            ActivityScheduleSupernodeToOps supernodeToOps;
            ActivityScheduleOpToSupernode opToSupernode;
            std::vector<std::vector<uint32_t>> dag;
            ActivityScheduleValueFanout valueFanout;
            std::vector<wolvrix::lib::core::OperationKind> valueSourceKind;
            std::vector<uint32_t> valueSourceSupernode;
            ActivityScheduleTopoOrder topoOrder;
            ActivityScheduleStateReadSupernodes stateReadSupernodes;
            ActivityScheduleSupernodeKinds supernodeKinds;
            ActivityScheduleComputeNodesBySupernode computeNodesBySupernode;
        };

        std::string encodeActivityScheduleSummaryStatsJson(const ActivityScheduleSummaryStats &stats)
        {
            const auto emitCountMap = [](std::ostringstream &out,
                                         std::string_view key,
                                         const ActivityScheduleSummaryStats::KindCountMap &counts)
            {
                out << ",\"" << key << "\":{";
                bool first = true;
                for (const auto &[name, count] : counts)
                {
                    if (!first)
                    {
                        out << ",";
                    }
                    first = false;
                    out << "\"" << name << "\":" << count;
                }
                out << "}";
            };
            std::ostringstream out;
            out << std::setprecision(17);
            out << "{";
            out << "\"supernodes\":" << stats.supernodes;
            out << ",\"compute_supernodes\":" << stats.computeSupernodes;
            out << ",\"commit_supernodes\":" << stats.commitSupernodes;
            out << ",\"dag_edges\":" << stats.dagEdges;
            out << ",\"boundary_values\":" << stats.boundaryValues;
            out << ",\"boundary_activation_edges\":" << stats.boundaryActivationEdges;
            out << ",\"compute_compute_value_pairs\":" << stats.computeComputeValuePairs;
            out << ",\"compute_commit_value_pairs\":" << stats.computeCommitValuePairs;
            out << ",\"state_read_activation_edges\":" << stats.stateReadActivationEdges;
            out << ",\"memory_read_activation_edges\":" << stats.memoryReadActivationEdges;
            out << ",\"constant_activation_edges\":" << stats.constantActivationEdges;
            out << ",\"other_compute_activation_edges\":" << stats.otherComputeActivationEdges;
            out << ",\"other_compute_single_target_values\":" << stats.otherComputeSingleTargetValues;
            out << ",\"other_compute_multi_target_values\":" << stats.otherComputeMultiTargetValues;
            out << ",\"other_compute_single_target_activation_edges\":"
                << stats.otherComputeSingleTargetActivationEdges;
            out << ",\"other_compute_multi_target_activation_edges\":"
                << stats.otherComputeMultiTargetActivationEdges;
            out << ",\"other_compute_unique_supernode_pairs\":" << stats.otherComputeUniqueSupernodePairs;
            out << ",\"other_compute_duplicate_activation_edges\":" << stats.otherComputeDuplicateActivationEdges;
            out << ",\"compute_nodes\":" << stats.computeNodes;
            out << ",\"compute_node_ops_total\":" << stats.computeNodeOpsTotal;
            out << ",\"compute_node_cycle_split_iters\":" << stats.computeNodeCycleSplitIters;
            out << ",\"initial_compute_supernodes\":" << stats.initialComputeSupernodes;
            out << ",\"initial_compute_supernode_ops_total\":"
                << stats.initialComputeSupernodeOpsTotal;
            out << ",\"initial_compute_supernode_dag_edges\":"
                << stats.initialComputeSupernodeDagEdges;
            out << ",\"initial_boundary_values\":" << stats.initialBoundaryValues;
            out << ",\"initial_boundary_activation_edges\":"
                << stats.initialBoundaryActivationEdges;
            out << ",\"initial_compute_compute_value_pairs\":"
                << stats.initialComputeComputeValuePairs;
            out << ",\"initial_compute_commit_value_pairs\":"
                << stats.initialComputeCommitValuePairs;
            out << ",\"source_clones_in_compute_nodes\":" << stats.sourceClonesInComputeNodes;
            out << ",\"local_shared_compute_clones_in_compute_nodes\":"
                << stats.localSharedComputeClonesInComputeNodes;
            out << ",\"direct_source_inputs_to_commit_supernodes\":"
                << stats.directSourceInputsToCommitSupernodes;
            out << ",\"common_expr_compute_nodes\":" << stats.commonExprComputeNodes;
            out << ",\"compute_node_boundary_inputs_total\":" << stats.computeNodeBoundaryInputsTotal;
            out << ",\"compute_node_boundary_input_no_def\":" << stats.computeNodeBoundaryInputNoDef;
            out << ",\"compute_node_boundary_input_def_out_of_range\":"
                << stats.computeNodeBoundaryInputDefOutOfRange;
            out << ",\"compute_node_boundary_input_declared\":" << stats.computeNodeBoundaryInputDeclared;
            out << ",\"compute_node_boundary_declared_values\":" << stats.computeNodeBoundaryDeclaredValues;
            out << ",\"compute_node_boundary_declared_edges\":" << stats.computeNodeBoundaryDeclaredEdges;
            out << ",\"compute_node_declared_cut_violations_fixed\":"
                << stats.computeNodeDeclaredCutViolationsFixed;
            out << ",\"compute_node_declared_cut_violations_fatal\":"
                << stats.computeNodeDeclaredCutViolationsFatal;
            out << ",\"compute_node_boundary_input_source_spill\":"
                << stats.computeNodeBoundaryInputSourceSpill;
            out << ",\"compute_node_boundary_input_unsupported\":"
                << stats.computeNodeBoundaryInputUnsupported;
            out << ",\"compute_node_boundary_input_existing_owner\":"
                << stats.computeNodeBoundaryInputExistingOwner;
            out << ",\"compute_node_boundary_input_existing_common_owner\":"
                << stats.computeNodeBoundaryInputExistingCommonOwner;
            out << ",\"compute_node_boundary_input_shared\":" << stats.computeNodeBoundaryInputShared;
            out << ",\"compute_node_boundary_input_capacity\":" << stats.computeNodeBoundaryInputCapacity;
            out << ",\"compute_node_boundary_values\":" << stats.computeNodeBoundaryValues;
            out << ",\"commit_input_root_values\":" << stats.commitInputRootValues;
            out << ",\"commit_sink_ops\":" << stats.commitSinkOps;
            out << ",\"commit_event_key_runs\":" << stats.commitEventKeyRuns;
            out << ",\"commit_event_keys\":" << stats.commitEventKeys;
            out << ",\"topo_edges\":" << stats.topoEdges;
            out << ",\"graph_ops\":" << stats.graphOps;
            out << ",\"graph_values\":" << stats.graphValues;
            emitCountMap(out, "activation_edges_by_source_kind", stats.activationEdgesBySourceKind);
            emitCountMap(out, "activation_source_values_by_source_kind", stats.activationSourceValuesBySourceKind);
            emitCountMap(out,
                         "compute_node_boundary_existing_common_owner_by_kind",
                         stats.computeNodeBoundaryExistingCommonOwnerByKind);
            emitCountMap(out,
                         "compute_node_boundary_existing_common_owner_by_width_bucket",
                         stats.computeNodeBoundaryExistingCommonOwnerByWidthBucket);
            emitCountMap(out,
                         "compute_node_boundary_existing_common_owner_by_fanout_bucket",
                         stats.computeNodeBoundaryExistingCommonOwnerByFanoutBucket);
            out << "}";
            return out.str();
        }

        template <typename RewriteBuildT, typename OpDataT>
        ActivityScheduleSummaryStats buildActivityScheduleSummaryStats(const ActivityScheduleBuild &build,
                                                                       const RewriteBuildT &rewrite,
                                                                       const OpDataT &opData,
                                                                       const wolvrix::lib::core::Graph &graph)
        {
            ActivityScheduleSummaryStats stats;
            std::unordered_set<uint64_t> otherComputeUniquePairs;
            stats.supernodes = build.supernodeToOps.size();
            stats.computeNodes = rewrite.stats.computeNodes;
            stats.computeNodeOpsTotal = rewrite.stats.computeNodeOpsTotal;
            stats.computeNodeCycleSplitIters = rewrite.stats.computeNodeCycleSplitIters;
            stats.initialComputeSupernodes = rewrite.stats.initialComputeSupernodes;
            stats.initialComputeSupernodeOpsTotal =
                rewrite.stats.initialComputeSupernodeOpsTotal;
            stats.initialComputeSupernodeDagEdges =
                rewrite.stats.initialComputeSupernodeDagEdges;
            stats.initialBoundaryValues = rewrite.stats.initialBoundaryValues;
            stats.initialBoundaryActivationEdges =
                rewrite.stats.initialBoundaryActivationEdges;
            stats.initialComputeComputeValuePairs =
                rewrite.stats.initialComputeComputeValuePairs;
            stats.initialComputeCommitValuePairs =
                rewrite.stats.initialComputeCommitValuePairs;
            stats.sourceClonesInComputeNodes = rewrite.stats.sourceClonesInComputeNodes;
            stats.localSharedComputeClonesInComputeNodes =
                rewrite.stats.localSharedComputeClonesInComputeNodes;
            stats.directSourceInputsToCommitSupernodes = rewrite.stats.directSourceInputsToCommitSupernodes;
            stats.commonExprComputeNodes = rewrite.stats.commonExprComputeNodes;
            stats.computeNodeBoundaryInputsTotal = rewrite.stats.computeNodeBoundaryInputsTotal;
            stats.computeNodeBoundaryInputNoDef = rewrite.stats.computeNodeBoundaryInputNoDef;
            stats.computeNodeBoundaryInputDefOutOfRange = rewrite.stats.computeNodeBoundaryInputDefOutOfRange;
            stats.computeNodeBoundaryInputDeclared = rewrite.stats.computeNodeBoundaryInputDeclared;
            stats.computeNodeBoundaryDeclaredValues = rewrite.stats.computeNodeBoundaryDeclaredValues;
            stats.computeNodeBoundaryDeclaredEdges = rewrite.stats.computeNodeBoundaryDeclaredEdges;
            stats.computeNodeDeclaredCutViolationsFixed = rewrite.stats.computeNodeDeclaredCutViolationsFixed;
            stats.computeNodeDeclaredCutViolationsFatal = rewrite.stats.computeNodeDeclaredCutViolationsFatal;
            stats.computeNodeBoundaryInputSourceSpill = rewrite.stats.computeNodeBoundaryInputSourceSpill;
            stats.computeNodeBoundaryInputUnsupported = rewrite.stats.computeNodeBoundaryInputUnsupported;
            stats.computeNodeBoundaryInputExistingOwner = rewrite.stats.computeNodeBoundaryInputExistingOwner;
            stats.computeNodeBoundaryInputExistingCommonOwner = rewrite.stats.computeNodeBoundaryInputExistingCommonOwner;
            stats.computeNodeBoundaryInputShared = rewrite.stats.computeNodeBoundaryInputShared;
            stats.computeNodeBoundaryInputCapacity = rewrite.stats.computeNodeBoundaryInputCapacity;
            stats.computeNodeBoundaryValues = rewrite.stats.computeNodeBoundaryValues;
            stats.commitInputRootValues = rewrite.stats.commitInputRootValues;
            stats.commitSinkOps = rewrite.stats.commitSinkOps;
            stats.commitEventKeyRuns = rewrite.stats.commitEventKeyRuns;
            stats.commitEventKeys = rewrite.stats.commitEventKeys;
            stats.computeNodeBoundaryExistingCommonOwnerByKind =
                rewrite.stats.computeNodeBoundaryExistingCommonOwnerByKind;
            stats.computeNodeBoundaryExistingCommonOwnerByWidthBucket =
                rewrite.stats.computeNodeBoundaryExistingCommonOwnerByWidthBucket;
            stats.computeNodeBoundaryExistingCommonOwnerByFanoutBucket =
                rewrite.stats.computeNodeBoundaryExistingCommonOwnerByFanoutBucket;
            stats.topoEdges = opData.topoEdges.size();
            stats.graphOps = graph.operations().size();
            stats.graphValues = graph.values().size();
            for (const auto kind : build.supernodeKinds)
            {
                if (kind == ActivityScheduleSupernodeKind::Compute)
                {
                    ++stats.computeSupernodes;
                }
                else if (kind == ActivityScheduleSupernodeKind::Commit)
                {
                    ++stats.commitSupernodes;
                }
            }
            for (const auto &succs : build.dag)
            {
                stats.dagEdges += succs.size();
            }
            for (std::size_t valueIndex = 0; valueIndex < build.valueFanout.size(); ++valueIndex)
            {
                const auto &fanout = build.valueFanout[valueIndex];
                if (fanout.empty())
                {
                    continue;
                }
                ++stats.boundaryValues;
                stats.boundaryActivationEdges += fanout.size();
                const std::string sourceKindName =
                    valueIndex + 1 < build.valueSourceKind.size()
                        ? std::string(wolvrix::lib::core::toString(build.valueSourceKind[valueIndex + 1]))
                        : std::string("unknown");
                stats.activationEdgesBySourceKind[sourceKindName] += fanout.size();
                stats.activationSourceValuesBySourceKind[sourceKindName] += 1;
                if (valueIndex + 1 < build.valueSourceKind.size())
                {
                    switch (build.valueSourceKind[valueIndex + 1])
                    {
                    case ::wolvrix::lib::dialect::grh::op::registerReadPort:
                    case ::wolvrix::lib::dialect::grh::op::latchReadPort:
                        stats.stateReadActivationEdges += fanout.size();
                        break;
                    case ::wolvrix::lib::dialect::grh::op::registerReadArrayPort:
                        stats.memoryReadActivationEdges += fanout.size();
                        break;
                    case ::wolvrix::lib::dialect::grh::op::constant:
                        stats.constantActivationEdges += fanout.size();
                        break;
                    default:
                        stats.otherComputeActivationEdges += fanout.size();
                        if (fanout.size() <= 1)
                        {
                            ++stats.otherComputeSingleTargetValues;
                            stats.otherComputeSingleTargetActivationEdges += fanout.size();
                        }
                        else
                        {
                            ++stats.otherComputeMultiTargetValues;
                            stats.otherComputeMultiTargetActivationEdges += fanout.size();
                        }
                        break;
                    }
                }
                else
                {
                    stats.otherComputeActivationEdges += fanout.size();
                    if (fanout.size() <= 1)
                    {
                        ++stats.otherComputeSingleTargetValues;
                        stats.otherComputeSingleTargetActivationEdges += fanout.size();
                    }
                    else
                    {
                        ++stats.otherComputeMultiTargetValues;
                        stats.otherComputeMultiTargetActivationEdges += fanout.size();
                    }
                }
                const bool isOtherCompute =
                    valueIndex + 1 >= build.valueSourceKind.size() ||
                    (build.valueSourceKind[valueIndex + 1] != ::wolvrix::lib::dialect::grh::op::registerReadPort &&
                     build.valueSourceKind[valueIndex + 1] != ::wolvrix::lib::dialect::grh::op::latchReadPort &&
                     build.valueSourceKind[valueIndex + 1] != ::wolvrix::lib::dialect::grh::op::registerReadArrayPort &&
                     build.valueSourceKind[valueIndex + 1] != ::wolvrix::lib::dialect::grh::op::constant);
                const uint32_t sourceSupernode =
                    valueIndex + 1 < build.valueSourceSupernode.size() ? build.valueSourceSupernode[valueIndex + 1]
                                                                       : kInvalidActivitySupernodeId;
                for (const auto targetSupernode : fanout)
                {
                    if (targetSupernode >= build.supernodeKinds.size())
                    {
                        continue;
                    }
                    if (isOtherCompute && sourceSupernode != kInvalidActivitySupernodeId)
                    {
                        const uint64_t packed =
                            (static_cast<uint64_t>(sourceSupernode) << 32) | targetSupernode;
                        otherComputeUniquePairs.insert(packed);
                    }
                    if (build.supernodeKinds[targetSupernode] == ActivityScheduleSupernodeKind::Compute)
                    {
                        ++stats.computeComputeValuePairs;
                    }
                    else if (build.supernodeKinds[targetSupernode] == ActivityScheduleSupernodeKind::Commit)
                    {
                        ++stats.computeCommitValuePairs;
                    }
                }
            }
            stats.otherComputeUniqueSupernodePairs = otherComputeUniquePairs.size();
            if (stats.otherComputeActivationEdges >= stats.otherComputeUniqueSupernodePairs)
            {
                stats.otherComputeDuplicateActivationEdges =
                    stats.otherComputeActivationEdges - stats.otherComputeUniqueSupernodePairs;
            }
            return stats;
        }
        struct ActivityOpData
        {
            std::vector<wolvrix::lib::core::OperationId> topoOps;
            std::vector<core::OperationId> orderedFirrtlEffects;
            std::vector<wolvrix::lib::core::SymbolId> topoSymbols;
            std::vector<wolvrix::lib::core::OperationKind> topoKinds;
            std::vector<uint8_t> topoSinkOnly;
            std::vector<std::pair<uint32_t, uint32_t>> topoEdges;
            std::vector<uint32_t> topoPosByOpIndex;
            std::size_t maxOpIndex = 0;
        };

        bool topoLessOp(const ActivityOpData &opData,
                        wolvrix::lib::core::OperationId lhs,
                        wolvrix::lib::core::OperationId rhs);

        struct SinkPartition
        {
            std::vector<std::vector<uint32_t>> clusters;
            ActivityScheduleCommitLocalityGroupByOp localityGroupByOp;
            uint32_t localityGroupCount = 0;
        };

        struct ComputeNodeMaterializePerfStats
        {
            struct CoarsenIteration
            {
                std::size_t iteration = 0;
                std::size_t clusters = 0;
                std::size_t clusterDelta = 0;
                bool changed = false;
                bool out1Changed = false;
                bool in1Changed = false;
                bool siblingsChanged = false;
                bool tailStopped = false;
                std::uint64_t elapsedMs = 0;
            };

            std::uint64_t initClustersMs = 0;
            std::uint64_t topoBeforeCoarsenMs = 0;
            std::uint64_t coarsenMs = 0;
            std::uint64_t topoAfterCoarsenMs = 0;
            std::uint64_t buildClusterViewMs = 0;
            std::uint64_t dpSegmentMs = 0;
            std::uint64_t flattenSegmentsMs = 0;
            std::uint64_t buildFinalSupernodesMs = 0;
            std::uint64_t buildFinalDagMs = 0;
            std::uint64_t buildStateReadSetsMs = 0;
            std::uint64_t finalTopoMs = 0;
            std::size_t clustersBeforeCoarsen = 0;
            std::size_t clustersAfterCoarsen = 0;
            std::size_t coarsenIterations = 0;
            std::size_t coarsenOut1Merges = 0;
            std::size_t coarsenIn1Merges = 0;
            std::size_t coarsenSiblingMerges = 0;
            std::size_t segments = 0;
            std::size_t computeSupernodes = 0;
            std::size_t splitOversizeComputeNodes = 0;
            std::size_t splitOversizeComputeNodeSupernodes = 0;
            bool coarsenTailStopped = false;
            std::size_t coarsenTailIterations = 0;
            std::vector<CoarsenIteration> coarsenIterationStats;
        };

        std::vector<uint32_t> findCyclePath(const std::vector<std::vector<uint32_t>> &dag)
        {
            std::vector<uint8_t> color(dag.size(), 0U);
            std::vector<uint32_t> stack;
            std::vector<uint32_t> stackIndex(dag.size(), kInvalidActivitySupernodeId);
            std::vector<uint32_t> cycle;

            const auto dfs = [&](auto &&self, uint32_t node) -> bool
            {
                color[node] = 1U;
                stackIndex[node] = static_cast<uint32_t>(stack.size());
                stack.push_back(node);
                for (const auto succ : dag[node])
                {
                    if (succ >= dag.size())
                    {
                        continue;
                    }
                    if (color[succ] == 0U)
                    {
                        if (self(self, succ))
                        {
                            return true;
                        }
                        continue;
                    }
                    if (color[succ] == 1U)
                    {
                        const uint32_t begin = stackIndex[succ];
                        cycle.assign(stack.begin() + begin, stack.end());
                        cycle.push_back(succ);
                        return true;
                    }
                }
                stackIndex[node] = kInvalidActivitySupernodeId;
                stack.pop_back();
                color[node] = 2U;
                return false;
            };

            for (uint32_t node = 0; node < dag.size(); ++node)
            {
                if (color[node] == 0U && dfs(dfs, node))
                {
                    break;
                }
            }
            return cycle;
        }


        constexpr std::size_t kComputeNodeCoarsenTailLargeClusterThreshold = 100000;
        constexpr std::size_t kComputeNodeCoarsenTailMaxClusterDeltaExclusive = 1024;
        constexpr std::size_t kComputeNodeCoarsenTailMaxConsecutiveIters = 3;

        std::uint64_t elapsedMs(const std::chrono::steady_clock::time_point &start) noexcept
        {
            return static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - start)
                    .count());
        }

        struct DisjointSet
        {
            explicit DisjointSet(std::size_t count)
                : parent(count), size(count, 1)
            {
                std::iota(parent.begin(), parent.end(), 0);
            }

            uint32_t find(uint32_t node)
            {
                uint32_t root = node;
                while (parent[root] != root)
                {
                    root = parent[root];
                }
                while (parent[node] != node)
                {
                    const uint32_t next = parent[node];
                    parent[node] = root;
                    node = next;
                }
                return root;
            }

            bool unite(uint32_t lhs, uint32_t rhs)
            {
                lhs = find(lhs);
                rhs = find(rhs);
                if (lhs == rhs)
                {
                    return false;
                }
                if (size[lhs] < size[rhs])
                {
                    std::swap(lhs, rhs);
                }
                parent[rhs] = lhs;
                size[lhs] += size[rhs];
                return true;
            }

            std::vector<uint32_t> parent;
            std::vector<uint32_t> size;
        };

        ActivityOpData buildActivityOpData(const wolvrix::lib::core::Graph &graph,
                                           std::string &error)
        {
            ActivityOpData data;

            for (const auto opId : graph.operations())
            {
                data.maxOpIndex = std::max<std::size_t>(data.maxOpIndex, opId.index);
            }

            std::vector<wolvrix::lib::core::OperationId> eligibleOps;
            eligibleOps.reserve(graph.operations().size());
            for (const auto opId : graph.operations())
            {
                if (isPartitionableOpKind(graph.opKind(opId)))
                {
                    eligibleOps.push_back(opId);
                    if (isFirrtlEffect(graph, opId))
                    {
                        data.orderedFirrtlEffects.push_back(opId);
                    }
                }
            }

            data.topoPosByOpIndex.assign(data.maxOpIndex + 1, kInvalidActivitySupernodeId);
            if (eligibleOps.empty())
            {
                return data;
            }

            std::vector<uint8_t> eligibleByOpIndex(data.maxOpIndex + 1, 0);
            for (const auto opId : eligibleOps)
            {
                eligibleByOpIndex[opId.index] = 1;
            }

            wolvrix::lib::core::detail::TopoDag<wolvrix::lib::core::OperationId, wolvrix::lib::core::OperationIdHash> topoDag;
            topoDag.reserveNodes(eligibleOps.size());
            for (const auto opId : eligibleOps)
            {
                topoDag.addNode(opId);
            }

            std::vector<std::pair<wolvrix::lib::core::OperationId, wolvrix::lib::core::OperationId>> opEdges;
            opEdges.reserve(eligibleOps.size() * 2);
            for (const auto opId : eligibleOps)
            {
                for (const auto operand : graph.opOperands(opId))
                {
                    const auto defOp = graph.valueDef(operand);
                    if (!defOp.valid())
                    {
                        continue;
                    }
                    if (defOp.index >= eligibleByOpIndex.size() || eligibleByOpIndex[defOp.index] == 0)
                    {
                        continue;
                    }
                    topoDag.addEdge(defOp, opId);
                    opEdges.emplace_back(defOp, opId);
                }
            }

            try
            {
                const auto layers = topoDag.toposort();
                for (const auto &layer : layers)
                {
                    data.topoOps.insert(data.topoOps.end(), layer.begin(), layer.end());
                }
            }
            catch (const std::exception &ex)
            {
                error = std::string("activity-schedule topo failed: ") + ex.what();
                return data;
            }

            if (data.topoOps.size() != eligibleOps.size())
            {
                error = "activity-schedule topo failed: combinational dependency cycle detected";
                data.topoOps.clear();
                return data;
            }

            data.topoSymbols.reserve(data.topoOps.size());
            data.topoKinds.reserve(data.topoOps.size());
            data.topoSinkOnly.reserve(data.topoOps.size());
            for (std::size_t pos = 0; pos < data.topoOps.size(); ++pos)
            {
                const auto opId = data.topoOps[pos];
                data.topoPosByOpIndex[opId.index] = static_cast<uint32_t>(pos);
                data.topoSymbols.push_back(graph.operationSymbol(opId));
                data.topoKinds.push_back(graph.opKind(opId));
                data.topoSinkOnly.push_back(isSinkPartitionOp(graph.getOperation(opId)) ? 1U : 0U);
            }

            data.topoEdges.reserve(opEdges.size());
            for (const auto &[srcOp, dstOp] : opEdges)
            {
                const uint32_t srcPos = data.topoPosByOpIndex[srcOp.index];
                const uint32_t dstPos = data.topoPosByOpIndex[dstOp.index];
                if (srcPos == kInvalidActivitySupernodeId || dstPos == kInvalidActivitySupernodeId)
                {
                    continue;
                }
                data.topoEdges.emplace_back(srcPos, dstPos);
            }
            std::sort(data.topoEdges.begin(), data.topoEdges.end());
            data.topoEdges.erase(std::unique(data.topoEdges.begin(), data.topoEdges.end()),
                                 data.topoEdges.end());

            return data;
        }

        std::string normalizedSinkEventKey(const wolvrix::lib::core::Graph &graph,
                                           const wolvrix::lib::core::Operation &op,
                                           const ValueCanonicalMap *canonicalValues)
        {
            const auto edges =
                getAttrValue<std::vector<std::string>>(op, "eventEdge").value_or(std::vector<std::string>{});
            if (edges.empty())
            {
                return "none";
            }

            const auto operands = op.operands();
            std::size_t eventStart = operands.size();
            switch (op.kind())
            {
            case ::wolvrix::lib::dialect::grh::op::registerWritePort:
            case ::wolvrix::lib::dialect::grh::op::registerWriteMaskPort:
            case ::wolvrix::lib::dialect::grh::op::registerWriteArrayPort:
            case ::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort:
            case ::wolvrix::lib::dialect::grh::op::latchWritePort:
            {
                // grh.registerFillPort intentionally stays in the default
                // ("opaque") bucket, mirroring the retired kMemoryFillPort.
                const std::optional<std::size_t> start =
                    ::wolvrix::lib::dialect::grh::firstEventOperandIndex(op);
                if (!start)
                {
                    return "opaque";
                }
                eventStart = *start;
                break;
            }
            case ::wolvrix::lib::dialect::grh::op::systemTask:
            case ::wolvrix::lib::dialect::grh::op::dpicCall:
                eventStart = operands.size() >= edges.size() ? operands.size() - edges.size() : operands.size();
                break;
            default:
                return "opaque";
            }

            const std::size_t safeStart = std::min(eventStart, operands.size());
            const std::size_t eventCount = std::min(edges.size(), operands.size() - safeStart);
            if (eventCount == 0)
            {
                return "none";
            }

            std::vector<std::string> parts;
            parts.reserve(eventCount);
            for (std::size_t i = 0; i < eventCount; ++i)
            {
                std::string edge = edges[i];
                if (edge.empty())
                {
                    edge = "any";
                }
                const auto canonicalValue = canonicalActivityValue(operands[safeStart + i], canonicalValues);
                parts.push_back(edge + ":" + std::to_string(canonicalValue.index));
            }
            std::sort(parts.begin(), parts.end());
            parts.erase(std::unique(parts.begin(), parts.end()), parts.end());

            std::ostringstream key;
            key << "ev";
            for (const auto &part : parts)
            {
                key << "|" << part;
            }
            return key.str();
        }

        void orderWritersInCluster(
            const wolvrix::lib::core::Graph &graph,
            const ActivityOpData &opData,
            std::vector<uint32_t> &positions)
        {
            if (positions.size() < 2)
            {
                return;
            }
            struct Writer
            {
                std::size_t slot;
                uint32_t topoPosition;
                int64_t order;
            };
            std::unordered_map<std::string_view, std::vector<Writer>> writersByState;
            for (std::size_t slot = 0; slot < positions.size(); ++slot)
            {
                const uint32_t topoPosition = positions[slot];
                const auto op = opData.topoOps[topoPosition];
                const auto attrs = graph.opAttrRange(op);
                const auto orderAttr = attrs.find("writerOrder");
                const bool latch = graph.opKind(op) == ::wolvrix::lib::dialect::grh::op::latchWritePort;
                const auto symbolAttr = attrs.find(latch ? "latchSymbol" : "regSymbol");
                if (!orderAttr || !symbolAttr)
                {
                    continue;
                }
                const auto order = orderAttr->value().get<int64_t>();
                const auto symbol = symbolAttr->value().get<std::string>();
                if (order && symbol)
                {
                    writersByState[*symbol].push_back({slot, topoPosition, *order});
                }
            }
            for (auto &[_, writers] : writersByState)
            {
                if (writers.size() < 2)
                {
                    continue;
                }
                std::vector<std::size_t> slots;
                slots.reserve(writers.size());
                for (const Writer &writer : writers)
                {
                    slots.push_back(writer.slot);
                }
                std::stable_sort(writers.begin(), writers.end(), [](const Writer &lhs, const Writer &rhs)
                {
                    return lhs.order < rhs.order;
                });
                for (std::size_t i = 0; i < slots.size(); ++i)
                {
                    positions[slots[i]] = writers[i].topoPosition;
                }
            }
        }

        std::optional<wolvrix::lib::core::ValueId> sinkUpdateCondValue(const wolvrix::lib::core::Operation &op)
        {
            switch (op.kind())
            {
            case ::wolvrix::lib::dialect::grh::op::registerWritePort:
            case ::wolvrix::lib::dialect::grh::op::registerWriteMaskPort:
            case ::wolvrix::lib::dialect::grh::op::registerWriteArrayPort:
            case ::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort:
            case ::wolvrix::lib::dialect::grh::op::latchWritePort:
                break;
            default:
                return std::nullopt;
            }

            const auto operands = op.operands();
            if (operands.empty())
            {
                return std::nullopt;
            }
            return operands[0];
        }

        std::string normalizedSinkEventGuardKey(const wolvrix::lib::core::Graph &graph,
                                                const wolvrix::lib::core::Operation &op,
                                                wolvrix::lib::core::OperationId opId,
                                                const ValueCanonicalMap *canonicalValues)
        {
            std::ostringstream key;
            key << normalizedSinkEventKey(graph, op, canonicalValues);
            const auto updateCond = sinkUpdateCondValue(op);
            if (!updateCond)
            {
                key << "|guard:opaque:" << static_cast<int>(op.kind());
                if (!op.symbolText().empty())
                {
                    key << ":" << op.symbolText();
                }
                key << ":" << opId.index;
                return key.str();
            }

            const auto canonicalCond = canonicalActivityValue(*updateCond, canonicalValues);
            key << "|guard:" << canonicalCond.index;
            return key.str();
        }

        SinkPartition buildEventClusteredSinkPartition(const wolvrix::lib::core::Graph &graph,
                                                       const ActivityOpData &opData,
                                                       const std::vector<uint32_t> &topoPositions,
                                                       std::size_t maxSize,
                                                       const ValueCanonicalMap *canonicalValues,
                                                       bool groupByGuard)
        {
            SinkPartition partition;
            if (topoPositions.empty())
            {
                return partition;
            }
            partition.localityGroupByOp.assign(opData.maxOpIndex, kInvalidActivitySupernodeId);
            const auto recordLocalityGroup = [&](const std::vector<uint32_t> &positions)
            {
                const uint32_t group = partition.localityGroupCount++;
                for (const uint32_t topoPosition : positions)
                {
                    const auto op = opData.topoOps[topoPosition];
                    partition.localityGroupByOp[op.index - 1] = group;
                }
            };

            const std::size_t chunkSize = maxSize == 0 ? topoPositions.size() : maxSize;

            if (groupByGuard)
            {
                constexpr std::size_t kMaxGuardEventMergeOps = 4096;
                const std::size_t mergeLimit =
                    maxSize == 0 ? kMaxGuardEventMergeOps : std::min(maxSize, kMaxGuardEventMergeOps);

                struct EventGuardBuckets
                {
                    std::vector<std::string> guardOrder;
                    std::unordered_map<std::string, std::vector<uint32_t>> positionsByGuard;
                };

                std::vector<std::string> eventOrder;
                std::unordered_map<std::string, EventGuardBuckets> bucketsByEvent;
                eventOrder.reserve(topoPositions.size());
                bucketsByEvent.reserve(topoPositions.size());
                for (const uint32_t topoPos : topoPositions)
                {
                    const auto opId = opData.topoOps[topoPos];
                    const auto op = graph.getOperation(opId);
                    const std::string eventKey = normalizedSinkEventKey(graph, op, canonicalValues);
                    const std::string guardKey = normalizedSinkEventGuardKey(graph, op, opId, canonicalValues);

                    auto [eventIt, eventInserted] = bucketsByEvent.try_emplace(eventKey);
                    if (eventInserted)
                    {
                        eventOrder.push_back(eventKey);
                        eventIt->second.positionsByGuard.reserve(4);
                    }

                    auto &eventBuckets = eventIt->second;
                    auto [guardIt, guardInserted] = eventBuckets.positionsByGuard.try_emplace(guardKey);
                    if (guardInserted)
                    {
                        eventBuckets.guardOrder.push_back(guardKey);
                    }
                    guardIt->second.push_back(topoPos);
                }

                partition.clusters.reserve(eventOrder.size());
                for (const auto &eventKey : eventOrder)
                {
                    const auto eventIt = bucketsByEvent.find(eventKey);
                    if (eventIt == bucketsByEvent.end())
                    {
                        continue;
                    }
                    const auto &eventBuckets = eventIt->second;
                    std::vector<std::vector<uint32_t>> localityGroups;
                    std::vector<uint32_t> positions;
                    auto flushPositions = [&]()
                    {
                        if (positions.empty())
                        {
                            return;
                        }
                        localityGroups.push_back(std::move(positions));
                        positions = {};
                    };
                    for (const auto &guardKey : eventBuckets.guardOrder)
                    {
                        const auto guardIt = eventBuckets.positionsByGuard.find(guardKey);
                        if (guardIt == eventBuckets.positionsByGuard.end())
                        {
                            continue;
                        }
                        std::vector<uint32_t> guardPositions = guardIt->second;
                        if (guardPositions.empty())
                        {
                            continue;
                        }
                        if (guardPositions.size() > mergeLimit)
                        {
                            flushPositions();
                            localityGroups.push_back(std::move(guardPositions));
                            continue;
                        }
                        if (!positions.empty() && positions.size() + guardPositions.size() > mergeLimit)
                        {
                            flushPositions();
                        }
                        positions.insert(positions.end(), guardPositions.begin(), guardPositions.end());
                    }
                    flushPositions();

                    for (const auto &group : localityGroups)
                    {
                        recordLocalityGroup(group);
                    }
                    if (maxSize <= mergeLimit)
                    {
                        for (auto &group : localityGroups)
                        {
                            orderWritersInCluster(graph, opData, group);
                            partition.clusters.push_back(std::move(group));
                        }
                        continue;
                    }
                    for (auto &group : localityGroups)
                    {
                        if (!positions.empty() && positions.size() + group.size() > maxSize)
                        {
                            orderWritersInCluster(graph, opData, positions);
                            partition.clusters.push_back(std::move(positions));
                            positions = {};
                        }
                        if (positions.empty())
                        {
                            positions = std::move(group);
                        }
                        else
                        {
                            positions.insert(positions.end(), group.begin(), group.end());
                        }
                    }
                    if (!positions.empty())
                    {
                        orderWritersInCluster(graph, opData, positions);
                        partition.clusters.push_back(std::move(positions));
                    }
                }

                return partition;
            }

            const std::size_t clusterReserve = (topoPositions.size() + chunkSize - 1) / chunkSize;
            partition.clusters.reserve(clusterReserve);

            std::vector<std::string> keyOrder;
            std::unordered_map<std::string, std::vector<uint32_t>> positionsByKey;
            keyOrder.reserve(topoPositions.size());
            positionsByKey.reserve(topoPositions.size());
            for (const uint32_t topoPos : topoPositions)
            {
                const auto opId = opData.topoOps[topoPos];
                const auto op = graph.getOperation(opId);
                const std::string key = normalizedSinkEventKey(graph, op, canonicalValues);
                auto [it, inserted] = positionsByKey.try_emplace(key);
                if (inserted)
                {
                    keyOrder.push_back(key);
                }
                it->second.push_back(topoPos);
            }

            for (const auto &key : keyOrder)
            {
                const auto it = positionsByKey.find(key);
                if (it == positionsByKey.end())
                {
                    continue;
                }
                const auto &positions = it->second;
                for (std::size_t start = 0; start < positions.size();)
                {
                    const std::size_t end = start + std::min(chunkSize, positions.size() - start);
                    std::vector<uint32_t> cluster(positions.begin() + start, positions.begin() + end);
                    recordLocalityGroup(cluster);
                    orderWritersInCluster(graph, opData, cluster);
                    partition.clusters.push_back(std::move(cluster));
                    start = end;
                }
            }

            return partition;
        }

        struct ComputeNodeRewriteStats
        {
            using KindCountMap = ActivityScheduleSummaryStats::KindCountMap;

            std::size_t computeNodes = 0;
            std::size_t computeNodeOpsTotal = 0;
            std::size_t computeNodeCycleSplitIters = 0;
            std::size_t initialComputeSupernodes = 0;
            std::size_t initialComputeSupernodeOpsTotal = 0;
            std::size_t initialComputeSupernodeDagEdges = 0;
            std::size_t initialBoundaryValues = 0;
            std::size_t initialBoundaryActivationEdges = 0;
            std::size_t initialComputeComputeValuePairs = 0;
            std::size_t initialComputeCommitValuePairs = 0;
            std::size_t sourceClonesInComputeNodes = 0;
            std::size_t localSharedComputeClonesInComputeNodes = 0;
            std::size_t directSourceInputsToCommitSupernodes = 0;
            std::size_t commonExprComputeNodes = 0;
            std::size_t computeNodeBoundaryInputsTotal = 0;
            std::size_t computeNodeBoundaryInputNoDef = 0;
            std::size_t computeNodeBoundaryInputDefOutOfRange = 0;
            std::size_t computeNodeBoundaryInputDeclared = 0;
            std::size_t computeNodeBoundaryDeclaredValues = 0;
            std::size_t computeNodeBoundaryDeclaredEdges = 0;
            std::size_t computeNodeDeclaredCutViolationsFixed = 0;
            std::size_t computeNodeDeclaredCutViolationsFatal = 0;
            std::size_t computeNodeBoundaryInputSourceSpill = 0;
            std::size_t computeNodeBoundaryInputUnsupported = 0;
            std::size_t computeNodeBoundaryInputExistingOwner = 0;
            std::size_t computeNodeBoundaryInputExistingCommonOwner = 0;
            std::size_t computeNodeBoundaryInputShared = 0;
            std::size_t computeNodeBoundaryInputCapacity = 0;
            std::size_t computeNodeBoundaryValues = 0;
            std::size_t commitInputRootValues = 0;
            std::size_t commitSinkOps = 0;
            std::size_t commitEventKeyRuns = 0;
            std::size_t commitEventKeys = 0;
            KindCountMap computeNodeBoundaryExistingCommonOwnerByKind;
            KindCountMap computeNodeBoundaryExistingCommonOwnerByWidthBucket;
            KindCountMap computeNodeBoundaryExistingCommonOwnerByFanoutBucket;
        };

        struct ComputeNode
        {
            std::vector<wolvrix::lib::core::OperationId> ops;
            std::vector<wolvrix::lib::core::ValueId> boundaryInputs;
            bool commonExpr = false;
        };

        struct CommitNode
        {
            std::vector<wolvrix::lib::core::OperationId> ops;
            std::vector<wolvrix::lib::core::ValueId> inputValues;
        };

        struct ComputeRewriteBuild
        {
            std::vector<ComputeNode> computeNodes;
            std::vector<CommitNode> commitNodes;
            std::vector<core::OperationId> orderedFirrtlEffects;
            std::vector<std::vector<uint32_t>> computeDag;
            std::vector<uint32_t> computeTopoOrder;
            std::vector<uint32_t> computeNodeOfOp;
            ActivityScheduleCommitLocalityGroupByOp commitLocalityGroupByOp;
            uint32_t commitLocalityGroupCount = 0;
            ValueCanonicalMap canonicalValues;
            bool declaredValueComputeNodeBoundary = false;
            ComputeNodeRewriteStats stats;
        };

        const char *activitySupernodeKindName(ActivityScheduleSupernodeKind kind) noexcept
        {
            switch (kind)
            {
            case ActivityScheduleSupernodeKind::Compute:
                return "compute";
            case ActivityScheduleSupernodeKind::Commit:
                return "commit";
            }
            return "unknown";
        }

        void appendFinalSupernodeSummary(std::ostringstream &oss,
                                         const wolvrix::lib::core::Graph &graph,
                                         const ComputeRewriteBuild &rewrite,
                                         const ActivityScheduleBuild &build,
                                         const std::vector<std::vector<uint32_t>> &computeNodesBySupernode,
                                         uint32_t supernodeId)
        {
            oss << "supernode=" << supernodeId;
            if (supernodeId < build.supernodeKinds.size())
            {
                oss << "(" << activitySupernodeKindName(build.supernodeKinds[supernodeId]) << ")";
            }
            if (supernodeId < computeNodesBySupernode.size() && !computeNodesBySupernode[supernodeId].empty())
            {
                oss << " computeNodes=[";
                const auto &nodes = computeNodesBySupernode[supernodeId];
                const std::size_t limit = std::min<std::size_t>(nodes.size(), 8);
                for (std::size_t i = 0; i < limit; ++i)
                {
                    if (i != 0)
                    {
                        oss << ",";
                    }
                    const uint32_t computeNodeId = nodes[i];
                    oss << computeNodeId;
                    if (computeNodeId < rewrite.computeNodes.size())
                    {
                        oss << ":ops=" << rewrite.computeNodes[computeNodeId].ops.size();
                        if (rewrite.computeNodes[computeNodeId].commonExpr)
                        {
                            oss << ":common";
                        }
                    }
                }
                if (nodes.size() > limit)
                {
                    oss << ",...";
                }
                oss << "]";
            }
            if (supernodeId < build.supernodeToOps.size())
            {
                const auto &ops = build.supernodeToOps[supernodeId];
                oss << " ops=[";
                const std::size_t limit = std::min<std::size_t>(ops.size(), 6);
                for (std::size_t i = 0; i < limit; ++i)
                {
                    if (i != 0)
                    {
                        oss << ",";
                    }
                    oss << describeOp(graph, ops[i]);
                }
                if (ops.size() > limit)
                {
                    oss << ",...";
                }
                oss << "]";
            }
        }

        void appendFinalEdgeReasons(std::ostringstream &oss,
                                    const wolvrix::lib::core::Graph &graph,
                                    const ComputeRewriteBuild &rewrite,
                                    const ActivityScheduleBuild &build,
                                    const std::vector<uint32_t> &supernodeOfOp,
                                    uint32_t from,
                                    uint32_t to)
        {
            oss << " edge " << from << " -> " << to << " via";
            if (to >= build.supernodeToOps.size())
            {
                oss << " <invalid-target>";
                return;
            }
            std::size_t printed = 0;
            for (const auto toOpId : build.supernodeToOps[to])
            {
                const auto operands = graph.opOperands(toOpId);
                for (std::size_t operandIndex = 0; operandIndex < operands.size(); ++operandIndex)
                {
                    const auto operand = operands[operandIndex];
                    const auto defOp = graph.valueDef(operand);
                    if (!defOp.valid() || defOp.index >= supernodeOfOp.size() ||
                        supernodeOfOp[defOp.index] != from)
                    {
                        continue;
                    }
                    if (printed == 0)
                    {
                        oss << " ";
                    }
                    else
                    {
                        oss << "; ";
                    }
                    oss << describeValue(graph, operand)
                        << " def=" << describeOp(graph, defOp);
                    if (defOp.index < rewrite.computeNodeOfOp.size() &&
                        rewrite.computeNodeOfOp[defOp.index] != kInvalidActivitySupernodeId)
                    {
                        oss << "(computeNode=" << rewrite.computeNodeOfOp[defOp.index] << ")";
                    }
                    oss << " use=" << describeOp(graph, toOpId)
                        << "(operand=" << operandIndex;
                    if (toOpId.index < rewrite.computeNodeOfOp.size() &&
                        rewrite.computeNodeOfOp[toOpId.index] != kInvalidActivitySupernodeId)
                    {
                        oss << ",computeNode=" << rewrite.computeNodeOfOp[toOpId.index];
                    }
                    oss << ")";
                    ++printed;
                    if (printed >= 6)
                    {
                        oss << "; ...";
                        return;
                    }
                }
            }
            if (printed == 0)
            {
                oss << " <no matching operand found>";
            }
        }

        std::string describeFinalScheduleCycle(const wolvrix::lib::core::Graph &graph,
                                               const ComputeRewriteBuild &rewrite,
                                               const ActivityScheduleBuild &build,
                                               const std::vector<std::vector<uint32_t>> &computeNodesBySupernode,
                                               const std::vector<uint32_t> &supernodeOfOp)
        {
            const std::vector<uint32_t> cycle = findCyclePath(build.dag);
            if (cycle.empty())
            {
                return "cycle=<unavailable>";
            }

            std::ostringstream oss;
            oss << "cycle_path=";
            const std::size_t nodeLimit = std::min<std::size_t>(cycle.size(), 16);
            for (std::size_t i = 0; i < nodeLimit; ++i)
            {
                if (i != 0)
                {
                    oss << " -> ";
                }
                oss << cycle[i];
            }
            if (cycle.size() > nodeLimit)
            {
                oss << " -> ...";
            }
            oss << " cycle_nodes={";
            const std::size_t summaryLimit = std::min<std::size_t>(cycle.size(), 12);
            for (std::size_t i = 0; i < summaryLimit; ++i)
            {
                if (i != 0)
                {
                    oss << " | ";
                }
                appendFinalSupernodeSummary(oss, graph, rewrite, build, computeNodesBySupernode, cycle[i]);
            }
            if (cycle.size() > summaryLimit)
            {
                oss << " | ...";
            }
            oss << "} cycle_edges={";
            const std::size_t edgeLimit = std::min<std::size_t>(cycle.size() - 1, 12);
            for (std::size_t i = 0; i < edgeLimit; ++i)
            {
                if (i != 0)
                {
                    oss << " | ";
                }
                appendFinalEdgeReasons(oss, graph, rewrite, build, supernodeOfOp, cycle[i], cycle[i + 1]);
            }
            if (cycle.size() - 1 > edgeLimit)
            {
                oss << " | ...";
            }
            oss << "}";
            return oss.str();
        }

        ActivityOpClass classifyActivityOp(wolvrix::lib::core::OperationKind kind) noexcept
        {
            switch (kind)
            {
            case ::wolvrix::lib::dialect::grh::op::constant:
            case ::wolvrix::lib::dialect::grh::op::registerReadPort:
            case ::wolvrix::lib::dialect::grh::op::registerReadArrayPort:
            case ::wolvrix::lib::dialect::grh::op::latchReadPort:
                return ActivityOpClass::Source;
            case ::wolvrix::lib::dialect::grh::op::registerWritePort:
            case ::wolvrix::lib::dialect::grh::op::registerWriteMaskPort:
            case ::wolvrix::lib::dialect::grh::op::registerWriteArrayPort:
            case ::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort:
            case ::wolvrix::lib::dialect::grh::op::registerFillPort:
            case ::wolvrix::lib::dialect::grh::op::latchWritePort:
                return ActivityOpClass::Sink;
            default:
                break;
            }
            if (isStorageDeclOpKind(kind) || isHierLikeOpKind(kind))
            {
                return ActivityOpClass::Declaration;
            }
            return ActivityOpClass::Compute;
        }

        std::vector<ActivityOpClass> buildOpClasses(const wolvrix::lib::core::Graph &graph,
                                                    std::size_t maxOpIndex)
        {
            std::vector<ActivityOpClass> out(maxOpIndex + 1, ActivityOpClass::Unsupported);
            for (const auto opId : graph.operations())
            {
                if (opId.index < out.size())
                {
                    out[opId.index] = classifyActivityOp(graph.opKind(opId));
                }
            }
            return out;
        }

        bool vectorContainsValue(const std::vector<wolvrix::lib::core::ValueId> &values,
                                 wolvrix::lib::core::ValueId value)
        {
            return std::find(values.begin(), values.end(), value) != values.end();
        }

        std::vector<wolvrix::lib::core::OperationId>
        uniqueOpsPreservingOrder(const std::vector<wolvrix::lib::core::OperationId> &ops)
        {
            std::vector<wolvrix::lib::core::OperationId> out;
            out.reserve(ops.size());
            std::unordered_set<wolvrix::lib::core::OperationId,
                               wolvrix::lib::core::OperationIdHash>
                seen;
            seen.reserve(ops.size());
            for (const auto opId : ops)
            {
                if (seen.insert(opId).second)
                {
                    out.push_back(opId);
                }
            }
            return out;
        }

        bool isDeclaredValue(const wolvrix::lib::core::Graph &graph,
                             wolvrix::lib::core::ValueId value) noexcept
        {
            if (!value.valid())
            {
                return false;
            }
            const auto symbol = graph.valueSymbol(value);
            return symbol.valid() && graph.isDeclaredSymbol(symbol);
        }

        bool isDeclaredCutValue(const wolvrix::lib::core::Graph &graph,
                                const ValueCanonicalMap &canonicalValues,
                                wolvrix::lib::core::ValueId value) noexcept
        {
            if (isDeclaredValue(graph, value))
            {
                return true;
            }
            const auto canonical = canonicalActivityValue(value, &canonicalValues);
            return canonical != value && isDeclaredValue(graph, canonical);
        }

        wolvrix::lib::core::OperationId cloneSingleResultSourceOp(wolvrix::lib::core::Graph &graph,
                                                                 wolvrix::lib::core::OperationId sourceOpId,
                                                                 wolvrix::lib::core::ValueId sourceValue,
                                                                 wolvrix::lib::core::ValueId &cloneValue,
                                                                 std::string &error)
        {
            try
            {
                const auto sourceOp = graph.getOperation(sourceOpId);
                const auto sourceInfo = graph.getValue(sourceValue);
                const auto cloneOp = graph.createOperation(sourceOp.kind(), graph.makeInternalOpSym());
                if (sourceOp.srcLoc())
                {
                    graph.setOpSrcLoc(cloneOp, *sourceOp.srcLoc());
                }
                for (const auto &attr : sourceOp.attrs())
                {
                    graph.setAttr(cloneOp, attr.key, attr.value);
                }
                for (const auto operand : sourceOp.operands())
                {
                    graph.addOperand(cloneOp, operand);
                }
                cloneValue = graph.createValue(graph.makeInternalValSym(), sourceInfo.logicalType());
                if (sourceInfo.srcLoc())
                {
                    graph.setValueSrcLoc(cloneValue, *sourceInfo.srcLoc());
                }
                graph.addResult(cloneOp, cloneValue);
                return cloneOp;
            }
            catch (const std::exception &ex)
            {
                error = "activity-schedule source clone failed source=" +
                        describeOp(graph, sourceOpId) + ": " + ex.what();
                return wolvrix::lib::core::OperationId::invalid();
            }
        }

        bool cloneSourceUsesForCompute(wolvrix::lib::core::Graph &graph,
                                       std::vector<ActivityOpClass> &opClasses,
                                       ComputeNodeRewriteStats &stats,
                                       ValueCanonicalMap &canonicalValues,
                                       bool &graphChanged,
                                       std::string &error)
        {
            using wolvrix::lib::core::OperationId;
            using wolvrix::lib::core::OperationIdHash;
            using wolvrix::lib::core::ValueId;
            using wolvrix::lib::core::ValueUser;

            struct Rewrite
            {
                OperationId sourceOp;
                ValueId sourceValue;
                OperationId userOp;
                uint32_t operandIndex = 0;
            };

            std::vector<Rewrite> rewrites;
            std::unordered_set<OperationId, OperationIdHash> originalSourceOps;
            for (const auto opId : graph.operations())
            {
                if (opId.index < opClasses.size() && opClasses[opId.index] == ActivityOpClass::Source)
                {
                    originalSourceOps.insert(opId);
                }
            }

            for (const auto sourceOp : originalSourceOps)
            {
                const auto results = graph.opResults(sourceOp);
                if (results.size() != 1)
                {
                    continue;
                }
                const ValueId sourceValue = results.front();
                const auto sourceValueInfo = graph.getValue(sourceValue);
                const std::vector<ValueUser> users(sourceValueInfo.users().begin(),
                                                   sourceValueInfo.users().end());
                for (const auto &user : users)
                {
                    if (!user.operation.valid() || user.operation.index >= opClasses.size())
                    {
                        continue;
                    }
                    if (opClasses[user.operation.index] != ActivityOpClass::Compute)
                    {
                        continue;
                    }
                    rewrites.push_back(Rewrite{sourceOp, sourceValue, user.operation, user.operandIndex});
                }
            }

            for (const auto &rewrite : rewrites)
            {
                ValueId cloneValue;
                const auto cloneOp =
                    cloneSingleResultSourceOp(graph, rewrite.sourceOp, rewrite.sourceValue, cloneValue, error);
                if (!cloneOp.valid())
                {
                    return false;
                }
                if (cloneOp.index >= opClasses.size())
                {
                    opClasses.resize(cloneOp.index + 1, ActivityOpClass::Unsupported);
                }
                opClasses[cloneOp.index] = ActivityOpClass::Source;
                canonicalValues[cloneValue] = rewrite.sourceValue;
                try
                {
                    graph.replaceOperand(rewrite.userOp, rewrite.operandIndex, cloneValue);
                }
                catch (const std::exception &ex)
                {
                    error = "activity-schedule source clone replaceOperand failed user=" +
                            describeOp(graph, rewrite.userOp) + ": " + ex.what();
                    return false;
                }
                ++stats.sourceClonesInComputeNodes;
                graphChanged = true;
            }
            return true;
        }

        bool isLocalSharedComputeOpKind(wolvrix::lib::core::OperationKind kind) noexcept
        {
            switch (kind)
            {
            case ::wolvrix::lib::dialect::grh::op::constant:
            case ::wolvrix::lib::dialect::grh::op::registerReadPort:
            case ::wolvrix::lib::dialect::grh::op::registerReadArrayPort:
            case ::wolvrix::lib::dialect::grh::op::latchReadPort:
            case ::wolvrix::lib::dialect::grh::op::registerWritePort:
            case ::wolvrix::lib::dialect::grh::op::registerWriteMaskPort:
            case ::wolvrix::lib::dialect::grh::op::registerWriteArrayPort:
            case ::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort:
            case ::wolvrix::lib::dialect::grh::op::registerFillPort:
            case ::wolvrix::lib::dialect::grh::op::latchWritePort:
            case ::wolvrix::lib::dialect::grh::op::systemFunction:
            case ::wolvrix::lib::dialect::grh::op::systemTask:
            case ::wolvrix::lib::dialect::grh::op::dpicCall:
            case ::wolvrix::lib::dialect::grh::op::instance:
            case ::wolvrix::lib::dialect::grh::op::blackbox:
            case ::wolvrix::lib::dialect::grh::op::dpicImport:
            case ::wolvrix::lib::dialect::grh::op::xmrRead:
            case ::wolvrix::lib::dialect::grh::op::xmrWrite:
                return false;
            default:
                return true;
            }
        }

        std::size_t semanticConsumerCount(const wolvrix::lib::core::Graph &graph,
                                          wolvrix::lib::core::ValueId value,
                                          const std::vector<ActivityOpClass> &opClasses,
                                          uint32_t currentNode,
                                          const std::vector<uint32_t> &nodeOfOp)
        {
            std::unordered_set<uint64_t> consumers;
            const auto valueInfo = graph.getValue(value);
            for (const auto &user : valueInfo.users())
            {
                if (!user.operation.valid() || user.operation.index >= opClasses.size())
                {
                    continue;
                }
                const ActivityOpClass opClass = opClasses[user.operation.index];
                if (opClass != ActivityOpClass::Compute && opClass != ActivityOpClass::Sink)
                {
                    continue;
                }
                if (user.operation.index < nodeOfOp.size() && nodeOfOp[user.operation.index] == currentNode)
                {
                    consumers.insert((static_cast<uint64_t>(currentNode) << 32) |
                                     static_cast<uint64_t>(user.operation.index));
                    continue;
                }
                consumers.insert(static_cast<uint64_t>(user.operation.index));
            }
            return consumers.size();
        }

        bool isEarliestSemanticConsumer(const wolvrix::lib::core::Graph &graph,
                                        wolvrix::lib::core::ValueId value,
                                        wolvrix::lib::core::OperationId candidate,
                                        const std::vector<ActivityOpClass> &opClasses,
                                        const ActivityOpData &opData)
        {
            if (!candidate.valid() || candidate.index >= opData.topoPosByOpIndex.size())
            {
                return false;
            }
            const uint32_t candidatePos = opData.topoPosByOpIndex[candidate.index];
            if (candidatePos == kInvalidActivitySupernodeId)
            {
                return false;
            }
            uint32_t bestPos = kInvalidActivitySupernodeId;
            wolvrix::lib::core::OperationId bestOp = wolvrix::lib::core::OperationId::invalid();
            const auto valueInfo = graph.getValue(value);
            for (const auto &user : valueInfo.users())
            {
                if (!user.operation.valid() || user.operation.index >= opClasses.size() ||
                    user.operation.index >= opData.topoPosByOpIndex.size())
                {
                    continue;
                }
                const ActivityOpClass opClass = opClasses[user.operation.index];
                if (opClass != ActivityOpClass::Compute && opClass != ActivityOpClass::Sink)
                {
                    continue;
                }
                const uint32_t userPos = opData.topoPosByOpIndex[user.operation.index];
                if (userPos == kInvalidActivitySupernodeId)
                {
                    continue;
                }
                if (bestOp == wolvrix::lib::core::OperationId::invalid() ||
                    userPos < bestPos ||
                    (userPos == bestPos && user.operation.index < bestOp.index))
                {
                    bestPos = userPos;
                    bestOp = user.operation;
                }
            }
            return bestOp == candidate;
        }

        bool otherSemanticConsumerCanReachNode(const wolvrix::lib::core::Graph &graph,
                                               wolvrix::lib::core::ValueId value,
                                               wolvrix::lib::core::OperationId currentConsumer,
                                               const std::vector<wolvrix::lib::core::OperationId> &nodeOps,
                                               const std::vector<ActivityOpClass> &opClasses,
                                               const ActivityOpData &opData)
        {
            std::unordered_set<wolvrix::lib::core::OperationId,
                               wolvrix::lib::core::OperationIdHash>
                targets;
            targets.reserve(nodeOps.size());
            uint32_t maxTargetPos = 0;
            bool haveTarget = false;
            for (const auto opId : nodeOps)
            {
                if (!opId.valid() || opId.index >= opData.topoPosByOpIndex.size())
                {
                    continue;
                }
                const uint32_t pos = opData.topoPosByOpIndex[opId.index];
                if (pos == kInvalidActivitySupernodeId)
                {
                    continue;
                }
                targets.insert(opId);
                maxTargetPos = haveTarget ? std::max(maxTargetPos, pos) : pos;
                haveTarget = true;
            }
            if (!haveTarget)
            {
                return false;
            }

            constexpr std::size_t kMaxReachabilityVisits = 4096;
            const auto canFollow = [&](wolvrix::lib::core::OperationId opId)
            {
                if (!opId.valid() || opId.index >= opClasses.size() ||
                    opId.index >= opData.topoPosByOpIndex.size())
                {
                    return false;
                }
                const ActivityOpClass opClass = opClasses[opId.index];
                if (opClass != ActivityOpClass::Compute && opClass != ActivityOpClass::Sink)
                {
                    return false;
                }
                const uint32_t pos = opData.topoPosByOpIndex[opId.index];
                return pos != kInvalidActivitySupernodeId && pos <= maxTargetPos;
            };

            const auto valueInfo = graph.getValue(value);
            for (const auto &user : valueInfo.users())
            {
                const auto start = user.operation;
                if (start == currentConsumer || targets.find(start) != targets.end() ||
                    !canFollow(start))
                {
                    continue;
                }

                std::vector<wolvrix::lib::core::OperationId> stack;
                std::unordered_set<wolvrix::lib::core::OperationId,
                                   wolvrix::lib::core::OperationIdHash>
                    seen;
                stack.push_back(start);
                seen.insert(start);
                std::size_t visits = 0;
                while (!stack.empty())
                {
                    const auto opId = stack.back();
                    stack.pop_back();
                    if (++visits > kMaxReachabilityVisits)
                    {
                        return true;
                    }
                    for (const auto result : graph.opResults(opId))
                    {
                        const auto resultInfo = graph.getValue(result);
                        for (const auto &nextUser : resultInfo.users())
                        {
                            const auto next = nextUser.operation;
                            if (targets.find(next) != targets.end())
                            {
                                return true;
                            }
                            if (!canFollow(next))
                            {
                                continue;
                            }
                            if (seen.insert(next).second)
                            {
                                stack.push_back(next);
                            }
                        }
                    }
                }
            }
            return false;
        }

        std::string widthBucket(std::size_t width)
        {
            if (width <= 1)
            {
                return "1";
            }
            if (width <= 8)
            {
                return "2-8";
            }
            if (width <= 32)
            {
                return "9-32";
            }
            if (width <= 64)
            {
                return "33-64";
            }
            if (width <= 256)
            {
                return "65-256";
            }
            return ">256";
        }

        std::string fanoutBucket(std::size_t fanout)
        {
            if (fanout <= 1)
            {
                return "1";
            }
            if (fanout <= 4)
            {
                return "2-4";
            }
            if (fanout <= 16)
            {
                return "5-16";
            }
            if (fanout <= 64)
            {
                return "17-64";
            }
            return ">64";
        }

        class ComputeNodeBuilder
        {
        public:
            ComputeNodeBuilder(wolvrix::lib::core::Graph &graph,
                               const ActivityScheduleOptions &options,
                               const ActivityOpData &opData,
                               std::vector<ActivityOpClass> &opClasses,
                               ComputeRewriteBuild &build,
                               std::string &error)
                : graph_(graph),
                  options_(options),
                  opData_(opData),
                  opClasses_(opClasses),
                  build_(build),
                  error_(error)
            {
            }

            uint32_t ensureSourceOwnerNode(wolvrix::lib::core::OperationId opId)
            {
                if (!opId.valid())
                {
                    return kInvalidActivitySupernodeId;
                }
                ensureOpCapacity(opId);
                uint32_t &owner = build_.computeNodeOfOp[opId.index];
                if (owner != kInvalidActivitySupernodeId)
                {
                    return owner;
                }
                owner = newNode(false);
                build_.computeNodes[owner].ops.push_back(opId);
                processOperandsBounded(owner, opId);
                return owner;
            }

            uint32_t ensureComputeNodeForOp(wolvrix::lib::core::OperationId opId, bool commonExpr)
            {
                if (!opId.valid())
                {
                    return kInvalidActivitySupernodeId;
                }
                ensureOpCapacity(opId);
                uint32_t &owner = build_.computeNodeOfOp[opId.index];
                if (owner != kInvalidActivitySupernodeId)
                {
                    return owner;
                }
                owner = newNode(commonExpr);
                absorbOp(owner, opId);
                return owner;
            }

        private:
            void ensureOpCapacity(wolvrix::lib::core::OperationId opId)
            {
                if (opId.index >= build_.computeNodeOfOp.size())
                {
                    build_.computeNodeOfOp.resize(opId.index + 1, kInvalidActivitySupernodeId);
                }
                if (opId.index >= opClasses_.size())
                {
                    opClasses_.resize(opId.index + 1, ActivityOpClass::Unsupported);
                }
            }

            uint32_t newNode(bool commonExpr)
            {
                const uint32_t nodeId = static_cast<uint32_t>(build_.computeNodes.size());
                ComputeNode node;
                node.commonExpr = commonExpr;
                build_.computeNodes.push_back(std::move(node));
                if (commonExpr)
                {
                    ++build_.stats.commonExprComputeNodes;
                }
                return nodeId;
            }

            bool canAddRawOp(uint32_t nodeId) const
            {
                const std::size_t maxOps =
                    options_.maxOpInComputeNode == 0 ? std::numeric_limits<std::size_t>::max()
                                                     : options_.maxOpInComputeNode;
                return nodeId < build_.computeNodes.size() && build_.computeNodes[nodeId].ops.size() < maxOps;
            }

            void addBoundary(uint32_t nodeId, wolvrix::lib::core::ValueId value)
            {
                if (nodeId >= build_.computeNodes.size() || !value.valid())
                {
                    return;
                }
                auto &inputs = build_.computeNodes[nodeId].boundaryInputs;
                if (!vectorContainsValue(inputs, value))
                {
                    inputs.push_back(value);
                }
            }

            void noteExistingCommonOwner(wolvrix::lib::core::OperationId defOp,
                                         wolvrix::lib::core::ValueId value)
            {
                ++build_.stats.computeNodeBoundaryInputExistingCommonOwner;
                build_.stats.computeNodeBoundaryExistingCommonOwnerByKind[
                    std::string(wolvrix::lib::core::toString(graph_.opKind(defOp)))]++;
                const auto valueInfo = graph_.getValue(value);
                build_.stats.computeNodeBoundaryExistingCommonOwnerByWidthBucket[
                    widthBucket(valueInfo.width())]++;
                build_.stats.computeNodeBoundaryExistingCommonOwnerByFanoutBucket[
                    fanoutBucket(valueInfo.users().size())]++;
            }

            void absorbOp(uint32_t nodeId, wolvrix::lib::core::OperationId opId)
            {
                if (nodeId >= build_.computeNodes.size() || !opId.valid() || !error_.empty())
                {
                    return;
                }
                auto &node = build_.computeNodes[nodeId];
                if (std::find(node.ops.begin(), node.ops.end(), opId) == node.ops.end())
                {
                    node.ops.push_back(opId);
                    ensureOpCapacity(opId);
                    build_.computeNodeOfOp[opId.index] = nodeId;
                }
                processOperandsBounded(nodeId, opId);
            }

            bool absorbSourceOp(uint32_t nodeId, wolvrix::lib::core::OperationId opId)
            {
                if (nodeId >= build_.computeNodes.size() || !opId.valid())
                {
                    return false;
                }
                ensureOpCapacity(opId);
                const uint32_t existingOwner = build_.computeNodeOfOp[opId.index];
                if (existingOwner != kInvalidActivitySupernodeId)
                {
                    return existingOwner == nodeId;
                }
                auto &node = build_.computeNodes[nodeId];
                if (std::find(node.ops.begin(), node.ops.end(), opId) != node.ops.end())
                {
                    build_.computeNodeOfOp[opId.index] = nodeId;
                    return true;
                }
                node.ops.push_back(opId);
                build_.computeNodeOfOp[opId.index] = nodeId;
                processOperandsBounded(nodeId, opId);
                return true;
            }

            void processOperandsBounded(uint32_t nodeId, wolvrix::lib::core::OperationId opId)
            {
                if (nodeId >= build_.computeNodes.size() || !opId.valid() || !error_.empty())
                {
                    return;
                }
                if (operandProcessDepth_ >= kMaxOperandProcessRecursion)
                {
                    pendingOperandProcesses_.push_back({nodeId, opId});
                    return;
                }
                ++operandProcessDepth_;
                processOperands(nodeId, opId);
                --operandProcessDepth_;
                if (operandProcessDepth_ == 0 && !drainingPendingOperands_)
                {
                    drainPendingOperandProcesses();
                }
            }

            void drainPendingOperandProcesses()
            {
                if (drainingPendingOperands_)
                {
                    return;
                }
                drainingPendingOperands_ = true;
                while (!pendingOperandProcesses_.empty() && error_.empty())
                {
                    const auto [nodeId, opId] = pendingOperandProcesses_.back();
                    pendingOperandProcesses_.pop_back();
                    processOperandsBounded(nodeId, opId);
                }
                drainingPendingOperands_ = false;
            }

            void processOperands(uint32_t nodeId, wolvrix::lib::core::OperationId opId)
            {
                    const auto originalOperands = graph_.opOperands(opId);
                    std::vector<wolvrix::lib::core::ValueId> operands(originalOperands.begin(), originalOperands.end());
                    const std::size_t operandCount = operands.size();
                    // Keep independently changing fields of a large packed bus in
                    // separate producer cones. A change to one field would otherwise
                    // evaluate the address and control logic for all of the others.
                    constexpr int32_t kWideConcatBoundaryBits = 4096;
                    const bool wideGather = graph_.opKind(opId) == grhOp::concat && operandCount > 1 &&
                        !graph_.opResults(opId).empty() &&
                        graph_.valueWidth(graph_.opResults(opId).front()) >= kWideConcatBoundaryBits;
                    for (std::size_t operandIndex = 0; operandIndex < operandCount; ++operandIndex)
                    {
                    if (operandIndex >= operands.size())
                    {
                        return;
                    }
                    const auto operand = operands[operandIndex];
                    const bool declaredCut =
                        options_.declaredValueComputeNodeBoundary &&
                        isDeclaredCutValue(graph_, build_.canonicalValues, operand);
                    const auto defOp = graph_.valueDef(operand);
                    if (!defOp.valid())
                    {
                        addBoundary(nodeId, operand);
                        ++build_.stats.computeNodeBoundaryInputsTotal;
                        if (declaredCut)
                        {
                            ++build_.stats.computeNodeBoundaryInputDeclared;
                        }
                        else
                        {
                            ++build_.stats.computeNodeBoundaryInputNoDef;
                        }
                        continue;
                    }
                    if (defOp.index >= opClasses_.size())
                    {
                        addBoundary(nodeId, operand);
                        ++build_.stats.computeNodeBoundaryInputsTotal;
                        ++build_.stats.computeNodeBoundaryInputDefOutOfRange;
                        continue;
                    }
                    const ActivityOpClass defClass = opClasses_[defOp.index];
                    if (defClass == ActivityOpClass::Source)
                    {
                        if (declaredCut)
                        {
                            ensureSourceOwnerNode(defOp);
                            if (!error_.empty())
                            {
                                return;
                            }
                            addBoundary(nodeId, operand);
                            ++build_.stats.computeNodeBoundaryInputsTotal;
                            ++build_.stats.computeNodeBoundaryInputDeclared;
                            continue;
                        }
                        ensureOpCapacity(defOp);
                        const uint32_t existingOwner = build_.computeNodeOfOp[defOp.index];
                        if (existingOwner == nodeId)
                        {
                            continue;
                        }
                        if (canAddRawOp(nodeId) && absorbSourceOp(nodeId, defOp))
                        {
                            continue;
                        }
                        ensureSourceOwnerNode(defOp);
                        addBoundary(nodeId, operand);
                        ++build_.stats.computeNodeBoundaryInputsTotal;
                        ++build_.stats.computeNodeBoundaryInputSourceSpill;
                        continue;
                    }
                    if (defClass == ActivityOpClass::Sink)
                    {
                        error_ = "activity-schedule compute-supernode builder encountered sink predecessor source=" +
                                 describeOp(graph_, defOp) + " user=" + describeOp(graph_, opId);
                        return;
                    }
                    if (defClass != ActivityOpClass::Compute)
                    {
                        addBoundary(nodeId, operand);
                        ++build_.stats.computeNodeBoundaryInputsTotal;
                        ++build_.stats.computeNodeBoundaryInputUnsupported;
                        continue;
                    }
                    if (declaredCut)
                    {
                        const bool common =
                            semanticConsumerCount(graph_,
                                                  operand,
                                                  opClasses_,
                                                  kInvalidActivitySupernodeId,
                                                  build_.computeNodeOfOp) > 1;
                        ensureComputeNodeForOp(defOp, common);
                        if (!error_.empty())
                        {
                            return;
                        }
                        addBoundary(nodeId, operand);
                        ++build_.stats.computeNodeBoundaryInputsTotal;
                        ++build_.stats.computeNodeBoundaryInputDeclared;
                        continue;
                    }
                    if (wideGather || !isLocalSharedComputeOpKind(graph_.opKind(defOp)))
                    {
                        // A boundary value still needs a producer when the op is pure.
                        ensureComputeNodeForOp(defOp, true);
                        if (!error_.empty())
                        {
                            return;
                        }
                        addBoundary(nodeId, operand);
                        ++build_.stats.computeNodeBoundaryInputsTotal;
                        if (wideGather)
                            ++build_.stats.computeNodeBoundaryInputCapacity;
                        else
                            ++build_.stats.computeNodeBoundaryInputUnsupported;
                        continue;
                    }
                    ensureOpCapacity(defOp);
                    const uint32_t existingOwner = build_.computeNodeOfOp[defOp.index];
                    if (existingOwner != kInvalidActivitySupernodeId)
                    {
                        if (existingOwner != nodeId)
                        {
                            addBoundary(nodeId, operand);
                            ++build_.stats.computeNodeBoundaryInputsTotal;
                            ++build_.stats.computeNodeBoundaryInputExistingOwner;
                            if (existingOwner < build_.computeNodes.size() &&
                                build_.computeNodes[existingOwner].commonExpr)
                            {
                                noteExistingCommonOwner(defOp, operand);
                            }
                        }
                        continue;
                    }
                    const std::size_t consumers =
                        semanticConsumerCount(graph_, operand, opClasses_, nodeId, build_.computeNodeOfOp);
                    const bool shared = consumers > 1;
                    if (shared)
                    {
                        if (canAddRawOp(nodeId) &&
                            nodeId < build_.computeNodes.size() &&
                            !build_.computeNodes[nodeId].commonExpr &&
                            isEarliestSemanticConsumer(graph_, operand, opId, opClasses_, opData_) &&
                            !otherSemanticConsumerCanReachNode(graph_,
                                                               operand,
                                                               opId,
                                                               build_.computeNodes[nodeId].ops,
                                                               opClasses_,
                                                               opData_))
                        {
                            absorbOp(nodeId, defOp);
                            if (!error_.empty())
                            {
                                return;
                            }
                            continue;
                        }
                        ensureComputeNodeForOp(defOp, true);
                        addBoundary(nodeId, operand);
                        ++build_.stats.computeNodeBoundaryInputsTotal;
                        ++build_.stats.computeNodeBoundaryInputShared;
                        continue;
                    }
                    if (!canAddRawOp(nodeId))
                    {
                        ensureComputeNodeForOp(defOp, false);
                        addBoundary(nodeId, operand);
                        ++build_.stats.computeNodeBoundaryInputsTotal;
                        ++build_.stats.computeNodeBoundaryInputCapacity;
                        continue;
                    }
                    absorbOp(nodeId, defOp);
                    if (!error_.empty())
                    {
                        return;
                    }
                }
            }

            wolvrix::lib::core::Graph &graph_;
            const ActivityScheduleOptions &options_;
            const ActivityOpData &opData_;
            std::vector<ActivityOpClass> &opClasses_;
            ComputeRewriteBuild &build_;
            std::string &error_;
            static constexpr std::size_t kMaxOperandProcessRecursion = 256;
            std::size_t operandProcessDepth_ = 0;
            bool drainingPendingOperands_ = false;
            std::vector<std::pair<uint32_t, wolvrix::lib::core::OperationId>> pendingOperandProcesses_;
        };

        struct ClusterValueEdges
        {
            struct ValueFanout
            {
                uint32_t sourceCluster = kInvalidActivitySupernodeId;
                std::vector<uint32_t> targetClusters;
            };

            std::unordered_map<uint64_t, std::size_t> weights;
            std::vector<std::vector<std::pair<uint32_t, std::size_t>>> outgoing;
            std::vector<ValueFanout> valueFanouts;
            std::vector<wolvrix::lib::core::ValueId> fanoutValues;
            std::vector<std::vector<uint32_t>> sourceValuesByCluster;
            std::vector<std::vector<uint32_t>> targetValuesByCluster;
            std::vector<std::vector<uint32_t>> commitSuccsByCluster;
        };

        uint64_t packClusterPair(uint32_t from, uint32_t to) noexcept
        {
            return (static_cast<uint64_t>(from) << 32) | static_cast<uint64_t>(to);
        }

        std::vector<uint32_t> computeNodeOpSizes(const ComputeRewriteBuild &rewrite)
        {
            std::vector<uint32_t> out;
            out.reserve(rewrite.computeNodes.size());
            for (const auto &node : rewrite.computeNodes)
            {
                out.push_back(static_cast<uint32_t>(node.ops.size()));
            }
            return out;
        }

        std::size_t clusterOpSize(const std::vector<uint32_t> &members,
                                  const std::vector<uint32_t> &nodeOpSizes)
        {
            std::size_t total = 0;
            for (const uint32_t node : members)
            {
                if (node < nodeOpSizes.size())
                {
                    total += nodeOpSizes[node];
                }
            }
            return total;
        }

        std::vector<uint32_t> topoOrderForDag(const std::vector<std::vector<uint32_t>> &dag,
                                              const std::vector<std::size_t> *layerOrderKeys = nullptr)
        {
            wolvrix::lib::core::detail::TopoDag<uint32_t> topoDag;
            topoDag.reserveNodes(dag.size());
            for (uint32_t node = 0; node < dag.size(); ++node)
            {
                topoDag.addNode(node);
            }
            for (uint32_t node = 0; node < dag.size(); ++node)
            {
                for (const auto succ : dag[node])
                {
                    topoDag.addEdge(node, succ);
                }
            }
            std::vector<uint32_t> out;
            const auto layers = topoDag.toposort();
            for (const auto &layer : layers)
            {
                std::vector<uint32_t> ordered(layer.begin(), layer.end());
                std::sort(ordered.begin(),
                          ordered.end(),
                          [&](uint32_t lhs, uint32_t rhs)
                          {
                              if (layerOrderKeys != nullptr &&
                                  lhs < layerOrderKeys->size() &&
                                  rhs < layerOrderKeys->size())
                              {
                                  const std::size_t lhsKey = (*layerOrderKeys)[lhs];
                                  const std::size_t rhsKey = (*layerOrderKeys)[rhs];
                                  if (lhsKey != rhsKey)
                                  {
                                      return lhsKey < rhsKey;
                                  }
                              }
                              return lhs < rhs;
                          });
                out.insert(out.end(), ordered.begin(), ordered.end());
            }
            return out;
        }

        ActivityScheduleCommitLocalityGroupOrder buildCommitLocalityGroupOrder(
            const wolvrix::lib::core::Graph &graph,
            const ActivityScheduleBuild &build,
            const ActivityScheduleCommitLocalityGroupByOp &groupByOp,
            uint32_t groupCount)
        {
            if (groupCount == 0)
            {
                return {};
            }
            // Rebuild the unmerged DAG for the placement order. A late input
            // in one locality group should not delay its sibling groups here.
            const auto firstCommit = std::find(build.supernodeKinds.begin(),
                                               build.supernodeKinds.end(),
                                               ActivityScheduleSupernodeKind::Commit);
            const auto computeCount = static_cast<uint32_t>(firstCommit - build.supernodeKinds.begin());
            ActivityScheduleDag localityDag(static_cast<std::size_t>(computeCount) + groupCount);
            for (uint32_t from = 0; from < computeCount; ++from)
            {
                for (const uint32_t to : build.dag[from])
                {
                    if (to < computeCount)
                    {
                        localityDag[from].push_back(to);
                    }
                }
            }
            for (std::size_t node = computeCount; node < build.supernodeToOps.size(); ++node)
            {
                for (const auto op : build.supernodeToOps[node])
                {
                    const uint32_t to = computeCount + groupByOp[op.index - 1];
                    for (const auto operand : graph.opOperands(op))
                    {
                        const auto def = graph.valueDef(operand);
                        if (!def.valid() || def.index > build.opToSupernode.size())
                        {
                            continue;
                        }
                        const uint32_t from = build.opToSupernode[def.index - 1];
                        if (from < computeCount)
                        {
                            localityDag[from].push_back(to);
                        }
                    }
                }
            }
            for (auto &successors : localityDag)
            {
                std::sort(successors.begin(), successors.end());
                successors.erase(std::unique(successors.begin(), successors.end()), successors.end());
            }
            ActivityScheduleCommitLocalityGroupOrder order;
            order.reserve(groupCount);
            for (const uint32_t node : topoOrderForDag(localityDag))
            {
                if (node >= computeCount)
                {
                    order.push_back(node - computeCount);
                }
            }
            return order;
        }

        std::vector<std::size_t> minOpIndexBySupernode(const ActivityScheduleBuild &build)
        {
            std::vector<std::size_t> keys(build.supernodeToOps.size(),
                                          std::numeric_limits<std::size_t>::max());
            for (std::size_t supernodeId = 0; supernodeId < build.supernodeToOps.size(); ++supernodeId)
            {
                for (const auto opId : build.supernodeToOps[supernodeId])
                {
                    keys[supernodeId] =
                        std::min(keys[supernodeId], static_cast<std::size_t>(opId.index));
                }
            }
            return keys;
        }

        std::vector<uint32_t> topoOrderForDagReadyStack(
            const std::vector<std::vector<uint32_t>> &dag,
            const std::vector<std::size_t> &orderKeys)
        {
            if (orderKeys.size() != dag.size())
            {
                throw std::runtime_error("toposort failed: ready-stack key count mismatch");
            }
            auto lessByKey = [&](uint32_t lhs, uint32_t rhs)
            {
                if (orderKeys[lhs] != orderKeys[rhs])
                {
                    return orderKeys[lhs] < orderKeys[rhs];
                }
                return lhs < rhs;
            };

            std::vector<uint32_t> indegree(dag.size(), 0);
            for (const auto &succs : dag)
            {
                for (const uint32_t succ : succs)
                {
                    if (succ >= indegree.size())
                    {
                        throw std::runtime_error("toposort failed: ready-stack successor out of range");
                    }
                    ++indegree[succ];
                }
            }

            std::vector<uint32_t> readyStack;
            readyStack.reserve(dag.size());
            for (uint32_t node = 0; node < indegree.size(); ++node)
            {
                if (indegree[node] == 0)
                {
                    readyStack.push_back(node);
                }
            }
            std::sort(readyStack.begin(), readyStack.end(), lessByKey);

            std::vector<uint32_t> out;
            out.reserve(dag.size());
            while (!readyStack.empty())
            {
                const uint32_t node = readyStack.back();
                readyStack.pop_back();
                out.push_back(node);

                std::vector<uint32_t> orderedSuccs = dag[node];
                std::sort(orderedSuccs.begin(), orderedSuccs.end(), lessByKey);
                for (const uint32_t succ : orderedSuccs)
                {
                    if (indegree[succ] == 0)
                    {
                        throw std::runtime_error("toposort failed: duplicate ready-stack edge");
                    }
                    --indegree[succ];
                    if (indegree[succ] == 0)
                    {
                        readyStack.push_back(succ);
                    }
                }
            }
            if (out.size() != dag.size())
            {
                throw std::runtime_error("toposort failed: graph contains cycle");
            }
            return out;
        }

        std::vector<uint32_t> topoOrderForDagValueLocal(const std::vector<std::vector<uint32_t>> &dag,
                                                        const ClusterValueEdges *valueEdges)
        {
            std::vector<uint32_t> indegree(dag.size(), 0);
            for (uint32_t node = 0; node < dag.size(); ++node)
            {
                for (const auto succ : dag[node])
                {
                    if (succ < indegree.size())
                    {
                        ++indegree[succ];
                    }
                }
            }

            std::set<uint32_t> ready;
            for (uint32_t node = 0; node < indegree.size(); ++node)
            {
                if (indegree[node] == 0)
                {
                    ready.insert(node);
                }
            }

            std::vector<uint32_t> out;
            out.reserve(dag.size());
            uint32_t previous = kInvalidActivitySupernodeId;
            while (!ready.empty())
            {
                uint32_t node = *ready.begin();
                if (valueEdges != nullptr && previous != kInvalidActivitySupernodeId &&
                    previous < valueEdges->outgoing.size())
                {
                    std::size_t bestWeight = 0;
                    for (const auto &[candidate, weight] : valueEdges->outgoing[previous])
                    {
                        if (ready.find(candidate) == ready.end())
                        {
                            continue;
                        }
                        if (weight > bestWeight || (weight == bestWeight && candidate < node))
                        {
                            node = candidate;
                            bestWeight = weight;
                        }
                    }
                }

                ready.erase(node);
                out.push_back(node);
                previous = node;

                if (node >= dag.size())
                {
                    continue;
                }
                for (const auto succ : dag[node])
                {
                    if (succ >= indegree.size() || indegree[succ] == 0)
                    {
                        continue;
                    }
                    --indegree[succ];
                    if (indegree[succ] == 0)
                    {
                        ready.insert(succ);
                    }
                }
            }
            if (out.size() != dag.size())
            {
                throw std::runtime_error("toposort failed: graph contains cycle");
            }
            return out;
        }

        void appendFirrtlEffectEdges(std::vector<std::vector<uint32_t>> &dag,
                                     std::span<const core::OperationId> effects,
                                     const std::vector<uint32_t> &ownerByOpIndex)
        {
            uint32_t previous = kInvalidActivitySupernodeId;
            for (const auto effect : effects)
            {
                const uint32_t owner = ownerByOpIndex[effect.index];
                if (owner == kInvalidActivitySupernodeId)
                {
                    continue;
                }
                if (previous != kInvalidActivitySupernodeId && previous != owner &&
                    std::ranges::find(dag[previous], owner) == dag[previous].end())
                {
                    dag[previous].push_back(owner);
                }
                previous = owner;
            }
        }

        void buildComputeDag(ComputeRewriteBuild &build,
                             const std::vector<uint32_t> &nodeOfOpByIndex,
                             const wolvrix::lib::core::Graph &graph)
        {
            build.computeDag.assign(build.computeNodes.size(), {});
            build.stats.computeNodeBoundaryValues = 0;
            build.stats.computeNodeBoundaryDeclaredValues = 0;
            build.stats.computeNodeBoundaryDeclaredEdges = 0;
            std::unordered_set<uint64_t> seen;
            std::unordered_set<wolvrix::lib::core::ValueId, wolvrix::lib::core::ValueIdHash> seenDeclaredValues;
            std::unordered_set<uint64_t> seenDeclaredEdges;
            for (uint32_t nodeId = 0; nodeId < build.computeNodes.size(); ++nodeId)
            {
                for (const auto boundary : build.computeNodes[nodeId].boundaryInputs)
                {
                    const bool declaredBoundary =
                        build.declaredValueComputeNodeBoundary &&
                        isDeclaredCutValue(graph, build.canonicalValues, boundary);
                    if (declaredBoundary && seenDeclaredValues.insert(boundary).second)
                    {
                        ++build.stats.computeNodeBoundaryDeclaredValues;
                    }
                    const auto defOp = graph.valueDef(boundary);
                    if (!defOp.valid() || defOp.index >= nodeOfOpByIndex.size())
                    {
                        continue;
                    }
                    const uint32_t pred = nodeOfOpByIndex[defOp.index];
                    if (pred == kInvalidActivitySupernodeId || pred == nodeId)
                    {
                        continue;
                    }
                    const uint64_t packed = (static_cast<uint64_t>(pred) << 32) | nodeId;
                    if (seen.insert(packed).second)
                    {
                        build.computeDag[pred].push_back(nodeId);
                        ++build.stats.computeNodeBoundaryValues;
                    }
                    if (declaredBoundary && seenDeclaredEdges.insert(packed).second)
                    {
                        ++build.stats.computeNodeBoundaryDeclaredEdges;
                    }
                }
            }
            appendFirrtlEffectEdges(build.computeDag, build.orderedFirrtlEffects, nodeOfOpByIndex);
            for (auto &succs : build.computeDag)
            {
                std::sort(succs.begin(), succs.end());
            }
        }

        uint32_t topoPosForOp(const ActivityOpData &opData, wolvrix::lib::core::OperationId opId)
        {
            if (!opId.valid() || opId.index >= opData.topoPosByOpIndex.size())
            {
                return kInvalidActivitySupernodeId;
            }
            return opData.topoPosByOpIndex[opId.index];
        }

        bool topoLessOp(const ActivityOpData &opData,
                        wolvrix::lib::core::OperationId lhs,
                        wolvrix::lib::core::OperationId rhs)
        {
            const uint32_t lhsPos = topoPosForOp(opData, lhs);
            const uint32_t rhsPos = topoPosForOp(opData, rhs);
            if (lhsPos != rhsPos)
            {
                if (lhsPos == kInvalidActivitySupernodeId)
                {
                    return false;
                }
                if (rhsPos == kInvalidActivitySupernodeId)
                {
                    return true;
                }
                return lhsPos < rhsPos;
            }
            return lhs.index < rhs.index;
        }

        void recomputeComputeNodeOwnersAndBoundaries(ComputeRewriteBuild &build,
                                                     const wolvrix::lib::core::Graph &graph)
        {
            std::size_t mapSize = build.computeNodeOfOp.size();
            for (const auto &node : build.computeNodes)
            {
                for (const auto opId : node.ops)
                {
                    mapSize = std::max<std::size_t>(mapSize, opId.index + 1);
                }
            }
            build.computeNodeOfOp.assign(mapSize, kInvalidActivitySupernodeId);
            for (uint32_t nodeId = 0; nodeId < build.computeNodes.size(); ++nodeId)
            {
                auto &node = build.computeNodes[nodeId];
                node.boundaryInputs.clear();
                for (const auto opId : node.ops)
                {
                    if (opId.index >= build.computeNodeOfOp.size())
                    {
                        build.computeNodeOfOp.resize(opId.index + 1, kInvalidActivitySupernodeId);
                    }
                    build.computeNodeOfOp[opId.index] = nodeId;
                }
            }
            for (uint32_t nodeId = 0; nodeId < build.computeNodes.size(); ++nodeId)
            {
                auto &node = build.computeNodes[nodeId];
                for (const auto opId : node.ops)
                {
                    for (const auto operand : graph.opOperands(opId))
                    {
                        const auto defOp = graph.valueDef(operand);
                        if (!defOp.valid() || defOp.index >= build.computeNodeOfOp.size() ||
                            build.computeNodeOfOp[defOp.index] != nodeId)
                        {
                            if (!vectorContainsValue(node.boundaryInputs, operand))
                            {
                                node.boundaryInputs.push_back(operand);
                            }
                        }
                    }
                }
            }
        }

        bool computeNodeHasDeclaredCutViolation(const ComputeRewriteBuild &build,
                                                const wolvrix::lib::core::Graph &graph,
                                                uint32_t nodeId)
        {
            if (!build.declaredValueComputeNodeBoundary || nodeId >= build.computeNodes.size())
            {
                return false;
            }
            for (const auto opId : build.computeNodes[nodeId].ops)
            {
                for (const auto operand : graph.opOperands(opId))
                {
                    if (!isDeclaredCutValue(graph, build.canonicalValues, operand))
                    {
                        continue;
                    }
                    const auto defOp = graph.valueDef(operand);
                    if (!defOp.valid() || defOp.index >= build.computeNodeOfOp.size())
                    {
                        continue;
                    }
                    if (build.computeNodeOfOp[defOp.index] == nodeId)
                    {
                        return true;
                    }
                }
            }
            return false;
        }

        bool hasDeclaredCutViolation(const ComputeRewriteBuild &build,
                                     const wolvrix::lib::core::Graph &graph)
        {
            if (!build.declaredValueComputeNodeBoundary)
            {
                return false;
            }
            for (uint32_t nodeId = 0; nodeId < build.computeNodes.size(); ++nodeId)
            {
                if (computeNodeHasDeclaredCutViolation(build, graph, nodeId))
                {
                    return true;
                }
            }
            return false;
        }

        bool splitDeclaredCutComputeNodes(ComputeRewriteBuild &build,
                                          const wolvrix::lib::core::Graph &graph,
                                          const ActivityOpData &opData)
        {
            if (!build.declaredValueComputeNodeBoundary)
            {
                return true;
            }

            bool changed = false;
            std::vector<ComputeNode> nextNodes;
            nextNodes.reserve(build.computeNodes.size());

            for (uint32_t nodeId = 0; nodeId < build.computeNodes.size(); ++nodeId)
            {
                const auto &node = build.computeNodes[nodeId];
                if (!computeNodeHasDeclaredCutViolation(build, graph, nodeId))
                {
                    nextNodes.push_back(node);
                    continue;
                }

                std::vector<wolvrix::lib::core::OperationId> orderedOps = node.ops;
                std::sort(orderedOps.begin(), orderedOps.end(), [&](const auto lhs, const auto rhs) {
                    return topoLessOp(opData, lhs, rhs);
                });

                std::vector<wolvrix::lib::core::OperationId> chunkOps;
                std::unordered_set<uint32_t> chunkOpIndices;
                auto flushChunk = [&]() {
                    if (chunkOps.empty())
                    {
                        return;
                    }
                    ComputeNode chunk;
                    chunk.ops = std::move(chunkOps);
                    chunk.commonExpr = node.commonExpr;
                    nextNodes.push_back(std::move(chunk));
                    chunkOps = {};
                    chunkOpIndices.clear();
                };

                for (const auto opId : orderedOps)
                {
                    bool cutBeforeOp = false;
                    for (const auto operand : graph.opOperands(opId))
                    {
                        if (!isDeclaredCutValue(graph, build.canonicalValues, operand))
                        {
                            continue;
                        }
                        const auto defOp = graph.valueDef(operand);
                        if (!defOp.valid())
                        {
                            continue;
                        }
                        if (chunkOpIndices.find(defOp.index) != chunkOpIndices.end())
                        {
                            cutBeforeOp = true;
                            break;
                        }
                    }
                    if (cutBeforeOp)
                    {
                        flushChunk();
                    }
                    chunkOps.push_back(opId);
                    chunkOpIndices.insert(opId.index);
                }
                flushChunk();
                ++build.stats.computeNodeDeclaredCutViolationsFixed;
                changed = true;
            }

            if (changed)
            {
                build.computeNodes = std::move(nextNodes);
                recomputeComputeNodeOwnersAndBoundaries(build, graph);
            }
            if (hasDeclaredCutViolation(build, graph))
            {
                ++build.stats.computeNodeDeclaredCutViolationsFatal;
                return false;
            }
            return true;
        }

        bool splitCycleComputeNodesToSingletons(ComputeRewriteBuild &build,
                                                const wolvrix::lib::core::Graph &graph,
                                                const ActivityOpData &opData,
                                                const std::vector<uint32_t> &cycle)
        {
            if (cycle.empty())
            {
                return false;
            }
            std::vector<uint8_t> splitNode(build.computeNodes.size(), 0U);
            bool anySplit = false;
            std::size_t extraNodes = 0;
            for (const uint32_t nodeId : cycle)
            {
                if (nodeId >= build.computeNodes.size())
                {
                    continue;
                }
                if (build.computeNodes[nodeId].ops.size() <= 1)
                {
                    continue;
                }
                if (splitNode[nodeId] == 0U)
                {
                    splitNode[nodeId] = 1U;
                    anySplit = true;
                    extraNodes += build.computeNodes[nodeId].ops.size() - 1;
                }
            }
            if (!anySplit)
            {
                return false;
            }

            std::vector<ComputeNode> nextNodes;
            nextNodes.reserve(build.computeNodes.size() + extraNodes);
            for (uint32_t nodeId = 0; nodeId < build.computeNodes.size(); ++nodeId)
            {
                const auto &node = build.computeNodes[nodeId];
                if (splitNode[nodeId] == 0U)
                {
                    ComputeNode copy;
                    copy.ops = node.ops;
                    copy.commonExpr = node.commonExpr;
                    nextNodes.push_back(std::move(copy));
                    continue;
                }
                std::vector<wolvrix::lib::core::OperationId> orderedOps = node.ops;
                std::sort(orderedOps.begin(), orderedOps.end(), [&](const auto lhs, const auto rhs) {
                    return topoLessOp(opData, lhs, rhs);
                });
                for (const auto opId : orderedOps)
                {
                    ComputeNode split;
                    split.ops.push_back(opId);
                    split.commonExpr = node.commonExpr;
                    nextNodes.push_back(std::move(split));
                }
            }
            build.computeNodes = std::move(nextNodes);
            recomputeComputeNodeOwnersAndBoundaries(build, graph);
            return true;
        }

        void appendComputeNodeSummary(std::ostringstream &oss,
                                      const wolvrix::lib::core::Graph &graph,
                                      const ComputeRewriteBuild &build,
                                      const ActivityOpData &opData,
                                      uint32_t nodeId)
        {
            oss << "node=" << nodeId;
            if (nodeId >= build.computeNodes.size())
            {
                return;
            }
            const auto &node = build.computeNodes[nodeId];
            oss << ":ops=" << node.ops.size()
                << ":boundaries=" << node.boundaryInputs.size();
            if (node.commonExpr)
            {
                oss << ":common";
            }
            uint32_t minTopo = kInvalidActivitySupernodeId;
            uint32_t maxTopo = 0;
            for (const auto opId : node.ops)
            {
                if (!opId.valid() || opId.index >= opData.topoPosByOpIndex.size())
                {
                    continue;
                }
                const uint32_t pos = opData.topoPosByOpIndex[opId.index];
                if (pos == kInvalidActivitySupernodeId)
                {
                    continue;
                }
                minTopo = std::min(minTopo, pos);
                maxTopo = std::max(maxTopo, pos);
            }
            if (minTopo != kInvalidActivitySupernodeId)
            {
                oss << ":topo=[" << minTopo << "," << maxTopo << "]";
            }
            oss << "[";
            const std::size_t opLimit = std::min<std::size_t>(node.ops.size(), 6);
            for (std::size_t opIndex = 0; opIndex < opLimit; ++opIndex)
            {
                if (opIndex != 0)
                {
                    oss << ",";
                }
                const auto opId = node.ops[opIndex];
                oss << describeOp(graph, opId);
                if (opId.valid() && opId.index < opData.topoPosByOpIndex.size())
                {
                    const uint32_t pos = opData.topoPosByOpIndex[opId.index];
                    if (pos != kInvalidActivitySupernodeId)
                    {
                        oss << "@topo" << pos;
                    }
                }
            }
            if (node.ops.size() > opLimit)
            {
                oss << ",...";
            }
            oss << "]";
        }

        void appendComputeNodeEdgeReasons(std::ostringstream &oss,
                                          const wolvrix::lib::core::Graph &graph,
                                          const ComputeRewriteBuild &build,
                                          const ActivityOpData &opData,
                                          uint32_t from,
                                          uint32_t to)
        {
            oss << " edge " << from << " -> " << to << " via";
            if (to >= build.computeNodes.size())
            {
                oss << " <invalid-target>";
                return;
            }
            std::size_t printed = 0;
            for (const auto boundary : build.computeNodes[to].boundaryInputs)
            {
                const auto defOp = graph.valueDef(boundary);
                if (!defOp.valid() || defOp.index >= build.computeNodeOfOp.size() ||
                    build.computeNodeOfOp[defOp.index] != from)
                {
                    continue;
                }
                for (const auto useOp : build.computeNodes[to].ops)
                {
                    const auto operands = graph.opOperands(useOp);
                    for (std::size_t operandIndex = 0; operandIndex < operands.size(); ++operandIndex)
                    {
                        if (operands[operandIndex] != boundary)
                        {
                            continue;
                        }
                        if (printed == 0)
                        {
                            oss << " ";
                        }
                        else
                        {
                            oss << "; ";
                        }
                        oss << describeValue(graph, boundary)
                            << " def=" << describeOp(graph, defOp);
                        if (defOp.index < opData.topoPosByOpIndex.size())
                        {
                            const uint32_t pos = opData.topoPosByOpIndex[defOp.index];
                            if (pos != kInvalidActivitySupernodeId)
                            {
                                oss << "@topo" << pos;
                            }
                        }
                        oss << " use=" << describeOp(graph, useOp)
                            << "(operand=" << operandIndex;
                        if (useOp.index < opData.topoPosByOpIndex.size())
                        {
                            const uint32_t pos = opData.topoPosByOpIndex[useOp.index];
                            if (pos != kInvalidActivitySupernodeId)
                            {
                                oss << ",topo=" << pos;
                            }
                        }
                        oss << ")";
                        ++printed;
                        if (printed >= 6)
                        {
                            oss << "; ...";
                            return;
                        }
                    }
                }
            }
            if (printed == 0)
            {
                oss << " <no matching boundary found>";
            }
        }

        struct NodeClusterView
        {
            std::vector<std::vector<uint32_t>> members;
            std::vector<std::vector<uint32_t>> preds;
            std::vector<std::vector<uint32_t>> succs;
            std::vector<uint32_t> clusterOfNode;
        };

        struct ComputeBoundaryIndex
        {
            struct Entry
            {
                uint32_t valueIndex;
                uint32_t predNode;
            };

            std::vector<std::size_t> nodeOffsets;
            std::vector<Entry> entries;
            std::vector<uint32_t> valueStamps;
            uint32_t stamp = 0;

            std::span<const Entry> forNode(uint32_t node) const
            {
                const std::size_t begin = nodeOffsets[node];
                return std::span(entries).subspan(begin, nodeOffsets[node + 1] - begin);
            }

            void beginTarget()
            {
                if (++stamp == 0)
                {
                    std::fill(valueStamps.begin(), valueStamps.end(), 0);
                    stamp = 1;
                }
            }

            bool firstUse(uint32_t valueIndex)
            {
                if (valueStamps[valueIndex] == stamp)
                {
                    return false;
                }
                valueStamps[valueIndex] = stamp;
                return true;
            }
        };

        ComputeBoundaryIndex buildComputeBoundaryIndex(const ComputeRewriteBuild &rewrite,
                                                       const wolvrix::lib::core::Graph &graph)
        {
            ComputeBoundaryIndex index;
            index.nodeOffsets.reserve(rewrite.computeNodes.size() + 1);
            std::size_t boundaryCount = 0;
            for (const auto &node : rewrite.computeNodes)
            {
                boundaryCount += node.boundaryInputs.size();
            }
            index.entries.reserve(boundaryCount);
            uint32_t maxValueIndex = 0;
            for (const auto &node : rewrite.computeNodes)
            {
                index.nodeOffsets.push_back(index.entries.size());
                for (const auto value : node.boundaryInputs)
                {
                    const auto def = graph.valueDef(value);
                    if (!def.valid() || def.index >= rewrite.computeNodeOfOp.size())
                    {
                        continue;
                    }
                    const uint32_t pred = rewrite.computeNodeOfOp[def.index];
                    if (pred < rewrite.computeNodes.size())
                    {
                        index.entries.push_back({value.index, pred});
                        maxValueIndex = std::max(maxValueIndex, value.index);
                    }
                }
            }
            index.nodeOffsets.push_back(index.entries.size());
            index.valueStamps.resize(static_cast<std::size_t>(maxValueIndex) + 1);
            return index;
        }

        NodeClusterView buildNodeClusterView(const std::vector<std::vector<uint32_t>> &clusters,
                                             const std::vector<std::vector<uint32_t>> &nodeDag,
                                             std::size_t nodeCount)
        {
            NodeClusterView view;
            view.members = clusters;
            view.preds.resize(clusters.size());
            view.succs.resize(clusters.size());
            view.clusterOfNode.assign(nodeCount, kInvalidActivitySupernodeId);
            for (uint32_t clusterId = 0; clusterId < view.members.size(); ++clusterId)
            {
                auto &members = view.members[clusterId];
                std::sort(members.begin(), members.end());
                members.erase(std::unique(members.begin(), members.end()), members.end());
                for (const auto node : members)
                {
                    if (node < view.clusterOfNode.size())
                    {
                        view.clusterOfNode[node] = clusterId;
                    }
                }
            }
            for (uint32_t node = 0; node < nodeDag.size(); ++node)
            {
                const uint32_t from = node < view.clusterOfNode.size() ? view.clusterOfNode[node]
                                                                       : kInvalidActivitySupernodeId;
                if (from == kInvalidActivitySupernodeId)
                {
                    continue;
                }
                for (const auto succNode : nodeDag[node])
                {
                    const uint32_t to = succNode < view.clusterOfNode.size() ? view.clusterOfNode[succNode]
                                                                             : kInvalidActivitySupernodeId;
                    if (to == kInvalidActivitySupernodeId || to == from)
                    {
                        continue;
                    }
                    view.succs[from].push_back(to);
                    view.preds[to].push_back(from);
                }
            }
            for (auto &preds : view.preds)
            {
                std::sort(preds.begin(), preds.end());
                preds.erase(std::unique(preds.begin(), preds.end()), preds.end());
            }
            for (auto &succs : view.succs)
            {
                std::sort(succs.begin(), succs.end());
                succs.erase(std::unique(succs.begin(), succs.end()), succs.end());
            }
            return view;
        }

        ClusterValueEdges buildClusterValueEdges(const NodeClusterView &view,
                                                 const ComputeRewriteBuild &rewrite,
                                                 const wolvrix::lib::core::Graph &graph)
        {
            ClusterValueEdges out;
            out.outgoing.resize(view.members.size());
            out.sourceValuesByCluster.resize(view.members.size());
            out.targetValuesByCluster.resize(view.members.size());
            out.commitSuccsByCluster.resize(view.members.size());
            std::unordered_map<wolvrix::lib::core::ValueId,
                               uint32_t,
                               wolvrix::lib::core::ValueIdHash>
                valueToFanout;
            for (uint32_t toCluster = 0; toCluster < view.members.size(); ++toCluster)
            {
                for (const auto nodeId : view.members[toCluster])
                {
                    if (nodeId >= rewrite.computeNodes.size())
                    {
                        continue;
                    }
                    for (const auto boundary : rewrite.computeNodes[nodeId].boundaryInputs)
                    {
                        const auto defOp = graph.valueDef(boundary);
                        if (!defOp.valid() || defOp.index >= rewrite.computeNodeOfOp.size())
                        {
                            continue;
                        }
                        const uint32_t predNode = rewrite.computeNodeOfOp[defOp.index];
                        if (predNode == kInvalidActivitySupernodeId || predNode >= view.clusterOfNode.size())
                        {
                            continue;
                        }
                        const uint32_t fromCluster = view.clusterOfNode[predNode];
                        if (fromCluster == kInvalidActivitySupernodeId || fromCluster == toCluster)
                        {
                            continue;
                        }
                        auto [it, inserted] =
                            valueToFanout.emplace(boundary, static_cast<uint32_t>(out.valueFanouts.size()));
                        if (inserted)
                        {
                            ClusterValueEdges::ValueFanout fanout;
                            fanout.sourceCluster = fromCluster;
                            out.valueFanouts.push_back(std::move(fanout));
                            out.fanoutValues.push_back(boundary);
                            if (fromCluster < out.sourceValuesByCluster.size())
                            {
                                out.sourceValuesByCluster[fromCluster].push_back(it->second);
                            }
                        }
                        auto &targets = out.valueFanouts[it->second].targetClusters;
                        if (std::find(targets.begin(), targets.end(), toCluster) == targets.end())
                        {
                            targets.push_back(toCluster);
                            ++out.weights[packClusterPair(fromCluster, toCluster)];
                            if (toCluster < out.targetValuesByCluster.size())
                            {
                                out.targetValuesByCluster[toCluster].push_back(it->second);
                            }
                        }
                    }
                }
            }
            const uint32_t commitBase = static_cast<uint32_t>(view.members.size());
            for (uint32_t commitId = 0; commitId < rewrite.commitNodes.size(); ++commitId)
            {
                const auto &commit = rewrite.commitNodes[commitId];
                for (const auto input : commit.inputValues)
                {
                    const auto defOp = graph.valueDef(input);
                    if (!defOp.valid() || defOp.index >= rewrite.computeNodeOfOp.size())
                    {
                        continue;
                    }
                    const uint32_t predNode = rewrite.computeNodeOfOp[defOp.index];
                    if (predNode == kInvalidActivitySupernodeId ||
                        predNode >= view.clusterOfNode.size())
                    {
                        continue;
                    }
                    const uint32_t fromCluster = view.clusterOfNode[predNode];
                    if (fromCluster == kInvalidActivitySupernodeId ||
                        fromCluster >= out.commitSuccsByCluster.size())
                    {
                        continue;
                    }
                    out.commitSuccsByCluster[fromCluster].push_back(commitBase + commitId);
                }
            }
            for (auto &fanout : out.valueFanouts)
            {
                std::sort(fanout.targetClusters.begin(), fanout.targetClusters.end());
            }
            for (auto &values : out.sourceValuesByCluster)
            {
                std::sort(values.begin(), values.end());
                values.erase(std::unique(values.begin(), values.end()), values.end());
            }
            for (auto &values : out.targetValuesByCluster)
            {
                std::sort(values.begin(), values.end());
                values.erase(std::unique(values.begin(), values.end()), values.end());
            }
            for (auto &succs : out.commitSuccsByCluster)
            {
                std::sort(succs.begin(), succs.end());
                succs.erase(std::unique(succs.begin(), succs.end()), succs.end());
            }
            for (const auto &[packed, weight] : out.weights)
            {
                const uint32_t from = static_cast<uint32_t>(packed >> 32);
                const uint32_t to = static_cast<uint32_t>(packed & 0xffffffffu);
                if (from < out.outgoing.size())
                {
                    out.outgoing[from].push_back({to, weight});
                }
            }
            for (auto &edges : out.outgoing)
            {
                std::sort(edges.begin(),
                          edges.end(),
                          [](const auto &lhs, const auto &rhs)
                          {
                              if (lhs.second != rhs.second)
                              {
                                  return lhs.second > rhs.second;
                              }
                              return lhs.first < rhs.first;
                          });
            }
            return out;
        }

        void recordInitialComputeSupernodeStats(const NodeClusterView &view,
                                                const ClusterValueEdges &valueEdges,
                                                ComputeRewriteBuild &rewrite,
                                                const wolvrix::lib::core::Graph &graph,
                                                const std::vector<uint32_t> &nodeOpSizes)
        {
            auto &stats = rewrite.stats;
            stats.initialComputeSupernodes = view.members.size();
            stats.initialComputeSupernodeOpsTotal = 0;
            stats.initialComputeSupernodeDagEdges = 0;
            stats.initialBoundaryValues = 0;
            stats.initialBoundaryActivationEdges = 0;
            stats.initialComputeComputeValuePairs = 0;
            stats.initialComputeCommitValuePairs = 0;
            for (const auto &members : view.members)
            {
                stats.initialComputeSupernodeOpsTotal += clusterOpSize(members, nodeOpSizes);
            }

            std::unordered_set<uint64_t> dagEdges;
            dagEdges.reserve(valueEdges.weights.size() + rewrite.commitNodes.size());
            std::unordered_set<std::size_t> boundaryValues;
            boundaryValues.reserve(valueEdges.valueFanouts.size() + rewrite.commitNodes.size());

            auto noteComputeFanout = [&](wolvrix::lib::core::ValueId value, uint32_t from, uint32_t to) {
                if (!value.valid() || from == kInvalidActivitySupernodeId ||
                    to == kInvalidActivitySupernodeId || from == to)
                {
                    return;
                }
                boundaryValues.insert(value.index);
                dagEdges.insert(packClusterPair(from, to));
                ++stats.initialBoundaryActivationEdges;
                ++stats.initialComputeComputeValuePairs;
            };

            for (std::size_t valueFanoutId = 0; valueFanoutId < valueEdges.valueFanouts.size(); ++valueFanoutId)
            {
                if (valueFanoutId >= valueEdges.fanoutValues.size())
                {
                    continue;
                }
                const auto value = valueEdges.fanoutValues[valueFanoutId];
                const auto &fanout = valueEdges.valueFanouts[valueFanoutId];
                for (const uint32_t to : fanout.targetClusters)
                {
                    noteComputeFanout(value, fanout.sourceCluster, to);
                }
            }

            const uint32_t commitBase = static_cast<uint32_t>(view.members.size());
            for (uint32_t commitId = 0; commitId < rewrite.commitNodes.size(); ++commitId)
            {
                const auto &commit = rewrite.commitNodes[commitId];
                for (const auto input : commit.inputValues)
                {
                    const auto defOp = graph.valueDef(input);
                    if (!defOp.valid() || defOp.index >= rewrite.computeNodeOfOp.size())
                    {
                        continue;
                    }
                    const uint32_t predNode = rewrite.computeNodeOfOp[defOp.index];
                    if (predNode == kInvalidActivitySupernodeId ||
                        predNode >= view.clusterOfNode.size())
                    {
                        continue;
                    }
                    const uint32_t from = view.clusterOfNode[predNode];
                    if (from == kInvalidActivitySupernodeId)
                    {
                        continue;
                    }
                    boundaryValues.insert(input.index);
                    dagEdges.insert(packClusterPair(from, commitBase + commitId));
                    ++stats.initialBoundaryActivationEdges;
                    ++stats.initialComputeCommitValuePairs;
                }
            }

            stats.initialComputeSupernodeDagEdges = dagEdges.size();
            stats.initialBoundaryValues = boundaryValues.size();
        }

        std::vector<std::vector<uint32_t>> canonicalizeNodeClusters(std::vector<std::vector<uint32_t>> clusters,
                                                                    const std::vector<uint32_t> &nodeTopoPos)
        {
            for (auto &members : clusters)
            {
                std::sort(members.begin(),
                          members.end(),
                          [&](uint32_t lhs, uint32_t rhs)
                          {
                              const uint32_t lhsPos = lhs < nodeTopoPos.size() ? nodeTopoPos[lhs]
                                                                               : kInvalidActivitySupernodeId;
                              const uint32_t rhsPos = rhs < nodeTopoPos.size() ? nodeTopoPos[rhs]
                                                                               : kInvalidActivitySupernodeId;
                              if (lhsPos != rhsPos)
                              {
                                  return lhsPos < rhsPos;
                              }
                              return lhs < rhs;
                          });
            }
            std::sort(clusters.begin(),
                      clusters.end(),
                      [&](const auto &lhs, const auto &rhs)
                      {
                          const uint32_t lhsHead =
                              lhs.empty() || lhs.front() >= nodeTopoPos.size() ? kInvalidActivitySupernodeId
                                                                               : nodeTopoPos[lhs.front()];
                          const uint32_t rhsHead =
                              rhs.empty() || rhs.front() >= nodeTopoPos.size() ? kInvalidActivitySupernodeId
                                                                               : nodeTopoPos[rhs.front()];
                          if (lhsHead != rhsHead)
                          {
                              return lhsHead < rhsHead;
                          }
                          return lhs < rhs;
                      });
            return clusters;
        }

        std::string formatTopCounts(const ActivityScheduleSummaryStats::KindCountMap &counts,
                                    std::size_t limit)
        {
            std::vector<std::pair<std::string, std::size_t>> ordered(counts.begin(), counts.end());
            std::sort(ordered.begin(),
                      ordered.end(),
                      [](const auto &lhs, const auto &rhs)
                      {
                          if (lhs.second != rhs.second)
                          {
                              return lhs.second > rhs.second;
                          }
                          return lhs.first < rhs.first;
                      });
            std::ostringstream oss;
            for (std::size_t i = 0; i < ordered.size() && i < limit; ++i)
            {
                if (i != 0)
                {
                    oss << ",";
                }
                oss << ordered[i].first << ":" << ordered[i].second;
            }
            return oss.str();
        }

        std::size_t percentileOfSorted(const std::vector<std::size_t> &values, std::size_t pct)
        {
            if (values.empty())
            {
                return 0;
            }
            const std::size_t index =
                std::min(values.size() - 1, (values.size() - 1) * pct / static_cast<std::size_t>(100));
            return values[index];
        }

        std::string summarizeCoarsenClusterShape(const NodeClusterView &view,
                                                 const ComputeRewriteBuild &rewrite,
                                                 const wolvrix::lib::core::Graph &graph,
                                                 const std::vector<uint32_t> &nodeOpSizes)
        {
            std::size_t isolated = 0;
            std::size_t sources = 0;
            std::size_t sinks = 0;
            std::size_t linear = 0;
            std::size_t forks = 0;
            std::size_t joins = 0;
            std::size_t maxPred = 0;
            std::size_t maxSucc = 0;
            std::vector<std::size_t> opSizes;
            opSizes.reserve(view.members.size());
            ActivityScheduleSummaryStats::KindCountMap boundaryDefKinds;
            ActivityScheduleSummaryStats::KindCountMap boundaryUseKinds;

            for (uint32_t clusterId = 0; clusterId < view.members.size(); ++clusterId)
            {
                const std::size_t predCount = clusterId < view.preds.size() ? view.preds[clusterId].size() : 0;
                const std::size_t succCount = clusterId < view.succs.size() ? view.succs[clusterId].size() : 0;
                maxPred = std::max(maxPred, predCount);
                maxSucc = std::max(maxSucc, succCount);
                if (predCount == 0 && succCount == 0)
                {
                    ++isolated;
                }
                if (predCount == 0 && succCount != 0)
                {
                    ++sources;
                }
                if (succCount == 0 && predCount != 0)
                {
                    ++sinks;
                }
                if (predCount == 1 && succCount == 1)
                {
                    ++linear;
                }
                if (succCount > 1)
                {
                    ++forks;
                }
                if (predCount > 1)
                {
                    ++joins;
                }
                opSizes.push_back(clusterOpSize(view.members[clusterId], nodeOpSizes));

                for (const auto nodeId : view.members[clusterId])
                {
                    if (nodeId >= rewrite.computeNodes.size())
                    {
                        continue;
                    }
                    const auto &computeNode = rewrite.computeNodes[nodeId];
                    for (const auto boundary : computeNode.boundaryInputs)
                    {
                        const auto defOp = graph.valueDef(boundary);
                        if (!defOp.valid() || defOp.index >= rewrite.computeNodeOfOp.size())
                        {
                            continue;
                        }
                        const uint32_t predNode = rewrite.computeNodeOfOp[defOp.index];
                        if (predNode == kInvalidActivitySupernodeId ||
                            predNode >= view.clusterOfNode.size() ||
                            view.clusterOfNode[predNode] == clusterId)
                        {
                            continue;
                        }
                        ++boundaryDefKinds[std::string(wolvrix::lib::core::toString(graph.opKind(defOp)))];
                        if (!computeNode.ops.empty())
                        {
                            ++boundaryUseKinds[
                                std::string(wolvrix::lib::core::toString(graph.opKind(computeNode.ops.front())))];
                        }
                    }
                }
            }

            std::sort(opSizes.begin(), opSizes.end());
            const std::size_t totalOps =
                std::accumulate(opSizes.begin(), opSizes.end(), static_cast<std::size_t>(0));
            const std::size_t meanOps = opSizes.empty() ? 0 : totalOps / opSizes.size();

            std::ostringstream oss;
            oss << "clusters=" << view.members.size()
                << " isolated=" << isolated
                << " sources=" << sources
                << " sinks=" << sinks
                << " linear=" << linear
                << " forks=" << forks
                << " joins=" << joins
                << " max_pred=" << maxPred
                << " max_succ=" << maxSucc
                << " op_size_min=" << (opSizes.empty() ? 0 : opSizes.front())
                << " op_size_mean=" << meanOps
                << " op_size_p50=" << percentileOfSorted(opSizes, 50)
                << " op_size_p90=" << percentileOfSorted(opSizes, 90)
                << " op_size_max=" << (opSizes.empty() ? 0 : opSizes.back())
                << " boundary_def_kinds=" << formatTopCounts(boundaryDefKinds, 12)
                << " boundary_use_kinds=" << formatTopCounts(boundaryUseKinds, 12);
            return oss.str();
        }

        bool orderNodeClustersTopologically(std::vector<std::vector<uint32_t>> &clusters,
                                            const std::vector<std::vector<uint32_t>> &nodeDag,
                                            std::size_t nodeCount,
                                            const ComputeRewriteBuild *rewrite,
                                            const wolvrix::lib::core::Graph *graph)
        {
            if (clusters.empty())
            {
                return true;
            }
            const NodeClusterView view = buildNodeClusterView(clusters, nodeDag, nodeCount);
            std::vector<uint32_t> order;
            try
            {
                (void)rewrite;
                (void)graph;
                order = topoOrderForDagValueLocal(view.succs, nullptr);
            }
            catch (const std::exception &)
            {
                return false;
            }
            if (order.size() != view.members.size())
            {
                return false;
            }
            std::vector<std::vector<uint32_t>> out;
            out.reserve(order.size());
            for (const auto clusterId : order)
            {
                if (clusterId >= view.members.size())
                {
                    return false;
                }
                out.push_back(view.members[clusterId]);
            }
            clusters = std::move(out);
            return true;
        }

        std::uint64_t nodeSiblingPredHash(const std::vector<uint32_t> &preds)
        {
            std::uint64_t hash = static_cast<std::uint64_t>(preds.size()) * 0x9e3779b185ebca87ull;
            for (uint32_t pred : preds)
            {
                hash ^= static_cast<std::uint64_t>(pred) + 0x9e3779b97f4a7c15ull + (hash << 6) + (hash >> 2);
            }
            return hash;
        }

        bool tryMergeNodeSiblings(std::vector<std::vector<uint32_t>> &clusters,
                                  const std::vector<std::vector<uint32_t>> &nodeDag,
                                  std::size_t nodeCount,
                                  const std::vector<uint32_t> &nodeTopoPos,
                                  const std::vector<uint32_t> &nodeOpSizes,
                                  std::size_t maxOps,
                                  const ComputeRewriteBuild &rewrite,
                                  const wolvrix::lib::core::Graph &graph)
        {
            const auto view = buildNodeClusterView(clusters, nodeDag, nodeCount);
            std::unordered_map<std::uint64_t, std::vector<std::vector<uint32_t>>> buckets;
            buckets.reserve(view.members.size());
            for (uint32_t clusterId = 0; clusterId < view.members.size(); ++clusterId)
            {
                if (view.preds[clusterId].empty())
                {
                    continue;
                }
                auto &bucket = buckets[nodeSiblingPredHash(view.preds[clusterId])];
                auto groupIt = std::find_if(bucket.begin(),
                                            bucket.end(),
                                            [&](const auto &group)
                                            {
                                                return !group.empty() &&
                                                       view.preds[group.front()] == view.preds[clusterId];
                                            });
                if (groupIt == bucket.end())
                {
                    bucket.push_back(std::vector<uint32_t>{clusterId});
                }
                else
                {
                    groupIt->push_back(clusterId);
                }
            }

            DisjointSet dsu(view.members.size());
            std::vector<std::size_t> sizes(view.members.size(), 0);
            for (uint32_t clusterId = 0; clusterId < view.members.size(); ++clusterId)
            {
                sizes[clusterId] = clusterOpSize(view.members[clusterId], nodeOpSizes);
            }

            bool changed = false;
            for (auto &[_, bucket] : buckets)
            {
                for (auto &siblings : bucket)
                {
                    if (siblings.size() < 2)
                    {
                        continue;
                    }
                    std::sort(siblings.begin(), siblings.end());
                    uint32_t anchor = dsu.find(siblings.front());
                    for (std::size_t index = 1; index < siblings.size(); ++index)
                    {
                        uint32_t lhs = dsu.find(anchor);
                        uint32_t rhs = dsu.find(siblings[index]);
                        if (lhs == rhs)
                        {
                            continue;
                        }
                        if (sizes[lhs] + sizes[rhs] > maxOps)
                        {
                            anchor = rhs;
                            continue;
                        }
                        if (dsu.unite(lhs, rhs))
                        {
                            const uint32_t root = dsu.find(lhs);
                            sizes[root] = sizes[lhs] + sizes[rhs];
                            anchor = root;
                            changed = true;
                        }
                    }
                }
            }
            if (!changed)
            {
                return false;
            }

            std::unordered_map<uint32_t, uint32_t> rootToCluster;
            std::vector<std::vector<uint32_t>> out;
            out.reserve(view.members.size());
            for (uint32_t clusterId = 0; clusterId < view.members.size(); ++clusterId)
            {
                const uint32_t root = dsu.find(clusterId);
                auto [it, inserted] = rootToCluster.emplace(root, static_cast<uint32_t>(out.size()));
                if (inserted)
                {
                    out.push_back({});
                }
                out[it->second].insert(out[it->second].end(),
                                       view.members[clusterId].begin(),
                                       view.members[clusterId].end());
            }
            out = canonicalizeNodeClusters(std::move(out), nodeTopoPos);
            if (!orderNodeClustersTopologically(out, nodeDag, nodeCount, &rewrite, &graph))
            {
                return false;
            }
            clusters = std::move(out);
            return true;
        }

        bool tryMergeNodeOut1(std::vector<std::vector<uint32_t>> &clusters,
                              const std::vector<std::vector<uint32_t>> &nodeDag,
                              std::size_t nodeCount,
                              const std::vector<uint32_t> &nodeTopoPos,
                              const std::vector<uint32_t> &nodeOpSizes,
                              std::size_t maxOps,
                              const ComputeRewriteBuild &rewrite,
                              const wolvrix::lib::core::Graph &graph,
                              ComputeBoundaryIndex &boundaries)
        {
            const auto view = buildNodeClusterView(clusters, nodeDag, nodeCount);
            const std::size_t clusterCount = view.members.size();
            std::vector<uint32_t> singleSucc(clusterCount, kInvalidActivitySupernodeId);
            std::vector<uint8_t> targetOfOut1(clusterCount, 0);
            std::size_t singleSuccCount = 0;
            for (uint32_t from = 0; from < clusterCount; ++from)
            {
                if (view.succs[from].size() == 1)
                {
                    singleSucc[from] = view.succs[from].front();
                    targetOfOut1[singleSucc[from]] = 1;
                    ++singleSuccCount;
                }
            }
            if (singleSuccCount == 0)
            {
                return false;
            }

            // Score only single-successor candidates. Repeated uses of one
            // value anywhere in a target cluster count as one activation edge.
            std::vector<std::size_t> weights(clusterCount, 0);
            for (uint32_t to = 0; to < clusterCount; ++to)
            {
                if (!targetOfOut1[to])
                {
                    continue;
                }
                boundaries.beginTarget();
                for (const uint32_t node : view.members[to])
                {
                    for (const auto &boundary : boundaries.forNode(node))
                    {
                        const uint32_t from = view.clusterOfNode[boundary.predNode];
                        if (from != kInvalidActivitySupernodeId && singleSucc[from] == to &&
                            boundaries.firstUse(boundary.valueIndex))
                        {
                            ++weights[from];
                        }
                    }
                }
            }
            struct Candidate
            {
                uint32_t from = 0;
                uint32_t to = 0;
                std::size_t weight = 0;
            };
            std::vector<Candidate> candidates;
            candidates.reserve(singleSuccCount);
            for (uint32_t from = 0; from < clusterCount; ++from)
            {
                if (weights[from] != 0)
                {
                    candidates.push_back(Candidate{from, singleSucc[from], weights[from]});
                }
            }
            if (candidates.empty())
            {
                return false;
            }
            std::sort(candidates.begin(),
                      candidates.end(),
                      [](const auto &lhs, const auto &rhs)
                      {
                          if (lhs.weight != rhs.weight)
                          {
                              return lhs.weight > rhs.weight;
                          }
                          if (lhs.from != rhs.from)
                          {
                              return lhs.from < rhs.from;
                          }
                          return lhs.to < rhs.to;
                      });
            DisjointSet dsu(view.members.size());
            std::vector<std::size_t> sizes(view.members.size(), 0);
            for (uint32_t id = 0; id < view.members.size(); ++id)
            {
                sizes[id] = clusterOpSize(view.members[id], nodeOpSizes);
            }
            bool changed = false;
            for (const auto &candidate : candidates)
            {
                uint32_t lhs = dsu.find(candidate.from);
                uint32_t rhs = dsu.find(candidate.to);
                if (lhs == rhs || sizes[lhs] + sizes[rhs] > maxOps)
                {
                    continue;
                }
                if (dsu.unite(lhs, rhs))
                {
                    const uint32_t root = dsu.find(lhs);
                    sizes[root] = sizes[lhs] + sizes[rhs];
                    changed = true;
                }
            }
            if (!changed)
            {
                return false;
            }
            std::unordered_map<uint32_t, uint32_t> rootToCluster;
            std::vector<std::vector<uint32_t>> out;
            for (uint32_t id = 0; id < view.members.size(); ++id)
            {
                const uint32_t root = dsu.find(id);
                auto [it, inserted] = rootToCluster.emplace(root, static_cast<uint32_t>(out.size()));
                if (inserted)
                {
                    out.push_back({});
                }
                out[it->second].insert(out[it->second].end(), view.members[id].begin(), view.members[id].end());
            }
            out = canonicalizeNodeClusters(std::move(out), nodeTopoPos);
            if (!orderNodeClustersTopologically(out, nodeDag, nodeCount, &rewrite, &graph))
            {
                return false;
            }
            clusters = std::move(out);
            return true;
        }

        bool tryMergeNodeIn1(std::vector<std::vector<uint32_t>> &clusters,
                             const std::vector<std::vector<uint32_t>> &nodeDag,
                             std::size_t nodeCount,
                             const std::vector<uint32_t> &nodeTopoPos,
                             const std::vector<uint32_t> &nodeOpSizes,
                             std::size_t maxOps,
                             const ComputeRewriteBuild &rewrite,
                             const wolvrix::lib::core::Graph &graph,
                             ComputeBoundaryIndex &boundaries)
        {
            const auto view = buildNodeClusterView(clusters, nodeDag, nodeCount);
            struct Candidate
            {
                uint32_t from = 0;
                uint32_t to = 0;
                std::size_t weight = 0;
            };
            std::vector<Candidate> candidates;
            candidates.reserve(view.members.size());
            for (uint32_t id = 0; id < view.members.size(); ++id)
            {
                if (view.preds[id].size() != 1)
                {
                    continue;
                }
                const uint32_t pred = view.preds[id].front();
                boundaries.beginTarget();
                std::size_t weight = 0;
                for (const uint32_t node : view.members[id])
                {
                    for (const auto &boundary : boundaries.forNode(node))
                    {
                        if (view.clusterOfNode[boundary.predNode] == pred &&
                            boundaries.firstUse(boundary.valueIndex))
                        {
                            ++weight;
                        }
                    }
                }
                if (weight == 0)
                {
                    continue;
                }
                candidates.push_back(Candidate{pred, id, weight});
            }
            if (candidates.empty())
            {
                return false;
            }
            std::sort(candidates.begin(),
                      candidates.end(),
                      [](const auto &lhs, const auto &rhs)
                      {
                          if (lhs.weight != rhs.weight)
                          {
                              return lhs.weight > rhs.weight;
                          }
                          if (lhs.from != rhs.from)
                          {
                              return lhs.from < rhs.from;
                          }
                          return lhs.to < rhs.to;
                      });
            DisjointSet dsu(view.members.size());
            std::vector<std::size_t> sizes(view.members.size(), 0);
            for (uint32_t id = 0; id < view.members.size(); ++id)
            {
                sizes[id] = clusterOpSize(view.members[id], nodeOpSizes);
            }
            bool changed = false;
            for (const auto &candidate : candidates)
            {
                uint32_t lhs = dsu.find(candidate.to);
                uint32_t rhs = dsu.find(candidate.from);
                if (lhs == rhs || sizes[lhs] + sizes[rhs] > maxOps)
                {
                    continue;
                }
                if (dsu.unite(lhs, rhs))
                {
                    const uint32_t root = dsu.find(lhs);
                    sizes[root] = sizes[lhs] + sizes[rhs];
                    changed = true;
                }
            }
            if (!changed)
            {
                return false;
            }
            std::unordered_map<uint32_t, uint32_t> rootToCluster;
            std::vector<std::vector<uint32_t>> out;
            for (uint32_t id = 0; id < view.members.size(); ++id)
            {
                const uint32_t root = dsu.find(id);
                auto [it, inserted] = rootToCluster.emplace(root, static_cast<uint32_t>(out.size()));
                if (inserted)
                {
                    out.push_back({});
                }
                out[it->second].insert(out[it->second].end(), view.members[id].begin(), view.members[id].end());
            }
            out = canonicalizeNodeClusters(std::move(out), nodeTopoPos);
            if (!orderNodeClustersTopologically(out, nodeDag, nodeCount, &rewrite, &graph))
            {
                return false;
            }
            clusters = std::move(out);
            return true;
        }

        std::vector<std::vector<uint32_t>> buildComputeSupernodeSegments(const NodeClusterView &view,
                                                                         const ClusterValueEdges &valueEdges,
                                                                         const std::vector<uint32_t> &nodeOpSizes,
                                                                         std::size_t maxNodes,
                                                                         const std::vector<double> *valueWeights,
                                                                         double segmentPenalty)
        {
            const std::size_t count = view.members.size();
            if (count == 0)
            {
                return {};
            }

            std::vector<std::size_t> prefixSize(count + 1, 0);
            for (std::size_t i = 0; i < count; ++i)
            {
                prefixSize[i + 1] = prefixSize[i] + clusterOpSize(view.members[i], nodeOpSizes);
            }

            auto segmentSize = [&](std::size_t begin, std::size_t end) {
                return prefixSize[end] - prefixSize[begin];
            };

            constexpr double kInf = std::numeric_limits<double>::infinity();
            std::vector<double> dp(count + 1, kInf);
            std::vector<std::size_t> prev(count + 1, 0);
            std::vector<uint32_t> targetSeen(valueEdges.valueFanouts.size(), 0);
            std::vector<uint32_t> countedIncoming(valueEdges.valueFanouts.size(), 0);
            const auto fanoutWeight = [&](uint32_t valueId) -> double {
                if (valueWeights != nullptr && valueId < valueWeights->size())
                {
                    return std::max(0.0, (*valueWeights)[valueId]);
                }
                return 1.0;
            };
            dp[0] = 0;
            for (std::size_t end = 1; end <= count; ++end)
            {
                const uint32_t stamp = static_cast<uint32_t>(end);
                double incomingActivationCost = 0.0;
                for (std::size_t begin = end; begin > 0; --begin)
                {
                    const std::size_t start = begin - 1;
                    const std::size_t size = segmentSize(start, end);
                    if (size > maxNodes && start + 1 < end)
                    {
                        break;
                    }
                    if (size > maxNodes && start + 1 == end)
                    {
                        continue;
                    }
                    if (start < valueEdges.targetValuesByCluster.size())
                    {
                        for (const auto valueId : valueEdges.targetValuesByCluster[start])
                        {
                            if (valueId >= valueEdges.valueFanouts.size() || targetSeen[valueId] == stamp)
                            {
                                continue;
                            }
                            targetSeen[valueId] = stamp;
                            if (valueEdges.valueFanouts[valueId].sourceCluster < start)
                            {
                                countedIncoming[valueId] = stamp;
                                incomingActivationCost += fanoutWeight(valueId);
                            }
                        }
                    }
                    if (start < valueEdges.sourceValuesByCluster.size())
                    {
                        for (const auto valueId : valueEdges.sourceValuesByCluster[start])
                        {
                            if (valueId < countedIncoming.size() && countedIncoming[valueId] == stamp)
                            {
                                countedIncoming[valueId] = 0;
                                incomingActivationCost -= fanoutWeight(valueId);
                            }
                        }
                    }
                    if (dp[start] == kInf)
                    {
                        continue;
                    }
                    const double candidate = dp[start] + incomingActivationCost + segmentPenalty;
                    if (candidate + 1e-12 < dp[end] ||
                        (std::fabs(candidate - dp[end]) <= 1e-12 && (end - start) > (end - prev[end])))
                    {
                        dp[end] = candidate;
                        prev[end] = start;
                    }
                }
                if (dp[end] == kInf)
                {
                    dp[end] = dp[end - 1] + 1;
                    prev[end] = end - 1;
                }
            }

            std::vector<std::pair<std::size_t, std::size_t>> ranges;
            for (std::size_t end = count; end > 0;)
            {
                const std::size_t begin = prev[end];
                ranges.emplace_back(begin, end);
                end = begin;
            }
            std::reverse(ranges.begin(), ranges.end());

            std::vector<std::vector<uint32_t>> segments;
            segments.reserve(ranges.size());
            for (const auto &[begin, end] : ranges)
            {
                std::vector<uint32_t> segment;
                segment.reserve(end - begin);
                for (std::size_t cluster = begin; cluster < end; ++cluster)
                {
                    segment.push_back(static_cast<uint32_t>(cluster));
                }
                segments.push_back(std::move(segment));
            }
            return segments;
        }

        std::vector<std::vector<uint32_t>> flattenNodeSegments(const NodeClusterView &view,
                                                               const std::vector<std::vector<uint32_t>> &segments,
                                                               const std::vector<uint32_t> &nodeTopoPos)
        {
            std::vector<std::vector<uint32_t>> out;
            out.reserve(segments.size());
            for (const auto &segment : segments)
            {
                std::vector<uint32_t> nodes;
                for (const auto clusterId : segment)
                {
                    if (clusterId < view.members.size())
                    {
                        nodes.insert(nodes.end(), view.members[clusterId].begin(), view.members[clusterId].end());
                    }
                }
                out.push_back(std::move(nodes));
            }
            for (auto &nodes : out)
            {
                std::sort(nodes.begin(),
                          nodes.end(),
                          [&](uint32_t lhs, uint32_t rhs)
                          {
                              const uint32_t lhsPos = lhs < nodeTopoPos.size() ? nodeTopoPos[lhs]
                                                                               : kInvalidActivitySupernodeId;
                              const uint32_t rhsPos = rhs < nodeTopoPos.size() ? nodeTopoPos[rhs]
                                                                               : kInvalidActivitySupernodeId;
                              if (lhsPos != rhsPos)
                              {
                                  return lhsPos < rhsPos;
                              }
                              return lhs < rhs;
                          });
            }
            return out;
        }

        bool topoSortLocalOps(const wolvrix::lib::core::Graph &graph,
                              const std::vector<wolvrix::lib::core::OperationId> &ops,
                              std::vector<wolvrix::lib::core::OperationId> &out,
                              std::string &error)
        {
            out.clear();
            const std::vector<wolvrix::lib::core::OperationId> uniqueOps =
                uniqueOpsPreservingOrder(ops);
            if (uniqueOps.size() < 2)
            {
                out = uniqueOps;
                return true;
            }

            std::unordered_set<wolvrix::lib::core::OperationId, wolvrix::lib::core::OperationIdHash> local;
            local.reserve(uniqueOps.size());
            for (const auto opId : uniqueOps)
            {
                local.insert(opId);
            }

            wolvrix::lib::core::detail::TopoDag<wolvrix::lib::core::OperationId,
                                            wolvrix::lib::core::OperationIdHash>
                dag;
            dag.reserveNodes(uniqueOps.size());
            for (const auto opId : uniqueOps)
            {
                dag.addNode(opId);
            }
            std::vector<core::OperationId> effects;
            for (const auto opId : uniqueOps)
            {
                if (isFirrtlEffect(graph, opId))
                {
                    effects.push_back(opId);
                }
                for (const auto operand : graph.opOperands(opId))
                {
                    const auto defOp = graph.valueDef(operand);
                    if (defOp.valid() && local.find(defOp) != local.end() && defOp != opId)
                    {
                        dag.addEdge(defOp, opId);
                    }
                }
            }
            // FIRRTL lowering appends tasks in statement order. A task with
            // fewer data dependencies can otherwise pass an earlier fatal.
            std::ranges::sort(effects, {}, &core::OperationId::index);
            for (std::size_t i = 1; i < effects.size(); ++i)
            {
                dag.addEdge(effects[i - 1], effects[i]);
            }

            try
            {
                const auto layers = dag.toposort();
                out.reserve(uniqueOps.size());
                for (const auto &layer : layers)
                {
                    std::vector<wolvrix::lib::core::OperationId> ordered(layer.begin(), layer.end());
                    std::sort(ordered.begin(),
                              ordered.end(),
                              [](const auto lhs, const auto rhs)
                              {
                                  return lhs.index < rhs.index;
                    });
                    out.insert(out.end(), ordered.begin(), ordered.end());
                }
                if (out.size() == uniqueOps.size())
                {
                    return true;
                }
                error = "activity-schedule local op topo failed: missing ops";
                return false;
            }
            catch (const std::exception &ex)
            {
                std::ostringstream oss;
                oss << "activity-schedule local op topo failed: " << ex.what()
                    << " ops=" << uniqueOps.size();
                const std::size_t limit = std::min<std::size_t>(uniqueOps.size(), 12);
                oss << " sample=[";
                for (std::size_t i = 0; i < limit; ++i)
                {
                    if (i != 0)
                    {
                        oss << ",";
                    }
                    oss << describeOp(graph, uniqueOps[i]);
                }
                if (uniqueOps.size() > limit)
                {
                    oss << ",...";
                }
                oss << "]";
                error = oss.str();
                return false;
            }
        }

        bool buildComputeNodeRewrite(wolvrix::lib::core::Graph &graph,
                                     const ActivityScheduleOptions &options,
                                     const ActivityOpData &opData,
                                     std::vector<ActivityOpClass> &opClasses,
                                     const ValueCanonicalMap &canonicalValues,
            ComputeRewriteBuild &out,
                                     std::string &error)
        {
            out = ComputeRewriteBuild{};
            out.canonicalValues = canonicalValues;
            out.declaredValueComputeNodeBoundary = options.declaredValueComputeNodeBoundary;
            out.computeNodeOfOp.assign(opClasses.size(), kInvalidActivitySupernodeId);
            out.orderedFirrtlEffects = opData.orderedFirrtlEffects;
            ComputeNodeBuilder builder(graph, options, opData, opClasses, out, error);

            const std::size_t maxCommitOps = options.maxOpInCommitSupernode;
            std::vector<uint32_t> sinkTopoPositions;
            sinkTopoPositions.reserve(opData.topoOps.size());
            for (uint32_t topoPos = 0; topoPos < opData.topoOps.size(); ++topoPos)
            {
                const auto opId = opData.topoOps[topoPos];
                if (opId.index < opClasses.size() && opClasses[opId.index] == ActivityOpClass::Sink)
                {
                    sinkTopoPositions.push_back(topoPos);
                }
            }
            SinkPartition sinkPartition =
                buildEventClusteredSinkPartition(graph,
                                                 opData,
                                                 sinkTopoPositions,
                                                 maxCommitOps,
                                                 &canonicalValues,
                                                 options.commitGuardEventBuckets);
            out.commitLocalityGroupByOp = std::move(sinkPartition.localityGroupByOp);
            out.commitLocalityGroupCount = sinkPartition.localityGroupCount;
            out.stats.commitSinkOps = sinkTopoPositions.size();
            out.stats.commitEventKeyRuns = sinkPartition.clusters.size();
            {
                std::unordered_set<std::string> uniqueEventKeys;
                uniqueEventKeys.reserve(sinkTopoPositions.size());
                for (const auto topoPos : sinkTopoPositions)
                {
                    const auto op = graph.getOperation(opData.topoOps[topoPos]);
                    uniqueEventKeys.insert(normalizedSinkEventKey(graph, op, &canonicalValues));
                }
                out.stats.commitEventKeys = uniqueEventKeys.size();
            }
            for (const auto &cluster : sinkPartition.clusters)
            {
                CommitNode commit;
                for (const auto topoPos : cluster)
                {
                    const auto sinkOp = opData.topoOps[topoPos];
                    commit.ops.push_back(sinkOp);
                    for (const auto operand : graph.opOperands(sinkOp))
                    {
                        if (!vectorContainsValue(commit.inputValues, operand))
                        {
                            commit.inputValues.push_back(operand);
                            ++out.stats.commitInputRootValues;
                        }
                    }
                }
                out.commitNodes.push_back(std::move(commit));
            }

            auto ensureRootValue = [&](wolvrix::lib::core::ValueId value, bool commitRoot) {
                if (!value.valid() || value.graph != graph.id())
                {
                    if (commitRoot)
                    {
                        error = "activity-schedule commit root value ownership mismatch";
                    }
                    return;
                }
                const auto defOp = graph.valueDef(value);
                if (!defOp.valid())
                {
                    return;
                }
                if (defOp.index >= opClasses.size())
                {
                    return;
                }
                const ActivityOpClass defClass = opClasses[defOp.index];
                if (defClass == ActivityOpClass::Source)
                {
                    if (commitRoot)
                    {
                        ++out.stats.directSourceInputsToCommitSupernodes;
                    }
                    builder.ensureSourceOwnerNode(defOp);
                    return;
                }
                if (defClass == ActivityOpClass::Sink)
                {
                    error = "activity-schedule compute root is defined by sink op value=" +
                            std::to_string(value.index) + " def=" + describeOp(graph, defOp);
                    return;
                }
                if (defClass == ActivityOpClass::Compute)
                {
                    const bool common =
                        semanticConsumerCount(graph,
                                              value,
                                              opClasses,
                                              kInvalidActivitySupernodeId,
                                              out.computeNodeOfOp) > 1;
                    builder.ensureComputeNodeForOp(defOp, common);
                }
            };

            for (const auto &commit : out.commitNodes)
            {
                for (const auto input : commit.inputValues)
                {
                    ensureRootValue(input, true);
                    if (!error.empty())
                    {
                        return false;
                    }
                }
            }
            for (const auto &port : graph.outputPorts())
            {
                ensureRootValue(port.value, false);
                if (!error.empty())
                {
                    return false;
                }
            }
            for (const auto &port : graph.inoutPorts())
            {
                ensureRootValue(port.out, false);
                if (!error.empty())
                {
                    return false;
                }
                ensureRootValue(port.oe, false);
                if (!error.empty())
                {
                    return false;
                }
            }
            for (const auto opId : opData.topoOps)
            {
                if (opId.index >= opClasses.size() || opClasses[opId.index] != ActivityOpClass::Compute)
                {
                    continue;
                }
                if (!graph.opResults(opId).empty())
                {
                    continue;
                }
                builder.ensureComputeNodeForOp(opId, false);
                if (!error.empty())
                {
                    return false;
                }
            }

            if (!splitDeclaredCutComputeNodes(out, graph, opData))
            {
                error = "activity-schedule declared-value compute-node boundary invariant failed";
                return false;
            }

            constexpr std::size_t kMaxComputeNodeCycleSplitIters = 1024;
            std::size_t cycleSplitIters = 0;
            while (true)
            {
                buildComputeDag(out, out.computeNodeOfOp, graph);
                try
                {
                    out.computeTopoOrder = topoOrderForDag(out.computeDag);
                    break;
                }
                catch (const std::exception &ex)
                {
                    const auto cycle = findCyclePath(out.computeDag);
                    if (cycleSplitIters < kMaxComputeNodeCycleSplitIters &&
                        splitCycleComputeNodesToSingletons(out, graph, opData, cycle))
                    {
                        ++cycleSplitIters;
                        if (!splitDeclaredCutComputeNodes(out, graph, opData))
                        {
                            error =
                                "activity-schedule declared-value compute-node boundary invariant failed after cycle split";
                            return false;
                        }
                        continue;
                    }

                    std::ostringstream oss;
                    oss << "activity-schedule compute-node topo failed: " << ex.what();
                    if (!cycle.empty())
                    {
                        oss << " cycle_path=";
                        const std::size_t nodeLimit = std::min<std::size_t>(cycle.size(), 12);
                        for (std::size_t i = 0; i < nodeLimit; ++i)
                        {
                            if (i != 0)
                            {
                                oss << " -> ";
                            }
                            oss << cycle[i];
                        }
                        if (cycle.size() > nodeLimit)
                        {
                            oss << " -> ...";
                        }
                        oss << " cycle_nodes={";
                        for (std::size_t i = 0; i < nodeLimit; ++i)
                        {
                            if (i != 0)
                            {
                                oss << " | ";
                            }
                            appendComputeNodeSummary(oss, graph, out, opData, cycle[i]);
                        }
                        oss << "}";
                        oss << " cycle_edges={";
                        const std::size_t edgeLimit =
                            cycle.empty() ? std::size_t{0} : std::min<std::size_t>(cycle.size() - 1, 12);
                        for (std::size_t i = 0; i < edgeLimit; ++i)
                        {
                            if (i != 0)
                            {
                                oss << " | ";
                            }
                            appendComputeNodeEdgeReasons(oss, graph, out, opData, cycle[i], cycle[i + 1]);
                        }
                        if (!cycle.empty() && cycle.size() - 1 > edgeLimit)
                        {
                            oss << " | ...";
                        }
                        oss << "}";
                    }
                    if (cycleSplitIters >= kMaxComputeNodeCycleSplitIters)
                    {
                        oss << " cycle_split_iters=" << cycleSplitIters;
                    }
                    error = oss.str();
                    return false;
                }
            }
            out.stats.computeNodes = out.computeNodes.size();
            out.stats.computeNodeCycleSplitIters = cycleSplitIters;
            out.stats.computeNodeOpsTotal = 0;
            for (const auto &node : out.computeNodes)
            {
                out.stats.computeNodeOpsTotal += node.ops.size();
            }
            return true;
        }

        bool exportComputeDagJson(const wolvrix::lib::core::Graph &graph,
                                  const ActivityScheduleOptions &options,
                                  const ComputeRewriteBuild &rewrite,
                                  std::string &error)
        {
            if (options.exportComputeDagPath.empty())
            {
                return true;
            }

            using wolvrix::lib::core::OperationId;
            using wolvrix::lib::core::OperationIdHash;
            using wolvrix::lib::core::ValueId;

            std::vector<OperationId> ops;
            std::unordered_set<OperationId, OperationIdHash> seenOps;
            for (const uint32_t computeNodeId : rewrite.computeTopoOrder)
            {
                if (computeNodeId >= rewrite.computeNodes.size())
                {
                    continue;
                }
                for (const OperationId opId : rewrite.computeNodes[computeNodeId].ops)
                {
                    if (opId.valid() && seenOps.insert(opId).second)
                    {
                        ops.push_back(opId);
                    }
                }
            }

            std::size_t maxOpIndex = 0;
            for (const OperationId opId : ops)
            {
                maxOpIndex = std::max<std::size_t>(maxOpIndex, opId.index);
            }
            std::vector<uint32_t> nodeOfOp(maxOpIndex + 1, kInvalidActivitySupernodeId);
            for (uint32_t nodeId = 0; nodeId < ops.size(); ++nodeId)
            {
                if (ops[nodeId].index < nodeOfOp.size())
                {
                    nodeOfOp[ops[nodeId].index] = nodeId;
                }
            }

            std::map<std::pair<uint32_t, uint32_t>, std::vector<ValueId>> edgeValues;
            for (uint32_t dstNode = 0; dstNode < ops.size(); ++dstNode)
            {
                const OperationId dstOp = ops[dstNode];
                for (const ValueId operand : graph.opOperands(dstOp))
                {
                    const OperationId srcOp = graph.valueDef(operand);
                    if (!srcOp.valid() || srcOp.index >= nodeOfOp.size())
                    {
                        continue;
                    }
                    const uint32_t srcNode = nodeOfOp[srcOp.index];
                    if (srcNode == kInvalidActivitySupernodeId || srcNode == dstNode)
                    {
                        continue;
                    }
                    auto &values = edgeValues[{srcNode, dstNode}];
                    if (std::find(values.begin(), values.end(), operand) == values.end())
                    {
                        values.push_back(operand);
                    }
                }
            }

            std::vector<std::vector<uint32_t>> opDag(ops.size());
            for (const auto &[pair, values] : edgeValues)
            {
                (void)values;
                if (pair.first < opDag.size() && pair.second < opDag.size())
                {
                    opDag[pair.first].push_back(pair.second);
                }
            }
            for (auto &succs : opDag)
            {
                std::sort(succs.begin(), succs.end());
                succs.erase(std::unique(succs.begin(), succs.end()), succs.end());
            }
            std::vector<uint32_t> opTopoOrder;
            try
            {
                opTopoOrder = topoOrderForDag(opDag);
            }
            catch (const std::exception &ex)
            {
                error = std::string("activity-schedule op-level compute DAG topo failed: ") + ex.what();
                return false;
            }
            if (opTopoOrder.size() != ops.size())
            {
                error = "activity-schedule op-level compute DAG topo failed: missing ops";
                return false;
            }
            std::vector<uint32_t> oldToNew(ops.size(), kInvalidActivitySupernodeId);
            for (uint32_t newNode = 0; newNode < opTopoOrder.size(); ++newNode)
            {
                oldToNew[opTopoOrder[newNode]] = newNode;
            }
            std::map<std::pair<uint32_t, uint32_t>, std::vector<ValueId>> topoEdgeValues;
            for (const auto &[pair, values] : edgeValues)
            {
                const uint32_t src = pair.first < oldToNew.size() ? oldToNew[pair.first]
                                                                  : kInvalidActivitySupernodeId;
                const uint32_t dst = pair.second < oldToNew.size() ? oldToNew[pair.second]
                                                                   : kInvalidActivitySupernodeId;
                if (src == kInvalidActivitySupernodeId || dst == kInvalidActivitySupernodeId)
                {
                    continue;
                }
                topoEdgeValues[{src, dst}] = values;
            }
            edgeValues = std::move(topoEdgeValues);

            const auto valueBitWidth = [](int32_t width) -> std::size_t {
                return width > 0 ? static_cast<std::size_t>(width) : std::size_t{1};
            };
            const auto edgeWeightForValues = [&](const std::vector<ValueId> &values) -> std::size_t {
                std::size_t bits = 0;
                for (const ValueId value : values)
                {
                    bits += valueBitWidth(graph.getValue(value).width());
                }
                return std::max<std::size_t>(std::size_t{1}, (bits + 63) / 64);
            };

            std::size_t edgeWeightTotal = 0;
            for (const auto &[pair, values] : edgeValues)
            {
                (void)pair;
                edgeWeightTotal += edgeWeightForValues(values);
            }

            std::ostringstream out;
            out << "{\n";
            out << "  \"format\":\"wolvrix.compute-op-dag.v1\",\n";
            out << "  \"graph_id\":\"" << escapeJsonString(std::string(graph.symbol()) + ".activity_compute") << "\",\n";
            out << "  \"source\":{\"pass\":\"activity-schedule\",\"path\":\""
                << escapeJsonString(options.path) << "\"},\n";
            out << "  \"options\":{\"node_granularity\":\"op\",\"edge_weight\":\"value_bitwidth_words\"},\n";
            out << "  \"stats\":{\"nodes\":" << ops.size()
                << ",\"edges\":" << edgeValues.size()
                << ",\"edge_weight_total\":" << edgeWeightTotal << "},\n";
            out << "  \"nodes\":[\n";
            for (uint32_t nodeId = 0; nodeId < ops.size(); ++nodeId)
            {
                const OperationId opId = ops[opTopoOrder[nodeId]];
                const auto op = graph.getOperation(opId);
                out << "    {\"id\":" << nodeId
                    << ",\"op_id\":" << opId.index
                    << ",\"kind\":\"" << escapeJsonString(std::string(wolvrix::lib::core::toString(op.kind())))
                    << "\",\"symbol\":\"" << escapeJsonString(std::string(op.symbolText()))
                    << "\",\"topo_pos\":" << nodeId
                    << ",\"attrs\":{\"granularity\":\"op\""
                    << "}}";
                if (nodeId + 1 != ops.size())
                {
                    out << ",";
                }
                out << "\n";
            }
            out << "  ],\n";
            out << "  \"edges\":[\n";
            std::size_t edgeIndex = 0;
            for (const auto &[pair, values] : edgeValues)
            {
                const std::size_t edgeWeight = edgeWeightForValues(values);
                out << "    {\"src\":" << pair.first
                    << ",\"dst\":" << pair.second
                    << ",\"weight\":" << edgeWeight
                    << ",\"values\":[";
                for (std::size_t i = 0; i < values.size(); ++i)
                {
                    if (i != 0)
                    {
                        out << ",";
                    }
                    const auto valueInfo = graph.getValue(values[i]);
                    const std::size_t width = valueBitWidth(valueInfo.width());
                    out << "{\"id\":" << values[i].index
                        << ",\"width\":" << width << "}";
                }
                out << "]}";
                if (++edgeIndex != edgeValues.size())
                {
                    out << ",";
                }
                out << "\n";
            }
            out << "  ]\n";
            out << "}\n";

            try
            {
                const std::filesystem::path path(options.exportComputeDagPath);
                if (path.has_parent_path())
                {
                    std::filesystem::create_directories(path.parent_path());
                }
                std::ofstream file(options.exportComputeDagPath);
                if (!file)
                {
                    error = "activity-schedule failed to open compute DAG export path: " +
                            options.exportComputeDagPath;
                    return false;
                }
                file << out.str();
            }
            catch (const std::exception &ex)
            {
                error = std::string("activity-schedule compute DAG export failed: ") + ex.what();
                return false;
            }
            return true;
        }

        bool finalizeActivitySchedule(const core::Graph &graph,
                                      const ActivityScheduleOptions &options,
                                      const ComputeRewriteBuild &rewrite,
                                      ActivityScheduleBuild &build,
                                      std::span<const uint32_t> splitOwnerComputeNodeBySupernode,
                                      std::span<const uint32_t> splitOrdinalBySupernode,
                                      ComputeNodeMaterializePerfStats *perf,
                                      std::string &error)
        {
            const auto buildFinalDagStart = std::chrono::steady_clock::now();
            std::size_t maxOpIndex = 0;
            for (const auto opId : graph.operations())
            {
                maxOpIndex = std::max<std::size_t>(maxOpIndex, opId.index);
            }
            build.opToSupernode.assign(maxOpIndex, kInvalidActivitySupernodeId);
            std::vector<uint32_t> supernodeOfOp(maxOpIndex + 1, kInvalidActivitySupernodeId);
            for (uint32_t supernodeId = 0; supernodeId < build.supernodeToOps.size(); ++supernodeId)
            {
                for (const auto opId : build.supernodeToOps[supernodeId])
                {
                    if (opId.index == 0 || opId.index > maxOpIndex)
                    {
                        error = "activity-schedule final materialization contains an invalid operation";
                        return false;
                    }
                    if (supernodeOfOp[opId.index] != kInvalidActivitySupernodeId)
                    {
                        error = "activity-schedule final materialization contains a duplicate operation";
                        return false;
                    }
                    build.opToSupernode[opId.index - 1] = supernodeId;
                    supernodeOfOp[opId.index] = supernodeId;
                }
            }

            build.dag.assign(build.supernodeToOps.size(), {});
            if (!graph.values().empty())
            {
                build.valueFanout.assign(graph.values().back().index, {});
                build.valueSourceKind.assign(graph.values().back().index + 1,
                                             ::wolvrix::lib::dialect::grh::op::constant);
                build.valueSourceSupernode.assign(graph.values().back().index + 1, kInvalidActivitySupernodeId);
                for (const auto valueId : graph.values())
                {
                    if (!valueId.valid() || valueId.index >= build.valueSourceKind.size())
                    {
                        continue;
                    }
                    const auto defOpId = graph.valueDef(valueId);
                    if (defOpId.valid())
                    {
                        build.valueSourceKind[valueId.index] = graph.opKind(defOpId);
                        if (defOpId.index > 0 && defOpId.index - 1 < build.opToSupernode.size())
                        {
                            build.valueSourceSupernode[valueId.index] = build.opToSupernode[defOpId.index - 1];
                        }
                    }
                }
            }
            std::unordered_set<uint64_t> seenEdges;
            for (uint32_t supernodeId = 0; supernodeId < build.supernodeToOps.size(); ++supernodeId)
            {
                for (const auto toOpId : build.supernodeToOps[supernodeId])
                {
                    const auto toOp = graph.getOperation(toOpId);
                    for (const auto operand : toOp.operands())
                    {
                        const auto defOp = graph.valueDef(operand);
                        if (!defOp.valid() || defOp.index >= supernodeOfOp.size())
                        {
                            continue;
                        }
                        const uint32_t from = supernodeOfOp[defOp.index];
                        const uint32_t to = supernodeId;
                        bool skipDagEdge = false;
                        if (defOp.index < rewrite.computeNodeOfOp.size() &&
                            toOpId.index < rewrite.computeNodeOfOp.size())
                        {
                            const uint32_t defComputeNode = rewrite.computeNodeOfOp[defOp.index];
                            const uint32_t useComputeNode = rewrite.computeNodeOfOp[toOpId.index];
                            if (defComputeNode != kInvalidActivitySupernodeId &&
                                defComputeNode == useComputeNode &&
                                from != to)
                            {
                                const bool splitForward =
                                    from < splitOwnerComputeNodeBySupernode.size() &&
                                    to < splitOwnerComputeNodeBySupernode.size() &&
                                    splitOwnerComputeNodeBySupernode[from] == defComputeNode &&
                                    splitOwnerComputeNodeBySupernode[to] == defComputeNode &&
                                    from < splitOrdinalBySupernode.size() &&
                                    to < splitOrdinalBySupernode.size() &&
                                    splitOrdinalBySupernode[from] < splitOrdinalBySupernode[to];
                                skipDagEdge = !splitForward;
                            }
                        }
                        if (from == kInvalidActivitySupernodeId || from == to)
                        {
                            continue;
                        }
                        if (from < build.supernodeKinds.size() &&
                            build.supernodeKinds[from] == ActivityScheduleSupernodeKind::Commit)
                        {
                            continue;
                        }
                        if (!skipDagEdge)
                        {
                            const uint64_t packed = (static_cast<uint64_t>(from) << 32) | to;
                            if (seenEdges.insert(packed).second)
                            {
                                build.dag[from].push_back(to);
                            }
                        }
                        if (!skipDagEdge && operand.index > 0 && operand.index <= build.valueFanout.size())
                        {
                            build.valueFanout[operand.index - 1].push_back(to);
                        }
                    }
                }
            }
            // Effect ordering contributes no value-change activation edges.
            appendFirrtlEffectEdges(build.dag, rewrite.orderedFirrtlEffects, supernodeOfOp);
            for (auto &succs : build.dag)
            {
                std::sort(succs.begin(), succs.end());
                succs.erase(std::unique(succs.begin(), succs.end()), succs.end());
            }
            for (auto &fanout : build.valueFanout)
            {
                std::sort(fanout.begin(), fanout.end());
                fanout.erase(std::unique(fanout.begin(), fanout.end()), fanout.end());
            }
            if (perf)
            {
                perf->buildFinalDagMs = elapsedMs(buildFinalDagStart);
            }

            const auto buildStateReadSetsStart = std::chrono::steady_clock::now();
            for (uint32_t supernodeId = 0; supernodeId < build.supernodeToOps.size(); ++supernodeId)
            {
                if (supernodeId < build.supernodeKinds.size() &&
                    build.supernodeKinds[supernodeId] == ActivityScheduleSupernodeKind::Commit)
                {
                    continue;
                }
                for (const auto opId : build.supernodeToOps[supernodeId])
                {
                    const auto stateSymbol = stateSymbolForReadOp(graph.getOperation(opId));
                    if (stateSymbol && !stateSymbol->empty())
                    {
                        build.stateReadSupernodes[*stateSymbol].push_back(supernodeId);
                    }
                }
            }
            for (auto &[_, supernodes] : build.stateReadSupernodes)
            {
                std::sort(supernodes.begin(), supernodes.end());
                supernodes.erase(std::unique(supernodes.begin(), supernodes.end()), supernodes.end());
            }
            if (perf)
            {
                perf->buildStateReadSetsMs = elapsedMs(buildStateReadSetsStart);
            }

            const auto finalTopoStart = std::chrono::steady_clock::now();
            try
            {
                if (options.finalTopoPolicy == "level-op" || options.finalTopoPolicy == "ready-op")
                {
                    const std::vector<std::size_t> layerOrderKeys = minOpIndexBySupernode(build);
                    if (options.finalTopoPolicy == "ready-op")
                    {
                        build.topoOrder = topoOrderForDagReadyStack(build.dag, layerOrderKeys);
                    }
                    else
                    {
                        build.topoOrder = topoOrderForDag(build.dag, &layerOrderKeys);
                    }
                }
                else
                {
                    build.topoOrder = topoOrderForDag(build.dag);
                }
            }
            catch (const std::exception &ex)
            {
                error = std::string("activity-schedule final topo failed: ") + ex.what() + " " +
                        describeFinalScheduleCycle(graph,
                                                   rewrite,
                                                   build,
                                                   build.computeNodesBySupernode,
                                                   supernodeOfOp);
                return false;
            }
            if (build.topoOrder.size() != build.supernodeToOps.size())
            {
                error = "activity-schedule final topo failed: missing supernodes";
                return false;
            }
            if (perf)
            {
                perf->finalTopoMs = elapsedMs(finalTopoStart);
            }
            return true;
        }

        bool materializeComputeNodeSchedule(const wolvrix::lib::core::Graph &graph,
                                            const ActivityScheduleOptions &options,
                                            const ActivityOpData &opData,
                                            ComputeRewriteBuild &rewrite,
                                            ActivityScheduleBuild &build,
                                            ComputeNodeMaterializePerfStats *perf,
                                            std::string &error)
        {
            ComputeNodeMaterializePerfStats fallbackPerf;
            if (perf == nullptr)
            {
                perf = &fallbackPerf;
            }
            const std::size_t maxOpsPerComputeSupernode = options.maxOpInComputeSupernode;
            const std::size_t maxOpsPerSplitComputeNode =
                options.splitOversizeComputeNodeMaxOps != 0
                    ? options.splitOversizeComputeNodeMaxOps
                    : maxOpsPerComputeSupernode;
            const std::vector<uint32_t> nodeOpSizes = computeNodeOpSizes(rewrite);
            const auto initClustersStart = std::chrono::steady_clock::now();
            std::vector<uint32_t> nodeTopoPos(rewrite.computeNodes.size(), kInvalidActivitySupernodeId);
            for (uint32_t pos = 0; pos < rewrite.computeTopoOrder.size(); ++pos)
            {
                const uint32_t node = rewrite.computeTopoOrder[pos];
                if (node < nodeTopoPos.size())
                {
                    nodeTopoPos[node] = pos;
                }
            }
            std::vector<std::vector<uint32_t>> clusters;
            clusters.reserve(rewrite.computeNodes.size());
            for (const auto node : rewrite.computeTopoOrder)
            {
                clusters.push_back(std::vector<uint32_t>{node});
            }
            clusters = canonicalizeNodeClusters(std::move(clusters), nodeTopoPos);
            if (perf)
            {
                perf->initClustersMs = elapsedMs(initClustersStart);
                perf->clustersBeforeCoarsen = clusters.size();
            }

            const auto topoBeforeStart = std::chrono::steady_clock::now();
            if (!orderNodeClustersTopologically(clusters, rewrite.computeDag, rewrite.computeNodes.size(), &rewrite, &graph))
            {
                error = "activity-schedule compute-node cluster topo failed before coarsen";
                return false;
            }
            if (perf)
            {
                perf->topoBeforeCoarsenMs = elapsedMs(topoBeforeStart);
            }

            const auto coarsenStart = std::chrono::steady_clock::now();
            if (options.enableCoarsen)
            {
                const std::size_t coarsenMaxOps =
                    maxOpsPerComputeSupernode == 0 ? std::numeric_limits<std::size_t>::max()
                                                   : maxOpsPerComputeSupernode;
                ComputeBoundaryIndex boundaries;
                if (options.enableChainMerge)
                {
                    boundaries = buildComputeBoundaryIndex(rewrite, graph);
                }
                bool changed = true;
                std::size_t tailIterations = 0;
                while (changed)
                {
                    const auto iterStart = std::chrono::steady_clock::now();
                    const std::size_t clustersBeforeIter = clusters.size();
                    changed = false;
                    bool out1Changed = false;
                    bool in1Changed = false;
                    bool siblingsChanged = false;
                    if (options.enableChainMerge)
                    {
                        const std::size_t clustersBeforeOut1 = clusters.size();
                        out1Changed = tryMergeNodeOut1(clusters,
                                                       rewrite.computeDag,
                                                       rewrite.computeNodes.size(),
                                                       nodeTopoPos,
                                                       nodeOpSizes,
                                                       coarsenMaxOps,
                                                       rewrite,
                                                       graph,
                                                       boundaries);
                        if (out1Changed && perf)
                        {
                            perf->coarsenOut1Merges += clustersBeforeOut1 >= clusters.size()
                                                           ? clustersBeforeOut1 - clusters.size()
                                                           : 0;
                        }
                        changed = out1Changed || changed;

                        const std::size_t clustersBeforeIn1 = clusters.size();
                        in1Changed = tryMergeNodeIn1(clusters,
                                                     rewrite.computeDag,
                                                     rewrite.computeNodes.size(),
                                                     nodeTopoPos,
                                                     nodeOpSizes,
                                                     coarsenMaxOps,
                                                     rewrite,
                                                     graph,
                                                     boundaries);
                        if (in1Changed && perf)
                        {
                            perf->coarsenIn1Merges += clustersBeforeIn1 >= clusters.size()
                                                          ? clustersBeforeIn1 - clusters.size()
                                                          : 0;
                        }
                        changed = in1Changed || changed;
                    }
                    const std::size_t clustersBeforeSiblings = clusters.size();
                    siblingsChanged = tryMergeNodeSiblings(clusters,
                                                           rewrite.computeDag,
                                                           rewrite.computeNodes.size(),
                                                           nodeTopoPos,
                                                           nodeOpSizes,
                                                           coarsenMaxOps,
                                                           rewrite,
                                                           graph);
                    if (siblingsChanged && perf)
                    {
                        perf->coarsenSiblingMerges += clustersBeforeSiblings >= clusters.size()
                                                          ? clustersBeforeSiblings - clusters.size()
                                                          : 0;
                    }
                    changed = siblingsChanged || changed;
                    if (perf)
                    {
                        const std::size_t clustersAfterIter = clusters.size();
                        const std::size_t clusterDelta =
                            clustersBeforeIter >= clustersAfterIter ? (clustersBeforeIter - clustersAfterIter) : 0;
                        const bool smallDeltaTail =
                            clustersBeforeIter >= kComputeNodeCoarsenTailLargeClusterThreshold &&
                            clusterDelta < kComputeNodeCoarsenTailMaxClusterDeltaExclusive;
                        if (changed && smallDeltaTail)
                        {
                            ++tailIterations;
                        }
                        else
                        {
                            tailIterations = 0;
                        }
                        const bool tailStopped =
                            tailIterations >= kComputeNodeCoarsenTailMaxConsecutiveIters;
                        if (tailStopped)
                        {
                            changed = false;
                            perf->coarsenTailStopped = true;
                            perf->coarsenTailIterations = tailIterations;
                        }
                        ++perf->coarsenIterations;
                        perf->coarsenIterationStats.push_back({
                            .iteration = perf->coarsenIterations,
                            .clusters = clustersAfterIter,
                            .clusterDelta = clusterDelta,
                            .changed = changed,
                            .out1Changed = out1Changed,
                            .in1Changed = in1Changed,
                            .siblingsChanged = siblingsChanged,
                            .tailStopped = tailStopped,
                            .elapsedMs = elapsedMs(iterStart),
                        });
                    }
                    else
                    {
                        const std::size_t clustersAfterIter = clusters.size();
                        const std::size_t clusterDelta =
                            clustersBeforeIter >= clustersAfterIter ? (clustersBeforeIter - clustersAfterIter) : 0;
                        const bool smallDeltaTail =
                            clustersBeforeIter >= kComputeNodeCoarsenTailLargeClusterThreshold &&
                            clusterDelta < kComputeNodeCoarsenTailMaxClusterDeltaExclusive;
                        if (changed && smallDeltaTail)
                        {
                            ++tailIterations;
                        }
                        else
                        {
                            tailIterations = 0;
                        }
                        if (tailIterations >= kComputeNodeCoarsenTailMaxConsecutiveIters)
                        {
                            changed = false;
                        }
                    }
                }
            }
            if (perf)
            {
                perf->coarsenMs = elapsedMs(coarsenStart);
                perf->clustersAfterCoarsen = clusters.size();
            }

            const auto topoAfterStart = std::chrono::steady_clock::now();
            if (!orderNodeClustersTopologically(clusters, rewrite.computeDag, rewrite.computeNodes.size(), &rewrite, &graph))
            {
                error = "activity-schedule compute-node cluster topo failed after coarsen";
                return false;
            }
            if (perf)
            {
                perf->topoAfterCoarsenMs = elapsedMs(topoAfterStart);
            }

            const auto buildClusterViewStart = std::chrono::steady_clock::now();
            const NodeClusterView clusterView =
                buildNodeClusterView(clusters, rewrite.computeDag, rewrite.computeNodes.size());
            if (perf)
            {
                perf->buildClusterViewMs = elapsedMs(buildClusterViewStart);
            }
            const std::string coarsenShape =
                summarizeCoarsenClusterShape(clusterView, rewrite, graph, nodeOpSizes);
            std::fprintf(stderr,
                         "activity-schedule: activity-schedule compute-node coarsen shape: %s\n",
                         coarsenShape.c_str());

            const auto dpSegmentStart = std::chrono::steady_clock::now();
            const auto clusterValueEdges = buildClusterValueEdges(clusterView, rewrite, graph);
            recordInitialComputeSupernodeStats(clusterView,
                                               clusterValueEdges,
                                               rewrite,
                                               graph,
                                               nodeOpSizes);
            std::vector<std::vector<uint32_t>> segments =
                buildComputeSupernodeSegments(clusterView,
                                              clusterValueEdges,
                                              nodeOpSizes,
                                              maxOpsPerComputeSupernode,
                                              nullptr,
                                              1.0);
            if (perf)
            {
                perf->dpSegmentMs = elapsedMs(dpSegmentStart);
                perf->segments = segments.size();
            }

            const auto flattenSegmentsStart = std::chrono::steady_clock::now();
            const auto computeSupernodes = flattenNodeSegments(clusterView, segments, nodeTopoPos);
            if (perf)
            {
                perf->flattenSegmentsMs = elapsedMs(flattenSegmentsStart);
                perf->computeSupernodes = computeSupernodes.size();
            }

            const auto buildFinalSupernodesStart = std::chrono::steady_clock::now();
            build = ActivityScheduleBuild{};
            build.supernodeToOps.reserve(computeSupernodes.size() + rewrite.commitNodes.size());
            build.supernodeKinds.reserve(computeSupernodes.size() + rewrite.commitNodes.size());
            build.computeNodesBySupernode.reserve(computeSupernodes.size() + rewrite.commitNodes.size());
            std::vector<uint32_t> splitOwnerComputeNodeBySupernode;
            std::vector<uint32_t> splitOrdinalBySupernode;
            std::vector<uint32_t> splitCountByComputeNode(rewrite.computeNodes.size(), 0);
            auto noteNonSplitSupernode = [&]()
            {
                splitOwnerComputeNodeBySupernode.push_back(kInvalidActivitySupernodeId);
                splitOrdinalBySupernode.push_back(kInvalidActivitySupernodeId);
            };
            for (uint32_t segmentId = 0; segmentId < computeSupernodes.size(); ++segmentId)
            {
                std::vector<wolvrix::lib::core::OperationId> ops;
                std::vector<uint32_t> supernodeComputeNodes;
                auto flushComputeSupernode = [&]() -> bool
                {
                    if (ops.empty())
                    {
                        return true;
                    }
                    std::vector<wolvrix::lib::core::OperationId> orderedOps;
                    if (!topoSortLocalOps(graph, ops, orderedOps, error))
                    {
                        return false;
                    }
                    build.supernodeToOps.push_back(std::move(orderedOps));
                    build.supernodeKinds.push_back(ActivityScheduleSupernodeKind::Compute);
                    build.computeNodesBySupernode.push_back(supernodeComputeNodes);
                    noteNonSplitSupernode();
                    ops.clear();
                    supernodeComputeNodes.clear();
                    return true;
                };

                for (const auto computeNodeId : computeSupernodes[segmentId])
                {
                    if (computeNodeId >= rewrite.computeNodes.size())
                    {
                        continue;
                    }
                    const auto &nodeOps = rewrite.computeNodes[computeNodeId].ops;
                    if (options.splitOversizeComputeNodes &&
                        maxOpsPerSplitComputeNode != 0 &&
                        nodeOps.size() > maxOpsPerSplitComputeNode)
                    {
                        std::vector<wolvrix::lib::core::OperationId> orderedNodeOps;
                        if (!topoSortLocalOps(graph, nodeOps, orderedNodeOps, error))
                        {
                            return false;
                        }
                        ++perf->splitOversizeComputeNodes;
                        for (std::size_t begin = 0; begin < orderedNodeOps.size(); begin += maxOpsPerSplitComputeNode)
                        {
                            if (!flushComputeSupernode())
                            {
                                return false;
                            }
                            const std::size_t end =
                                std::min(orderedNodeOps.size(), begin + maxOpsPerSplitComputeNode);
                            std::vector<wolvrix::lib::core::OperationId> chunkOps(
                                orderedNodeOps.begin() + static_cast<std::ptrdiff_t>(begin),
                                orderedNodeOps.begin() + static_cast<std::ptrdiff_t>(end));
                            build.supernodeToOps.push_back(std::move(chunkOps));
                            build.supernodeKinds.push_back(ActivityScheduleSupernodeKind::Compute);
                            build.computeNodesBySupernode.push_back({computeNodeId});
                            splitOwnerComputeNodeBySupernode.push_back(computeNodeId);
                            splitOrdinalBySupernode.push_back(splitCountByComputeNode[computeNodeId]++);
                            ++perf->splitOversizeComputeNodeSupernodes;
                        }
                        continue;
                    }
                    ops.insert(ops.end(), nodeOps.begin(), nodeOps.end());
                    supernodeComputeNodes.push_back(computeNodeId);
                }
                if (!flushComputeSupernode())
                {
                    return false;
                }
            }
            for (const auto &commit : rewrite.commitNodes)
            {
                build.supernodeToOps.push_back(commit.ops);
                build.supernodeKinds.push_back(ActivityScheduleSupernodeKind::Commit);
                build.computeNodesBySupernode.push_back({});
                noteNonSplitSupernode();
            }
            if (perf)
            {
                perf->buildFinalSupernodesMs = elapsedMs(buildFinalSupernodesStart);
            }

            return finalizeActivitySchedule(graph, options, rewrite, build,
                                            splitOwnerComputeNodeBySupernode, splitOrdinalBySupernode,
                                            perf, error);
        }

        struct EventRegionStats {
            std::size_t regions = 0;
            std::size_t nodes = 0;
            std::size_t ops = 0;
            std::size_t oversized = 0;
            std::size_t boundaryBefore = 0;
            std::size_t boundaryAfter = 0;
            std::size_t liveStepsBefore = 0;
            std::size_t liveStepsAfter = 0;
            std::size_t sourceGroups = 0;
            std::size_t terminalLimit = 0;
            std::size_t splitGroups = 0;
            std::size_t cycleRounds = 0;
            std::size_t cycleRejected = 0;
            std::size_t workComponents = 0;
            std::size_t equalActivationJoins = 0;
            std::size_t noContraction = 0;
        };

        std::size_t eventRegionBoundaryValues(const ActivityScheduleBuild &build)
        {
            return std::count_if(build.valueFanout.begin(), build.valueFanout.end(),
                                 [](const auto &targets) { return !targets.empty(); });
        }

        bool opHasSideEffects(const core::Operation &op)
        {
            return getAttrValue<bool>(op, "hasSideEffects").value_or(false);
        }

        bool isEventRegionBarrier(const core::Graph &graph, const ComputeNode &node)
        {
            return std::any_of(node.ops.begin(), node.ops.end(), [&](core::OperationId id) {
                const auto op = graph.getOperation(id);
                const auto kind = op.kind();
                if (opHasSideEffects(op) ||
                    (!isLocalSharedComputeOpKind(kind) && kind != grhOp::constant && kind != grhOp::registerReadPort)) {
                    return true;
                }
                for (const auto &attr : op.attrs()) {
                    if (std::string_view(attr.key).starts_with("regToMem.intent.")) {
                        return true;
                    }
                }
                return std::any_of(op.results().begin(), op.results().end(), [&](core::ValueId result) {
                    return graph.valueType(result) != core::ValueType::Logic;
                });
            });
        }

        bool containsEventRegionEffect(const core::Graph &graph, std::span<const core::OperationId> group)
        {
            return std::any_of(group.begin(), group.end(), [&](core::OperationId id) {
                const auto op = graph.getOperation(id);
                const auto kind = op.kind();
                return opHasSideEffects(op) || kind == grhOp::systemFunction || kind == grhOp::dpicCall ||
                       kind == grhOp::systemTask;
            });
        }

        bool orderEventRegionByUse(const core::Graph &graph, const ActivityScheduleBuild &baseline,
                                   std::vector<core::OperationId> &ordered, EventRegionStats &stats, std::string &error)
        {
            using namespace core;
            // Layer order makes many independent intermediates live
            // simultaneously in a large region. Emit dependencies at
            // first use, retaining one definition for shared producers.
            std::unordered_map<OperationId, std::size_t, OperationIdHash> positions;
            for (std::size_t i = 0; i < ordered.size(); ++i) {
                positions.emplace(ordered[i], i);
            }
            std::vector<std::vector<std::size_t>> dependencies(ordered.size());
            std::vector<bool> roots(ordered.size(), false);
            std::unordered_set<ValueId, ValueIdHash> observable;
            for (const auto &port : graph.outputPorts()) {
                observable.insert(port.value);
            }
            for (const auto &port : graph.inoutPorts()) {
                observable.insert(port.out);
                observable.insert(port.oe);
            }
            for (std::size_t i = 0; i < ordered.size(); ++i) {
                const auto op = graph.getOperation(ordered[i]);
                for (const auto operand : op.operands()) {
                    if (const auto it = positions.find(graph.valueDef(operand)); it != positions.end()) {
                        if (it->second >= i) {
                            error = "event-regions use order requires acyclic producer-before-consumer dependencies";
                            return false;
                        }
                        dependencies[i].push_back(it->second);
                    }
                }
                for (const auto result : op.results()) {
                    if (observable.contains(result)) {
                        roots[i] = true;
                    }
                    const auto usersOwner_result = graph.getValue(result);
                    for (const auto &use : usersOwner_result.users()) {
                        if (!positions.contains(use.operation) && use.operation.index > 0 &&
                            use.operation.index <= baseline.opToSupernode.size() &&
                            baseline.opToSupernode[use.operation.index - 1] != kInvalidActivitySupernodeId) {
                            roots[i] = true;
                        }
                    }
                }
            }
            const auto liveSteps = [&](const std::vector<OperationId> &order) {
                std::unordered_map<OperationId, std::size_t, OperationIdHash> position;
                for (std::size_t i = 0; i < order.size(); ++i) {
                    position.emplace(order[i], i);
                }
                std::size_t total = 0;
                for (std::size_t i = 0; i < order.size(); ++i) {
                    const auto op = graph.getOperation(order[i]);
                    if (op.kind() == grhOp::constant || op.kind() == grhOp::registerReadPort) {
                        continue;
                    }
                    for (const auto result : op.results()) {
                        std::size_t last = i;
                        const auto usersOwner_result = graph.getValue(result);
                        for (const auto &use : usersOwner_result.users()) {
                            if (const auto it = position.find(use.operation); it != position.end()) {
                                last = std::max(last, it->second);
                            }
                        }
                        total += last - i;
                    }
                }
                return total;
            };
            std::vector<OperationId> byUse;
            std::vector<bool> emitted(ordered.size(), false);
            std::vector<std::pair<std::size_t, std::size_t>> stack;
            const auto emit = [&](std::size_t root) {
                if (emitted[root]) {
                    return;
                }
                stack.emplace_back(root, 0);
                while (!stack.empty()) {
                    auto &[index, next] = stack.back();
                    if (next < dependencies[index].size()) {
                        const auto dependency = dependencies[index][next++];
                        if (!emitted[dependency]) {
                            stack.emplace_back(dependency, 0);
                        }
                    } else {
                        byUse.push_back(ordered[index]);
                        emitted[index] = true;
                        stack.pop_back();
                    }
                }
            };
            for (std::size_t i = 0; i < ordered.size(); ++i) {
                if (roots[i]) {
                    emit(i);
                }
            }
            for (std::size_t i = 0; i < ordered.size(); ++i) {
                emit(i);
            }
            stats.liveStepsBefore += liveSteps(ordered);
            stats.liveStepsAfter += liveSteps(byUse);
            ordered = std::move(byUse);
            return true;
        }

        bool finishEventRegions(const core::Graph &graph, const ActivityScheduleOptions &options,
                                const ComputeRewriteBuild &rewrite, ActivityScheduleBuild &build,
                                ActivityScheduleBuild &candidate, EventRegionStats &stats, std::string &error)
        {
            std::vector<uint32_t> commitOrder;
            for (const uint32_t group : build.topoOrder) {
                if (build.supernodeKinds[group] != ActivityScheduleSupernodeKind::Commit) {
                    continue;
                }
                commitOrder.push_back(static_cast<uint32_t>(candidate.supernodeToOps.size()));
                candidate.supernodeToOps.push_back(build.supernodeToOps[group]);
                candidate.computeNodesBySupernode.push_back({});
                candidate.supernodeKinds.push_back(ActivityScheduleSupernodeKind::Commit);
            }
            if (!finalizeActivitySchedule(graph, options, rewrite, candidate, {}, {}, nullptr, error)) {
                return false;
            }
            if (!std::equal(build.opToSupernode.begin(), build.opToSupernode.end(), candidate.opToSupernode.begin(),
                            candidate.opToSupernode.end(), [](uint32_t before, uint32_t after) {
                                return (before == kInvalidActivitySupernodeId) ==
                                       (after == kInvalidActivitySupernodeId);
                            })) {
                error = "event-regions changed the scheduled operation set";
                return false;
            }
            std::erase_if(candidate.topoOrder, [&](uint32_t group) {
                return candidate.supernodeKinds[group] == ActivityScheduleSupernodeKind::Commit;
            });
            candidate.topoOrder.insert(candidate.topoOrder.end(), commitOrder.begin(), commitOrder.end());
            stats.boundaryAfter = eventRegionBoundaryValues(candidate);
            build = std::move(candidate);
            return true;
        }

        std::vector<core::OperationId> eventRegionOperations(const ComputeRewriteBuild &rewrite,
                                                             std::span<const uint32_t> nodes)
        {
            std::vector<core::OperationId> ops;
            for (const auto node : nodes) {
                const auto &members = rewrite.computeNodes[node].ops;
                ops.insert(ops.end(), members.begin(), members.end());
            }
            return ops;
        }

        std::vector<core::OperationId> retainedRegionOperations(const ActivityScheduleBuild &baseline,
                                                                const ComputeRewriteBuild &rewrite, uint32_t group,
                                                                std::span<const uint32_t> nodes)
        {
            const auto &ops = baseline.supernodeToOps[group];
            if (nodes.size() == baseline.computeNodesBySupernode[group].size()) {
                return ops;
            }
            const auto members = eventRegionOperations(rewrite, nodes);
            const std::unordered_set<core::OperationId, core::OperationIdHash> membership(members.begin(),
                                                                                          members.end());
            std::vector<core::OperationId> retained;
            for (const auto op : ops) {
                if (membership.contains(op)) {
                    retained.push_back(op);
                }
            }
            return retained;
        }

        void appendEventRegion(ActivityScheduleBuild &candidate, std::vector<core::OperationId> ops,
                               std::vector<uint32_t> nodes)
        {
            candidate.supernodeToOps.push_back(std::move(ops));
            candidate.computeNodesBySupernode.push_back(std::move(nodes));
            candidate.supernodeKinds.push_back(ActivityScheduleSupernodeKind::Compute);
        }

        bool buildEventRegions(const core::Graph &graph, const ActivityScheduleOptions &options,
                               const ComputeRewriteBuild &rewrite, ActivityScheduleBuild &build,
                               EventRegionStats &stats, std::string &error)
        {
            using namespace core;
            constexpr int64_t empty = -1;
            constexpr int64_t barrier = -2;
            constexpr std::size_t maxRegionOps = 8192;
            const ActivityScheduleBuild &baseline = build;
            const std::size_t count = rewrite.computeNodes.size();
            std::vector<int64_t> terminal(count, empty);
            const auto join = [&](uint32_t node, int64_t target) {
                if (node >= count || target == empty) {
                    return;
                }
                auto &current = terminal[node];
                if (current == empty) {
                    current = target;
                } else if (current != target) {
                    current = barrier;
                }
            };
            const auto owner = [&](ValueId value) {
                const auto def = graph.valueDef(value);
                return def.valid() && def.index < rewrite.computeNodeOfOp.size() ? rewrite.computeNodeOfOp[def.index]
                                                                                 : kInvalidActivitySupernodeId;
            };
            // Region-local values are evaluated before commits, on the old snapshot.
            for (uint32_t node = 0; node < count; ++node) {
                if (isEventRegionBarrier(graph, rewrite.computeNodes[node])) {
                    join(node, barrier);
                }
            }
            for (const auto &port : graph.outputPorts()) {
                join(owner(port.value), barrier);
            }
            for (const auto &port : graph.inoutPorts()) {
                join(owner(port.out), barrier);
                join(owner(port.oe), barrier);
            }
            // Do not change the activation context of observable compute effects,
            // even by extracting a pure sibling from their original supernode.
            for (uint32_t group = 0; group < baseline.supernodeToOps.size(); ++group) {
                if (baseline.supernodeKinds[group] != ActivityScheduleSupernodeKind::Compute) {
                    continue;
                }
                const bool effect = containsEventRegionEffect(graph, baseline.supernodeToOps[group]);
                if (effect) {
                    for (const auto node : baseline.computeNodesBySupernode[group]) {
                        join(node, barrier);
                    }
                }
            }
            for (uint32_t group = 0; group < baseline.supernodeToOps.size(); ++group) {
                if (baseline.supernodeKinds[group] != ActivityScheduleSupernodeKind::Commit) {
                    continue;
                }
                bool eligible = !baseline.supernodeToOps[group].empty();
                std::vector<std::string> eventEdges;
                std::vector<ValueId> eventValues;
                for (const auto id : baseline.supernodeToOps[group]) {
                    const auto op = graph.getOperation(id);
                    const auto edges =
                        getAttrValue<std::vector<std::string>>(op, "eventEdge").value_or(std::vector<std::string>{});
                    const auto operands = op.operands();
                    if ((op.kind() != grhOp::registerWritePort && op.kind() != grhOp::registerWriteMaskPort) ||
                        edges.empty() || operands.size() < edges.size() || opHasSideEffects(op)) {
                        eligible = false;
                        continue;
                    }
                    const std::vector<ValueId> events(operands.end() - edges.size(), operands.end());
                    if (eventEdges.empty()) {
                        eventEdges = edges;
                        eventValues = events;
                    } else if (eventEdges != edges || eventValues != events) {
                        eligible = false;
                    }
                }
                for (const auto id : baseline.supernodeToOps[group]) {
                    const auto op = graph.getOperation(id);
                    const auto edges =
                        getAttrValue<std::vector<std::string>>(op, "eventEdge").value_or(std::vector<std::string>{});
                    const auto operands = op.operands();
                    for (std::size_t i = 0; i < operands.size(); ++i) {
                        const bool isEvent = edges.size() <= operands.size() && i >= operands.size() - edges.size();
                        join(owner(operands[i]), eligible && !isEvent ? int64_t{group} : barrier);
                    }
                }
            }
            // A single-terminal set is closed towards its consumers. Therefore
            // coalescing the whole set cannot introduce a compute quotient cycle.
            // Multi-terminal and barrier cones retain their original grouping.
            for (auto it = rewrite.computeTopoOrder.rbegin(); it != rewrite.computeTopoOrder.rend(); ++it) {
                for (const auto successor : rewrite.computeDag[*it]) {
                    join(*it, terminal[successor]);
                }
                if (terminal[*it] == empty) {
                    terminal[*it] = barrier;
                }
            }
            std::vector<uint32_t> oldGroup(count, kInvalidActivitySupernodeId);
            for (uint32_t group = 0; group < baseline.computeNodesBySupernode.size(); ++group) {
                for (const auto node : baseline.computeNodesBySupernode[group]) {
                    if (node >= count || oldGroup[node] != kInvalidActivitySupernodeId) {
                        error = "event-regions requires whole compute nodes (disable oversize-node splitting)";
                        return false;
                    }
                    oldGroup[node] = group;
                }
            }
            std::map<int64_t, std::vector<uint32_t>> regions;
            for (uint32_t node = 0; node < count; ++node) {
                if (terminal[node] >= 0 && oldGroup[node] != kInvalidActivitySupernodeId) {
                    regions[terminal[node]].push_back(node);
                }
            }
            std::vector<bool> moved(count, false);
            for (auto it = regions.begin(); it != regions.end();) {
                std::size_t size = 0;
                std::set<uint32_t> groups;
                for (const auto node : it->second) {
                    size += rewrite.computeNodes[node].ops.size();
                    groups.insert(oldGroup[node]);
                }
                if (size > maxRegionOps || groups.size() < 2) {
                    if (size > maxRegionOps) {
                        ++stats.oversized;
                    }
                    it = regions.erase(it);
                    continue;
                }
                ++stats.regions;
                stats.nodes += it->second.size();
                stats.ops += size;
                for (const auto node : it->second) {
                    moved[node] = true;
                }
                ++it;
            }
            stats.boundaryBefore = eventRegionBoundaryValues(baseline);
            if (regions.empty()) {
                stats.boundaryAfter = stats.boundaryBefore;
                return true;
            }
            ActivityScheduleBuild candidate;
            for (uint32_t group = 0; group < baseline.supernodeToOps.size(); ++group) {
                if (baseline.supernodeKinds[group] != ActivityScheduleSupernodeKind::Compute) {
                    continue;
                }
                std::vector<uint32_t> remaining;
                for (const auto node : baseline.computeNodesBySupernode[group]) {
                    if (!moved[node]) {
                        remaining.push_back(node);
                    }
                }
                if (!remaining.empty()) {
                    auto ops = retainedRegionOperations(baseline, rewrite, group, remaining);
                    appendEventRegion(candidate, std::move(ops), std::move(remaining));
                }
            }
            for (auto &[target, nodes] : regions) {
                (void)target;
                std::vector<OperationId> ordered;
                if (!topoSortLocalOps(graph, eventRegionOperations(rewrite, nodes), ordered, error) ||
                    !orderEventRegionByUse(graph, baseline, ordered, stats, error)) {
                    return false;
                }
                appendEventRegion(candidate, std::move(ordered), std::move(nodes));
            }
            return finishEventRegions(graph, options, rewrite, build, candidate, stats, error);
        }

        struct SharedEventRegionCost {
            std::size_t computeGroups = 0;
            std::size_t boundaryValues = 0;
            std::size_t boundaryActivationEdges = 0;
            std::size_t stateReadActivationEdges = 0;
        };

        SharedEventRegionCost sharedEventRegionCost(const ActivityScheduleBuild &build)
        {
            SharedEventRegionCost cost;
            for (const auto kind : build.supernodeKinds) {
                if (kind == ActivityScheduleSupernodeKind::Compute) {
                    ++cost.computeGroups;
                }
            }
            for (const auto &fanout : build.valueFanout) {
                if (!fanout.empty()) {
                    ++cost.boundaryValues;
                }
                cost.boundaryActivationEdges += fanout.size();
            }
            for (const auto &[_, supernodes] : build.stateReadSupernodes) {
                cost.stateReadActivationEdges += supernodes.size();
            }
            return cost;
        }

        bool buildSharedEventRegions(const core::Graph &graph, const ActivityScheduleOptions &options,
                                     const ComputeRewriteBuild &rewrite, ActivityScheduleBuild &build,
                                     EventRegionStats &stats, std::string &error, bool cycleRefinement = false,
                                     bool connected = false)
        {
            using namespace core;
            constexpr std::size_t maxRegionOps = 8192;
            constexpr std::size_t maxTerminals = 32;
            const ActivityScheduleBuild &baseline = build;
            const std::size_t count = rewrite.computeNodes.size();
            std::vector<bool> blocked(count, false);
            std::vector<std::vector<uint32_t>> terminals(count);
            std::vector<uint32_t> oldGroup(count, kInvalidActivitySupernodeId);
            const auto owner = [&](ValueId value) {
                const auto def = graph.valueDef(value);
                return def.valid() && def.index < rewrite.computeNodeOfOp.size() ? rewrite.computeNodeOfOp[def.index]
                                                                                 : kInvalidActivitySupernodeId;
            };
            const auto block = [&](uint32_t node) {
                if (node < count) {
                    blocked[node] = true;
                    terminals[node].clear();
                }
            };
            const auto join = [&](uint32_t node, uint32_t terminal) {
                if (node >= count || blocked[node]) {
                    return;
                }
                auto &set = terminals[node];
                const auto it = std::lower_bound(set.begin(), set.end(), terminal);
                if (it != set.end() && *it == terminal) {
                    return;
                }
                if (set.size() == maxTerminals) {
                    block(node);
                    ++stats.terminalLimit;
                } else {
                    set.insert(it, terminal);
                }
            };
            for (uint32_t node = 0; node < count; ++node) {
                if (isEventRegionBarrier(graph, rewrite.computeNodes[node])) {
                    block(node);
                }
            }
            for (uint32_t group = 0; group < baseline.supernodeToOps.size(); ++group) {
                if (baseline.supernodeKinds[group] != ActivityScheduleSupernodeKind::Compute) {
                    continue;
                }
                const bool effect = containsEventRegionEffect(graph, baseline.supernodeToOps[group]);
                for (const auto node : baseline.computeNodesBySupernode[group]) {
                    if (node >= count || oldGroup[node] != kInvalidActivitySupernodeId) {
                        error = "shared event-regions requires whole compute nodes";
                        return false;
                    }
                    oldGroup[node] = group;
                    if (effect) {
                        block(node);
                    }
                }
            }
            // Ports are observable endpoints, not clock-qualified execution.
            // Event producers remain hard barriers. Data/enable/address inputs
            // of every commit are endpoints; the commits themselves never move.
            uint32_t endpoint = static_cast<uint32_t>(baseline.supernodeToOps.size());
            for (const auto &port : graph.outputPorts()) {
                join(owner(port.value), endpoint++);
            }
            for (const auto &port : graph.inoutPorts()) {
                join(owner(port.out), endpoint++);
                join(owner(port.oe), endpoint++);
            }
            for (uint32_t group = 0; group < baseline.supernodeToOps.size(); ++group) {
                if (baseline.supernodeKinds[group] != ActivityScheduleSupernodeKind::Commit) {
                    continue;
                }
                for (const auto id : baseline.supernodeToOps[group]) {
                    const auto op = graph.getOperation(id);
                    const auto edges =
                        getAttrValue<std::vector<std::string>>(op, "eventEdge").value_or(std::vector<std::string>{});
                    const auto operands = op.operands();
                    for (std::size_t i = 0; i < operands.size(); ++i) {
                        const bool event = edges.size() <= operands.size() && i >= operands.size() - edges.size();
                        if (!event) {
                            join(owner(operands[i]), group);
                        } else {
                            block(owner(operands[i]));
                        }
                    }
                }
            }
            // Preserve the complete original context of every hard boundary.
            // Its pure inputs may form regions, but the boundary is a distinct
            // endpoint rather than poisoning its entire combinational fanin.
            std::vector<uint32_t> barrierEndpoint(count, kInvalidActivitySupernodeId);
            for (uint32_t group = 0; group < baseline.computeNodesBySupernode.size(); ++group) {
                const auto &nodes = baseline.computeNodesBySupernode[group];
                if (!std::any_of(nodes.begin(), nodes.end(), [&](uint32_t n) { return blocked[n]; })) {
                    continue;
                }
                const auto token = endpoint++;
                for (const auto node : nodes) {
                    block(node);
                    barrierEndpoint[node] = token;
                }
            }
            for (auto it = rewrite.computeTopoOrder.rbegin(); it != rewrite.computeTopoOrder.rend(); ++it) {
                const auto node = *it;
                if (barrierEndpoint[node] != kInvalidActivitySupernodeId) {
                    continue;
                }
                for (const auto successor : rewrite.computeDag[node]) {
                    if (barrierEndpoint[successor] != kInvalidActivitySupernodeId) {
                        join(node, barrierEndpoint[successor]);
                    } else if (blocked[successor]) {
                        block(node);
                    } else {
                        for (const auto terminal : terminals[successor]) {
                            join(node, terminal);
                        }
                    }
                }
                if (terminals[node].empty()) {
                    block(node);
                }
            }
            // Endpoint sets only shrink along compute-node edges. Contract all
            // nodes in an equal-set class; partition every unmerged remainder by
            // the same classes. Leaving mixed remainders could create a quotient
            // cycle despite an acyclic node DAG. Effect groups are wholly blocked
            // and retain their original membership, order and activation context.
            std::map<std::vector<uint32_t>, std::vector<uint32_t>> terminalClasses;
            for (uint32_t node = 0; node < count; ++node) {
                if (!blocked[node] && terminals[node].size() > 1 && oldGroup[node] != kInvalidActivitySupernodeId) {
                    terminalClasses[terminals[node]].push_back(node);
                }
            }
            std::vector<std::vector<uint32_t>> regions;
            for (const auto &[key, nodes] : terminalClasses) {
                regions.push_back(nodes);
            }
            if (connected) {
                std::vector<detail::SharedComponentNode> nodes(count);
                std::vector<std::vector<uint32_t>> workDag(count);
                std::map<std::string, uint64_t> states;
                const auto isWork = [](OperationKind kind) {
                    return kind != grhOp::constant && kind != grhOp::registerReadPort;
                };
                for (uint32_t node = 0; node < count; ++node) {
                    for (const auto id : rewrite.computeNodes[node].ops) {
                        const auto op = graph.getOperation(id);
                        nodes[node].work = nodes[node].work || isWork(op.kind());
                        if (op.kind() == grhOp::registerReadPort) {
                            const auto state = getAttrValue<std::string>(op, "regSymbol");
                            if (!state) {
                                nodes[node].activationKnown = false;
                            } else {
                                const auto [it, inserted] = states.emplace(*state, states.size());
                                nodes[node].states.push_back((uint64_t{1} << 63) | it->second);
                            }
                        }
                        for (const auto value : op.operands()) {
                            const auto def = graph.valueDef(value);
                            if (def.valid() && graph.getOperation(def).kind() == grhOp::constant) {
                                continue;
                            }
                            const auto source = owner(value);
                            if (source != node) {
                                nodes[node].inputs.emplace_back(source, value.index);
                            }
                            if (source < count && source != node && isWork(op.kind()) && def.valid() &&
                                isWork(graph.getOperation(def).kind())) {
                                workDag[source].push_back(node);
                            }
                        }
                    }
                }
                const auto selected =
                    detail::connectedSharedClasses(rewrite.computeDag, workDag, oldGroup, regions, nodes);
                regions = selected.classes;
                stats.workComponents = selected.workComponents;
                stats.equalActivationJoins = selected.equalActivationJoins;
                stats.noContraction = selected.noContraction;
            }
            std::vector<bool> moved(count, false);
            std::set<uint32_t> allSources;
            for (auto it = regions.begin(); it != regions.end();) {
                std::size_t ops = 0;
                std::set<uint32_t> sources;
                for (const auto node : *it) {
                    ops += rewrite.computeNodes[node].ops.size();
                    sources.insert(oldGroup[node]);
                }
                if (sources.size() < 2 || ops > maxRegionOps) {
                    if (ops > maxRegionOps) {
                        ++stats.oversized;
                    }
                    it = regions.erase(it);
                    continue;
                }
                ++stats.regions;
                stats.ops += ops;
                stats.nodes += it->size();
                allSources.insert(sources.begin(), sources.end());
                for (const auto node : *it) {
                    moved[node] = true;
                }
                ++it;
            }
            stats.sourceGroups = allSources.size();
            stats.boundaryBefore = stats.boundaryAfter = eventRegionBoundaryValues(baseline);
            if (regions.empty()) {
                return true;
            }
            ActivityScheduleBuild candidate;
            if (cycleRefinement || connected) {
                const auto refined = detail::refineSharedPartitions(
                    rewrite.computeDag, baseline.computeNodesBySupernode, terminals, regions);
                stats.regions = stats.nodes = stats.ops = 0;
                stats.splitGroups = refined.splitGroups;
                stats.cycleRounds = refined.rounds;
                stats.cycleRejected = refined.rejected;
                allSources.clear();
                for (const auto &partition : refined.partitions) {
                    std::vector<OperationId> ops, ordered;
                    if (partition.originalGroup != detail::noSharedGroup) {
                        ops = retainedRegionOperations(baseline, rewrite, partition.originalGroup, partition.nodes);
                    } else {
                        ++stats.regions;
                        stats.nodes += partition.nodes.size();
                        for (const auto node : partition.nodes) {
                            allSources.insert(oldGroup[node]);
                        }
                        ops = eventRegionOperations(rewrite, partition.nodes);
                        stats.ops += ops.size();
                        if (!topoSortLocalOps(graph, ops, ordered, error) ||
                            !orderEventRegionByUse(graph, baseline, ordered, stats, error)) {
                            return false;
                        }
                        ops = std::move(ordered);
                    }
                    appendEventRegion(candidate, std::move(ops), partition.nodes);
                }
                stats.sourceGroups = allSources.size();
                // Preserve exact IDs and all derived data if every class fell back.
                if (stats.regions == 0) {
                    return true;
                }
            } else {
                for (uint32_t group = 0; group < baseline.supernodeToOps.size(); ++group) {
                    if (baseline.supernodeKinds[group] != ActivityScheduleSupernodeKind::Compute) {
                        continue;
                    }
                    std::map<std::vector<uint32_t>, std::vector<uint32_t>> fragments;
                    for (const auto node : baseline.computeNodesBySupernode[group]) {
                        if (!moved[node]) {
                            fragments[terminals[node]].push_back(node);
                        }
                    }
                    if (fragments.size() > 1) {
                        ++stats.splitGroups;
                    }
                    for (auto &[key, nodes] : fragments) {
                        (void)key;
                        auto ops = retainedRegionOperations(baseline, rewrite, group, nodes);
                        appendEventRegion(candidate, std::move(ops), std::move(nodes));
                    }
                }
                for (auto &nodes : regions) {
                    std::vector<OperationId> ordered;
                    if (!topoSortLocalOps(graph, eventRegionOperations(rewrite, nodes), ordered, error) ||
                        !orderEventRegionByUse(graph, baseline, ordered, stats, error)) {
                        return false;
                    }
                    appendEventRegion(candidate, std::move(ordered), std::move(nodes));
                }
            }
            return finishEventRegions(graph, options, rewrite, build, candidate, stats, error);
        }

        std::string validateActivityScheduleInput(const core::Graph &graph)
        {
            return detail::validateRtlInput(graph);
        }

    } // namespace

    ActivitySchedulePass::ActivitySchedulePass()
        : core::Pass("activity-schedule",
               "activity-schedule",
               "Build activity schedule for a single graph", validateActivityScheduleInput),
          options_({})
    {
    }

    ActivitySchedulePass::ActivitySchedulePass(ActivityScheduleOptions options)
        : core::Pass("activity-schedule",
               "activity-schedule",
               "Build activity schedule for a single graph", validateActivityScheduleInput),
          options_(std::move(options))
    {
    }

    core::PassResult ActivitySchedulePass::run()
    {
        core::PassResult result;
        const auto totalStart = std::chrono::steady_clock::now();
        if (options_.eventRegionsShared && !options_.eventRegions)
        {
            error("event-regions-shared requires event-regions");
            result.failed = true;
            return result;
        }
        if (options_.eventRegionsSharedConnected && !options_.eventRegionsShared)
        {
            error("event-regions-shared-connected requires event-regions-shared");
            result.failed = true;
            return result;
        }
        if (options_.eventRegionsSharedCycleRefinement && !options_.eventRegionsShared)
        {
            error("event-regions-shared-cycle-refinement requires event-regions-shared");
            result.failed = true;
            return result;
        }
        if (options_.eventRegionsSharedCostGuard && !options_.eventRegionsShared)
        {
            error("event-regions-shared-cost-guard requires event-regions-shared");
            result.failed = true;
            return result;
        }

        if (options_.path.empty())
        {
            error("activity-schedule requires -path");
            result.failed = true;
            return result;
        }
        if (options_.finalTopoPolicy != "level-id" &&
            options_.finalTopoPolicy != "level-op" &&
            options_.finalTopoPolicy != "ready-op")
        {
            error("activity-schedule final_topo_policy must be level-id, level-op, or ready-op");
            result.failed = true;
            return result;
        }

        const std::size_t maxOpsPerComputeSupernode = options_.maxOpInComputeSupernode;
        const std::size_t maxCommitOps = options_.maxOpInCommitSupernode;
        if (maxOpsPerComputeSupernode == 0)
        {
            error("activity-schedule max_op_in_compute_supernode must be >= 1");
            result.failed = true;
            return result;
        }
        if (maxCommitOps == 0)
        {
            error("activity-schedule max_op_in_commit_supernode must be >= 1");
            result.failed = true;
            return result;
        }
        options_.maxOpInComputeSupernode = maxOpsPerComputeSupernode;
        options_.maxOpInCommitSupernode = maxCommitOps;

        std::string resolveError;
        const std::optional<std::string> targetGraphName =
            resolveTargetGraphName(design(), options_.path, resolveError);
        if (!targetGraphName)
        {
            error(resolveError);
            result.failed = true;
            return result;
        }

        auto *graph = design().findGraph(*targetGraphName);
        if (graph == nullptr)
        {
            error("activity-schedule target graph not found: " + *targetGraphName);
            result.failed = true;
            return result;
        }

        bool graphChanged = false;
        std::vector<wolvrix::lib::core::OperationId> opsNeedingSymbol;
        opsNeedingSymbol.reserve(graph->operations().size());
        for (const auto opId : graph->operations())
        {
            const auto op = graph->getOperation(opId);
            if (isHierLikeOpKind(op.kind()))
            {
                error(*graph,
                      op,
                      "activity-schedule guard: target graph must not contain hierarchical ops kind=" +
                          std::string(wolvrix::lib::core::toString(op.kind())));
                result.failed = true;
            }
            if (!graph->operationSymbol(opId).valid() && isPartitionableOpKind(op.kind()))
            {
                opsNeedingSymbol.push_back(opId);
            }
        }
        if (result.failed)
        {
            return result;
        }

        for (const auto opId : opsNeedingSymbol)
        {
            graph->setOpSymbol(opId, graph->makeInternalOpSym());
            graphChanged = true;
        }

        const auto buildOpDataStart = std::chrono::steady_clock::now();
        logInfo("activity-schedule progress: build_op_data start graph=" + *targetGraphName);
        graph->freeze();
        std::string buildError;
        ActivityOpData opData = buildActivityOpData(*graph, buildError);
        const std::uint64_t buildOpDataMs = elapsedMs(buildOpDataStart);
        if (!buildError.empty())
        {
            error(*graph, buildError);
            result.failed = true;
            return result;
        }
        logInfo("activity-schedule progress: build_op_data done ops=" +
                std::to_string(opData.topoOps.size()) +
                " topo_edges=" + std::to_string(opData.topoEdges.size()) +
                " elapsed_ms=" + std::to_string(buildOpDataMs));

        std::vector<ActivityOpClass> opClasses = buildOpClasses(*graph, opData.maxOpIndex);
        ComputeNodeRewriteStats precloneStats;
        ValueCanonicalMap canonicalValues;
        bool sourceCloneGraphChanged = false;
        const auto sourceCloneStart = std::chrono::steady_clock::now();
        logInfo("activity-schedule progress: source_clone start");
        // A source clone redirects operand uses. Keep the original producer
        // when those uses can carry semantic boundary references.
        if (!graph->semanticTree() && !cloneSourceUsesForCompute(*graph,
                                       opClasses,
                                       precloneStats,
                                       canonicalValues,
                                       sourceCloneGraphChanged,
                                       buildError))
        {
            error(*graph, buildError);
            result.failed = true;
            return result;
        }
        logInfo("activity-schedule progress: source_clone done clones=" +
                std::to_string(precloneStats.sourceClonesInComputeNodes) +
                " graph_changed=" + std::string(sourceCloneGraphChanged ? "true" : "false") +
                " elapsed_ms=" + std::to_string(elapsedMs(sourceCloneStart)));
        if (sourceCloneGraphChanged)
        {
            graphChanged = true;
            const auto refreezeStart = std::chrono::steady_clock::now();
            logInfo("activity-schedule progress: source_clone_refreeze start");
            graph->freeze();
            opData = buildActivityOpData(*graph, buildError);
            if (!buildError.empty())
            {
                error(*graph, buildError);
                result.failed = true;
                return result;
            }
            opClasses = buildOpClasses(*graph, opData.maxOpIndex);
            logInfo("activity-schedule progress: source_clone_refreeze done ops=" +
                    std::to_string(opData.topoOps.size()) +
                    " topo_edges=" + std::to_string(opData.topoEdges.size()) +
                    " elapsed_ms=" + std::to_string(elapsedMs(refreezeStart)));
        }
        ComputeRewriteBuild rewrite;
        const auto computeNodeStart = std::chrono::steady_clock::now();
        logInfo("activity-schedule progress: compute_node_build start mode=default");
        const bool computeNodeBuildOk = buildComputeNodeRewrite(*graph,
                                                               options_,
                                                               opData,
                                                               opClasses,
                                                               canonicalValues,
                                                               rewrite,
                                                               buildError);
        if (!computeNodeBuildOk)
        {
            error(*graph, buildError);
            result.failed = true;
            return result;
        }
        rewrite.stats.sourceClonesInComputeNodes = precloneStats.sourceClonesInComputeNodes;
        const std::uint64_t computeNodeMs = elapsedMs(computeNodeStart);
        logInfo("activity-schedule progress: compute_node_build done compute_nodes=" +
                std::to_string(rewrite.computeNodes.size()) +
                " commit_nodes=" + std::to_string(rewrite.commitNodes.size()) +
                " cycle_split_iters=" + std::to_string(rewrite.stats.computeNodeCycleSplitIters) +
                " elapsed_ms=" + std::to_string(computeNodeMs));
        if (!exportComputeDagJson(*graph, options_, rewrite, buildError))
        {
            error(*graph, buildError);
            result.failed = true;
            return result;
        }
        if (!options_.exportComputeDagPath.empty())
        {
            logInfo("activity-schedule compute DAG exported: path=" + options_.exportComputeDagPath);
        }
        if (rewrite.stats.sourceClonesInComputeNodes != 0)
        {
            graphChanged = true;
        }

        const auto freezeStart = std::chrono::steady_clock::now();
        logInfo("activity-schedule progress: freeze_after_compute_node start");
        graph->freeze();
        const std::uint64_t freezeMs = elapsedMs(freezeStart);
        logInfo("activity-schedule progress: freeze_after_compute_node done elapsed_ms=" +
                std::to_string(freezeMs));

        ActivityScheduleBuild build;
        ComputeNodeMaterializePerfStats materializePerf;
        const auto materializeStart = std::chrono::steady_clock::now();
        logInfo("activity-schedule progress: final_materialize start");
        if (!materializeComputeNodeSchedule(*graph,
                                            options_,
                                            opData,
                                            rewrite,
                                            build,
                                            &materializePerf,
                                            buildError))
        {
            error(*graph, buildError);
            result.failed = true;
            return result;
        }
        const std::uint64_t materializeMs = elapsedMs(materializeStart);
        logInfo("activity-schedule progress: final_materialize done supernodes=" +
                std::to_string(build.supernodeToOps.size()) +
                " elapsed_ms=" + std::to_string(materializeMs));

        if (options_.eventRegions)
        {
            EventRegionStats regionStats;
            if (!buildEventRegions(*graph, options_, rewrite, build, regionStats, buildError))
            {
                error(*graph, buildError);
                result.failed = true;
                return result;
            }
            logInfo("activity-schedule event-regions: regions=" + std::to_string(regionStats.regions) +
                    " compute_nodes=" + std::to_string(regionStats.nodes) +
                    " ops=" + std::to_string(regionStats.ops) +
                    " oversized=" + std::to_string(regionStats.oversized) +
                    " boundary_values_before=" + std::to_string(regionStats.boundaryBefore) +
                    " boundary_values_after=" + std::to_string(regionStats.boundaryAfter) +
                    " local_value_live_steps_before=" + std::to_string(regionStats.liveStepsBefore) +
                    " local_value_live_steps_after=" + std::to_string(regionStats.liveStepsAfter) +
                    " commit_order_preserved=true");
        }

        if (options_.eventRegionsShared)
        {
            std::optional<ActivityScheduleBuild> sharedBaseline;
            if (options_.eventRegionsSharedCostGuard) sharedBaseline = build;
            EventRegionStats shared;
            if (!buildSharedEventRegions(*graph, options_, rewrite, build, shared, buildError,
                                         options_.eventRegionsSharedCycleRefinement, options_.eventRegionsSharedConnected))
            {
                error(*graph, buildError);
                result.failed = true;
                return result;
            }
            if (options_.eventRegionsSharedCostGuard)
            {
                const auto before = sharedEventRegionCost(*sharedBaseline);
                const auto after = sharedEventRegionCost(build);
                const bool noGrowth = after.computeGroups <= before.computeGroups &&
                                      after.boundaryValues <= before.boundaryValues &&
                                      after.boundaryActivationEdges <= before.boundaryActivationEdges &&
                                      after.stateReadActivationEdges <= before.stateReadActivationEdges;
                const bool strictImprovement = after.computeGroups < before.computeGroups ||
                                               after.boundaryValues < before.boundaryValues ||
                                               after.boundaryActivationEdges < before.boundaryActivationEdges ||
                                               after.stateReadActivationEdges < before.stateReadActivationEdges;
                const bool accepted = noGrowth && strictImprovement;
                logInfo("activity-schedule shared event-regions cost guard: accepted=" +
                        std::string(accepted ? "true" : "false") +
                        " compute_groups_before=" + std::to_string(before.computeGroups) +
                        " compute_groups_after=" + std::to_string(after.computeGroups) +
                        " boundary_values_before=" + std::to_string(before.boundaryValues) +
                        " boundary_values_after=" + std::to_string(after.boundaryValues) +
                        " boundary_activation_edges_before=" +
                        std::to_string(before.boundaryActivationEdges) +
                        " boundary_activation_edges_after=" +
                        std::to_string(after.boundaryActivationEdges) +
                        " state_read_activation_edges_before=" +
                        std::to_string(before.stateReadActivationEdges) +
                        " state_read_activation_edges_after=" +
                        std::to_string(after.stateReadActivationEdges));
                if (!accepted) build = std::move(*sharedBaseline);
            }
            if (options_.eventRegionsSharedConnected)
                logInfo("activity-schedule shared connected components: work_components=" + std::to_string(shared.workComponents) +
                        " equal_activation_joins=" + std::to_string(shared.equalActivationJoins) +
                        " no_contraction=" + std::to_string(shared.noContraction) +
                        " retained_classes=" + std::to_string(shared.regions));
            if (options_.eventRegionsSharedCycleRefinement || options_.eventRegionsSharedConnected)
                logInfo("activity-schedule shared cycle refinement: rounds=" + std::to_string(shared.cycleRounds) +
                        " split_groups=" + std::to_string(shared.splitGroups) +
                        " rejected_classes=" + std::to_string(shared.cycleRejected) +
                        " retained_classes=" + std::to_string(shared.regions));
            logInfo("activity-schedule shared event-regions: regions=" + std::to_string(shared.regions) +
                    " source_groups=" + std::to_string(shared.sourceGroups) +
                    " compute_nodes=" + std::to_string(shared.nodes) + " ops=" + std::to_string(shared.ops) +
                    " oversized=" + std::to_string(shared.oversized) +
                    " terminal_limit=" + std::to_string(shared.terminalLimit) +
                    " split_groups=" + std::to_string(shared.splitGroups) +
                    " boundary_values_before=" + std::to_string(shared.boundaryBefore) +
                    " boundary_values_after=" + std::to_string(shared.boundaryAfter) +
                    " local_value_live_steps_before=" + std::to_string(shared.liveStepsBefore) +
                    " local_value_live_steps_after=" + std::to_string(shared.liveStepsAfter) +
                    " commit_order_preserved=true");
        }

        ActivityScheduleCommitLocalityGroupOrder commitLocalityGroupOrder;
        rewrite.commitLocalityGroupByOp.resize(build.opToSupernode.size(), kInvalidActivitySupernodeId);
        if (options_.finalTopoPolicy == "level-id")
        {
            try
            {
                commitLocalityGroupOrder = buildCommitLocalityGroupOrder(*graph, build,
                                                                        rewrite.commitLocalityGroupByOp,
                                                                        rewrite.commitLocalityGroupCount);
            }
            catch (const std::exception &ex)
            {
                error(*graph, std::string("activity-schedule commit locality order failed: ") + ex.what());
                result.failed = true;
                return result;
            }
        }

        const std::string keyPrefix = options_.path + ".activity_schedule.";
        const auto exportStart = std::chrono::steady_clock::now();
        logInfo("activity-schedule progress: export_session start");
        setSessionValue(keyPrefix + "supernode_to_ops",
                        build.supernodeToOps,
                        "activity-schedule.supernode-to-ops");
        setSessionValue(keyPrefix + "op_to_supernode",
                        build.opToSupernode,
                        "activity-schedule.op-to-supernode");
        setSessionValue(keyPrefix + "commit_locality_group_by_op",
                        std::move(rewrite.commitLocalityGroupByOp),
                        "activity-schedule.commit-locality-group-by-op");
        setSessionValue(keyPrefix + "commit_locality_group_order",
                        std::move(commitLocalityGroupOrder),
                        "activity-schedule.commit-locality-group-order");
        setSessionValue(keyPrefix + "dag", build.dag, "activity-schedule.dag");
        setSessionValue(keyPrefix + "supernode_kind",
                        build.supernodeKinds,
                        "activity-schedule.supernode-kind");
        setSessionValue(keyPrefix + "compute_nodes_by_supernode",
                        build.computeNodesBySupernode,
                        "activity-schedule.compute-nodes-by-supernode");
        setSessionValue(keyPrefix + "value_fanout", build.valueFanout, "activity-schedule.value-fanout");
        setSessionValue(keyPrefix + "topo_order", build.topoOrder, "activity-schedule.topo-order");
        setSessionValue(keyPrefix + "state_read_supernodes",
                        build.stateReadSupernodes,
                        "activity-schedule.state-read-supernodes");
        const ActivityScheduleSummaryStats summaryStats =
            buildActivityScheduleSummaryStats(build, rewrite, opData, *graph);
        setSessionValue(keyPrefix + "summary_stats",
                        encodeActivityScheduleSummaryStatsJson(summaryStats),
                        "stats");
        const std::uint64_t exportMs = elapsedMs(exportStart);
        logInfo("activity-schedule progress: export_session done elapsed_ms=" +
                std::to_string(exportMs));

        const std::size_t computeSupernodes =
            std::count(build.supernodeKinds.begin(),
                       build.supernodeKinds.end(),
                       ActivityScheduleSupernodeKind::Compute);
        const std::size_t commitSupernodes =
            std::count(build.supernodeKinds.begin(),
                       build.supernodeKinds.end(),
                       ActivityScheduleSupernodeKind::Commit);

        logInfo("activity-schedule timing(ms): build_op_data=" + std::to_string(buildOpDataMs) +
                " compute_node_build=" + std::to_string(computeNodeMs) +
                " freeze_after_compute_node=" + std::to_string(freezeMs) +
                " final_materialize=" + std::to_string(materializeMs) +
                " export_session=" + std::to_string(exportMs) +
                " total=" + std::to_string(elapsedMs(totalStart)));
        logInfo("activity-schedule compute-node materialize timing(ms): init_clusters=" +
                std::to_string(materializePerf.initClustersMs) +
                " topo_before_coarsen=" + std::to_string(materializePerf.topoBeforeCoarsenMs) +
                " coarsen=" + std::to_string(materializePerf.coarsenMs) +
                " topo_after_coarsen=" + std::to_string(materializePerf.topoAfterCoarsenMs) +
                " build_cluster_view=" + std::to_string(materializePerf.buildClusterViewMs) +
                " dp_segment=" + std::to_string(materializePerf.dpSegmentMs) +
                " flatten_segments=" + std::to_string(materializePerf.flattenSegmentsMs) +
                " build_final_supernodes=" + std::to_string(materializePerf.buildFinalSupernodesMs) +
                " build_final_dag=" + std::to_string(materializePerf.buildFinalDagMs) +
                " build_state_read_sets=" + std::to_string(materializePerf.buildStateReadSetsMs) +
                " final_topo=" + std::to_string(materializePerf.finalTopoMs));
        logInfo("activity-schedule compute-node final split detail: oversize_compute_nodes=" +
                std::to_string(materializePerf.splitOversizeComputeNodes) +
                " split_supernodes=" +
                std::to_string(materializePerf.splitOversizeComputeNodeSupernodes));
        logInfo("activity-schedule final topo policy: " + options_.finalTopoPolicy);
        logInfo("activity-schedule compute-node coarsen detail: enabled=" +
                std::string(options_.enableCoarsen ? "true" : "false") +
                " chain_merge=" + std::string(options_.enableChainMerge ? "true" : "false") +
                " iterations=" + std::to_string(materializePerf.coarsenIterations) +
                " out1_merges=" + std::to_string(materializePerf.coarsenOut1Merges) +
                " in1_merges=" + std::to_string(materializePerf.coarsenIn1Merges) +
                " sibling_merges=" + std::to_string(materializePerf.coarsenSiblingMerges) +
                " clusters_before=" + std::to_string(materializePerf.clustersBeforeCoarsen) +
                " clusters_after=" + std::to_string(materializePerf.clustersAfterCoarsen) +
                " tail_stopped=" + std::string(materializePerf.coarsenTailStopped ? "true" : "false") +
                " tail_iterations=" + std::to_string(materializePerf.coarsenTailIterations) +
                " segments=" + std::to_string(materializePerf.segments) +
                " compute_supernodes=" + std::to_string(materializePerf.computeSupernodes));
        for (const auto &iter : materializePerf.coarsenIterationStats)
        {
            logInfo("activity-schedule timing: compute_node_coarsen_iter=" +
                    std::to_string(iter.iteration) +
                    " clusters=" + std::to_string(iter.clusters) +
                    " cluster_delta=" + std::to_string(iter.clusterDelta) +
                    " changed=" + (iter.changed ? std::string("true") : std::string("false")) +
                    " out1=" + (iter.out1Changed ? std::string("1") : std::string("0")) +
                    " in1=" + (iter.in1Changed ? std::string("1") : std::string("0")) +
                    " siblings=" + (iter.siblingsChanged ? std::string("1") : std::string("0")) +
                    " tail_stop=" + (iter.tailStopped ? std::string("1") : std::string("0")) +
                    " elapsed_ms=" + std::to_string(iter.elapsedMs));
        }
        logInfo("activity-schedule timing detail: compute_nodes=" +
                std::to_string(rewrite.stats.computeNodes) +
                " compute_node_ops_total=" + std::to_string(rewrite.stats.computeNodeOpsTotal) +
                " compute_node_cycle_split_iters=" +
                std::to_string(rewrite.stats.computeNodeCycleSplitIters) +
                " initial_compute_supernodes=" +
                std::to_string(rewrite.stats.initialComputeSupernodes) +
                " initial_compute_supernode_ops_total=" +
                std::to_string(rewrite.stats.initialComputeSupernodeOpsTotal) +
                " initial_compute_supernode_dag_edges=" +
                std::to_string(rewrite.stats.initialComputeSupernodeDagEdges) +
                " initial_boundary_values=" + std::to_string(rewrite.stats.initialBoundaryValues) +
                " initial_boundary_activation_edges=" +
                std::to_string(rewrite.stats.initialBoundaryActivationEdges) +
                " initial_compute_compute_value_pairs=" +
                std::to_string(rewrite.stats.initialComputeComputeValuePairs) +
                " initial_compute_commit_value_pairs=" +
                std::to_string(rewrite.stats.initialComputeCommitValuePairs) +
                " source_clones_in_compute_nodes=" +
                std::to_string(rewrite.stats.sourceClonesInComputeNodes) +
                " local_shared_compute_clones_in_compute_nodes=" +
                std::to_string(rewrite.stats.localSharedComputeClonesInComputeNodes) +
                " direct_source_inputs_to_commit_supernodes=" +
                std::to_string(rewrite.stats.directSourceInputsToCommitSupernodes) +
                " common_expr_compute_nodes=" + std::to_string(rewrite.stats.commonExprComputeNodes) +
                " compute_node_boundary_inputs_total=" +
                std::to_string(rewrite.stats.computeNodeBoundaryInputsTotal) +
                " boundary_no_def=" + std::to_string(rewrite.stats.computeNodeBoundaryInputNoDef) +
                " boundary_def_out_of_range=" +
                std::to_string(rewrite.stats.computeNodeBoundaryInputDefOutOfRange) +
                " boundary_declared=" + std::to_string(rewrite.stats.computeNodeBoundaryInputDeclared) +
                " declared_boundary_values=" +
                std::to_string(rewrite.stats.computeNodeBoundaryDeclaredValues) +
                " declared_boundary_edges=" +
                std::to_string(rewrite.stats.computeNodeBoundaryDeclaredEdges) +
                " declared_cut_fixed=" +
                std::to_string(rewrite.stats.computeNodeDeclaredCutViolationsFixed) +
                " declared_cut_fatal=" +
                std::to_string(rewrite.stats.computeNodeDeclaredCutViolationsFatal) +
                " boundary_source_spill=" +
                std::to_string(rewrite.stats.computeNodeBoundaryInputSourceSpill) +
                " boundary_unsupported=" +
                std::to_string(rewrite.stats.computeNodeBoundaryInputUnsupported) +
                " boundary_existing_owner=" +
                std::to_string(rewrite.stats.computeNodeBoundaryInputExistingOwner) +
                " boundary_existing_common_owner=" +
                std::to_string(rewrite.stats.computeNodeBoundaryInputExistingCommonOwner) +
                " boundary_shared=" + std::to_string(rewrite.stats.computeNodeBoundaryInputShared) +
                " boundary_capacity=" + std::to_string(rewrite.stats.computeNodeBoundaryInputCapacity) +
                " compute_node_boundary_values=" +
                std::to_string(rewrite.stats.computeNodeBoundaryValues) +
                " commit_input_root_values=" + std::to_string(rewrite.stats.commitInputRootValues) +
                " commit_sink_ops=" + std::to_string(rewrite.stats.commitSinkOps) +
                " commit_event_key_runs=" + std::to_string(rewrite.stats.commitEventKeyRuns) +
                " commit_event_keys=" + std::to_string(rewrite.stats.commitEventKeys) +
                " compute_supernodes=" + std::to_string(computeSupernodes) +
                " commit_supernodes=" + std::to_string(commitSupernodes) +
                " topo_edges=" + std::to_string(opData.topoEdges.size()) +
                " graph_ops=" + std::to_string(graph->operations().size()) +
                " graph_values=" + std::to_string(graph->values().size()));
        logInfo("activity-schedule compute-node existing common owner detail: by_kind_top=" +
                formatTopCounts(rewrite.stats.computeNodeBoundaryExistingCommonOwnerByKind, 10) +
                " by_width=" +
                formatTopCounts(rewrite.stats.computeNodeBoundaryExistingCommonOwnerByWidthBucket, 10) +
                " by_fanout=" +
                formatTopCounts(rewrite.stats.computeNodeBoundaryExistingCommonOwnerByFanoutBucket, 10));

        std::ostringstream summary;
        summary << "activity-schedule: path=" << options_.path
                << " graph=" << graph->symbol()
                << " supernodes=" << build.supernodeToOps.size()
                << " compute_supernodes=" << computeSupernodes
                << " commit_supernodes=" << commitSupernodes
                << " compute_nodes=" << rewrite.stats.computeNodes
                << " source_clones=" << rewrite.stats.sourceClonesInComputeNodes
                << " local_shared_compute_clones=" << rewrite.stats.localSharedComputeClonesInComputeNodes
                << " eligible_ops=" << opData.topoOps.size()
                << " state_read_sets=" << build.stateReadSupernodes.size()
                << " final_topo_policy=" << options_.finalTopoPolicy
                << " graph_changed=" << (graphChanged ? "true" : "false");
        logInfo(summary.str());

        result.changed = graphChanged;
        result.failed = false;
        return result;
    }

} // namespace wolvrix::lib::transform
