#include "transform/activity_schedule.hpp"

#include "core/toposort.hpp"
#include "activity_stage_trace.hpp"
#include "activity_shared_refinement.hpp"
#include "activity_shared_components.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <iomanip>
#include <limits>
#include <map>
#include <mutex>
#include <numeric>
#include <optional>
#include <queue>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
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
        std::optional<std::string> getAttrString(const wolvrix::lib::grh::Operation &op,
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
        std::optional<T> getAttrValue(const wolvrix::lib::grh::Operation &op, std::string_view key)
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

        using ValueCanonicalMap =
            std::unordered_map<wolvrix::lib::grh::ValueId, wolvrix::lib::grh::ValueId, wolvrix::lib::grh::ValueIdHash>;

        wolvrix::lib::grh::ValueId canonicalActivityValue(wolvrix::lib::grh::ValueId value,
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

        bool isSinkPartitionOp(const wolvrix::lib::grh::Operation &op)
        {
            if (!op.results().empty())
            {
                return false;
            }
            switch (op.kind())
            {
            case wolvrix::lib::grh::OperationKind::kRegisterWritePort:
            case wolvrix::lib::grh::OperationKind::kLatchWritePort:
            case wolvrix::lib::grh::OperationKind::kMemoryWritePort:
            case wolvrix::lib::grh::OperationKind::kMemoryFillPort:
            case wolvrix::lib::grh::OperationKind::kBehaviorStateGroup:
                return true;
            default:
                return false;
            }
        }

        std::string describeOp(const wolvrix::lib::grh::Graph &graph,
                               wolvrix::lib::grh::OperationId opId)
        {
            const wolvrix::lib::grh::Operation op = graph.getOperation(opId);
            if (!op.symbolText().empty())
            {
                return std::string(op.symbolText());
            }
            std::ostringstream oss;
            oss << wolvrix::lib::grh::toString(op.kind()) << "#" << opId.index;
            return oss.str();
        }

        std::string describeValue(const wolvrix::lib::grh::Graph &graph,
                                  wolvrix::lib::grh::ValueId value)
        {
            if (!value.valid())
            {
                return "<invalid>";
            }
            const wolvrix::lib::grh::Value valueInfo = graph.getValue(value);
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

        wolvrix::lib::grh::OperationId findUniqueInstance(const wolvrix::lib::grh::Graph &graph,
                                                          std::string_view instanceName)
        {
            wolvrix::lib::grh::OperationId found = wolvrix::lib::grh::OperationId::invalid();
            for (const auto opId : graph.operations())
            {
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

        bool isHierLikeOpKind(wolvrix::lib::grh::OperationKind kind) noexcept
        {
            switch (kind)
            {
            case wolvrix::lib::grh::OperationKind::kInstance:
            case wolvrix::lib::grh::OperationKind::kBlackbox:
            case wolvrix::lib::grh::OperationKind::kXMRRead:
            case wolvrix::lib::grh::OperationKind::kXMRWrite:
                return true;
            default:
                return false;
            }
        }

        bool isStorageDeclOpKind(wolvrix::lib::grh::OperationKind kind) noexcept
        {
            switch (kind)
            {
            case wolvrix::lib::grh::OperationKind::kRegister:
            case wolvrix::lib::grh::OperationKind::kMemory:
            case wolvrix::lib::grh::OperationKind::kLatch:
            case wolvrix::lib::grh::OperationKind::kDpicImport:
                return true;
            default:
                return false;
            }
        }

        bool isPartitionableOpKind(wolvrix::lib::grh::OperationKind kind) noexcept
        {
            return !isStorageDeclOpKind(kind) && !isHierLikeOpKind(kind);
        }

        std::optional<std::string_view> getAttrStringView(const wolvrix::lib::grh::Graph &graph,
                                                          wolvrix::lib::grh::OperationId opId,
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

        template <typename T>
        const T *getAttrPtr(const wolvrix::lib::grh::Graph &graph,
                            wolvrix::lib::grh::OperationId opId,
                            std::string_view key)
        {
            const auto *attr = graph.opAttr(opId, key);
            return attr ? std::get_if<T>(attr) : nullptr;
        }

        std::optional<std::string_view> stateSymbolForReadOpFast(const wolvrix::lib::grh::Graph &graph,
                                                                 wolvrix::lib::grh::OperationId opId)
        {
            switch (graph.opKind(opId))
            {
            case wolvrix::lib::grh::OperationKind::kRegisterReadPort:
                return getAttrStringView(graph, opId, "regSymbol");
            case wolvrix::lib::grh::OperationKind::kLatchReadPort:
                return getAttrStringView(graph, opId, "latchSymbol");
            case wolvrix::lib::grh::OperationKind::kMemoryReadPort:
                return getAttrStringView(graph, opId, "memSymbol");
            default:
                return std::nullopt;
            }
        }

        std::optional<std::string> stateSymbolForReadOp(const wolvrix::lib::grh::Operation &op)
        {
            switch (op.kind())
            {
            case wolvrix::lib::grh::OperationKind::kRegisterReadPort:
                return getAttrString(op, "regSymbol");
            case wolvrix::lib::grh::OperationKind::kLatchReadPort:
                return getAttrString(op, "latchSymbol");
            case wolvrix::lib::grh::OperationKind::kMemoryReadPort:
                return getAttrString(op, "memSymbol");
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
            std::vector<wolvrix::lib::grh::OperationKind> valueSourceKind;
            std::vector<uint32_t> valueSourceSupernode;
            ActivityScheduleTopoOrder topoOrder;
            ActivityScheduleStateReadSupernodes stateReadSupernodes;
            ActivityScheduleSupernodeKinds supernodeKinds;
            ActivityScheduleComputeNodesBySupernode computeNodesBySupernode;
        };

        bool isRegToMemIntentSliceFast(const wolvrix::lib::grh::Graph &graph,
                                       wolvrix::lib::grh::OperationId opId)
        {
            using wolvrix::lib::grh::OperationKind;
            const auto kind = graph.opKind(opId);
            if (kind != OperationKind::kSliceArray && kind != OperationKind::kSliceDynamic)
            {
                return false;
            }
            const auto *group = getAttrPtr<std::string>(graph, opId, "regToMem.intent.group");
            if (!group || group->empty())
            {
                return false;
            }
            const auto *role = getAttrPtr<std::string>(graph, opId, "regToMem.intent.role");
            const auto *mode = getAttrPtr<std::string>(graph, opId, "regToMem.intent.mode");
            return role && *role == "slice" && mode && *mode == "array-index";
        }

        bool isRegToMemIntentSlice(const wolvrix::lib::grh::Operation &op);

        std::optional<wolvrix::lib::grh::ValueId>
        regToMemIntentSliceIndexValue(const wolvrix::lib::grh::Graph &graph,
                                      const wolvrix::lib::grh::Operation &op);

        std::vector<std::string>
        regToMemIntentSliceStorageReadSymbols(const wolvrix::lib::grh::Graph &graph,
                                              const wolvrix::lib::grh::Operation &op);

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
                                                                       const wolvrix::lib::grh::Graph &graph)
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
            stats.topoEdges = opData.topoEdgeCount;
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
            std::array<std::size_t, 128> edgesByKind{};
            std::array<std::size_t, 128> valuesByKind{};
            std::size_t unknownKindEdges = 0;
            std::size_t unknownKindValues = 0;
            for (std::size_t valueIndex = 0; valueIndex < build.valueFanout.size(); ++valueIndex)
            {
                const auto &fanout = build.valueFanout[valueIndex];
                if (fanout.empty())
                {
                    continue;
                }
                ++stats.boundaryValues;
                stats.boundaryActivationEdges += fanout.size();
                if (valueIndex + 1 < build.valueSourceKind.size())
                {
                    const auto srcKind = build.valueSourceKind[valueIndex + 1];
                    const auto kIdx = static_cast<std::size_t>(srcKind);
                    if (kIdx < edgesByKind.size())
                    {
                        edgesByKind[kIdx] += fanout.size();
                        valuesByKind[kIdx] += 1;
                    }
                    else
                    {
                        const std::string sourceKindName(wolvrix::lib::grh::toString(srcKind));
                        stats.activationEdgesBySourceKind[sourceKindName] += fanout.size();
                        stats.activationSourceValuesBySourceKind[sourceKindName] += 1;
                    }
                }
                else
                {
                    unknownKindEdges += fanout.size();
                    unknownKindValues += 1;
                }
                if (valueIndex + 1 < build.valueSourceKind.size())
                {
                    switch (build.valueSourceKind[valueIndex + 1])
                    {
                    case wolvrix::lib::grh::OperationKind::kRegisterReadPort:
                    case wolvrix::lib::grh::OperationKind::kLatchReadPort:
                        stats.stateReadActivationEdges += fanout.size();
                        break;
                    case wolvrix::lib::grh::OperationKind::kMemoryReadPort:
                        stats.memoryReadActivationEdges += fanout.size();
                        break;
                    case wolvrix::lib::grh::OperationKind::kConstant:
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
                    (build.valueSourceKind[valueIndex + 1] != wolvrix::lib::grh::OperationKind::kRegisterReadPort &&
                     build.valueSourceKind[valueIndex + 1] != wolvrix::lib::grh::OperationKind::kLatchReadPort &&
                     build.valueSourceKind[valueIndex + 1] != wolvrix::lib::grh::OperationKind::kMemoryReadPort &&
                     build.valueSourceKind[valueIndex + 1] != wolvrix::lib::grh::OperationKind::kConstant);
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
            for (std::size_t k = 0; k < edgesByKind.size(); ++k)
            {
                if (valuesByKind[k] != 0)
                {
                    const std::string name(
                        wolvrix::lib::grh::toString(static_cast<wolvrix::lib::grh::OperationKind>(k)));
                    stats.activationEdgesBySourceKind[name] += edgesByKind[k];
                    stats.activationSourceValuesBySourceKind[name] += valuesByKind[k];
                }
            }
            if (unknownKindValues != 0)
            {
                stats.activationEdgesBySourceKind["unknown"] += unknownKindEdges;
                stats.activationSourceValuesBySourceKind["unknown"] += unknownKindValues;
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
            std::vector<wolvrix::lib::grh::OperationId> topoOps;
            std::size_t topoEdgeCount = 0;
            std::vector<uint32_t> topoPosByOpIndex;
            std::size_t maxOpIndex = 0;
        };

        bool topoLessOp(const ActivityOpData &opData,
                        wolvrix::lib::grh::OperationId lhs,
                        wolvrix::lib::grh::OperationId rhs);

        struct SinkPartition
        {
            std::vector<std::vector<uint32_t>> clusters;
            ActivityScheduleCommitLocalityGroupByOp localityGroupByOp;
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

            struct PostDpSwapProbe
            {
                bool evaluated = false;
                std::size_t capacityBlockedSeeds = 0;
                std::size_t enumeratedRhs = 0;
                std::size_t rejectedLocked = 0;
                std::size_t rejectedEqualLoad = 0;
                std::size_t rejectedTopo = 0;
                std::size_t rejectedDagSupport = 0;
                std::size_t rejectedDagEdgeCount = 0;
                std::size_t rejectedDagSupportKey = 0;
                std::size_t rejectedNonpositiveBae = 0;
                std::size_t rejectedScanLimit = 0;
                std::size_t rawEligible = 0;
                std::size_t eligibleBaeGain = 0;
                std::map<std::size_t, std::size_t> eligibleByClusterOps;
                std::size_t selected = 0;
                std::size_t selectedMovedClusters = 0;
                std::size_t selectedMovedOps = 0;
                std::size_t rejectedConflict = 0;
                std::size_t rejectedBudget = 0;
                std::size_t projectedBaeGain = 0;
                std::size_t actualBaeGain = 0;
                std::size_t computeBaeCandidate = 0;
                std::size_t boundaryValuesBefore = 0;
                std::size_t boundaryValuesCandidate = 0;
                std::size_t dagEdgesCandidate = 0;
                bool segmentCountValid = false;
                bool segmentOpsValid = false;
                bool segmentShapeValid = false;
                bool dagSupportValid = false;
                bool topoValid = false;
                bool projectedActualValid = false;
                bool valid = false;
            };

            std::uint64_t initClustersMs = 0;
            std::uint64_t topoBeforeCoarsenMs = 0;
            std::uint64_t coarsenMs = 0;
            std::uint64_t topoAfterCoarsenMs = 0;
            std::uint64_t buildClusterViewMs = 0;
            std::uint64_t dpSegmentMs = 0;
            std::uint64_t kahnLevelPackMs = 0;
            std::uint64_t postDpRefineMs = 0;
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
            std::size_t kahnLevelPackLevels = 0;
            std::size_t kahnLevelPackLockedClusters = 0;
            std::size_t kahnLevelPackSharedValues = 0;
            std::size_t kahnLevelPackAffinityPairs = 0;
            std::size_t kahnLevelPackCandidates = 0;
            std::size_t kahnLevelPackSwaps = 0;
            std::size_t kahnLevelPackMovedClusters = 0;
            std::size_t kahnLevelPackMovedOps = 0;
            std::size_t kahnLevelPackRejectedBudget = 0;
            std::size_t kahnLevelPackRejectedLocked = 0;
            std::size_t kahnLevelPackRejectedTopo = 0;
            std::size_t kahnLevelPackRejectedSegmentCount = 0;
            std::size_t kahnLevelPackRejectedSegmentShape = 0;
            std::size_t kahnLevelPackRejectedPolicy = 0;
            std::size_t kahnLevelPackBaselineSegments = 0;
            std::size_t kahnLevelPackCandidateSegments = 0;
            std::size_t kahnLevelPackBeforeComputeBae = 0;
            std::size_t kahnLevelPackCandidateComputeBae = 0;
            std::size_t kahnLevelPackAfterComputeBae = 0;
            std::size_t kahnLevelPackBeforeDagEdges = 0;
            std::size_t kahnLevelPackCandidateDagEdges = 0;
            std::size_t kahnLevelPackAfterDagEdges = 0;
            bool kahnLevelPackEvaluated = false;
            bool kahnLevelPackCandidateBuilt = false;
            bool kahnLevelPackAdopted = false;
            bool kahnLevelPackSkippedOversize = false;
            bool kahnLevelPackSkippedSplitSensitive = false;
            bool kahnLevelPackFinalTopoValid = false;
            std::size_t postDpRefineRounds = 0;
            std::size_t postDpRefineCandidates = 0;
            std::size_t postDpRefineMoves = 0;
            std::size_t postDpRefineSwaps = 0;
            std::size_t postDpRefineMovedOps = 0;
            std::size_t postDpRefineRejectedCapacity = 0;
            std::size_t postDpRefineRejectedTopo = 0;
            std::size_t postDpRefineRejectedPolicy = 0;
            std::size_t postDpRefineLockedClusters = 0;
            std::size_t postDpRefineBeforeComputeBae = 0;
            std::size_t postDpRefineAfterComputeBae = 0;
            std::size_t postDpRefineBeforeDagEdges = 0;
            std::size_t postDpRefineAfterDagEdges = 0;
            bool postDpRefineEvaluated = false;
            PostDpSwapProbe postDpSwapProbe;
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

        ActivityOpData buildActivityOpData(const wolvrix::lib::grh::Graph &graph,
                                           std::string &error)
        {
            ActivityOpData data;

            for (const auto opId : graph.operations())
            {
                data.maxOpIndex = std::max<std::size_t>(data.maxOpIndex, opId.index);
            }

            std::vector<wolvrix::lib::grh::OperationId> eligibleOps;
            eligibleOps.reserve(graph.operations().size());
            for (const auto opId : graph.operations())
            {
                if (isPartitionableOpKind(graph.opKind(opId)))
                {
                    eligibleOps.push_back(opId);
                }
            }

            data.topoPosByOpIndex.assign(data.maxOpIndex + 1, kInvalidActivitySupernodeId);
            if (eligibleOps.empty())
            {
                return data;
            }

            const std::size_t nodeCount = eligibleOps.size();
            std::vector<uint32_t> opIndexToDense(data.maxOpIndex + 1, kInvalidActivitySupernodeId);
            for (std::size_t i = 0; i < nodeCount; ++i)
            {
                opIndexToDense[eligibleOps[i].index] = static_cast<uint32_t>(i);
            }

            // 2-pass dense CSR Kahn toposort (strictly ascending colIndices per row,
            // bit-exact with TopoDag<OperationId>::toposort()).
            std::vector<uint64_t> rowOffsets(nodeCount + 1, 0);
            std::vector<uint32_t> indegree(nodeCount, 0);
            std::vector<uint32_t> predStamp(nodeCount, 0);
            uint64_t uniqueEdgeCount = 0;
            uint32_t stamp = 0;

            for (std::size_t to = 0; to < nodeCount; ++to)
            {
                if (++stamp == 0)
                {
                    std::fill(predStamp.begin(), predStamp.end(), 0);
                    stamp = 1;
                }
                const auto opId = eligibleOps[to];
                for (const auto operand : graph.opOperands(opId))
                {
                    const auto defOp = graph.valueDef(operand);
                    if (!defOp.valid() || defOp.index >= opIndexToDense.size())
                    {
                        continue;
                    }
                    const uint32_t from = opIndexToDense[defOp.index];
                    if (from == kInvalidActivitySupernodeId || predStamp[from] == stamp)
                    {
                        continue;
                    }
                    predStamp[from] = stamp;
                    ++rowOffsets[static_cast<std::size_t>(from) + 1];
                    ++indegree[to];
                    ++uniqueEdgeCount;
                }
            }

            for (std::size_t i = 1; i <= nodeCount; ++i)
            {
                rowOffsets[i] += rowOffsets[i - 1];
            }

            std::vector<uint64_t> writeOffsets = rowOffsets;
            std::vector<uint32_t> colIndices(static_cast<std::size_t>(uniqueEdgeCount), 0);
            for (std::size_t to = 0; to < nodeCount; ++to)
            {
                if (++stamp == 0)
                {
                    std::fill(predStamp.begin(), predStamp.end(), 0);
                    stamp = 1;
                }
                const auto opId = eligibleOps[to];
                for (const auto operand : graph.opOperands(opId))
                {
                    const auto defOp = graph.valueDef(operand);
                    if (!defOp.valid() || defOp.index >= opIndexToDense.size())
                    {
                        continue;
                    }
                    const uint32_t from = opIndexToDense[defOp.index];
                    if (from == kInvalidActivitySupernodeId || predStamp[from] == stamp)
                    {
                        continue;
                    }
                    predStamp[from] = stamp;
                    colIndices[writeOffsets[from]++] = static_cast<uint32_t>(to);
                }
            }

            std::vector<uint32_t> frontier;
            frontier.reserve(nodeCount);
            for (uint32_t id = 0; id < nodeCount; ++id)
            {
                if (indegree[id] == 0)
                {
                    frontier.push_back(id);
                }
            }

            std::vector<uint32_t> nextFrontier;
            nextFrontier.reserve(nodeCount);
            data.topoOps.reserve(nodeCount);

            while (!frontier.empty())
            {
                nextFrontier.clear();
                for (const uint32_t denseId : frontier)
                {
                    data.topoOps.push_back(eligibleOps[denseId]);
                }
                for (const uint32_t denseId : frontier)
                {
                    const uint64_t begin = rowOffsets[denseId];
                    const uint64_t end = rowOffsets[static_cast<std::size_t>(denseId) + 1];
                    for (uint64_t edgeIdx = begin; edgeIdx < end; ++edgeIdx)
                    {
                        const uint32_t target = colIndices[edgeIdx];
                        if (--indegree[target] == 0)
                        {
                            nextFrontier.push_back(target);
                        }
                    }
                }
                frontier.swap(nextFrontier);
            }

            if (data.topoOps.size() != nodeCount)
            {
                error = "activity-schedule topo failed: graph contains a cycle";
                data.topoOps.clear();
                return data;
            }

            for (std::size_t pos = 0; pos < data.topoOps.size(); ++pos)
            {
                data.topoPosByOpIndex[data.topoOps[pos].index] = static_cast<uint32_t>(pos);
            }
            data.topoEdgeCount = static_cast<std::size_t>(uniqueEdgeCount);

            return data;
        }

        std::string normalizedSinkEventKeyFast(const wolvrix::lib::grh::Graph &graph,
                                               wolvrix::lib::grh::OperationId opId,
                                               const ValueCanonicalMap *canonicalValues)
        {
            const auto *edges = getAttrPtr<std::vector<std::string>>(graph, opId, "eventEdge");
            if (!edges || edges->empty())
            {
                return "none";
            }

            const auto operands = graph.opOperands(opId);
            std::size_t eventStart = operands.size();
            switch (graph.opKind(opId))
            {
            case wolvrix::lib::grh::OperationKind::kRegisterWritePort:
            case wolvrix::lib::grh::OperationKind::kLatchWritePort:
                eventStart = 3;
                break;
            case wolvrix::lib::grh::OperationKind::kMemoryWritePort:
                eventStart = 4;
                break;
            case wolvrix::lib::grh::OperationKind::kBehaviorStateGroup:
            case wolvrix::lib::grh::OperationKind::kSystemTask:
            case wolvrix::lib::grh::OperationKind::kDpicCall:
                eventStart = operands.size() >= edges->size() ? operands.size() - edges->size() : operands.size();
                break;
            default:
                return "opaque";
            }

            const std::size_t safeStart = std::min(eventStart, operands.size());
            const std::size_t eventCount = std::min(edges->size(), operands.size() - safeStart);
            if (eventCount == 0)
            {
                return "none";
            }

            if (eventCount == 1)
            {
                const std::string_view edge = (*edges)[0].empty() ? std::string_view("any") : std::string_view((*edges)[0]);
                const auto canonicalValue = canonicalActivityValue(operands[safeStart], canonicalValues);
                std::string key;
                key.reserve(4 + edge.size() + 12);
                key.append("ev|");
                key.append(edge);
                key.push_back(':');
                key.append(std::to_string(canonicalValue.index));
                return key;
            }

            std::vector<std::string> parts;
            parts.reserve(eventCount);
            for (std::size_t i = 0; i < eventCount; ++i)
            {
                const std::string_view edge = (*edges)[i].empty() ? std::string_view("any") : std::string_view((*edges)[i]);
                const auto canonicalValue = canonicalActivityValue(operands[safeStart + i], canonicalValues);
                std::string part;
                part.reserve(edge.size() + 12);
                part.append(edge);
                part.push_back(':');
                part.append(std::to_string(canonicalValue.index));
                parts.push_back(std::move(part));
            }
            std::sort(parts.begin(), parts.end());
            parts.erase(std::unique(parts.begin(), parts.end()), parts.end());

            std::string key = "ev";
            for (const auto &part : parts)
            {
                key.push_back('|');
                key.append(part);
            }
            return key;
        }

        std::string normalizedSinkEventKey(const wolvrix::lib::grh::Graph &graph,
                                           const wolvrix::lib::grh::Operation &op,
                                           const ValueCanonicalMap *canonicalValues)
        {
            return normalizedSinkEventKeyFast(graph, op.id(), canonicalValues);
        }

        struct MemoryWritePriority
        {
            std::string group;
            int64_t priority = 0;
        };

        std::optional<MemoryWritePriority> memoryWritePriority(
            const wolvrix::lib::grh::Operation &op)
        {
            const auto group = getAttrString(op, wolvrix::lib::grh::kMemoryWritePriorityGroupAttr);
            const auto priority = getAttrValue<int64_t>(op, wolvrix::lib::grh::kMemoryWritePriorityAttr);
            if (!group || !priority)
            {
                return std::nullopt;
            }
            return MemoryWritePriority{.group = *group, .priority = *priority};
        }

        struct MemoryWritePriorityView
        {
            std::string_view group;
            int64_t priority = 0;
        };

        std::optional<MemoryWritePriorityView> memoryWritePriorityFast(
            const wolvrix::lib::grh::Graph &graph, wolvrix::lib::grh::OperationId opId)
        {
            const auto *group = getAttrPtr<std::string>(graph, opId, wolvrix::lib::grh::kMemoryWritePriorityGroupAttr);
            if (!group)
            {
                return std::nullopt;
            }
            const auto *priority = getAttrPtr<int64_t>(graph, opId, wolvrix::lib::grh::kMemoryWritePriorityAttr);
            if (!priority)
            {
                return std::nullopt;
            }
            return MemoryWritePriorityView{.group = *group, .priority = *priority};
        }

        bool validateMemoryWritePriorityGroups(const wolvrix::lib::grh::Graph &graph,
                                               std::string &error)
        {
            struct GroupInfo
            {
                std::string memSymbol;
                std::string eventKey;
                std::set<int64_t> priorities;
            };
            std::unordered_map<std::string, GroupInfo> groups;
            for (const auto opId : graph.operations())
            {
                const auto *groupAttr = graph.opAttr(opId, wolvrix::lib::grh::kMemoryWritePriorityGroupAttr);
                const auto *priorityAttr = graph.opAttr(opId, wolvrix::lib::grh::kMemoryWritePriorityAttr);
                if (!groupAttr && !priorityAttr)
                {
                    continue;
                }
                const auto *group = groupAttr ? std::get_if<std::string>(groupAttr) : nullptr;
                const auto *priority = priorityAttr ? std::get_if<int64_t>(priorityAttr) : nullptr;
                if (!group && !priority)
                {
                    continue;
                }
                if (graph.opKind(opId) != wolvrix::lib::grh::OperationKind::kMemoryWritePort ||
                    !group || group->empty() || !priority || *priority < 0)
                {
                    error = "activity-schedule invalid ordered memory write attrs: " + describeOp(graph, opId);
                    return false;
                }
                const auto *memSymbol = getAttrPtr<std::string>(graph, opId, "memSymbol");
                if (!memSymbol || memSymbol->empty())
                {
                    error = "activity-schedule ordered memory write missing memSymbol: " + describeOp(graph, opId);
                    return false;
                }
                const std::string eventKey = normalizedSinkEventKeyFast(graph, opId, nullptr);
                auto [it, inserted] = groups.try_emplace(*group);
                if (inserted)
                {
                    it->second.memSymbol = *memSymbol;
                    it->second.eventKey = eventKey;
                }
                else if (it->second.memSymbol != *memSymbol || it->second.eventKey != eventKey)
                {
                    error = "activity-schedule ordered memory write group crosses memory or event: " + *group;
                    return false;
                }
                if (!it->second.priorities.insert(*priority).second)
                {
                    error = "activity-schedule duplicate ordered memory write priority: " + *group;
                    return false;
                }
            }
            for (const auto &[group, info] : groups)
            {
                int64_t expected = 0;
                for (const int64_t priority : info.priorities)
                {
                    if (priority != expected++)
                    {
                        error = "activity-schedule non-contiguous ordered memory write priorities: " + group;
                        return false;
                    }
                }
            }
            return true;
        }

        void orderMemoryWritePriorityGroups(const wolvrix::lib::grh::Graph &graph,
                                            const ActivityOpData &opData,
                                            std::vector<uint32_t> &positions)
        {
            struct Entry
            {
                std::size_t slot = 0;
                uint32_t topoPosition = 0;
                int64_t priority = 0;
            };
            std::unordered_map<std::string_view, std::vector<Entry>> entriesByGroup;
            for (std::size_t slot = 0; slot < positions.size(); ++slot)
            {
                const uint32_t topoPosition = positions[slot];
                const auto ordered = memoryWritePriorityFast(graph, opData.topoOps[topoPosition]);
                if (!ordered)
                {
                    continue;
                }
                entriesByGroup[ordered->group].push_back(Entry{
                    .slot = slot,
                    .topoPosition = topoPosition,
                    .priority = ordered->priority,
                });
            }
            for (auto &[group, entries] : entriesByGroup)
            {
                (void)group;
                std::vector<std::size_t> slots;
                slots.reserve(entries.size());
                for (const Entry &entry : entries)
                {
                    slots.push_back(entry.slot);
                }
                std::sort(entries.begin(), entries.end(), [](const Entry &lhs, const Entry &rhs) {
                    if (lhs.priority != rhs.priority)
                    {
                        return lhs.priority > rhs.priority;
                    }
                    return lhs.topoPosition < rhs.topoPosition;
                });
                for (std::size_t index = 0; index < entries.size(); ++index)
                {
                    positions[slots[index]] = entries[index].topoPosition;
                }
            }
        }

        std::vector<std::vector<uint32_t>> buildAtomicSinkUnits(
            const wolvrix::lib::grh::Graph &graph,
            const ActivityOpData &opData,
            const std::vector<uint32_t> &positions)
        {
            std::unordered_map<std::string_view, std::vector<uint32_t>> orderedGroups;
            for (const uint32_t topoPosition : positions)
            {
                if (const auto ordered = memoryWritePriorityFast(graph, opData.topoOps[topoPosition]))
                {
                    orderedGroups[ordered->group].push_back(topoPosition);
                }
            }
            for (auto &[group, groupPositions] : orderedGroups)
            {
                (void)group;
                orderMemoryWritePriorityGroups(graph, opData, groupPositions);
            }

            std::vector<std::vector<uint32_t>> units;
            units.reserve(positions.size());
            std::unordered_set<std::string_view> emittedGroups;
            for (const uint32_t topoPosition : positions)
            {
                const auto ordered = memoryWritePriorityFast(graph, opData.topoOps[topoPosition]);
                if (!ordered)
                {
                    units.push_back(std::vector<uint32_t>{topoPosition});
                    continue;
                }
                if (!emittedGroups.insert(ordered->group).second)
                {
                    continue;
                }
                units.push_back(orderedGroups.at(ordered->group));
            }
            return units;
        }

        std::optional<wolvrix::lib::grh::ValueId> sinkUpdateCondValueFast(
            const wolvrix::lib::grh::Graph &graph, wolvrix::lib::grh::OperationId opId)
        {
            switch (graph.opKind(opId))
            {
            case wolvrix::lib::grh::OperationKind::kRegisterWritePort:
            case wolvrix::lib::grh::OperationKind::kLatchWritePort:
            case wolvrix::lib::grh::OperationKind::kMemoryWritePort:
            case wolvrix::lib::grh::OperationKind::kBehaviorStateGroup:
                break;
            default:
                return std::nullopt;
            }

            const auto operands = graph.opOperands(opId);
            if (operands.empty())
            {
                return std::nullopt;
            }
            return operands[0];
        }

        std::string normalizedSinkEventGuardKeyWithEvent(const wolvrix::lib::grh::Graph &graph,
                                                         wolvrix::lib::grh::OperationId opId,
                                                         std::string_view eventKey,
                                                         const ValueCanonicalMap *canonicalValues)
        {
            std::string key;
            key.reserve(eventKey.size() + 32);
            key.append(eventKey);
            if (const auto ordered = memoryWritePriorityFast(graph, opId))
            {
                key.append("|ordered:");
                key.append(std::to_string(ordered->group.size()));
                key.push_back(':');
                key.append(ordered->group);
                return key;
            }
            const auto updateCond = sinkUpdateCondValueFast(graph, opId);
            if (!updateCond)
            {
                key.append("|guard:opaque:");
                key.append(std::to_string(static_cast<int>(graph.opKind(opId))));
                const std::string_view symText = graph.symbolText(graph.operationSymbol(opId));
                if (!symText.empty())
                {
                    key.push_back(':');
                    key.append(symText);
                }
                key.push_back(':');
                key.append(std::to_string(opId.index));
                return key;
            }

            const auto canonicalCond = canonicalActivityValue(*updateCond, canonicalValues);
            key.append("|guard:");
            key.append(std::to_string(canonicalCond.index));
            return key;
        }

        SinkPartition buildEventClusteredSinkPartition(const wolvrix::lib::grh::Graph &graph,
                                                       const ActivityOpData &opData,
                                                       const std::vector<uint32_t> &topoPositions,
                                                       std::size_t maxSize,
                                                       const ValueCanonicalMap *canonicalValues,
                                                       bool groupByGuard)
        {
            SinkPartition partition;
            partition.localityGroupByOp.assign(opData.maxOpIndex,
                                               kInvalidActivitySupernodeId);
            if (topoPositions.empty())
            {
                return partition;
            }

            uint32_t nextLocalityGroup = 0;
            const auto assignLocalityGroup = [&](const std::vector<uint32_t> &cluster)
            {
                const uint32_t group = nextLocalityGroup++;
                for (const uint32_t topoPos : cluster)
                {
                    if (topoPos >= opData.topoOps.size())
                    {
                        continue;
                    }
                    const auto opId = opData.topoOps[topoPos];
                    if (opId.index == 0 || opId.index > partition.localityGroupByOp.size())
                    {
                        continue;
                    }
                    partition.localityGroupByOp[opId.index - 1] = group;
                }
            };

            const std::size_t chunkSize = maxSize == 0 ? topoPositions.size() : maxSize;

            if (groupByGuard)
            {
                constexpr std::size_t kMaxGuardEventMergeOps = 4096;
                const std::size_t baselineMergeLimit =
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
                    const std::string eventKey = normalizedSinkEventKeyFast(graph, opId, canonicalValues);
                    const std::string guardKey = normalizedSinkEventGuardKeyWithEvent(graph, opId, eventKey, canonicalValues);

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
                    std::vector<std::vector<uint32_t>> baselineClusters;
                    std::vector<uint32_t> positions;
                    auto flushPositions = [&]()
                    {
                        if (positions.empty())
                        {
                            return;
                        }
                        baselineClusters.push_back(std::move(positions));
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
                        orderMemoryWritePriorityGroups(graph, opData, guardPositions);
                        if (guardPositions.size() > baselineMergeLimit)
                        {
                            flushPositions();
                            baselineClusters.emplace_back(guardPositions.begin(), guardPositions.end());
                            continue;
                        }
                        if (!positions.empty() &&
                            positions.size() + guardPositions.size() > baselineMergeLimit)
                        {
                            flushPositions();
                        }
                        positions.insert(positions.end(), guardPositions.begin(), guardPositions.end());
                    }
                    flushPositions();

                    for (const auto &cluster : baselineClusters)
                    {
                        assignLocalityGroup(cluster);
                    }

                    if (maxSize == 0 || maxSize <= kMaxGuardEventMergeOps)
                    {
                        for (auto &cluster : baselineClusters)
                        {
                            partition.clusters.push_back(std::move(cluster));
                        }
                        continue;
                    }

                    std::vector<uint32_t> mergedPositions;
                    auto flushMergedPositions = [&]()
                    {
                        if (mergedPositions.empty())
                        {
                            return;
                        }
                        partition.clusters.push_back(std::move(mergedPositions));
                        mergedPositions = {};
                    };
                    for (auto &cluster : baselineClusters)
                    {
                        if (cluster.size() > maxSize)
                        {
                            flushMergedPositions();
                            partition.clusters.push_back(std::move(cluster));
                            continue;
                        }
                        if (!mergedPositions.empty() &&
                            mergedPositions.size() + cluster.size() > maxSize)
                        {
                            flushMergedPositions();
                        }
                        mergedPositions.insert(mergedPositions.end(), cluster.begin(), cluster.end());
                    }
                    flushMergedPositions();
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
                std::vector<uint32_t> cluster;
                auto flushCluster = [&]()
                {
                    if (cluster.empty())
                    {
                        return;
                    }
                    assignLocalityGroup(cluster);
                    partition.clusters.push_back(std::move(cluster));
                    cluster = {};
                };
                for (auto &unit : buildAtomicSinkUnits(graph, opData, it->second))
                {
                    if (unit.size() > chunkSize)
                    {
                        flushCluster();
                        assignLocalityGroup(unit);
                        partition.clusters.push_back(std::move(unit));
                        continue;
                    }
                    if (!cluster.empty() && cluster.size() + unit.size() > chunkSize)
                    {
                        flushCluster();
                    }
                    cluster.insert(cluster.end(), unit.begin(), unit.end());
                }
                flushCluster();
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
            std::vector<wolvrix::lib::grh::OperationId> ops;
            std::vector<wolvrix::lib::grh::ValueId> boundaryInputs;
            bool commonExpr = false;
            bool indivisible = false;
            std::string intentGroup;
        };

        struct CommitNode
        {
            std::vector<wolvrix::lib::grh::OperationId> ops;
            std::vector<wolvrix::lib::grh::ValueId> inputValues;
        };

        struct ComputeRewriteBuild
        {
            std::vector<ComputeNode> computeNodes;
            std::vector<CommitNode> commitNodes;
            ActivityScheduleCommitLocalityGroupByOp commitLocalityGroupByOp;
            std::vector<std::vector<uint32_t>> computeDag;
            std::vector<uint32_t> computeTopoOrder;
            std::vector<uint32_t> computeNodeOfOp;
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
                                         const wolvrix::lib::grh::Graph &graph,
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
                if (rewrite.computeNodes[computeNodeId].indivisible)
                {
                    oss << ":indivisible";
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
                                    const wolvrix::lib::grh::Graph &graph,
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

        std::string describeFinalScheduleCycle(const wolvrix::lib::grh::Graph &graph,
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

        ActivityOpClass classifyActivityOp(wolvrix::lib::grh::OperationKind kind) noexcept
        {
            switch (kind)
            {
            case wolvrix::lib::grh::OperationKind::kConstant:
            case wolvrix::lib::grh::OperationKind::kRegisterReadPort:
            case wolvrix::lib::grh::OperationKind::kLatchReadPort:
            case wolvrix::lib::grh::OperationKind::kMemoryReadPort:
                return ActivityOpClass::Source;
            case wolvrix::lib::grh::OperationKind::kRegisterWritePort:
            case wolvrix::lib::grh::OperationKind::kLatchWritePort:
            case wolvrix::lib::grh::OperationKind::kMemoryWritePort:
            case wolvrix::lib::grh::OperationKind::kMemoryFillPort:
            case wolvrix::lib::grh::OperationKind::kBehaviorStateGroup:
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

        std::vector<ActivityOpClass> buildOpClasses(const wolvrix::lib::grh::Graph &graph,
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

        bool vectorContainsValue(const std::vector<wolvrix::lib::grh::ValueId> &values,
                                 wolvrix::lib::grh::ValueId value)
        {
            return std::find(values.begin(), values.end(), value) != values.end();
        }

        std::vector<wolvrix::lib::grh::OperationId>
        uniqueOpsPreservingOrder(const std::vector<wolvrix::lib::grh::OperationId> &ops)
        {
            std::vector<wolvrix::lib::grh::OperationId> out;
            out.reserve(ops.size());
            std::unordered_set<wolvrix::lib::grh::OperationId,
                               wolvrix::lib::grh::OperationIdHash>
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

        bool isDeclaredValue(const wolvrix::lib::grh::Graph &graph,
                             wolvrix::lib::grh::ValueId value) noexcept
        {
            if (!value.valid())
            {
                return false;
            }
            const auto symbol = graph.valueSymbol(value);
            return symbol.valid() && graph.isDeclaredSymbol(symbol);
        }

        bool isDeclaredCutValue(const wolvrix::lib::grh::Graph &graph,
                                const ValueCanonicalMap &canonicalValues,
                                wolvrix::lib::grh::ValueId value) noexcept
        {
            if (isDeclaredValue(graph, value))
            {
                return true;
            }
            const auto canonical = canonicalActivityValue(value, &canonicalValues);
            return canonical != value && isDeclaredValue(graph, canonical);
        }

        wolvrix::lib::grh::OperationId cloneSingleResultSourceOp(wolvrix::lib::grh::Graph &graph,
                                                                 wolvrix::lib::grh::OperationId sourceOpId,
                                                                 wolvrix::lib::grh::ValueId sourceValue,
                                                                 wolvrix::lib::grh::ValueId &cloneValue,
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
                cloneValue = graph.createValue(graph.makeInternalValSym(),
                                               sourceInfo.width(),
                                               sourceInfo.isSigned(),
                                               sourceInfo.type());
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
                return wolvrix::lib::grh::OperationId::invalid();
            }
        }

        bool cloneSourceUsesForCompute(wolvrix::lib::grh::Graph &graph,
                                       std::vector<ActivityOpClass> &opClasses,
                                       ComputeNodeRewriteStats &stats,
                                       ValueCanonicalMap &canonicalValues,
                                       bool &graphChanged,
                                       std::string &error)
        {
            using wolvrix::lib::grh::OperationId;
            using wolvrix::lib::grh::OperationIdHash;
            using wolvrix::lib::grh::ValueId;
            using wolvrix::lib::grh::ValueUser;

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

            std::vector<OperationId> sourceOrder(originalSourceOps.begin(), originalSourceOps.end());
            stage_trace::sourceOrder(graph, sourceOrder);
            stage_trace::order(sourceOrder, "source-original-iteration");
            auto cloneTrace = stage_trace::open("source-clones.bin");
            for (const auto sourceOp : sourceOrder)
            {
                const auto results = graph.opResults(sourceOp);
                if (results.size() != 1)
                {
                    continue;
                }
                const ValueId sourceValue = results.front();
                for (const auto &user : graph.valueUsers(sourceValue))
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

            canonicalValues.reserve(canonicalValues.size() + rewrites.size());
            if (!rewrites.empty())
            {
                opClasses.reserve(opClasses.size() + rewrites.size() + 1);
            }

            // Cache source metadata across contiguous clones of the same sourceOp.
            OperationId cachedSourceOp = OperationId::invalid();
            wolvrix::lib::grh::OperationKind cachedKind = wolvrix::lib::grh::OperationKind::kConstant;
            std::optional<wolvrix::lib::grh::SrcLoc> cachedOpSrcLoc;
            std::vector<wolvrix::lib::grh::AttrKV> cachedAttrs;
            std::vector<ValueId> cachedOperands;
            int32_t cachedWidth = 1;
            bool cachedSigned = false;
            wolvrix::lib::grh::ValueType cachedType = wolvrix::lib::grh::ValueType::Logic;
            std::optional<wolvrix::lib::grh::SrcLoc> cachedValSrcLoc;

            for (const auto &rewrite : rewrites)
            {
                if (rewrite.sourceOp != cachedSourceOp)
                {
                    cachedSourceOp = rewrite.sourceOp;
                    cachedKind = graph.opKind(cachedSourceOp);
                    cachedOpSrcLoc = graph.opSrcLoc(cachedSourceOp);
                    const auto attrsSpan = graph.opAttrs(cachedSourceOp);
                    cachedAttrs.assign(attrsSpan.begin(), attrsSpan.end());
                    const auto opsSpan = graph.opOperands(cachedSourceOp);
                    cachedOperands.assign(opsSpan.begin(), opsSpan.end());
                    cachedWidth = graph.valueWidth(rewrite.sourceValue);
                    cachedSigned = graph.valueSigned(rewrite.sourceValue);
                    cachedType = graph.valueType(rewrite.sourceValue);
                    cachedValSrcLoc = graph.valueSrcLoc(rewrite.sourceValue);
                }
                ValueId cloneValue;
                OperationId cloneOp = OperationId::invalid();
                try
                {
                    cloneOp = graph.createOperation(cachedKind, graph.makeInternalOpSym());
                    if (cachedOpSrcLoc)
                    {
                        graph.setOpSrcLoc(cloneOp, *cachedOpSrcLoc);
                    }
                    for (const auto &attr : cachedAttrs)
                    {
                        graph.setAttr(cloneOp, attr.key, attr.value);
                    }
                    for (const auto operand : cachedOperands)
                    {
                        graph.addOperand(cloneOp, operand);
                    }
                    cloneValue = graph.createValue(graph.makeInternalValSym(),
                                                   cachedWidth,
                                                   cachedSigned,
                                                   cachedType);
                    if (cachedValSrcLoc)
                    {
                        graph.setValueSrcLoc(cloneValue, *cachedValSrcLoc);
                    }
                    graph.addResult(cloneOp, cloneValue);
                }
                catch (const std::exception &ex)
                {
                    error = "activity-schedule source clone failed source=" +
                            describeOp(graph, rewrite.sourceOp) + ": " + ex.what();
                    return false;
                }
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
                if (cloneTrace.is_open()) {
                    for (uint32_t value : {rewrite.sourceOp.index, rewrite.sourceValue.index,
                                          rewrite.userOp.index, rewrite.operandIndex,
                                          cloneOp.index, cloneValue.index}) stage_trace::word(cloneTrace, value);
                }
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

        bool isLocalSharedComputeOpKind(wolvrix::lib::grh::OperationKind kind) noexcept
        {
            switch (kind)
            {
            case wolvrix::lib::grh::OperationKind::kConstant:
            case wolvrix::lib::grh::OperationKind::kRegisterReadPort:
            case wolvrix::lib::grh::OperationKind::kLatchReadPort:
            case wolvrix::lib::grh::OperationKind::kMemoryReadPort:
            case wolvrix::lib::grh::OperationKind::kRegisterWritePort:
            case wolvrix::lib::grh::OperationKind::kLatchWritePort:
            case wolvrix::lib::grh::OperationKind::kMemoryWritePort:
            case wolvrix::lib::grh::OperationKind::kMemoryFillPort:
            case wolvrix::lib::grh::OperationKind::kBehaviorStateGroup:
            case wolvrix::lib::grh::OperationKind::kSystemFunction:
            case wolvrix::lib::grh::OperationKind::kSystemTask:
            case wolvrix::lib::grh::OperationKind::kDpicCall:
            case wolvrix::lib::grh::OperationKind::kInstance:
            case wolvrix::lib::grh::OperationKind::kBlackbox:
            case wolvrix::lib::grh::OperationKind::kDpicImport:
            case wolvrix::lib::grh::OperationKind::kXMRRead:
            case wolvrix::lib::grh::OperationKind::kXMRWrite:
                return false;
            default:
                return true;
            }
        }

        bool opHasSideEffects(const wolvrix::lib::grh::Operation &op)
        {
            return getAttrValue<bool>(op, "hasSideEffects").value_or(false);
        }

        std::optional<uint64_t> parseSimpleConstUInt64(std::string_view literal)
        {
            std::string compact;
            compact.reserve(literal.size());
            for (char ch : literal)
            {
                if (ch == '_' || std::isspace(static_cast<unsigned char>(ch)))
                {
                    continue;
                }
                compact.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
            }
            if (compact.empty() || compact.front() == '-')
            {
                return std::nullopt;
            }
            if (compact.front() == '+')
            {
                compact.erase(compact.begin());
            }
            if (compact.empty())
            {
                return std::nullopt;
            }

            int base = 10;
            std::string digits;
            const std::size_t tick = compact.find('\'');
            if (tick == std::string::npos)
            {
                digits = compact;
            }
            else
            {
                std::size_t pos = tick + 1;
                if (pos < compact.size() && compact[pos] == 's')
                {
                    ++pos;
                }
                if (pos >= compact.size())
                {
                    return std::nullopt;
                }
                switch (compact[pos++])
                {
                case 'b': base = 2; break;
                case 'o': base = 8; break;
                case 'd': base = 10; break;
                case 'h': base = 16; break;
                default: return std::nullopt;
                }
                digits = compact.substr(pos);
            }
            if (digits.empty())
            {
                return std::nullopt;
            }

            uint64_t value = 0;
            for (char ch : digits)
            {
                int digit = -1;
                if (ch >= '0' && ch <= '9')
                {
                    digit = ch - '0';
                }
                else if (ch >= 'a' && ch <= 'f')
                {
                    digit = 10 + (ch - 'a');
                }
                else
                {
                    return std::nullopt;
                }
                if (digit < 0 || digit >= base)
                {
                    return std::nullopt;
                }
                if (value > (std::numeric_limits<uint64_t>::max() - static_cast<uint64_t>(digit)) /
                                static_cast<uint64_t>(base))
                {
                    return std::nullopt;
                }
                value = value * static_cast<uint64_t>(base) + static_cast<uint64_t>(digit);
            }
            return value;
        }

        bool isRegToMemIntentSlice(const wolvrix::lib::grh::Operation &op)
        {
            using wolvrix::lib::grh::OperationKind;
            const auto group = getAttrString(op, "regToMem.intent.group");
            return (op.kind() == OperationKind::kSliceArray || op.kind() == OperationKind::kSliceDynamic) &&
                   getAttrString(op, "regToMem.intent.role").value_or(std::string()) == "slice" &&
                   getAttrString(op, "regToMem.intent.mode").value_or(std::string()) == "array-index" &&
                   group && !group->empty();
        }

        std::optional<wolvrix::lib::grh::ValueId>
        regToMemIntentSliceIndexValue(const wolvrix::lib::grh::Graph &graph,
                                      const wolvrix::lib::grh::Operation &op)
        {
            using wolvrix::lib::grh::OperationKind;
            if (!isRegToMemIntentSlice(op) || op.operands().size() != 2)
            {
                return std::nullopt;
            }
            if (op.kind() == OperationKind::kSliceArray)
            {
                return op.operands()[1];
            }

            const auto elementWidth = getAttrValue<int64_t>(op, "regToMem.intent.elementWidth");
            if (!elementWidth || *elementWidth <= 0)
            {
                return std::nullopt;
            }
            if (*elementWidth == 1)
            {
                return op.operands()[1];
            }
            const auto startDefId = graph.valueDef(op.operands()[1]);
            if (!startDefId.valid())
            {
                return std::nullopt;
            }
            const auto startDef = graph.getOperation(startDefId);
            if (startDef.kind() != OperationKind::kMul || startDef.operands().size() != 2)
            {
                return std::nullopt;
            }

            const auto constMatchesWidth = [&](wolvrix::lib::grh::ValueId value) {
                const auto defId = graph.valueDef(value);
                if (!defId.valid())
                {
                    return false;
                }
                const auto def = graph.getOperation(defId);
                if (def.kind() != OperationKind::kConstant)
                {
                    return false;
                }
                const auto literal = getAttrString(def, "constValue");
                if (!literal)
                {
                    return false;
                }
                const auto parsedValue = parseSimpleConstUInt64(*literal);
                return parsedValue && *parsedValue == static_cast<uint64_t>(*elementWidth);
            };

            const auto operands = startDef.operands();
            if (constMatchesWidth(operands[0]))
            {
                return operands[1];
            }
            if (constMatchesWidth(operands[1]))
            {
                return operands[0];
            }
            return std::nullopt;
        }

        std::vector<std::string>
        regToMemIntentSliceStorageReadSymbols(const wolvrix::lib::grh::Graph &graph,
                                              const wolvrix::lib::grh::Operation &op)
        {
            using wolvrix::lib::grh::OperationKind;

            std::vector<std::string> symbols;
            if (!isRegToMemIntentSlice(op) || op.operands().size() != 2)
            {
                return symbols;
            }
            const auto group = getAttrString(op, "regToMem.intent.group");
            const auto elementCount = getAttrValue<int64_t>(op, "regToMem.intent.elementCount");
            if (!group || group->empty() || !elementCount || *elementCount <= 0)
            {
                return symbols;
            }

            const auto concatOpId = graph.valueDef(op.operands().front());
            if (!concatOpId.valid())
            {
                return symbols;
            }
            const auto concatOp = graph.getOperation(concatOpId);
            if (concatOp.kind() != OperationKind::kConcat ||
                getAttrString(concatOp, "regToMem.intent.group").value_or(std::string()) != *group ||
                getAttrString(concatOp, "regToMem.intent.role").value_or(std::string()) != "concat" ||
                getAttrString(concatOp, "regToMem.intent.mode").value_or(std::string()) != "array-index")
            {
                return symbols;
            }

            const auto localRegSymbols =
                getAttrValue<std::vector<std::string>>(concatOp, "regToMem.intent.regSymbols");
            const auto storageRegSymbols =
                getAttrValue<std::vector<std::string>>(concatOp, "regToMem.intent.storageRegSymbols");
            const auto storageElementCount =
                getAttrValue<int64_t>(concatOp, "regToMem.intent.storageElementCount").value_or(*elementCount);
            const auto storageRowOffset =
                getAttrValue<int64_t>(concatOp, "regToMem.intent.storageRowOffset").value_or(0);
            if (!localRegSymbols ||
                localRegSymbols->size() != static_cast<std::size_t>(*elementCount) ||
                storageElementCount < *elementCount ||
                storageRowOffset < 0 ||
                storageRowOffset > storageElementCount ||
                storageElementCount - storageRowOffset < *elementCount)
            {
                return symbols;
            }

            const std::vector<std::string> &storageSymbols =
                storageRegSymbols ? *storageRegSymbols : *localRegSymbols;
            if (storageSymbols.size() != static_cast<std::size_t>(storageElementCount))
            {
                return symbols;
            }

            symbols.reserve(static_cast<std::size_t>(*elementCount));
            for (int64_t row = 0; row < *elementCount; ++row)
            {
                const auto storageRow = static_cast<std::size_t>(storageRowOffset + row);
                if (storageRow >= storageSymbols.size() || storageSymbols[storageRow].empty())
                {
                    symbols.clear();
                    return symbols;
                }
                symbols.push_back(storageSymbols[storageRow]);
            }
            return symbols;
        }

        bool hasMultipleSemanticConsumers(const wolvrix::lib::grh::Graph &graph,
                                          wolvrix::lib::grh::ValueId value,
                                          const std::vector<ActivityOpClass> &opClasses,
                                          uint32_t currentNode,
                                          const std::vector<uint32_t> &nodeOfOp)
        {
            uint64_t firstKey = 0;
            bool haveFirst = false;
            for (const auto &user : graph.valueUsers(value))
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
                const uint64_t key =
                    (user.operation.index < nodeOfOp.size() && nodeOfOp[user.operation.index] == currentNode)
                        ? ((static_cast<uint64_t>(currentNode) << 32) | static_cast<uint64_t>(user.operation.index))
                        : static_cast<uint64_t>(user.operation.index);
                if (!haveFirst)
                {
                    firstKey = key;
                    haveFirst = true;
                }
                else if (key != firstKey)
                {
                    return true;
                }
            }
            return false;
        }

        std::size_t semanticConsumerCount(const wolvrix::lib::grh::Graph &graph,
                                          wolvrix::lib::grh::ValueId value,
                                          const std::vector<ActivityOpClass> &opClasses,
                                          uint32_t currentNode,
                                          const std::vector<uint32_t> &nodeOfOp)
        {
            std::unordered_set<uint64_t> consumers;
            for (const auto &user : graph.valueUsers(value))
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

        bool isEarliestSemanticConsumer(const wolvrix::lib::grh::Graph &graph,
                                        wolvrix::lib::grh::ValueId value,
                                        wolvrix::lib::grh::OperationId candidate,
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
            bool sawCandidate = false;
            for (const auto &user : graph.valueUsers(value))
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
                if (user.operation == candidate)
                {
                    sawCandidate = true;
                    continue;
                }
                if (userPos < candidatePos ||
                    (userPos == candidatePos && user.operation.index < candidate.index))
                {
                    return false;
                }
            }
            return sawCandidate;
        }

        bool otherSemanticConsumerCanReachNodeFast(const wolvrix::lib::grh::Graph &graph,
                                                   wolvrix::lib::grh::ValueId value,
                                                   wolvrix::lib::grh::OperationId currentConsumer,
                                                   uint32_t targetNodeId,
                                                   uint32_t maxTargetPos,
                                                   bool haveTarget,
                                                   const std::vector<uint32_t> &computeNodeOfOp,
                                                   const std::vector<uint8_t> &opInNodeOps,
                                                   const std::vector<ActivityOpClass> &opClasses,
                                                   const ActivityOpData &opData,
                                                   std::vector<uint32_t> &seenStamp,
                                                   uint32_t &seenEpoch,
                                                   std::vector<wolvrix::lib::grh::OperationId> &stack)
        {
            if (!haveTarget)
            {
                return false;
            }

            constexpr std::size_t kMaxReachabilityVisits = 4096;
            const auto isTarget = [&](wolvrix::lib::grh::OperationId opId) noexcept -> bool
            {
                return opId.valid() &&
                       opId.index < computeNodeOfOp.size() &&
                       computeNodeOfOp[opId.index] == targetNodeId &&
                       opId.index < opInNodeOps.size() &&
                       opInNodeOps[opId.index] != 0 &&
                       opId.index < opData.topoPosByOpIndex.size() &&
                       opData.topoPosByOpIndex[opId.index] != kInvalidActivitySupernodeId;
            };
            const auto canFollow = [&](wolvrix::lib::grh::OperationId opId) noexcept -> bool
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

            for (const auto &user : graph.valueUsers(value))
            {
                const auto start = user.operation;
                if (start == currentConsumer || isTarget(start) || !canFollow(start))
                {
                    continue;
                }

                if (++seenEpoch == 0)
                {
                    std::fill(seenStamp.begin(), seenStamp.end(), 0);
                    seenEpoch = 1;
                }
                stack.clear();
                stack.push_back(start);
                if (start.index >= seenStamp.size())
                {
                    seenStamp.resize(start.index + 1, 0);
                }
                seenStamp[start.index] = seenEpoch;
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
                        for (const auto &nextUser : graph.valueUsers(result))
                        {
                            const auto next = nextUser.operation;
                            if (isTarget(next))
                            {
                                return true;
                            }
                            if (!canFollow(next))
                            {
                                continue;
                            }
                            if (next.index >= seenStamp.size())
                            {
                                seenStamp.resize(next.index + 1, 0);
                            }
                            if (seenStamp[next.index] != seenEpoch)
                            {
                                seenStamp[next.index] = seenEpoch;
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
            ComputeNodeBuilder(wolvrix::lib::grh::Graph &graph,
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
                  error_(error),
                  opInNodeOps_(build.computeNodeOfOp.size(), 0),
                  reachSeenStamp_(opData.maxOpIndex + 1, 0)
            {
                reachStack_.reserve(256);
                if (!stage_trace::directory().empty()) {
                    decisions_ = stage_trace::open("shared-decisions.bin");
                }
            }

            uint32_t ensureSourceOwnerNode(wolvrix::lib::grh::OperationId opId)
            {
                if (!opId.valid())
                {
                    return kInvalidActivitySupernodeId;
                }
                ensureOpCapacity(opId);
                const uint32_t existing = build_.computeNodeOfOp[opId.index];
                if (existing != kInvalidActivitySupernodeId)
                {
                    return existing;
                }
                const uint32_t nodeId = newNode(false);
                addOpToNode(nodeId, opId);
                processOperandsBounded(nodeId, opId);
                return nodeId;
            }

            uint32_t ensureComputeNodeForOp(wolvrix::lib::grh::OperationId opId, bool commonExpr)
            {
                if (!opId.valid())
                {
                    return kInvalidActivitySupernodeId;
                }
                ensureOpCapacity(opId);
                const uint32_t existing = build_.computeNodeOfOp[opId.index];
                if (existing != kInvalidActivitySupernodeId)
                {
                    return existing;
                }
                const uint32_t nodeId = newNode(commonExpr);
                absorbOp(nodeId, opId);
                return nodeId;
            }

            std::optional<uint32_t> createIntentGroupNode(std::string group,
                                                          std::vector<wolvrix::lib::grh::OperationId> ops)
            {
                ops = uniqueOpsPreservingOrder(ops);
                if (group.empty() || ops.empty())
                {
                    return std::nullopt;
                }
                for (const auto opId : ops)
                {
                    if (!opId.valid())
                    {
                        continue;
                    }
                    ensureOpCapacity(opId);
                    const uint32_t existingOwner = build_.computeNodeOfOp[opId.index];
                    if (existingOwner != kInvalidActivitySupernodeId)
                    {
                        if (existingOwner < build_.computeNodes.size() &&
                            build_.computeNodes[existingOwner].intentGroup == group)
                        {
                            continue;
                        }
                        error_ = "activity-schedule reg-to-mem intent group overlaps existing compute node group=" +
                                 group + " op=" + describeOp(graph_, opId);
                        return std::nullopt;
                    }
                }

                const uint32_t nodeId = newNode(false);
                auto &node = build_.computeNodes[nodeId];
                node.indivisible = true;
                node.intentGroup = std::move(group);
                std::sort(ops.begin(), ops.end(), [&](const auto lhs, const auto rhs) {
                    return topoLessOp(opData_, lhs, rhs);
                });
                ops = uniqueOpsPreservingOrder(ops);
                for (const auto opId : ops)
                {
                    if (!opId.valid())
                    {
                        continue;
                    }
                    addOpToNode(nodeId, opId);
                }
                return nodeId;
            }

            bool processIntentGroupNode(uint32_t nodeId)
            {
                if (nodeId >= build_.computeNodes.size())
                {
                    return true;
                }
                const auto ops = build_.computeNodes[nodeId].ops;
                for (const auto opId : ops)
                {
                    processOperandsBounded(nodeId, opId);
                    if (!error_.empty())
                    {
                        return false;
                    }
                }
                return true;
            }

        private:
            void ensureOpCapacity(wolvrix::lib::grh::OperationId opId)
            {
                if (opId.index >= build_.computeNodeOfOp.size())
                {
                    build_.computeNodeOfOp.resize(opId.index + 1, kInvalidActivitySupernodeId);
                }
                if (opId.index >= opInNodeOps_.size())
                {
                    opInNodeOps_.resize(opId.index + 1, 0);
                }
                if (opId.index >= opClasses_.size())
                {
                    opClasses_.resize(opId.index + 1, ActivityOpClass::Unsupported);
                }
            }

            void addOpToNode(uint32_t nodeId, wolvrix::lib::grh::OperationId opId)
            {
                ensureOpCapacity(opId);
                build_.computeNodes[nodeId].ops.push_back(opId);
                build_.computeNodeOfOp[opId.index] = nodeId;
                opInNodeOps_[opId.index] = 1;
                if (opId.index < opData_.topoPosByOpIndex.size())
                {
                    const uint32_t pos = opData_.topoPosByOpIndex[opId.index];
                    if (pos != kInvalidActivitySupernodeId)
                    {
                        if (!nodeHasValidTopoPos_[nodeId] || pos > nodeMaxTopoPos_[nodeId])
                        {
                            nodeMaxTopoPos_[nodeId] = pos;
                            nodeHasValidTopoPos_[nodeId] = 1;
                        }
                    }
                }
            }

            uint32_t newNode(bool commonExpr)
            {
                const uint32_t nodeId = static_cast<uint32_t>(build_.computeNodes.size());
                ComputeNode node;
                node.commonExpr = commonExpr;
                build_.computeNodes.push_back(std::move(node));
                nodeMaxTopoPos_.push_back(0);
                nodeHasValidTopoPos_.push_back(0);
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

            void addBoundary(uint32_t nodeId, wolvrix::lib::grh::ValueId value)
            {
                if (nodeId >= build_.computeNodes.size() || !value.valid())
                {
                    return;
                }
                auto &inputs = build_.computeNodes[nodeId].boundaryInputs;
                if (inputs.size() < 16)
                {
                    if (!vectorContainsValue(inputs, value))
                    {
                        inputs.push_back(value);
                    }
                    return;
                }
                if (nodeId >= boundarySets_.size())
                {
                    boundarySets_.resize(build_.computeNodes.size());
                }
                auto &bset = boundarySets_[nodeId];
                if (bset.empty())
                {
                    bset.reserve(32);
                    for (const auto existing : inputs)
                    {
                        bset.insert(existing.index);
                    }
                }
                if (bset.insert(value.index).second)
                {
                    inputs.push_back(value);
                }
            }

            void noteExistingCommonOwner(wolvrix::lib::grh::OperationId defOp,
                                         wolvrix::lib::grh::ValueId value)
            {
                ++build_.stats.computeNodeBoundaryInputExistingCommonOwner;
                build_.stats.computeNodeBoundaryExistingCommonOwnerByKind[
                    std::string(wolvrix::lib::grh::toString(graph_.opKind(defOp)))]++;
                build_.stats.computeNodeBoundaryExistingCommonOwnerByWidthBucket[
                    widthBucket(graph_.valueWidth(value))]++;
                build_.stats.computeNodeBoundaryExistingCommonOwnerByFanoutBucket[
                    fanoutBucket(graph_.valueUsers(value).size())]++;
            }

            void absorbOp(uint32_t nodeId, wolvrix::lib::grh::OperationId opId)
            {
                if (nodeId >= build_.computeNodes.size() || !opId.valid() || !error_.empty())
                {
                    return;
                }
                ensureOpCapacity(opId);
                if (opInNodeOps_[opId.index] == 0 || build_.computeNodeOfOp[opId.index] != nodeId)
                {
                    addOpToNode(nodeId, opId);
                }
                processOperandsBounded(nodeId, opId);
            }

            bool absorbSourceOp(uint32_t nodeId, wolvrix::lib::grh::OperationId opId)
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
                addOpToNode(nodeId, opId);
                processOperandsBounded(nodeId, opId);
                return true;
            }

            void processOperandsBounded(uint32_t nodeId, wolvrix::lib::grh::OperationId opId)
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

            void processOperands(uint32_t nodeId, wolvrix::lib::grh::OperationId opId)
            {
                    const bool nodeIndivisible =
                        nodeId < build_.computeNodes.size() && build_.computeNodes[nodeId].indivisible;
                    const bool nodeIsIntentGroup =
                        nodeId < build_.computeNodes.size() && !build_.computeNodes[nodeId].intentGroup.empty();
                    std::span<const wolvrix::lib::grh::ValueId> operands = graph_.opOperands(opId);
                    wolvrix::lib::grh::ValueId singleIntentOperand = wolvrix::lib::grh::ValueId::invalid();
                    if (nodeIsIntentGroup && isRegToMemIntentSliceFast(graph_, opId))
                    {
                        const auto op = graph_.getOperation(opId);
                        if (const auto indexValue = regToMemIntentSliceIndexValue(graph_, op))
                        {
                            singleIntentOperand = *indexValue;
                            operands = std::span<const wolvrix::lib::grh::ValueId>(&singleIntentOperand, 1);
                        }
                        else
                        {
                            operands = {};
                        }
                    }
                    const std::size_t operandCount = operands.size();
                    for (std::size_t operandIndex = 0; operandIndex < operandCount; ++operandIndex)
                    {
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
                        if (nodeIsIntentGroup)
                        {
                            ensureSourceOwnerNode(defOp);
                            if (!error_.empty())
                            {
                                return;
                            }
                            addBoundary(nodeId, operand);
                            ++build_.stats.computeNodeBoundaryInputsTotal;
                            ++build_.stats.computeNodeBoundaryInputSourceSpill;
                            continue;
                        }
                        if (nodeIndivisible)
                        {
                            ensureSourceOwnerNode(defOp);
                            addBoundary(nodeId, operand);
                            ++build_.stats.computeNodeBoundaryInputsTotal;
                            ++build_.stats.computeNodeBoundaryInputSourceSpill;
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
                            hasMultipleSemanticConsumers(graph_,
                                                         operand,
                                                         opClasses_,
                                                         kInvalidActivitySupernodeId,
                                                         build_.computeNodeOfOp);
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
                    if (!isLocalSharedComputeOpKind(graph_.opKind(defOp)))
                    {
                        // This operand crosses a node boundary. Its producer
                        // must run even when computing the value has no side effects.
                        ensureComputeNodeForOp(defOp, true);
                        if (!error_.empty())
                        {
                            return;
                        }
                        addBoundary(nodeId, operand);
                        ++build_.stats.computeNodeBoundaryInputsTotal;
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
                    if (nodeIsIntentGroup)
                    {
                        const bool common =
                            hasMultipleSemanticConsumers(graph_,
                                                         operand,
                                                         opClasses_,
                                                         kInvalidActivitySupernodeId,
                                                         build_.computeNodeOfOp);
                        ensureComputeNodeForOp(defOp, common);
                        if (!error_.empty())
                        {
                            return;
                        }
                        addBoundary(nodeId, operand);
                        ++build_.stats.computeNodeBoundaryInputsTotal;
                        ++build_.stats.computeNodeBoundaryInputExistingOwner;
                        continue;
                    }
                    if (nodeIndivisible)
                    {
                        const bool common =
                            hasMultipleSemanticConsumers(graph_,
                                                         operand,
                                                         opClasses_,
                                                         kInvalidActivitySupernodeId,
                                                         build_.computeNodeOfOp);
                        ensureComputeNodeForOp(defOp, common);
                        if (!error_.empty())
                        {
                            return;
                        }
                        addBoundary(nodeId, operand);
                        ++build_.stats.computeNodeBoundaryInputsTotal;
                        ++build_.stats.computeNodeBoundaryInputExistingOwner;
                        continue;
                    }

                    const bool shared = decisions_.is_open()
                                            ? (semanticConsumerCount(graph_, operand, opClasses_, nodeId, build_.computeNodeOfOp) > 1)
                                            : hasMultipleSemanticConsumers(graph_, operand, opClasses_, nodeId, build_.computeNodeOfOp);
                    if (shared)
                    {
                        // Keep the original short-circuit evaluation order. A failed
                        // predicate is the reason for creating a separate common node.
                        uint32_t reason = 0;
                        if (!canAddRawOp(nodeId)) reason = 1;
                        else if (nodeId >= build_.computeNodes.size()) reason = 2;
                        else if (build_.computeNodes[nodeId].commonExpr) reason = 3;
                        else if (!isEarliestSemanticConsumer(graph_, operand, opId, opClasses_, opData_)) reason = 4;
                        else if (otherSemanticConsumerCanReachNodeFast(graph_, operand, opId,
                                     nodeId, nodeMaxTopoPos_[nodeId], nodeHasValidTopoPos_[nodeId] != 0,
                                     build_.computeNodeOfOp, opInNodeOps_, opClasses_, opData_,
                                     reachSeenStamp_, reachEpoch_, reachStack_)) reason = 5;
                        if (decisions_.is_open()) {
                            const std::size_t consumers =
                                semanticConsumerCount(graph_, operand, opClasses_, nodeId, build_.computeNodeOfOp);
                            for (uint32_t value : {nodeId, opId.index, defOp.index, operand.index,
                                                   static_cast<uint32_t>(consumers), reason}) {
                                stage_trace::word(decisions_, value);
                            }
                        }
                        if (reason == 0)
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

            wolvrix::lib::grh::Graph &graph_;
            const ActivityScheduleOptions &options_;
            const ActivityOpData &opData_;
            std::vector<ActivityOpClass> &opClasses_;
            ComputeRewriteBuild &build_;
            std::string &error_;
            std::ofstream decisions_;
            static constexpr std::size_t kMaxOperandProcessRecursion = 256;
            std::size_t operandProcessDepth_ = 0;
            bool drainingPendingOperands_ = false;
            std::vector<std::pair<uint32_t, wolvrix::lib::grh::OperationId>> pendingOperandProcesses_;
            std::vector<uint8_t> opInNodeOps_;
            std::vector<uint32_t> nodeMaxTopoPos_;
            std::vector<uint8_t> nodeHasValidTopoPos_;
            std::vector<std::unordered_set<uint32_t>> boundarySets_;
            std::vector<uint32_t> reachSeenStamp_;
            uint32_t reachEpoch_ = 0;
            std::vector<wolvrix::lib::grh::OperationId> reachStack_;
        };

        struct RegToMemIntentComputeGroup
        {
            std::string group;
            std::vector<wolvrix::lib::grh::OperationId> ops;
        };

        std::vector<RegToMemIntentComputeGroup>
        collectRegToMemIntentComputeGroups(const wolvrix::lib::grh::Graph &graph,
                                           const std::vector<ActivityOpClass> &opClasses)
        {
            using wolvrix::lib::grh::OperationId;
            using wolvrix::lib::grh::OperationKind;
            using wolvrix::lib::grh::OperationIdHash;

            struct GroupBuild
            {
                std::string group;
                std::vector<OperationId> ops;
                std::unordered_set<OperationId, OperationIdHash> seen;
                std::optional<int64_t> elementWidth;
                std::optional<int64_t> elementCount;
                bool valid = true;
            };

            std::vector<GroupBuild> builders;
            std::unordered_map<std::string, std::size_t> indexByGroup;

            const auto addOp = [&](GroupBuild &builder, OperationId opId)
            {
                if (!opId.valid() || opId.index >= opClasses.size())
                {
                    return;
                }
                const ActivityOpClass opClass = opClasses[opId.index];
                if (opClass != ActivityOpClass::Compute && opClass != ActivityOpClass::Source)
                {
                    return;
                }
                if (builder.seen.insert(opId).second)
                {
                    builder.ops.push_back(opId);
                }
            };

            const auto validateCommonAttrs = [](const wolvrix::lib::grh::Operation &op,
                                                std::string_view group,
                                                std::string_view role,
                                                GroupBuild &builder) {
                if (getAttrString(op, "regToMem.intent.group").value_or(std::string()) != group ||
                    getAttrString(op, "regToMem.intent.role").value_or(std::string()) != role ||
                    getAttrString(op, "regToMem.intent.mode").value_or(std::string()) != "array-index")
                {
                    return false;
                }
                const auto elementWidth = getAttrValue<int64_t>(op, "regToMem.intent.elementWidth");
                const auto elementCount = getAttrValue<int64_t>(op, "regToMem.intent.elementCount");
                if (!elementWidth || !elementCount || *elementWidth <= 0 || *elementCount <= 0)
                {
                    return false;
                }
                if (builder.elementWidth && *builder.elementWidth != *elementWidth)
                {
                    return false;
                }
                if (builder.elementCount && *builder.elementCount != *elementCount)
                {
                    return false;
                }
                builder.elementWidth = *elementWidth;
                builder.elementCount = *elementCount;
                return true;
            };

            for (const auto sliceOpId : graph.operations())
            {
                const auto sliceKind = graph.opKind(sliceOpId);
                if (sliceKind != OperationKind::kSliceArray &&
                    sliceKind != OperationKind::kSliceDynamic)
                {
                    continue;
                }
                const auto *groupPtr = getAttrPtr<std::string>(graph, sliceOpId, "regToMem.intent.group");
                if (!groupPtr || groupPtr->empty())
                {
                    continue;
                }
                const auto *rolePtr = getAttrPtr<std::string>(graph, sliceOpId, "regToMem.intent.role");
                const auto *modePtr = getAttrPtr<std::string>(graph, sliceOpId, "regToMem.intent.mode");
                if (!rolePtr || *rolePtr != "slice" || !modePtr || *modePtr != "array-index")
                {
                    continue;
                }
                const auto sliceOp = graph.getOperation(sliceOpId);
                const std::string &groupStr = *groupPtr;
                auto [it, inserted] = indexByGroup.emplace(groupStr, builders.size());
                if (inserted)
                {
                    GroupBuild build;
                    build.group = groupStr;
                    builders.push_back(std::move(build));
                }
                GroupBuild &build = builders[it->second];
                if (!build.valid)
                {
                    continue;
                }
                if (!validateCommonAttrs(sliceOp, groupStr, "slice", build))
                {
                    build.valid = false;
                    continue;
                }
                const auto sliceWidth = getAttrValue<int64_t>(sliceOp, "sliceWidth");
                if (!sliceWidth || *sliceWidth != *build.elementWidth ||
                    sliceOp.results().empty() ||
                    graph.valueWidth(sliceOp.results().front()) != *build.elementWidth ||
                    !regToMemIntentSliceIndexValue(graph, sliceOp))
                {
                    build.valid = false;
                    continue;
                }
                addOp(build, sliceOpId);
                const auto sliceOperands = sliceOp.operands();
                if (sliceOperands.size() != 2)
                {
                    build.valid = false;
                    continue;
                }
                const OperationId concatOpId = graph.valueDef(sliceOperands.front());
                if (!concatOpId.valid())
                {
                    build.valid = false;
                    continue;
                }
                const auto concatOp = graph.getOperation(concatOpId);
                if (concatOp.kind() != OperationKind::kConcat ||
                    concatOp.results().size() != 1 ||
                    !validateCommonAttrs(concatOp, groupStr, "concat", build))
                {
                    build.valid = false;
                    continue;
                }
                const auto regSymbols = getAttrValue<std::vector<std::string>>(concatOp, "regToMem.intent.regSymbols");
                const auto operandRows = getAttrValue<std::vector<int64_t>>(concatOp, "regToMem.intent.operandRows");
                const auto storageGroup =
                    getAttrString(concatOp, "regToMem.intent.storageGroup").value_or(groupStr);
                const auto storageRowOffset =
                    getAttrValue<int64_t>(concatOp, "regToMem.intent.storageRowOffset").value_or(0);
                const auto storageElementCount =
                    getAttrValue<int64_t>(concatOp, "regToMem.intent.storageElementCount")
                        .value_or(*build.elementCount);
                const auto concatOperands = concatOp.operands();
                if (!regSymbols || !operandRows ||
                    regSymbols->size() != static_cast<std::size_t>(*build.elementCount) ||
                    operandRows->size() != concatOperands.size() ||
                    concatOperands.size() != static_cast<std::size_t>(*build.elementCount) ||
                    storageGroup.empty() ||
                    storageElementCount < *build.elementCount ||
                    storageRowOffset < 0 ||
                    storageRowOffset > storageElementCount ||
                    storageElementCount - storageRowOffset < *build.elementCount)
                {
                    build.valid = false;
                    continue;
                }
                addOp(build, concatOpId);
                for (std::size_t operandIndex = 0; operandIndex < concatOperands.size(); ++operandIndex)
                {
                    const auto operand = concatOperands[operandIndex];
                    const OperationId readOpId = graph.valueDef(operand);
                    if (!readOpId.valid())
                    {
                        build.valid = false;
                        break;
                    }
                    const auto readOp = graph.getOperation(readOpId);
                    const int64_t row = (*operandRows)[operandIndex];
                    const auto readGroup = getAttrString(readOp, "regToMem.intent.group");
                    const auto readRow = getAttrValue<int64_t>(readOp, "regToMem.intent.row");
                    const auto readStorageGroup = getAttrString(readOp, "regToMem.intent.storageGroup");
                    const auto readStorageRow = getAttrValue<int64_t>(readOp, "regToMem.intent.storageRow");
                    const bool readLocalMatch = readGroup && *readGroup == groupStr && readRow && *readRow == row;
                    const bool readStorageMatch = readStorageGroup && *readStorageGroup == storageGroup &&
                                                  readStorageRow &&
                                                  *readStorageRow == row + storageRowOffset;
                    const auto readRegSymbol = getAttrString(readOp, "regSymbol");
                    if (readOp.kind() != OperationKind::kRegisterReadPort ||
                        getAttrString(readOp, "regToMem.intent.role").value_or(std::string()) != "read" ||
                        getAttrString(readOp, "regToMem.intent.mode").value_or(std::string()) != "array-index" ||
                        (!readLocalMatch && !readStorageMatch) ||
                        row < 0 || row >= *build.elementCount ||
                        !readRegSymbol ||
                        (*regSymbols)[static_cast<std::size_t>(row)] != *readRegSymbol ||
                        graph.valueWidth(operand) != *build.elementWidth)
                    {
                        build.valid = false;
                        break;
                    }
                    if (readLocalMatch)
                    {
                        addOp(build, readOpId);
                    }
                }
            }

            std::vector<RegToMemIntentComputeGroup> out;
            out.reserve(builders.size());
            for (auto &builder : builders)
            {
                if (!builder.valid || builder.ops.size() < 3)
                {
                    continue;
                }
                RegToMemIntentComputeGroup group;
                group.group = std::move(builder.group);
                group.ops = std::move(builder.ops);
                out.push_back(std::move(group));
            }
            return out;
        }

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
            std::vector<wolvrix::lib::grh::ValueId> fanoutValues;
            std::vector<std::vector<uint32_t>> sourceValuesByCluster;
            std::vector<std::vector<uint32_t>> targetValuesByCluster;
            std::vector<std::vector<uint32_t>> commitSuccsByCluster;
        };

        uint64_t packClusterPair(uint32_t from, uint32_t to) noexcept
        {
            return (static_cast<uint64_t>(from) << 32) | static_cast<uint64_t>(to);
        }

        std::size_t clusterEdgeWeight(const ClusterValueEdges &edges, uint32_t from, uint32_t to)
        {
            const auto it = edges.weights.find(packClusterPair(from, to));
            return it == edges.weights.end() ? 0 : it->second;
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
            const std::size_t nodeCount = dag.size();
            if (nodeCount == 0)
            {
                return {};
            }

            std::vector<uint32_t> indegree(nodeCount, 0);
            for (uint32_t node = 0; node < nodeCount; ++node)
            {
                for (const uint32_t succ : dag[node])
                {
                    if (succ < nodeCount)
                    {
                        ++indegree[succ];
                    }
                }
            }

            std::vector<uint32_t> frontier;
            frontier.reserve(nodeCount);
            for (uint32_t node = 0; node < nodeCount; ++node)
            {
                if (indegree[node] == 0)
                {
                    frontier.push_back(node);
                }
            }

            auto layerLess = [&](uint32_t lhs, uint32_t rhs)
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
            };

            std::vector<uint32_t> nextFrontier;
            nextFrontier.reserve(nodeCount);
            std::vector<uint32_t> out;
            out.reserve(nodeCount);

            while (!frontier.empty())
            {
                std::sort(frontier.begin(), frontier.end(), layerLess);
                out.insert(out.end(), frontier.begin(), frontier.end());
                nextFrontier.clear();
                for (const uint32_t node : frontier)
                {
                    for (const uint32_t succ : dag[node])
                    {
                        if (succ >= nodeCount)
                        {
                            continue;
                        }
                        if (--indegree[succ] == 0)
                        {
                            nextFrontier.push_back(succ);
                        }
                    }
                }
                frontier.swap(nextFrontier);
            }

            if (out.size() != nodeCount)
            {
                throw std::runtime_error("toposort failed: graph contains a cycle");
            }
            return out;
        }

        bool buildCommitLocalityGroupOrder(
            const wolvrix::lib::grh::Graph &graph,
            const ActivityScheduleBuild &build,
            const ActivityScheduleCommitLocalityGroupByOp &groupByOp,
            std::string_view finalTopoPolicy,
            ActivityScheduleCommitLocalityGroupOrder &groupOrder,
            std::string &error)
        {
            groupOrder.clear();
            if (finalTopoPolicy != "level-id")
            {
                return true;
            }
            std::size_t computeSupernodes = 0;
            while (computeSupernodes < build.supernodeKinds.size() &&
                   build.supernodeKinds[computeSupernodes] ==
                       ActivityScheduleSupernodeKind::Compute)
            {
                ++computeSupernodes;
            }
            for (std::size_t supernode = computeSupernodes;
                 supernode < build.supernodeKinds.size();
                 ++supernode)
            {
                if (build.supernodeKinds[supernode] !=
                    ActivityScheduleSupernodeKind::Commit)
                {
                    error = "activity-schedule commit locality order requires compute-before-commit storage order";
                    return false;
                }
            }

            std::size_t commitOps = 0;
            uint32_t maxGroup = 0;
            bool haveGroup = false;
            for (std::size_t supernode = computeSupernodes;
                 supernode < build.supernodeToOps.size();
                 ++supernode)
            {
                for (const auto opId : build.supernodeToOps[supernode])
                {
                    ++commitOps;
                    if (opId.index == 0 || opId.index > groupByOp.size())
                    {
                        error = "activity-schedule commit locality order map does not cover commit op=" +
                                std::to_string(opId.index);
                        return false;
                    }
                    const uint32_t group = groupByOp[opId.index - 1];
                    if (group == kInvalidActivitySupernodeId)
                    {
                        error = "activity-schedule commit locality order found an ungrouped commit op=" +
                                std::to_string(opId.index);
                        return false;
                    }
                    maxGroup = haveGroup ? std::max(maxGroup, group) : group;
                    haveGroup = true;
                }
            }
            const std::size_t groupCount = haveGroup ? static_cast<std::size_t>(maxGroup) + 1 : 0;
            if (groupCount > commitOps)
            {
                error = "activity-schedule commit locality order group id is out of range";
                return false;
            }
            std::vector<uint8_t> seenGroups(groupCount, 0U);
            for (std::size_t supernode = computeSupernodes;
                 supernode < build.supernodeToOps.size();
                 ++supernode)
            {
                for (const auto opId : build.supernodeToOps[supernode])
                {
                    const uint32_t group = groupByOp[opId.index - 1];
                    if (group >= seenGroups.size())
                    {
                        error = "activity-schedule commit locality order group id is out of range";
                        return false;
                    }
                    seenGroups[group] = 1U;
                }
            }
            if (std::find(seenGroups.begin(), seenGroups.end(), uint8_t{0}) !=
                seenGroups.end())
            {
                error = "activity-schedule commit locality order group ids are not dense";
                return false;
            }

            std::vector<std::vector<uint32_t>> baselineDag(computeSupernodes + groupCount);
            for (uint32_t from = 0; from < computeSupernodes; ++from)
            {
                for (const uint32_t to : build.dag[from])
                {
                    if (to < computeSupernodes)
                    {
                        baselineDag[from].push_back(to);
                    }
                }
            }
            for (std::size_t supernode = computeSupernodes;
                 supernode < build.supernodeToOps.size();
                 ++supernode)
            {
                for (const auto opId : build.supernodeToOps[supernode])
                {
                    const uint32_t group = groupByOp[opId.index - 1];
                    const uint32_t groupNode =
                        static_cast<uint32_t>(computeSupernodes + group);
                    for (const auto operand : graph.opOperands(opId))
                    {
                        const auto defOp = graph.valueDef(operand);
                        if (!defOp.valid() || defOp.index == 0 ||
                            defOp.index > build.opToSupernode.size())
                        {
                            continue;
                        }
                        const uint32_t from = build.opToSupernode[defOp.index - 1];
                        if (from < computeSupernodes)
                        {
                            baselineDag[from].push_back(groupNode);
                        }
                    }
                }
            }
            for (auto &succs : baselineDag)
            {
                std::sort(succs.begin(), succs.end());
                succs.erase(std::unique(succs.begin(), succs.end()), succs.end());
            }

            try
            {
                const auto baselineTopo = topoOrderForDag(baselineDag);
                for (const uint32_t node : baselineTopo)
                {
                    if (node >= computeSupernodes)
                    {
                        groupOrder.push_back(
                            static_cast<uint32_t>(node - computeSupernodes));
                    }
                }
            }
            catch (const std::exception &ex)
            {
                error = std::string("activity-schedule commit locality order topo failed: ") +
                        ex.what();
                return false;
            }
            if (groupOrder.size() != groupCount)
            {
                error = "activity-schedule commit locality order topo lost groups";
                return false;
            }
            return true;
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
            const std::size_t nodeCount = dag.size();
            std::vector<uint32_t> indegree(nodeCount, 0);
            for (uint32_t node = 0; node < nodeCount; ++node)
            {
                for (const auto succ : dag[node])
                {
                    if (succ < nodeCount)
                    {
                        ++indegree[succ];
                    }
                }
            }

            std::priority_queue<uint32_t, std::vector<uint32_t>, std::greater<uint32_t>> readyHeap;
            std::vector<uint8_t> inReady(nodeCount, 0);
            std::size_t readyCount = 0;
            for (uint32_t node = 0; node < nodeCount; ++node)
            {
                if (indegree[node] == 0)
                {
                    readyHeap.push(node);
                    inReady[node] = 1;
                    ++readyCount;
                }
            }

            std::vector<uint32_t> out;
            out.reserve(nodeCount);
            uint32_t previous = kInvalidActivitySupernodeId;
            while (readyCount > 0)
            {
                while (!readyHeap.empty() && !inReady[readyHeap.top()])
                {
                    readyHeap.pop();
                }
                uint32_t node = readyHeap.top();
                if (valueEdges != nullptr && previous != kInvalidActivitySupernodeId &&
                    previous < valueEdges->outgoing.size())
                {
                    std::size_t bestWeight = 0;
                    for (const auto &[candidate, weight] : valueEdges->outgoing[previous])
                    {
                        if (candidate >= inReady.size() || !inReady[candidate])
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

                inReady[node] = 0;
                --readyCount;
                if (!readyHeap.empty() && readyHeap.top() == node)
                {
                    readyHeap.pop();
                }
                out.push_back(node);
                previous = node;

                if (node >= nodeCount)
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
                        readyHeap.push(succ);
                        inReady[succ] = 1;
                        ++readyCount;
                    }
                }
            }
            if (out.size() != nodeCount)
            {
                throw std::runtime_error("toposort failed: graph contains cycle");
            }
            return out;
        }

        void buildComputeDag(ComputeRewriteBuild &build,
                             const std::vector<uint32_t> &nodeOfOpByIndex,
                             const wolvrix::lib::grh::Graph &graph)
        {
            const std::size_t nodeCount = build.computeNodes.size();
            build.computeDag.assign(nodeCount, {});
            build.stats.computeNodeBoundaryValues = 0;
            build.stats.computeNodeBoundaryDeclaredValues = 0;
            build.stats.computeNodeBoundaryDeclaredEdges = 0;
            std::vector<uint32_t> lastToForFrom(nodeCount, kInvalidActivitySupernodeId);
            std::unordered_set<wolvrix::lib::grh::ValueId, wolvrix::lib::grh::ValueIdHash> seenDeclaredValues;
            std::unordered_set<uint64_t> seenDeclaredEdges;
            const bool checkDeclared = build.declaredValueComputeNodeBoundary;
            for (uint32_t nodeId = 0; nodeId < nodeCount; ++nodeId)
            {
                for (const auto boundary : build.computeNodes[nodeId].boundaryInputs)
                {
                    const bool declaredBoundary =
                        checkDeclared &&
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
                    if (lastToForFrom[pred] != nodeId)
                    {
                        lastToForFrom[pred] = nodeId;
                        build.computeDag[pred].push_back(nodeId);
                        ++build.stats.computeNodeBoundaryValues;
                    }
                    if (declaredBoundary)
                    {
                        const uint64_t packed = (static_cast<uint64_t>(pred) << 32) | nodeId;
                        if (seenDeclaredEdges.insert(packed).second)
                        {
                            ++build.stats.computeNodeBoundaryDeclaredEdges;
                        }
                    }
                }
            }
        }

        uint32_t topoPosForOp(const ActivityOpData &opData, wolvrix::lib::grh::OperationId opId)
        {
            if (!opId.valid() || opId.index >= opData.topoPosByOpIndex.size())
            {
                return kInvalidActivitySupernodeId;
            }
            return opData.topoPosByOpIndex[opId.index];
        }

        bool topoLessOp(const ActivityOpData &opData,
                        wolvrix::lib::grh::OperationId lhs,
                        wolvrix::lib::grh::OperationId rhs)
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
                                                     const wolvrix::lib::grh::Graph &graph)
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
            std::vector<uint32_t> seenValStamp;
            uint32_t seenValEpoch = 0;
            for (uint32_t nodeId = 0; nodeId < build.computeNodes.size(); ++nodeId)
            {
                auto &node = build.computeNodes[nodeId];
                if (++seenValEpoch == 0)
                {
                    std::fill(seenValStamp.begin(), seenValStamp.end(), 0);
                    seenValEpoch = 1;
                }
                for (const auto opId : node.ops)
                {
                    for (const auto operand : graph.opOperands(opId))
                    {
                        const auto defOp = graph.valueDef(operand);
                        if (!defOp.valid() || defOp.index >= build.computeNodeOfOp.size() ||
                            build.computeNodeOfOp[defOp.index] != nodeId)
                        {
                            if (operand.index >= seenValStamp.size())
                            {
                                seenValStamp.resize(operand.index + 1, 0);
                            }
                            if (seenValStamp[operand.index] != seenValEpoch)
                            {
                                seenValStamp[operand.index] = seenValEpoch;
                                node.boundaryInputs.push_back(operand);
                            }
                        }
                    }
                }
            }
        }

        bool computeNodeHasDeclaredCutViolation(const ComputeRewriteBuild &build,
                                                const wolvrix::lib::grh::Graph &graph,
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
                                     const wolvrix::lib::grh::Graph &graph)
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
                                          const wolvrix::lib::grh::Graph &graph,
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

                std::vector<wolvrix::lib::grh::OperationId> orderedOps = node.ops;
                std::sort(orderedOps.begin(), orderedOps.end(), [&](const auto lhs, const auto rhs) {
                    return topoLessOp(opData, lhs, rhs);
                });

                std::vector<wolvrix::lib::grh::OperationId> chunkOps;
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
                                                const wolvrix::lib::grh::Graph &graph,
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
                std::vector<wolvrix::lib::grh::OperationId> orderedOps = node.ops;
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
                                      const wolvrix::lib::grh::Graph &graph,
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
                                          const wolvrix::lib::grh::Graph &graph,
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

        struct PrecomputedComputeBoundaries
        {
            struct Entry
            {
                uint32_t valueIndex = 0;
                uint32_t predNode = 0;
            };
            std::vector<uint32_t> nodeOffsets;
            std::vector<Entry> entries;
            std::vector<uint8_t> externalActivatedByValueIndex;
            std::size_t maxValueIndex = 0;
        };

        PrecomputedComputeBoundaries buildPrecomputedComputeBoundaries(
            const ComputeRewriteBuild &rewrite,
            const wolvrix::lib::grh::Graph &graph)
        {
            PrecomputedComputeBoundaries out;
            const std::size_t nodeCount = rewrite.computeNodes.size();
            out.nodeOffsets.resize(nodeCount + 1, 0);

            std::size_t maxValIdx = 0;
            if (!graph.values().empty())
            {
                maxValIdx = graph.values().back().index;
            }

            std::size_t totalBoundaries = 0;
            for (const auto &node : rewrite.computeNodes)
            {
                totalBoundaries += node.boundaryInputs.size();
            }
            out.entries.reserve(totalBoundaries);

            for (std::size_t nodeId = 0; nodeId < nodeCount; ++nodeId)
            {
                out.nodeOffsets[nodeId] = static_cast<uint32_t>(out.entries.size());
                for (const auto boundary : rewrite.computeNodes[nodeId].boundaryInputs)
                {
                    if (boundary.index > maxValIdx)
                    {
                        maxValIdx = boundary.index;
                    }
                    const auto defOp = graph.valueDef(boundary);
                    if (!defOp.valid() || defOp.index >= rewrite.computeNodeOfOp.size())
                    {
                        continue;
                    }
                    const uint32_t predNode = rewrite.computeNodeOfOp[defOp.index];
                    if (predNode == kInvalidActivitySupernodeId || predNode >= nodeCount)
                    {
                        continue;
                    }
                    out.entries.push_back(PrecomputedComputeBoundaries::Entry{boundary.index, predNode});
                }
            }
            out.nodeOffsets[nodeCount] = static_cast<uint32_t>(out.entries.size());

            out.externalActivatedByValueIndex.assign(maxValIdx + 1, 0);
            for (const auto &node : rewrite.computeNodes)
            {
                for (const auto opId : node.ops)
                {
                    if (!isRegToMemIntentSliceFast(graph, opId))
                    {
                        continue;
                    }
                    const auto op = graph.getOperation(opId);
                    const auto indexValue = regToMemIntentSliceIndexValue(graph, op);
                    if (indexValue && !graph.valueDef(*indexValue).valid())
                    {
                        if (indexValue->index > maxValIdx)
                        {
                            maxValIdx = indexValue->index;
                            out.externalActivatedByValueIndex.resize(maxValIdx + 1, 0);
                        }
                        out.externalActivatedByValueIndex[indexValue->index] = 1;
                    }
                }
            }
            out.maxValueIndex = maxValIdx;
            return out;
        }

        ClusterValueEdges buildClusterValueEdges(const NodeClusterView &view,
                                                 const ComputeRewriteBuild &rewrite,
                                                 const wolvrix::lib::grh::Graph &graph,
                                                 const PrecomputedComputeBoundaries *precomp = nullptr)
        {
            ClusterValueEdges out;
            out.outgoing.resize(view.members.size());
            out.sourceValuesByCluster.resize(view.members.size());
            out.targetValuesByCluster.resize(view.members.size());
            out.commitSuccsByCluster.resize(view.members.size());

            std::size_t maxValIdx = precomp != nullptr ? precomp->maxValueIndex : 0;
            if (precomp == nullptr && !graph.values().empty())
            {
                maxValIdx = graph.values().back().index;
            }

            std::vector<uint8_t> localExternalActivated;
            const std::vector<uint8_t> *externalActivatedPtr = nullptr;
            if (precomp != nullptr)
            {
                externalActivatedPtr = &precomp->externalActivatedByValueIndex;
            }
            else
            {
                localExternalActivated.assign(maxValIdx + 1, 0);
                for (const auto &node : rewrite.computeNodes)
                {
                    for (const auto opId : node.ops)
                    {
                        if (!isRegToMemIntentSliceFast(graph, opId))
                        {
                            continue;
                        }
                        const auto op = graph.getOperation(opId);
                        const auto indexValue = regToMemIntentSliceIndexValue(graph, op);
                        if (indexValue && !graph.valueDef(*indexValue).valid())
                        {
                            if (indexValue->index >= localExternalActivated.size())
                            {
                                localExternalActivated.resize(indexValue->index + 1, 0);
                            }
                            localExternalActivated[indexValue->index] = 1;
                        }
                    }
                }
                externalActivatedPtr = &localExternalActivated;
                maxValIdx = std::max(maxValIdx, localExternalActivated.size() > 0 ? localExternalActivated.size() - 1 : 0);
            }

            std::vector<uint32_t> valueToFanout(maxValIdx + 1, kInvalidActivitySupernodeId);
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
                        uint32_t fromCluster = kInvalidActivitySupernodeId;
                        if (!defOp.valid())
                        {
                            if (boundary.index >= externalActivatedPtr->size() ||
                                (*externalActivatedPtr)[boundary.index] == 0)
                            {
                                continue;
                            }
                        }
                        else if (defOp.index >= rewrite.computeNodeOfOp.size())
                        {
                            continue;
                        }
                        else
                        {
                            const uint32_t predNode = rewrite.computeNodeOfOp[defOp.index];
                            if (predNode == kInvalidActivitySupernodeId ||
                                predNode >= view.clusterOfNode.size())
                            {
                                continue;
                            }
                            fromCluster = view.clusterOfNode[predNode];
                        }
                        if (fromCluster == toCluster)
                        {
                            continue;
                        }
                        if (boundary.index >= valueToFanout.size())
                        {
                            valueToFanout.resize(boundary.index + 1, kInvalidActivitySupernodeId);
                        }
                        uint32_t fanoutId = valueToFanout[boundary.index];
                        if (fanoutId == kInvalidActivitySupernodeId)
                        {
                            fanoutId = static_cast<uint32_t>(out.valueFanouts.size());
                            valueToFanout[boundary.index] = fanoutId;
                            ClusterValueEdges::ValueFanout fanout;
                            fanout.sourceCluster = fromCluster;
                            out.valueFanouts.push_back(std::move(fanout));
                            out.fanoutValues.push_back(boundary);
                            if (fromCluster != kInvalidActivitySupernodeId &&
                                fromCluster < out.sourceValuesByCluster.size())
                            {
                                out.sourceValuesByCluster[fromCluster].push_back(fanoutId);
                            }
                        }
                        auto &targets = out.valueFanouts[fanoutId].targetClusters;
                        // toCluster iterates in strictly ascending order.
                        if (targets.empty() || targets.back() != toCluster)
                        {
                            targets.push_back(toCluster);
                            if (fromCluster != kInvalidActivitySupernodeId)
                            {
                                ++out.weights[packClusterPair(fromCluster, toCluster)];
                            }
                            if (toCluster < out.targetValuesByCluster.size())
                            {
                                out.targetValuesByCluster[toCluster].push_back(fanoutId);
                            }
                        }
                    }
                }
            }
            const uint32_t commitBase = static_cast<uint32_t>(view.members.size());
            for (uint32_t commitId = 0; commitId < rewrite.commitNodes.size(); ++commitId)
            {
                const auto &commit = rewrite.commitNodes[commitId];
                const uint32_t commitTarget = commitBase + commitId;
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
                    auto &succs = out.commitSuccsByCluster[fromCluster];
                    if (succs.empty() || succs.back() != commitTarget)
                    {
                        succs.push_back(commitTarget);
                    }
                }
            }
            for (auto &values : out.targetValuesByCluster)
            {
                std::sort(values.begin(), values.end());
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
                                                const wolvrix::lib::grh::Graph &graph,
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

            auto noteComputeFanout = [&](wolvrix::lib::grh::ValueId value, uint32_t from, uint32_t to) {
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
                                                 const wolvrix::lib::grh::Graph &graph,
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
            std::array<std::size_t, 128> defKindCounts{};
            std::array<std::size_t, 128> useKindCounts{};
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
                    const bool hasUseKind = !computeNode.ops.empty();
                    const auto useKind = hasUseKind ? graph.opKind(computeNode.ops.front())
                                                    : wolvrix::lib::grh::OperationKind::kConstant;
                    const auto useKindIdx = static_cast<std::size_t>(useKind);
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
                        const auto defKind = graph.opKind(defOp);
                        const auto defKindIdx = static_cast<std::size_t>(defKind);
                        if (defKindIdx < defKindCounts.size())
                        {
                            ++defKindCounts[defKindIdx];
                        }
                        else
                        {
                            ++boundaryDefKinds[std::string(wolvrix::lib::grh::toString(defKind))];
                        }
                        if (hasUseKind)
                        {
                            if (useKindIdx < useKindCounts.size())
                            {
                                ++useKindCounts[useKindIdx];
                            }
                            else
                            {
                                ++boundaryUseKinds[std::string(wolvrix::lib::grh::toString(useKind))];
                            }
                        }
                    }
                }
            }
            for (std::size_t k = 0; k < defKindCounts.size(); ++k)
            {
                if (defKindCounts[k] != 0)
                {
                    boundaryDefKinds[std::string(
                        wolvrix::lib::grh::toString(static_cast<wolvrix::lib::grh::OperationKind>(k)))] +=
                        defKindCounts[k];
                }
                if (useKindCounts[k] != 0)
                {
                    boundaryUseKinds[std::string(
                        wolvrix::lib::grh::toString(static_cast<wolvrix::lib::grh::OperationKind>(k)))] +=
                        useKindCounts[k];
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
                                            const wolvrix::lib::grh::Graph *graph)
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
                                  const wolvrix::lib::grh::Graph &graph)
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

            std::vector<uint32_t> rootToCluster(view.members.size(), kInvalidActivitySupernodeId);
            std::vector<std::vector<uint32_t>> out;
            out.reserve(view.members.size());
            for (uint32_t clusterId = 0; clusterId < view.members.size(); ++clusterId)
            {
                const uint32_t root = dsu.find(clusterId);
                uint32_t &dst = rootToCluster[root];
                if (dst == kInvalidActivitySupernodeId)
                {
                    dst = static_cast<uint32_t>(out.size());
                    out.push_back({});
                }
                out[dst].insert(out[dst].end(),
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
                              const wolvrix::lib::grh::Graph &graph,
                              const PrecomputedComputeBoundaries &precomp,
                              std::vector<uint32_t> &valueSeenStamp,
                              uint32_t &valueSeenEpoch)
        {
            const auto view = buildNodeClusterView(clusters, nodeDag, nodeCount);
            const std::size_t clusterCount = view.members.size();
            std::vector<uint32_t> singleSuccOf(clusterCount, kInvalidActivitySupernodeId);
            std::vector<uint8_t> isTargetOfOut1(clusterCount, 0);
            std::size_t out1Count = 0;
            for (uint32_t id = 0; id < clusterCount; ++id)
            {
                if (view.succs[id].size() == 1)
                {
                    const uint32_t succ = view.succs[id].front();
                    singleSuccOf[id] = succ;
                    if (succ < clusterCount)
                    {
                        isTargetOfOut1[succ] = 1;
                    }
                    ++out1Count;
                }
            }
            if (out1Count == 0)
            {
                return false;
            }

            std::vector<std::size_t> out1Weight(clusterCount, 0);
            for (uint32_t toCluster = 0; toCluster < clusterCount; ++toCluster)
            {
                if (!isTargetOfOut1[toCluster])
                {
                    continue;
                }
                if (++valueSeenEpoch == 0)
                {
                    std::fill(valueSeenStamp.begin(), valueSeenStamp.end(), 0);
                    valueSeenEpoch = 1;
                }
                for (const uint32_t nodeId : view.members[toCluster])
                {
                    if (nodeId + 1 >= precomp.nodeOffsets.size())
                    {
                        continue;
                    }
                    const uint32_t begin = precomp.nodeOffsets[nodeId];
                    const uint32_t end = precomp.nodeOffsets[nodeId + 1];
                    for (uint32_t e = begin; e < end; ++e)
                    {
                        const auto &entry = precomp.entries[e];
                        const uint32_t fromCluster = view.clusterOfNode[entry.predNode];
                        if (fromCluster == toCluster || fromCluster >= clusterCount ||
                            singleSuccOf[fromCluster] != toCluster)
                        {
                            continue;
                        }
                        if (valueSeenStamp[entry.valueIndex] != valueSeenEpoch)
                        {
                            valueSeenStamp[entry.valueIndex] = valueSeenEpoch;
                            ++out1Weight[fromCluster];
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
            candidates.reserve(out1Count);
            for (uint32_t id = 0; id < clusterCount; ++id)
            {
                const std::size_t weight = out1Weight[id];
                if (weight == 0)
                {
                    continue;
                }
                candidates.push_back(Candidate{id, singleSuccOf[id], weight});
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
            DisjointSet dsu(clusterCount);
            std::vector<std::size_t> sizes(clusterCount, 0);
            for (uint32_t id = 0; id < clusterCount; ++id)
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
            std::vector<uint32_t> rootToCluster(clusterCount, kInvalidActivitySupernodeId);
            std::vector<std::vector<uint32_t>> out;
            out.reserve(clusterCount);
            for (uint32_t id = 0; id < clusterCount; ++id)
            {
                const uint32_t root = dsu.find(id);
                uint32_t &dst = rootToCluster[root];
                if (dst == kInvalidActivitySupernodeId)
                {
                    dst = static_cast<uint32_t>(out.size());
                    out.push_back({});
                }
                out[dst].insert(out[dst].end(), view.members[id].begin(), view.members[id].end());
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
                             const wolvrix::lib::grh::Graph &graph,
                             const PrecomputedComputeBoundaries &precomp,
                             std::vector<uint32_t> &valueSeenStamp,
                             uint32_t &valueSeenEpoch)
        {
            const auto view = buildNodeClusterView(clusters, nodeDag, nodeCount);
            const std::size_t clusterCount = view.members.size();
            struct Candidate
            {
                uint32_t from = 0;
                uint32_t to = 0;
                std::size_t weight = 0;
            };
            std::vector<Candidate> candidates;
            candidates.reserve(clusterCount);
            for (uint32_t id = 0; id < clusterCount; ++id)
            {
                if (view.preds[id].size() != 1)
                {
                    continue;
                }
                const uint32_t pred = view.preds[id].front();
                if (++valueSeenEpoch == 0)
                {
                    std::fill(valueSeenStamp.begin(), valueSeenStamp.end(), 0);
                    valueSeenEpoch = 1;
                }
                std::size_t weight = 0;
                for (const uint32_t nodeId : view.members[id])
                {
                    if (nodeId + 1 >= precomp.nodeOffsets.size())
                    {
                        continue;
                    }
                    const uint32_t begin = precomp.nodeOffsets[nodeId];
                    const uint32_t end = precomp.nodeOffsets[nodeId + 1];
                    for (uint32_t e = begin; e < end; ++e)
                    {
                        const auto &entry = precomp.entries[e];
                        if (view.clusterOfNode[entry.predNode] != pred)
                        {
                            continue;
                        }
                        if (valueSeenStamp[entry.valueIndex] != valueSeenEpoch)
                        {
                            valueSeenStamp[entry.valueIndex] = valueSeenEpoch;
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
            DisjointSet dsu(clusterCount);
            std::vector<std::size_t> sizes(clusterCount, 0);
            for (uint32_t id = 0; id < clusterCount; ++id)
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
            std::vector<uint32_t> rootToCluster(clusterCount, kInvalidActivitySupernodeId);
            std::vector<std::vector<uint32_t>> out;
            out.reserve(clusterCount);
            for (uint32_t id = 0; id < clusterCount; ++id)
            {
                const uint32_t root = dsu.find(id);
                uint32_t &dst = rootToCluster[root];
                if (dst == kInvalidActivitySupernodeId)
                {
                    dst = static_cast<uint32_t>(out.size());
                    out.push_back({});
                }
                out[dst].insert(out[dst].end(), view.members[id].begin(), view.members[id].end());
            }
            out = canonicalizeNodeClusters(std::move(out), nodeTopoPos);
            if (!orderNodeClustersTopologically(out, nodeDag, nodeCount, &rewrite, &graph))
            {
                return false;
            }
            clusters = std::move(out);
            return true;
        }

        // Use the hottest observed member as a proxy for the cluster's
        // firing rate. The new partition may differ from the training graph.
        std::vector<double> clusterActivityRates(const NodeClusterView &view,
                                                 const ComputeRewriteBuild &rewrite,
                                                 const grh::Graph &graph,
                                                 const ActivityScheduleOptions &options)
        {
            if (!options.computeActivity) return {};
            std::vector<double> rates(view.members.size(), -1.0);
            for (std::size_t i = 0; i < view.members.size(); ++i)
            {
                for (const auto node : view.members[i])
                {
                    for (const auto op : rewrite.computeNodes[node].ops)
                    {
                        if (const auto rate = options.computeActivity(graph, op))
                        {
                            rates[i] = std::max(rates[i], std::min(*rate, 1.0));
                        }
                    }
                }
            }
            return rates;
        }

        std::vector<std::vector<uint32_t>> buildComputeSupernodeSegments(const NodeClusterView &view,
                                                                         const ClusterValueEdges &valueEdges,
                                                                         const std::vector<uint32_t> &nodeOpSizes,
                                                                         std::size_t maxNodes,
                                                                         const std::vector<double> *valueWeights,
                                                                         double segmentPenalty,
                                                                         const std::vector<double> &rates = {})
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
                double peakRate = 0.0;
                double separateWork = 0.0;
                std::size_t observedOps = 0;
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
                    // Track the additional work of waking colder clusters at
                    // the hottest rate in this segment. Update even when the
                    // preceding prefix is infeasible. Unknowns cost nothing.
                    if (!rates.empty() && rates[start] >= 0.0)
                    {
                        const auto ops = segmentSize(start, start + 1);
                        peakRate = std::max(peakRate, rates[start]);
                        observedOps += ops;
                        separateWork += rates[start] * ops;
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
                    const double excessWork = std::max(0.0, peakRate * observedOps - separateWork);
                    const double candidate = dp[start] + incomingActivationCost + segmentPenalty + excessWork;
                    if (candidate + 1e-12 < dp[end] ||
                        (std::fabs(candidate - dp[end]) <= 1e-12 && (end - start) > (end - prev[end])))
                    {
                        dp[end] = candidate;
                        prev[end] = start;
                    }
                }
                if (dp[end] == kInf)
                {
                    dp[end] = dp[end - 1] + segmentPenalty;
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

        struct PostDpPartitionMetrics
        {
            std::size_t computeBae = 0;
            std::size_t dagEdges = 0;
        };

        struct PostDpDagState
        {
            std::unordered_map<uint64_t, uint32_t> refs;
            std::size_t edges = 0;
        };

        std::vector<uint32_t> postDpSegmentOwners(
            const NodeClusterView &view,
            const std::vector<std::vector<uint32_t>> &segments)
        {
            std::vector<uint32_t> owners(view.members.size(), kInvalidActivitySupernodeId);
            for (uint32_t segmentId = 0; segmentId < segments.size(); ++segmentId)
            {
                for (const uint32_t clusterId : segments[segmentId])
                {
                    if (clusterId < owners.size())
                    {
                        owners[clusterId] = segmentId;
                    }
                }
            }
            return owners;
        }

        std::size_t recountPostDpComputeBae(const ClusterValueEdges &valueEdges,
                                            const std::vector<uint32_t> &ownerByCluster,
                                            std::size_t segmentCount)
        {
            std::vector<uint32_t> segmentSeen(segmentCount, 0);
            uint32_t stamp = 0;
            std::size_t total = 0;
            for (const auto &fanout : valueEdges.valueFanouts)
            {
                ++stamp;
                if (stamp == 0)
                {
                    std::fill(segmentSeen.begin(), segmentSeen.end(), 0);
                    stamp = 1;
                }
                const uint32_t sourceSegment =
                    fanout.sourceCluster < ownerByCluster.size()
                        ? ownerByCluster[fanout.sourceCluster]
                        : kInvalidActivitySupernodeId;
                for (const uint32_t targetCluster : fanout.targetClusters)
                {
                    const uint32_t targetSegment =
                        targetCluster < ownerByCluster.size()
                            ? ownerByCluster[targetCluster]
                            : kInvalidActivitySupernodeId;
                    if (targetSegment == kInvalidActivitySupernodeId ||
                        targetSegment >= segmentSeen.size() ||
                        (sourceSegment != kInvalidActivitySupernodeId &&
                         targetSegment == sourceSegment) ||
                        segmentSeen[targetSegment] == stamp)
                    {
                        continue;
                    }
                    segmentSeen[targetSegment] = stamp;
                    ++total;
                }
            }
            return total;
        }

        std::size_t recountPostDpComputeBoundaryValues(
            const ClusterValueEdges &valueEdges,
            const std::vector<uint32_t> &ownerByCluster)
        {
            std::size_t total = 0;
            for (const auto &fanout : valueEdges.valueFanouts)
            {
                const uint32_t sourceSegment =
                    fanout.sourceCluster < ownerByCluster.size()
                        ? ownerByCluster[fanout.sourceCluster]
                        : kInvalidActivitySupernodeId;
                if (sourceSegment == kInvalidActivitySupernodeId)
                {
                    continue;
                }
                const bool boundary = std::any_of(
                    fanout.targetClusters.begin(),
                    fanout.targetClusters.end(),
                    [&](uint32_t targetCluster)
                    {
                        return targetCluster < ownerByCluster.size() &&
                               ownerByCluster[targetCluster] != kInvalidActivitySupernodeId &&
                               ownerByCluster[targetCluster] != sourceSegment;
                    });
                total += boundary ? 1U : 0U;
            }
            return total;
        }

        PostDpDagState buildPostDpDagState(const NodeClusterView &view,
                                           const ClusterValueEdges &valueEdges,
                                           const std::vector<uint32_t> &ownerByCluster,
                                           std::size_t segmentCount)
        {
            PostDpDagState state;
            state.refs.reserve(valueEdges.weights.size() + view.members.size());
            const auto notePair = [&](uint32_t from, uint32_t to)
            {
                if (from == kInvalidActivitySupernodeId ||
                    to == kInvalidActivitySupernodeId ||
                    from == to)
                {
                    return;
                }
                auto [it, inserted] = state.refs.try_emplace(packClusterPair(from, to), 0);
                ++it->second;
                if (inserted)
                {
                    ++state.edges;
                }
            };
            for (uint32_t fromCluster = 0; fromCluster < view.succs.size(); ++fromCluster)
            {
                if (fromCluster >= ownerByCluster.size())
                {
                    continue;
                }
                for (const uint32_t toCluster : view.succs[fromCluster])
                {
                    if (toCluster < ownerByCluster.size())
                    {
                        notePair(ownerByCluster[fromCluster], ownerByCluster[toCluster]);
                    }
                }
            }
            const uint32_t clusterCount = static_cast<uint32_t>(view.members.size());
            for (uint32_t fromCluster = 0;
                 fromCluster < valueEdges.commitSuccsByCluster.size();
                 ++fromCluster)
            {
                if (fromCluster >= ownerByCluster.size())
                {
                    continue;
                }
                for (const uint32_t rawCommit : valueEdges.commitSuccsByCluster[fromCluster])
                {
                    if (rawCommit < clusterCount)
                    {
                        continue;
                    }
                    const uint32_t commitEndpoint =
                        static_cast<uint32_t>(segmentCount) + (rawCommit - clusterCount);
                    notePair(ownerByCluster[fromCluster], commitEndpoint);
                }
            }
            return state;
        }

        bool equalPostDpDagStates(const PostDpDagState &lhs, const PostDpDagState &rhs)
        {
            if (lhs.edges != rhs.edges || lhs.refs.size() != rhs.refs.size())
            {
                return false;
            }
            for (const auto &[pair, count] : lhs.refs)
            {
                const auto it = rhs.refs.find(pair);
                if (it == rhs.refs.end() || it->second != count)
                {
                    return false;
                }
            }
            return true;
        }

        bool equalPostDpDagSupport(const PostDpDagState &lhs,
                                   const PostDpDagState &rhs)
        {
            if (lhs.edges != rhs.edges || lhs.refs.size() != rhs.refs.size())
            {
                return false;
            }
            return std::all_of(
                lhs.refs.begin(),
                lhs.refs.end(),
                [&](const auto &entry)
                {
                    return rhs.refs.contains(entry.first);
                });
        }

        PostDpPartitionMetrics recountPostDpPartitionMetrics(
            const NodeClusterView &view,
            const ClusterValueEdges &valueEdges,
            const std::vector<std::vector<uint32_t>> &segments)
        {
            const std::vector<uint32_t> owners = postDpSegmentOwners(view, segments);
            return {
                .computeBae = recountPostDpComputeBae(valueEdges, owners, segments.size()),
                .dagEdges = buildPostDpDagState(view, valueEdges, owners, segments.size()).edges,
            };
        }

        bool partitionPolicyAccepts(std::string_view policy,
                                    const PostDpPartitionMetrics &baseline,
                                    const PostDpPartitionMetrics &current,
                                    const PostDpPartitionMetrics &candidate,
                                    std::size_t maxRegressionPpm)
        {
            const std::int64_t localBaeGain =
                static_cast<std::int64_t>(current.computeBae) -
                static_cast<std::int64_t>(candidate.computeBae);
            const std::int64_t localDagGain =
                static_cast<std::int64_t>(current.dagEdges) -
                static_cast<std::int64_t>(candidate.dagEdges);
            const std::int64_t globalBaeGain =
                static_cast<std::int64_t>(baseline.computeBae) -
                static_cast<std::int64_t>(candidate.computeBae);
            const std::int64_t globalDagGain =
                static_cast<std::int64_t>(baseline.dagEdges) -
                static_cast<std::int64_t>(candidate.dagEdges);
            const std::size_t baeRegressionBudget = static_cast<std::size_t>(
                (static_cast<unsigned __int128>(baseline.computeBae) * maxRegressionPpm) /
                1000000U);
            const std::size_t dagRegressionBudget = static_cast<std::size_t>(
                (static_cast<unsigned __int128>(baseline.dagEdges) * maxRegressionPpm) /
                1000000U);

            if (policy == "strict")
            {
                return localBaeGain >= 0 && localDagGain >= 0 &&
                       (localBaeGain > 0 || localDagGain > 0);
            }
            if (policy == "bae-budget")
            {
                return localBaeGain > 0 &&
                       candidate.dagEdges <= baseline.dagEdges + dagRegressionBudget;
            }
            if (policy == "balanced")
            {
                const __int128 localGain =
                    static_cast<__int128>(localBaeGain) *
                        std::max<std::size_t>(baseline.dagEdges, 1) +
                    static_cast<__int128>(localDagGain) *
                        std::max<std::size_t>(baseline.computeBae, 1);
                const __int128 globalGain =
                    static_cast<__int128>(globalBaeGain) *
                        std::max<std::size_t>(baseline.dagEdges, 1) +
                    static_cast<__int128>(globalDagGain) *
                        std::max<std::size_t>(baseline.computeBae, 1);
                return localGain > 0 && globalGain > 0 &&
                       candidate.computeBae <= baseline.computeBae + baeRegressionBudget &&
                       candidate.dagEdges <= baseline.dagEdges + dagRegressionBudget;
            }
            return false;
        }

        bool validateComputeSupernodeSegments(
            const NodeClusterView &view,
            const std::vector<std::vector<uint32_t>> &segments,
            const std::vector<uint32_t> &nodeOpSizes,
            std::size_t maxOps)
        {
            std::vector<uint8_t> seen(view.members.size(), 0U);
            for (const auto &segment : segments)
            {
                if (segment.empty())
                {
                    return false;
                }
                std::size_t segmentOps = 0;
                for (const uint32_t clusterId : segment)
                {
                    if (clusterId >= view.members.size() || seen[clusterId] != 0)
                    {
                        return false;
                    }
                    seen[clusterId] = 1U;
                    segmentOps += clusterOpSize(view.members[clusterId], nodeOpSizes);
                }
                if (segmentOps > maxOps)
                {
                    return false;
                }
            }
            return std::find(seen.begin(), seen.end(), uint8_t{0}) == seen.end();
        }

        bool validateClusterOrderPermutationAndTopo(
            const NodeClusterView &view,
            const std::vector<uint32_t> &order,
            std::vector<uint32_t> *positionOut = nullptr)
        {
            if (order.size() != view.members.size())
            {
                return false;
            }
            std::vector<uint32_t> position(order.size(), kInvalidActivitySupernodeId);
            for (uint32_t pos = 0; pos < order.size(); ++pos)
            {
                const uint32_t clusterId = order[pos];
                if (clusterId >= position.size() ||
                    position[clusterId] != kInvalidActivitySupernodeId)
                {
                    return false;
                }
                position[clusterId] = pos;
            }
            for (uint32_t from = 0; from < view.succs.size(); ++from)
            {
                for (const uint32_t to : view.succs[from])
                {
                    if (to >= position.size() || position[from] >= position[to])
                    {
                        return false;
                    }
                }
            }
            if (positionOut != nullptr)
            {
                *positionOut = std::move(position);
            }
            return true;
        }

        bool packKahnLevelClusters(
            std::vector<std::vector<uint32_t>> &clusters,
            NodeClusterView &view,
            ClusterValueEdges &valueEdges,
            std::vector<std::vector<uint32_t>> &segments,
            const std::vector<uint32_t> &nodeOpSizes,
            const ComputeRewriteBuild &rewrite,
            const wolvrix::lib::grh::Graph &graph,
            const ActivityScheduleOptions &options,
            std::size_t maxOps,
            std::size_t splitNodeMaxOps,
            ComputeNodeMaterializePerfStats &perf,
            std::string &error)
        {
            if (options.kahnLevelPackPolicy == "off")
            {
                return true;
            }

            perf.kahnLevelPackEvaluated = true;
            perf.kahnLevelPackBaselineSegments = segments.size();
            const PostDpPartitionMetrics baselineMetrics =
                recountPostDpPartitionMetrics(view, valueEdges, segments);
            perf.kahnLevelPackBeforeComputeBae = baselineMetrics.computeBae;
            perf.kahnLevelPackAfterComputeBae = baselineMetrics.computeBae;
            perf.kahnLevelPackBeforeDagEdges = baselineMetrics.dagEdges;
            perf.kahnLevelPackAfterDagEdges = baselineMetrics.dagEdges;
            perf.kahnLevelPackFinalTopoValid = true;

            const std::size_t clusterCount = view.members.size();
            if (clusterCount < 3 || segments.empty())
            {
                return true;
            }

            std::vector<std::size_t> clusterOps(clusterCount, 0);
            std::vector<uint8_t> locked(clusterCount, 0U);
            std::size_t totalOps = 0;
            for (uint32_t clusterId = 0; clusterId < clusterCount; ++clusterId)
            {
                clusterOps[clusterId] = clusterOpSize(view.members[clusterId], nodeOpSizes);
                totalOps += clusterOps[clusterId];
                if (clusterOps[clusterId] > maxOps)
                {
                    perf.kahnLevelPackSkippedOversize = true;
                    return true;
                }
                for (const uint32_t nodeId : view.members[clusterId])
                {
                    if (nodeId >= rewrite.computeNodes.size())
                    {
                        error = "activity-schedule Kahn-level pack found an invalid compute node";
                        return false;
                    }
                    const auto &node = rewrite.computeNodes[nodeId];
                    if (node.indivisible || !node.intentGroup.empty())
                    {
                        locked[clusterId] = 1U;
                    }
                    if (options.splitOversizeComputeNodes && splitNodeMaxOps != 0 &&
                        node.ops.size() > splitNodeMaxOps)
                    {
                        perf.kahnLevelPackSkippedSplitSensitive = true;
                        return true;
                    }
                }
            }
            perf.kahnLevelPackLockedClusters =
                std::count(locked.begin(), locked.end(), uint8_t{1});

            std::vector<uint32_t> indegree(clusterCount, 0);
            for (uint32_t from = 0; from < clusterCount; ++from)
            {
                for (const uint32_t to : view.succs[from])
                {
                    if (to >= clusterCount)
                    {
                        error = "activity-schedule Kahn-level pack found an invalid quotient edge";
                        return false;
                    }
                    ++indegree[to];
                }
            }
            std::set<uint32_t> ready;
            for (uint32_t clusterId = 0; clusterId < clusterCount; ++clusterId)
            {
                if (indegree[clusterId] == 0)
                {
                    ready.insert(clusterId);
                }
            }
            std::vector<uint32_t> level(clusterCount, 0);
            std::size_t visited = 0;
            while (!ready.empty())
            {
                const uint32_t clusterId = *ready.begin();
                ready.erase(ready.begin());
                ++visited;
                for (const uint32_t succ : view.succs[clusterId])
                {
                    level[succ] = std::max(level[succ], level[clusterId] + 1);
                    if (--indegree[succ] == 0)
                    {
                        ready.insert(succ);
                    }
                }
            }
            if (visited != clusterCount)
            {
                error = "activity-schedule Kahn-level pack found a cyclic quotient graph";
                return false;
            }
            const uint32_t levelCount =
                *std::max_element(level.begin(), level.end()) + 1;
            perf.kahnLevelPackLevels = levelCount;
            std::vector<std::vector<uint32_t>> levelSlots(levelCount);
            std::vector<uint32_t> slotRankByPosition(clusterCount, 0);
            for (uint32_t pos = 0; pos < clusterCount; ++pos)
            {
                const uint32_t clusterLevel = level[pos];
                slotRankByPosition[pos] =
                    static_cast<uint32_t>(levelSlots[clusterLevel].size());
                levelSlots[clusterLevel].push_back(pos);
            }

            std::size_t affinityReserve = 0;
            for (const auto &targetValues : valueEdges.targetValuesByCluster)
            {
                affinityReserve += targetValues.size();
            }
            std::unordered_map<uint64_t, std::size_t> affinityByPair;
            affinityByPair.reserve(affinityReserve + 1);
            std::vector<uint32_t> previousTargetByLevel(levelCount, 0);
            std::vector<uint32_t> previousTargetStamp(levelCount, 0);
            uint32_t fanoutStamp = 0;
            for (const auto &fanout : valueEdges.valueFanouts)
            {
                ++fanoutStamp;
                if (fanoutStamp == 0)
                {
                    std::fill(previousTargetStamp.begin(), previousTargetStamp.end(), 0);
                    fanoutStamp = 1;
                }
                bool sharedAtLevel = false;
                for (const uint32_t target : fanout.targetClusters)
                {
                    if (target >= clusterCount)
                    {
                        continue;
                    }
                    const uint32_t targetLevel = level[target];
                    if (previousTargetStamp[targetLevel] == fanoutStamp)
                    {
                        const uint32_t lhs = std::min(previousTargetByLevel[targetLevel], target);
                        const uint32_t rhs = std::max(previousTargetByLevel[targetLevel], target);
                        ++affinityByPair[packClusterPair(lhs, rhs)];
                        sharedAtLevel = true;
                    }
                    previousTargetByLevel[targetLevel] = target;
                    previousTargetStamp[targetLevel] = fanoutStamp;
                }
                if (sharedAtLevel)
                {
                    ++perf.kahnLevelPackSharedValues;
                }
            }
            perf.kahnLevelPackAffinityPairs = affinityByPair.size();

            struct Peer
            {
                uint32_t cluster = 0;
                std::size_t affinity = 0;
            };
            constexpr std::size_t kTopPeers = 32;
            std::vector<std::vector<Peer>> peers(clusterCount);
            for (const auto &[packed, affinity] : affinityByPair)
            {
                const uint32_t lhs = static_cast<uint32_t>(packed >> 32);
                const uint32_t rhs = static_cast<uint32_t>(packed);
                if (lhs >= clusterCount || rhs >= clusterCount || level[lhs] != level[rhs])
                {
                    continue;
                }
                peers[lhs].push_back({rhs, affinity});
                peers[rhs].push_back({lhs, affinity});
            }
            for (auto &clusterPeers : peers)
            {
                std::sort(clusterPeers.begin(),
                          clusterPeers.end(),
                          [](const Peer &lhs, const Peer &rhs)
                          {
                              if (lhs.affinity != rhs.affinity)
                              {
                                  return lhs.affinity > rhs.affinity;
                              }
                              return lhs.cluster < rhs.cluster;
                          });
                if (clusterPeers.size() > kTopPeers)
                {
                    clusterPeers.resize(kTopPeers);
                }
            }

            struct Candidate
            {
                uint32_t cluster = 0;
                uint32_t peer = 0;
                std::size_t affinity = 0;
                uint32_t distance = 0;
                bool packsBaselineSegment = false;
            };
            constexpr std::size_t kCandidatesPerCluster = 4;
            const std::vector<uint32_t> baselineOwners =
                postDpSegmentOwners(view, segments);
            std::vector<Candidate> candidates;
            for (uint32_t clusterId = 0; clusterId < clusterCount; ++clusterId)
            {
                const uint32_t clusterRank = slotRankByPosition[clusterId];
                std::size_t added = 0;
                for (const Peer &peer : peers[clusterId])
                {
                    const uint32_t peerRank = slotRankByPosition[peer.cluster];
                    const uint32_t distance = clusterRank > peerRank
                                                  ? clusterRank - peerRank
                                                  : peerRank - clusterRank;
                    if (distance > 1)
                    {
                        const uint32_t destinationRank =
                            clusterRank < peerRank ? peerRank - 1 : peerRank + 1;
                        const auto &slots = levelSlots[level[clusterId]];
                        const uint32_t destinationPosition = slots[destinationRank];
                        const bool packsBaselineSegment =
                            destinationPosition < baselineOwners.size() &&
                            peer.cluster < baselineOwners.size() &&
                            baselineOwners[destinationPosition] == baselineOwners[peer.cluster];
                        candidates.push_back({clusterId,
                                              peer.cluster,
                                              peer.affinity,
                                              distance,
                                              packsBaselineSegment});
                        if (++added >= kCandidatesPerCluster)
                        {
                            break;
                        }
                    }
                }
            }
            std::sort(candidates.begin(),
                      candidates.end(),
                      [](const Candidate &lhs, const Candidate &rhs)
                      {
                          if (lhs.affinity != rhs.affinity)
                          {
                              return lhs.affinity > rhs.affinity;
                          }
                          if (lhs.packsBaselineSegment != rhs.packsBaselineSegment)
                          {
                              return lhs.packsBaselineSegment > rhs.packsBaselineSegment;
                          }
                          if (lhs.distance != rhs.distance)
                          {
                              return lhs.distance > rhs.distance;
                          }
                          if (lhs.cluster != rhs.cluster)
                          {
                              return lhs.cluster < rhs.cluster;
                          }
                          return lhs.peer < rhs.peer;
                      });
            perf.kahnLevelPackCandidates = candidates.size();
            if (candidates.empty())
            {
                return true;
            }

            const std::size_t movedOpBudget = static_cast<std::size_t>(
                (static_cast<unsigned __int128>(totalOps) *
                 options.kahnLevelPackMaxMovedOpPpm) /
                1000000U);
            std::vector<uint32_t> order(clusterCount, 0);
            std::iota(order.begin(), order.end(), 0U);
            std::vector<uint32_t> position = order;
            std::vector<uint8_t> moved(clusterCount, 0U);
            std::size_t movedClusters = 0;
            std::size_t movedOps = 0;

            const auto proposedPosition = [&](uint32_t clusterId,
                                              uint32_t lhs,
                                              uint32_t rhs)
            {
                if (clusterId == lhs)
                {
                    return position[rhs];
                }
                if (clusterId == rhs)
                {
                    return position[lhs];
                }
                return position[clusterId];
            };
            const auto swapPreservesTopo = [&](uint32_t lhs, uint32_t rhs)
            {
                const auto clusterPreservesTopo = [&](uint32_t clusterId)
                {
                    const uint32_t clusterPosition = proposedPosition(clusterId, lhs, rhs);
                    for (const uint32_t pred : view.preds[clusterId])
                    {
                        if (pred >= clusterCount ||
                            proposedPosition(pred, lhs, rhs) >= clusterPosition)
                        {
                            return false;
                        }
                    }
                    for (const uint32_t succ : view.succs[clusterId])
                    {
                        if (succ >= clusterCount ||
                            clusterPosition >= proposedPosition(succ, lhs, rhs))
                        {
                            return false;
                        }
                    }
                    return true;
                };
                return clusterPreservesTopo(lhs) && clusterPreservesTopo(rhs);
            };

            for (const Candidate &candidate : candidates)
            {
                if (movedClusters + 2 > options.kahnLevelPackMaxMoves)
                {
                    ++perf.kahnLevelPackRejectedBudget;
                    break;
                }
                if (candidate.cluster >= clusterCount || candidate.peer >= clusterCount ||
                    moved[candidate.cluster] != 0)
                {
                    continue;
                }
                const uint32_t clusterPosition = position[candidate.cluster];
                const uint32_t peerPosition = position[candidate.peer];
                if (level[candidate.cluster] != level[candidate.peer] ||
                    level[candidate.cluster] != level[order[clusterPosition]] ||
                    level[candidate.peer] != level[order[peerPosition]])
                {
                    error = "activity-schedule Kahn-level pack lost a level slot";
                    return false;
                }
                const uint32_t clusterRank = slotRankByPosition[clusterPosition];
                const uint32_t peerRank = slotRankByPosition[peerPosition];
                const uint32_t distance = clusterRank > peerRank
                                              ? clusterRank - peerRank
                                              : peerRank - clusterRank;
                if (distance <= 1)
                {
                    continue;
                }
                const uint32_t destinationRank =
                    clusterRank < peerRank ? peerRank - 1 : peerRank + 1;
                const auto &slots = levelSlots[level[candidate.cluster]];
                if (destinationRank >= slots.size())
                {
                    continue;
                }
                const uint32_t destinationPosition = slots[destinationRank];
                const uint32_t rhs = order[destinationPosition];
                if (rhs == candidate.cluster || rhs == candidate.peer || moved[rhs] != 0)
                {
                    continue;
                }
                if (locked[candidate.cluster] != 0 || locked[rhs] != 0)
                {
                    ++perf.kahnLevelPackRejectedLocked;
                    continue;
                }
                const std::size_t swapOps = clusterOps[candidate.cluster] + clusterOps[rhs];
                if (movedOps + swapOps > movedOpBudget)
                {
                    ++perf.kahnLevelPackRejectedBudget;
                    continue;
                }
                if (!swapPreservesTopo(candidate.cluster, rhs))
                {
                    ++perf.kahnLevelPackRejectedTopo;
                    continue;
                }
                std::swap(order[clusterPosition], order[destinationPosition]);
                position[candidate.cluster] = destinationPosition;
                position[rhs] = clusterPosition;
                moved[candidate.cluster] = 1U;
                moved[rhs] = 1U;
                movedClusters += 2;
                movedOps += swapOps;
                ++perf.kahnLevelPackSwaps;
            }

            if (perf.kahnLevelPackSwaps == 0)
            {
                return true;
            }
            std::vector<uint32_t> exactPosition;
            if (!validateClusterOrderPermutationAndTopo(view, order, &exactPosition))
            {
                ++perf.kahnLevelPackRejectedTopo;
                return true;
            }
            std::size_t exactMovedClusters = 0;
            std::size_t exactMovedOps = 0;
            for (uint32_t clusterId = 0; clusterId < clusterCount; ++clusterId)
            {
                if (exactPosition[clusterId] != clusterId)
                {
                    ++exactMovedClusters;
                    exactMovedOps += clusterOps[clusterId];
                }
            }
            if (exactMovedClusters != movedClusters || exactMovedOps != movedOps ||
                exactMovedClusters > options.kahnLevelPackMaxMoves ||
                exactMovedOps > movedOpBudget)
            {
                error = "activity-schedule Kahn-level pack moved-cluster budget mismatch";
                return false;
            }
            perf.kahnLevelPackMovedClusters = exactMovedClusters;
            perf.kahnLevelPackMovedOps = exactMovedOps;

            std::vector<std::vector<uint32_t>> candidateClusters;
            candidateClusters.reserve(clusterCount);
            for (const uint32_t clusterId : order)
            {
                candidateClusters.push_back(view.members[clusterId]);
            }
            NodeClusterView candidateView =
                buildNodeClusterView(candidateClusters, rewrite.computeDag, rewrite.computeNodes.size());
            ClusterValueEdges candidateValueEdges =
                buildClusterValueEdges(candidateView, rewrite, graph);
            std::vector<std::vector<uint32_t>> candidateSegments =
                buildComputeSupernodeSegments(candidateView,
                                              candidateValueEdges,
                                              nodeOpSizes,
                                              maxOps,
                                              nullptr,
                                              static_cast<double>(options.dpSegmentPenaltyPpm) /
                                                  1000000.0);
            perf.kahnLevelPackCandidateBuilt = true;
            perf.kahnLevelPackCandidateSegments = candidateSegments.size();
            if (candidateSegments.size() > segments.size())
            {
                ++perf.kahnLevelPackRejectedSegmentCount;
                return true;
            }
            if (!validateComputeSupernodeSegments(candidateView,
                                                  candidateSegments,
                                                  nodeOpSizes,
                                                  maxOps))
            {
                ++perf.kahnLevelPackRejectedSegmentShape;
                return true;
            }
            const PostDpPartitionMetrics candidateMetrics =
                recountPostDpPartitionMetrics(candidateView,
                                              candidateValueEdges,
                                              candidateSegments);
            perf.kahnLevelPackCandidateComputeBae = candidateMetrics.computeBae;
            perf.kahnLevelPackCandidateDagEdges = candidateMetrics.dagEdges;
            if (!partitionPolicyAccepts(options.kahnLevelPackPolicy,
                                        baselineMetrics,
                                        baselineMetrics,
                                        candidateMetrics,
                                        options.kahnLevelPackMaxRegressionPpm))
            {
                ++perf.kahnLevelPackRejectedPolicy;
                return true;
            }

            clusters = std::move(candidateClusters);
            view = std::move(candidateView);
            valueEdges = std::move(candidateValueEdges);
            segments = std::move(candidateSegments);
            perf.kahnLevelPackAfterComputeBae = candidateMetrics.computeBae;
            perf.kahnLevelPackAfterDagEdges = candidateMetrics.dagEdges;
            perf.kahnLevelPackAdopted = true;
            return true;
        }

        bool refinePostDpSegments(const NodeClusterView &view,
                                  const ClusterValueEdges &valueEdges,
                                  const std::vector<uint32_t> &nodeOpSizes,
                                  const ComputeRewriteBuild &rewrite,
                                  std::vector<std::vector<uint32_t>> &segments,
                                  const ActivityScheduleOptions &options,
                                  std::size_t maxOps,
                                  std::size_t splitNodeMaxOps,
                                  ComputeNodeMaterializePerfStats &perf,
                                  std::string &error)
        {
            if (options.postDpRefinePolicy == "off" || segments.empty())
            {
                return true;
            }

            std::vector<uint32_t> ownerByCluster = postDpSegmentOwners(view, segments);
            if (std::find(ownerByCluster.begin(),
                          ownerByCluster.end(),
                          kInvalidActivitySupernodeId) != ownerByCluster.end())
            {
                error = "activity-schedule post-DP refine found an unowned cluster";
                return false;
            }

            std::vector<std::size_t> clusterOps(view.members.size(), 0);
            std::vector<std::size_t> segmentOps(segments.size(), 0);
            std::size_t totalOps = 0;
            for (uint32_t clusterId = 0; clusterId < view.members.size(); ++clusterId)
            {
                clusterOps[clusterId] = clusterOpSize(view.members[clusterId], nodeOpSizes);
                totalOps += clusterOps[clusterId];
                segmentOps[ownerByCluster[clusterId]] += clusterOps[clusterId];
            }

            std::vector<uint8_t> locked(view.members.size(), 0);
            std::vector<uint8_t> splitSensitive(view.members.size(), 0);
            for (uint32_t clusterId = 0; clusterId < view.members.size(); ++clusterId)
            {
                bool lock = clusterOps[clusterId] > maxOps;
                for (const uint32_t nodeId : view.members[clusterId])
                {
                    if (nodeId >= rewrite.computeNodes.size())
                    {
                        lock = true;
                        break;
                    }
                    const auto &node = rewrite.computeNodes[nodeId];
                    if (node.indivisible || !node.intentGroup.empty())
                    {
                        lock = true;
                    }
                    if (options.splitOversizeComputeNodes && splitNodeMaxOps != 0 &&
                        node.ops.size() > splitNodeMaxOps)
                    {
                        lock = true;
                        splitSensitive[clusterId] = 1U;
                    }
                }
                locked[clusterId] = lock ? 1U : 0U;
            }
            std::vector<uint8_t> splitSensitiveSegments(segments.size(), 0);
            for (uint32_t clusterId = 0; clusterId < splitSensitive.size(); ++clusterId)
            {
                if (splitSensitive[clusterId] != 0 &&
                    ownerByCluster[clusterId] < splitSensitiveSegments.size())
                {
                    splitSensitiveSegments[ownerByCluster[clusterId]] = 1U;
                }
            }
            for (uint32_t clusterId = 0; clusterId < locked.size(); ++clusterId)
            {
                if (ownerByCluster[clusterId] < splitSensitiveSegments.size() &&
                    splitSensitiveSegments[ownerByCluster[clusterId]] != 0)
                {
                    locked[clusterId] = 1U;
                }
            }
            for (uint32_t clusterId = 0; clusterId < view.members.size(); ++clusterId)
            {
                if (clusterOps[clusterId] <= maxOps && splitSensitive[clusterId] == 0)
                {
                    continue;
                }
                for (const uint32_t pred : view.preds[clusterId])
                {
                    if (pred < locked.size())
                    {
                        locked[pred] = 1U;
                    }
                }
                for (const uint32_t succ : view.succs[clusterId])
                {
                    if (succ < locked.size())
                    {
                        locked[succ] = 1U;
                    }
                }
            }
            perf.postDpRefineLockedClusters =
                std::count(locked.begin(), locked.end(), uint8_t{1});

            const std::size_t movedOpBudget = static_cast<std::size_t>(
                (static_cast<unsigned __int128>(totalOps) *
                 options.postDpRefineMaxMovedOpPpm) /
                1000000U);
            std::vector<uint8_t> moved(view.members.size(), 0);
            std::size_t movedClusters = 0;

            const PostDpPartitionMetrics baselineMetrics =
                recountPostDpPartitionMetrics(view, valueEdges, segments);
            std::size_t currentBae = baselineMetrics.computeBae;
            PostDpDagState dagState =
                buildPostDpDagState(view, valueEdges, ownerByCluster, segments.size());
            const std::size_t baselineBae = baselineMetrics.computeBae;
            const std::size_t baselineDag = baselineMetrics.dagEdges;
            if (dagState.edges != baselineDag)
            {
                error = "activity-schedule post-DP refine baseline recount mismatch";
                return false;
            }
            perf.postDpRefineBeforeComputeBae = baselineBae;
            perf.postDpRefineBeforeDagEdges = baselineDag;
            perf.postDpRefineEvaluated = true;

            std::vector<uint32_t> valueSeen(valueEdges.valueFanouts.size(), 0);
            uint32_t valueStamp = 0;
            const auto nextStamp = [](std::vector<uint32_t> &seen, uint32_t &stamp)
            {
                ++stamp;
                if (stamp == 0)
                {
                    std::fill(seen.begin(), seen.end(), 0);
                    stamp = 1;
                }
                return stamp;
            };

            std::unordered_map<uint64_t, uint32_t> valueTargetSegmentRefs;
            valueTargetSegmentRefs.reserve(valueEdges.weights.size() * 2 + 1);
            std::vector<std::size_t> valueTargetDistinct(valueEdges.valueFanouts.size(), 0);
            for (uint32_t valueId = 0; valueId < valueEdges.valueFanouts.size(); ++valueId)
            {
                for (const uint32_t targetCluster : valueEdges.valueFanouts[valueId].targetClusters)
                {
                    if (targetCluster >= ownerByCluster.size())
                    {
                        continue;
                    }
                    const uint32_t targetSegment = ownerByCluster[targetCluster];
                    auto [it, inserted] = valueTargetSegmentRefs.try_emplace(
                        packClusterPair(valueId, targetSegment),
                        0);
                    ++it->second;
                    if (inserted)
                    {
                        ++valueTargetDistinct[valueId];
                    }
                }
            }

            const auto valueTargetSegmentCount = [&](uint32_t valueId, uint32_t segmentId)
            {
                if (segmentId == kInvalidActivitySupernodeId)
                {
                    return uint32_t{0};
                }
                const auto it = valueTargetSegmentRefs.find(packClusterPair(valueId, segmentId));
                return it == valueTargetSegmentRefs.end() ? uint32_t{0} : it->second;
            };

            const auto applyTargetClusterMove = [&](uint32_t clusterId,
                                                    uint32_t from,
                                                    uint32_t to)
            {
                if (from == to || clusterId >= valueEdges.targetValuesByCluster.size())
                {
                    return;
                }
                for (const uint32_t valueId : valueEdges.targetValuesByCluster[clusterId])
                {
                    const uint64_t fromKey = packClusterPair(valueId, from);
                    const auto fromIt = valueTargetSegmentRefs.find(fromKey);
                    if (fromIt != valueTargetSegmentRefs.end())
                    {
                        if (--fromIt->second == 0)
                        {
                            valueTargetSegmentRefs.erase(fromIt);
                            --valueTargetDistinct[valueId];
                        }
                    }
                    const uint64_t toKey = packClusterPair(valueId, to);
                    auto [toIt, inserted] = valueTargetSegmentRefs.try_emplace(toKey, 0);
                    ++toIt->second;
                    if (inserted)
                    {
                        ++valueTargetDistinct[valueId];
                    }
                }
            };

            const uint32_t clusterCount = static_cast<uint32_t>(view.members.size());
            std::unordered_map<uint64_t, uint32_t> commitSegmentRefs;
            std::size_t commitCount = 0;
            for (uint32_t clusterId = 0;
                 clusterId < valueEdges.commitSuccsByCluster.size();
                 ++clusterId)
            {
                for (const uint32_t rawCommit : valueEdges.commitSuccsByCluster[clusterId])
                {
                    if (rawCommit < clusterCount)
                    {
                        continue;
                    }
                    const uint32_t commitId = rawCommit - clusterCount;
                    commitCount = std::max(commitCount,
                                           static_cast<std::size_t>(commitId) + 1);
                    ++commitSegmentRefs[packClusterPair(commitId,
                                                        ownerByCluster[clusterId])];
                }
            }
            const auto applyCommitClusterMove = [&](uint32_t clusterId,
                                                    uint32_t from,
                                                    uint32_t to)
            {
                if (from == to || clusterId >= valueEdges.commitSuccsByCluster.size())
                {
                    return;
                }
                for (const uint32_t rawCommit : valueEdges.commitSuccsByCluster[clusterId])
                {
                    if (rawCommit < clusterCount)
                    {
                        continue;
                    }
                    const uint32_t commitId = rawCommit - clusterCount;
                    const uint64_t fromKey = packClusterPair(commitId, from);
                    const auto fromIt = commitSegmentRefs.find(fromKey);
                    if (fromIt != commitSegmentRefs.end() && --fromIt->second == 0)
                    {
                        commitSegmentRefs.erase(fromIt);
                    }
                    ++commitSegmentRefs[packClusterPair(commitId, to)];
                }
            };

            struct ProposalEval
            {
                std::int64_t baeGain = 0;
                std::int64_t dagGain = 0;
                std::vector<std::pair<uint64_t, int32_t>> dagRefDeltas;
            };
            std::vector<uint64_t> logicalEdgeScratch;
            std::vector<std::pair<uint64_t, int32_t>> pairDeltaScratch;

            const auto ownerAfter = [&](uint32_t clusterId,
                                        uint32_t lhs,
                                        uint32_t lhsTo,
                                        uint32_t rhs,
                                        uint32_t rhsTo)
            {
                if (clusterId == lhs)
                {
                    return lhsTo;
                }
                if (clusterId == rhs)
                {
                    return rhsTo;
                }
                return clusterId < ownerByCluster.size()
                           ? ownerByCluster[clusterId]
                           : kInvalidActivitySupernodeId;
            };

            const auto valueTargetCountAfter = [&](uint32_t valueId,
                                                   uint32_t lhs,
                                                   uint32_t lhsTo,
                                                   uint32_t rhs,
                                                   uint32_t rhsTo)
            {
                if (valueId >= valueEdges.valueFanouts.size())
                {
                    return std::size_t{0};
                }
                const auto &fanout = valueEdges.valueFanouts[valueId];
                std::pair<uint32_t, int32_t> deltas[4];
                std::size_t deltaCount = 0;
                const auto addDelta = [&](uint32_t segmentId, int32_t delta)
                {
                    if (segmentId == kInvalidActivitySupernodeId)
                    {
                        return;
                    }
                    for (std::size_t i = 0; i < deltaCount; ++i)
                    {
                        if (deltas[i].first == segmentId)
                        {
                            deltas[i].second += delta;
                            return;
                        }
                    }
                    deltas[deltaCount++] = {segmentId, delta};
                };
                const auto noteTargetMove = [&](uint32_t clusterId, uint32_t destination)
                {
                    if (clusterId == kInvalidActivitySupernodeId ||
                        clusterId >= ownerByCluster.size() ||
                        !std::binary_search(fanout.targetClusters.begin(),
                                            fanout.targetClusters.end(),
                                            clusterId))
                    {
                        return;
                    }
                    addDelta(ownerByCluster[clusterId], -1);
                    addDelta(destination, 1);
                };
                noteTargetMove(lhs, lhsTo);
                noteTargetMove(rhs, rhsTo);

                std::int64_t distinct =
                    static_cast<std::int64_t>(valueTargetDistinct[valueId]);
                for (std::size_t i = 0; i < deltaCount; ++i)
                {
                    const std::int64_t before =
                        valueTargetSegmentCount(valueId, deltas[i].first);
                    const std::int64_t after = before + deltas[i].second;
                    distinct += static_cast<std::int64_t>(after > 0) -
                                static_cast<std::int64_t>(before > 0);
                }
                const uint32_t sourceSegment =
                    ownerAfter(fanout.sourceCluster, lhs, lhsTo, rhs, rhsTo);
                if (sourceSegment != kInvalidActivitySupernodeId)
                {
                    std::int64_t sourceTargets =
                        valueTargetSegmentCount(valueId, sourceSegment);
                    for (std::size_t i = 0; i < deltaCount; ++i)
                    {
                        if (deltas[i].first == sourceSegment)
                        {
                            sourceTargets += deltas[i].second;
                            break;
                        }
                    }
                    if (sourceTargets > 0)
                    {
                        --distinct;
                    }
                }
                return distinct < 0 ? std::size_t{0} : static_cast<std::size_t>(distinct);
            };

            const auto evaluateProposal = [&](uint32_t lhs,
                                              uint32_t lhsTo,
                                              uint32_t rhs,
                                              uint32_t rhsTo,
                                              bool keepDagDeltas)
            {
                ProposalEval eval;
                const uint32_t valueVisitStamp = nextStamp(valueSeen, valueStamp);
                const auto visitValue = [&](uint32_t valueId)
                {
                    if (valueId >= valueSeen.size() ||
                        valueSeen[valueId] == valueVisitStamp)
                    {
                        return;
                    }
                    valueSeen[valueId] = valueVisitStamp;
                    const std::size_t before = valueTargetCountAfter(
                        valueId,
                        kInvalidActivitySupernodeId,
                        kInvalidActivitySupernodeId,
                        kInvalidActivitySupernodeId,
                        kInvalidActivitySupernodeId);
                    const std::size_t after =
                        valueTargetCountAfter(valueId, lhs, lhsTo, rhs, rhsTo);
                    eval.baeGain += static_cast<std::int64_t>(before) -
                                    static_cast<std::int64_t>(after);
                };
                const auto visitClusterValues = [&](uint32_t clusterId)
                {
                    if (clusterId < valueEdges.sourceValuesByCluster.size())
                    {
                        for (const uint32_t valueId : valueEdges.sourceValuesByCluster[clusterId])
                        {
                            visitValue(valueId);
                        }
                    }
                    if (clusterId < valueEdges.targetValuesByCluster.size())
                    {
                        for (const uint32_t valueId : valueEdges.targetValuesByCluster[clusterId])
                        {
                            visitValue(valueId);
                        }
                    }
                };
                visitClusterValues(lhs);
                if (rhs != kInvalidActivitySupernodeId)
                {
                    visitClusterValues(rhs);
                }

                logicalEdgeScratch.clear();
                const auto visitClusterEdges = [&](uint32_t clusterId)
                {
                    if (clusterId >= view.members.size())
                    {
                        return;
                    }
                    for (const uint32_t pred : view.preds[clusterId])
                    {
                        logicalEdgeScratch.push_back(packClusterPair(pred, clusterId));
                    }
                    for (const uint32_t succ : view.succs[clusterId])
                    {
                        logicalEdgeScratch.push_back(packClusterPair(clusterId, succ));
                    }
                    if (clusterId < valueEdges.commitSuccsByCluster.size())
                    {
                        for (const uint32_t rawCommit : valueEdges.commitSuccsByCluster[clusterId])
                        {
                            logicalEdgeScratch.push_back(packClusterPair(clusterId, rawCommit));
                        }
                    }
                };
                visitClusterEdges(lhs);
                if (rhs != kInvalidActivitySupernodeId)
                {
                    visitClusterEdges(rhs);
                }
                std::sort(logicalEdgeScratch.begin(), logicalEdgeScratch.end());
                logicalEdgeScratch.erase(
                    std::unique(logicalEdgeScratch.begin(), logicalEdgeScratch.end()),
                    logicalEdgeScratch.end());

                pairDeltaScratch.clear();
                const uint32_t clusterCount = static_cast<uint32_t>(view.members.size());
                const auto quotientPair = [&](uint32_t fromCluster,
                                              uint32_t logicalTo,
                                              bool after) -> std::optional<uint64_t>
                {
                    const uint32_t from =
                        after ? ownerAfter(fromCluster, lhs, lhsTo, rhs, rhsTo)
                              : ownerByCluster[fromCluster];
                    uint32_t to = kInvalidActivitySupernodeId;
                    if (logicalTo < clusterCount)
                    {
                        to = after ? ownerAfter(logicalTo, lhs, lhsTo, rhs, rhsTo)
                                   : ownerByCluster[logicalTo];
                    }
                    else
                    {
                        to = static_cast<uint32_t>(segments.size()) +
                             (logicalTo - clusterCount);
                    }
                    if (from == kInvalidActivitySupernodeId ||
                        to == kInvalidActivitySupernodeId ||
                        from == to)
                    {
                        return std::nullopt;
                    }
                    return packClusterPair(from, to);
                };
                for (const uint64_t logical : logicalEdgeScratch)
                {
                    const uint32_t fromCluster = static_cast<uint32_t>(logical >> 32);
                    const uint32_t logicalTo = static_cast<uint32_t>(logical);
                    const auto before = quotientPair(fromCluster, logicalTo, false);
                    const auto after = quotientPair(fromCluster, logicalTo, true);
                    if (before == after)
                    {
                        continue;
                    }
                    if (before)
                    {
                        pairDeltaScratch.push_back({*before, -1});
                    }
                    if (after)
                    {
                        pairDeltaScratch.push_back({*after, 1});
                    }
                }
                std::sort(pairDeltaScratch.begin(),
                          pairDeltaScratch.end(),
                          [](const auto &lhsDelta, const auto &rhsDelta)
                          {
                              return lhsDelta.first < rhsDelta.first;
                          });
                std::int64_t afterEdges = static_cast<std::int64_t>(dagState.edges);
                for (std::size_t begin = 0; begin < pairDeltaScratch.size();)
                {
                    const uint64_t pair = pairDeltaScratch[begin].first;
                    int32_t delta = 0;
                    std::size_t end = begin;
                    while (end < pairDeltaScratch.size() &&
                           pairDeltaScratch[end].first == pair)
                    {
                        delta += pairDeltaScratch[end].second;
                        ++end;
                    }
                    if (delta == 0)
                    {
                        begin = end;
                        continue;
                    }
                    const auto it = dagState.refs.find(pair);
                    const std::int64_t beforeCount =
                        it == dagState.refs.end() ? 0 : it->second;
                    const std::int64_t afterCount = beforeCount + delta;
                    if (afterCount < 0)
                    {
                        eval.dagRefDeltas.clear();
                        eval.dagGain = std::numeric_limits<std::int64_t>::min();
                        return eval;
                    }
                    afterEdges += static_cast<std::int64_t>(afterCount > 0) -
                                  static_cast<std::int64_t>(beforeCount > 0);
                    if (keepDagDeltas)
                    {
                        eval.dagRefDeltas.push_back({pair, delta});
                    }
                    begin = end;
                }
                eval.dagGain = static_cast<std::int64_t>(dagState.edges) - afterEdges;
                return eval;
            };

            const auto proposalPreservesTopo = [&](uint32_t lhs,
                                                   uint32_t lhsTo,
                                                   uint32_t rhs,
                                                   uint32_t rhsTo)
            {
                const auto clusterOk = [&](uint32_t clusterId)
                {
                    if (clusterId >= view.members.size())
                    {
                        return false;
                    }
                    const uint32_t segment =
                        ownerAfter(clusterId, lhs, lhsTo, rhs, rhsTo);
                    if (segment == kInvalidActivitySupernodeId)
                    {
                        return false;
                    }
                    for (const uint32_t pred : view.preds[clusterId])
                    {
                        const uint32_t predSegment =
                            ownerAfter(pred, lhs, lhsTo, rhs, rhsTo);
                        if (predSegment == kInvalidActivitySupernodeId ||
                            (predSegment != segment && predSegment >= segment))
                        {
                            return false;
                        }
                    }
                    for (const uint32_t succ : view.succs[clusterId])
                    {
                        const uint32_t succSegment =
                            ownerAfter(succ, lhs, lhsTo, rhs, rhsTo);
                        if (succSegment == kInvalidActivitySupernodeId ||
                            (succSegment != segment && segment >= succSegment))
                        {
                            return false;
                        }
                    }
                    return true;
                };
                return clusterOk(lhs) &&
                       (rhs == kInvalidActivitySupernodeId || clusterOk(rhs));
            };

            const auto policyAccepts = [&](const ProposalEval &eval)
            {
                if (eval.dagGain == std::numeric_limits<std::int64_t>::min())
                {
                    return false;
                }
                const std::int64_t nextBae =
                    static_cast<std::int64_t>(currentBae) - eval.baeGain;
                const std::int64_t nextDag =
                    static_cast<std::int64_t>(dagState.edges) - eval.dagGain;
                if (nextBae < 0 || nextDag < 0)
                {
                    return false;
                }
                return partitionPolicyAccepts(
                    options.postDpRefinePolicy,
                    baselineMetrics,
                    PostDpPartitionMetrics{
                        .computeBae = currentBae,
                        .dagEdges = dagState.edges,
                    },
                    PostDpPartitionMetrics{
                        .computeBae = static_cast<std::size_t>(nextBae),
                        .dagEdges = static_cast<std::size_t>(nextDag),
                    },
                    options.postDpRefineMaxRegressionPpm);
            };

            const auto proposalScore = [&](const ProposalEval &eval)
            {
                return static_cast<long double>(eval.baeGain) /
                           std::max<std::size_t>(baselineBae, 1) +
                       static_cast<long double>(eval.dagGain) /
                           std::max<std::size_t>(baselineDag, 1);
            };

            const auto applyDagDeltas = [&](const ProposalEval &eval)
            {
                for (const auto &[pair, delta] : eval.dagRefDeltas)
                {
                    const auto it = dagState.refs.find(pair);
                    const uint32_t before =
                        it == dagState.refs.end() ? 0U : it->second;
                    const std::int64_t after = static_cast<std::int64_t>(before) + delta;
                    if (before == 0 && after > 0)
                    {
                        ++dagState.edges;
                    }
                    else if (before > 0 && after == 0)
                    {
                        --dagState.edges;
                    }
                    if (after == 0)
                    {
                        if (it != dagState.refs.end())
                        {
                            dagState.refs.erase(it);
                        }
                    }
                    else
                    {
                        dagState.refs[pair] = static_cast<uint32_t>(after);
                    }
                }
            };

            struct MoveCandidate
            {
                uint32_t cluster = 0;
                uint32_t from = 0;
                uint32_t to = 0;
                std::int64_t baeGain = 0;
                std::int64_t dagGain = 0;
                long double score = 0.0;
            };
            struct BlockedMove
            {
                uint32_t cluster = 0;
                uint32_t from = 0;
                uint32_t to = 0;
                std::size_t affinity = 0;
            };
            struct SwapCandidate
            {
                uint32_t lhs = 0;
                uint32_t rhs = 0;
                uint32_t lhsFrom = 0;
                uint32_t lhsTo = 0;
                std::int64_t baeGain = 0;
                std::int64_t dagGain = 0;
                long double score = 0.0;
            };

            constexpr std::size_t kTopDestinations = 16;
            constexpr std::size_t kTopPeerDestinations = 4;
            constexpr std::size_t kMaxBlockedMoves = 32768;
            constexpr std::size_t kMaxSwapCandidates = 65536;
            constexpr std::size_t kMaxSwapPairScans = 4 * 1024 * 1024;
            struct TopPeerDestinations
            {
                uint32_t segments[kTopPeerDestinations]{};
                uint32_t counts[kTopPeerDestinations]{};
                std::size_t size = 0;
            };
            const auto addTopPeer = [&](TopPeerDestinations &top,
                                        uint32_t segment,
                                        uint32_t count)
            {
                std::size_t position = 0;
                while (position < top.size &&
                       (top.counts[position] > count ||
                        (top.counts[position] == count &&
                         top.segments[position] < segment)))
                {
                    ++position;
                }
                if (position >= kTopPeerDestinations)
                {
                    return;
                }
                const std::size_t nextSize =
                    std::min<std::size_t>(top.size + 1, kTopPeerDestinations);
                for (std::size_t i = nextSize; i > position + 1; --i)
                {
                    top.segments[i - 1] = top.segments[i - 2];
                    top.counts[i - 1] = top.counts[i - 2];
                }
                top.segments[position] = segment;
                top.counts[position] = count;
                top.size = nextSize;
            };

            if (options.postDpRefinePolicy == "swap-probe")
            {
                auto &probe = perf.postDpSwapProbe;
                probe.evaluated = true;
                probe.boundaryValuesBefore =
                    recountPostDpComputeBoundaryValues(valueEdges, ownerByCluster);

                std::vector<TopPeerDestinations> valuePeers(
                    valueEdges.valueFanouts.size());
                for (const auto &[packed, count] : valueTargetSegmentRefs)
                {
                    const uint32_t valueId = static_cast<uint32_t>(packed >> 32);
                    const uint32_t segmentId = static_cast<uint32_t>(packed);
                    if (valueId < valuePeers.size())
                    {
                        addTopPeer(valuePeers[valueId], segmentId, count);
                    }
                }
                std::vector<TopPeerDestinations> commitPeers(commitCount);
                for (const auto &[packed, count] : commitSegmentRefs)
                {
                    const uint32_t commitId = static_cast<uint32_t>(packed >> 32);
                    const uint32_t segmentId = static_cast<uint32_t>(packed);
                    if (commitId < commitPeers.size())
                    {
                        addTopPeer(commitPeers[commitId], segmentId, count);
                    }
                }

                const auto affinityDestinations = [&](uint32_t clusterId)
                {
                    std::unordered_map<uint32_t, std::size_t> affinity;
                    if (clusterId >= ownerByCluster.size())
                    {
                        return std::vector<std::pair<uint32_t, std::size_t>>{};
                    }
                    const uint32_t from = ownerByCluster[clusterId];
                    const auto addDestination = [&](uint32_t destination,
                                                    std::size_t amount)
                    {
                        if (destination != kInvalidActivitySupernodeId &&
                            destination < segments.size() && destination != from &&
                            splitSensitiveSegments[destination] == 0)
                        {
                            affinity[destination] += amount;
                        }
                    };
                    const auto addValuePeers = [&](uint32_t valueId)
                    {
                        if (valueId >= valuePeers.size())
                        {
                            return;
                        }
                        const auto &peers = valuePeers[valueId];
                        for (std::size_t i = 0; i < peers.size; ++i)
                        {
                            addDestination(peers.segments[i], peers.counts[i]);
                        }
                    };
                    if (clusterId < valueEdges.sourceValuesByCluster.size())
                    {
                        for (const uint32_t valueId :
                             valueEdges.sourceValuesByCluster[clusterId])
                        {
                            addValuePeers(valueId);
                        }
                    }
                    if (clusterId < valueEdges.targetValuesByCluster.size())
                    {
                        for (const uint32_t valueId :
                             valueEdges.targetValuesByCluster[clusterId])
                        {
                            if (valueId >= valueEdges.valueFanouts.size())
                            {
                                continue;
                            }
                            const uint32_t sourceCluster =
                                valueEdges.valueFanouts[valueId].sourceCluster;
                            if (sourceCluster < ownerByCluster.size())
                            {
                                addDestination(ownerByCluster[sourceCluster], 1);
                            }
                            addValuePeers(valueId);
                        }
                    }
                    if (clusterId < valueEdges.commitSuccsByCluster.size())
                    {
                        for (const uint32_t rawCommit :
                             valueEdges.commitSuccsByCluster[clusterId])
                        {
                            if (rawCommit < clusterCount)
                            {
                                continue;
                            }
                            const uint32_t commitId = rawCommit - clusterCount;
                            if (commitId >= commitPeers.size())
                            {
                                continue;
                            }
                            const auto &peers = commitPeers[commitId];
                            for (std::size_t i = 0; i < peers.size; ++i)
                            {
                                addDestination(peers.segments[i], peers.counts[i]);
                            }
                        }
                    }
                    for (const uint32_t pred : view.preds[clusterId])
                    {
                        if (pred < ownerByCluster.size())
                        {
                            addDestination(ownerByCluster[pred], 1);
                        }
                    }
                    for (const uint32_t succ : view.succs[clusterId])
                    {
                        if (succ < ownerByCluster.size())
                        {
                            addDestination(ownerByCluster[succ], 1);
                        }
                    }
                    std::vector<std::pair<uint32_t, std::size_t>> destinations(
                        affinity.begin(), affinity.end());
                    std::sort(destinations.begin(),
                              destinations.end(),
                              [](const auto &lhs, const auto &rhs)
                              {
                                  if (lhs.second != rhs.second)
                                  {
                                      return lhs.second > rhs.second;
                                  }
                                  return lhs.first < rhs.first;
                              });
                    if (destinations.size() > kTopDestinations)
                    {
                        destinations.resize(kTopDestinations);
                    }
                    return destinations;
                };

                const auto blockedMoveBetter = [](const BlockedMove &lhs,
                                                  const BlockedMove &rhs)
                {
                    if (lhs.affinity != rhs.affinity)
                    {
                        return lhs.affinity > rhs.affinity;
                    }
                    if (lhs.cluster != rhs.cluster)
                    {
                        return lhs.cluster < rhs.cluster;
                    }
                    if (lhs.to != rhs.to)
                    {
                        return lhs.to < rhs.to;
                    }
                    return lhs.from < rhs.from;
                };
                std::set<BlockedMove, decltype(blockedMoveBetter)> blockedMoveTop(
                    blockedMoveBetter);
                if (options.postDpRefineMaxRounds != 0)
                {
                    for (uint32_t lhs = 0; lhs < view.members.size(); ++lhs)
                    {
                        if (locked[lhs] != 0)
                        {
                            continue;
                        }
                        const uint32_t from = ownerByCluster[lhs];
                        if (from >= segments.size())
                        {
                            continue;
                        }
                        for (const auto &[to, affinity] : affinityDestinations(lhs))
                        {
                            if (segments[from].size() > 1 &&
                                segmentOps[to] + clusterOps[lhs] <= maxOps)
                            {
                                continue;
                            }
                            ++probe.capacityBlockedSeeds;
                            const BlockedMove candidate{lhs, from, to, affinity};
                            if (blockedMoveTop.size() < kMaxBlockedMoves)
                            {
                                blockedMoveTop.insert(candidate);
                                continue;
                            }
                            ++probe.rejectedScanLimit;
                            const auto worst = std::prev(blockedMoveTop.end());
                            if (blockedMoveBetter(candidate, *worst))
                            {
                                blockedMoveTop.erase(worst);
                                blockedMoveTop.insert(candidate);
                            }
                        }
                    }
                }
                const std::vector<BlockedMove> blockedMoves(blockedMoveTop.begin(),
                                                            blockedMoveTop.end());

                struct SwapProbeCandidate
                {
                    uint32_t lhs = 0;
                    uint32_t rhs = 0;
                    uint32_t lhsFrom = 0;
                    uint32_t lhsTo = 0;
                    std::size_t clusterOps = 0;
                    std::size_t affinity = 0;
                    std::size_t baeGain = 0;
                };
                const auto proposalPreservesDagSupport = [&](const ProposalEval &eval)
                {
                    if (eval.dagGain == std::numeric_limits<std::int64_t>::min())
                    {
                        return false;
                    }
                    for (const auto &[pair, delta] : eval.dagRefDeltas)
                    {
                        const auto it = dagState.refs.find(pair);
                        const std::int64_t before =
                            it == dagState.refs.end() ? 0 : it->second;
                        const std::int64_t after = before + delta;
                        if (after < 0 || (before > 0) != (after > 0))
                        {
                            return false;
                        }
                    }
                    return true;
                };

                const auto swapCandidateBetter = [](const SwapProbeCandidate &lhs,
                                                    const SwapProbeCandidate &rhs)
                {
                    if (lhs.baeGain != rhs.baeGain)
                    {
                        return lhs.baeGain > rhs.baeGain;
                    }
                    if (lhs.affinity != rhs.affinity)
                    {
                        return lhs.affinity > rhs.affinity;
                    }
                    if (lhs.clusterOps != rhs.clusterOps)
                    {
                        return lhs.clusterOps < rhs.clusterOps;
                    }
                    if (lhs.lhs != rhs.lhs)
                    {
                        return lhs.lhs < rhs.lhs;
                    }
                    return lhs.rhs < rhs.rhs;
                };
                std::set<SwapProbeCandidate, decltype(swapCandidateBetter)> eligibleTop(
                    swapCandidateBetter);
                std::unordered_set<uint64_t> seenClusterPairs;
                seenClusterPairs.reserve(kMaxSwapCandidates * 2);
                std::size_t totalRhsPairs = 0;
                for (const auto &blocked : blockedMoves)
                {
                    if (blocked.to >= segments.size())
                    {
                        continue;
                    }
                    const std::size_t rhsCount = segments[blocked.to].size();
                    if (rhsCount > std::numeric_limits<std::size_t>::max() - totalRhsPairs)
                    {
                        totalRhsPairs = std::numeric_limits<std::size_t>::max();
                        break;
                    }
                    totalRhsPairs += rhsCount;
                }
                bool pairScanLimitReached = false;
                for (const auto &blocked : blockedMoves)
                {
                    if (blocked.cluster >= ownerByCluster.size() ||
                        blocked.to >= segments.size())
                    {
                        continue;
                    }
                    for (const uint32_t rhs : segments[blocked.to])
                    {
                        if (probe.enumeratedRhs >= kMaxSwapPairScans)
                        {
                            pairScanLimitReached = true;
                            break;
                        }
                        ++probe.enumeratedRhs;
                        if (rhs >= ownerByCluster.size() || rhs == blocked.cluster ||
                            locked[rhs] != 0 || splitSensitive[rhs] != 0)
                        {
                            ++probe.rejectedLocked;
                            continue;
                        }
                        if (clusterOps[blocked.cluster] != clusterOps[rhs])
                        {
                            ++probe.rejectedEqualLoad;
                            continue;
                        }
                        if (!proposalPreservesTopo(blocked.cluster,
                                                   blocked.to,
                                                   rhs,
                                                   blocked.from))
                        {
                            ++probe.rejectedTopo;
                            continue;
                        }
                        ProposalEval eval = evaluateProposal(blocked.cluster,
                                                             blocked.to,
                                                             rhs,
                                                             blocked.from,
                                                             true);
                        if (!proposalPreservesDagSupport(eval))
                        {
                            ++probe.rejectedDagSupport;
                            if (eval.dagGain == 0)
                            {
                                ++probe.rejectedDagSupportKey;
                            }
                            else
                            {
                                ++probe.rejectedDagEdgeCount;
                            }
                            continue;
                        }
                        if (eval.baeGain <= 0)
                        {
                            ++probe.rejectedNonpositiveBae;
                            continue;
                        }
                        const auto [pairLhs, pairRhs] =
                            std::minmax(blocked.cluster, rhs);
                        if (!seenClusterPairs.insert(packClusterPair(pairLhs, pairRhs)).second)
                        {
                            continue;
                        }
                        const SwapProbeCandidate candidate{
                            blocked.cluster,
                            rhs,
                            blocked.from,
                            blocked.to,
                            clusterOps[blocked.cluster],
                            blocked.affinity,
                            static_cast<std::size_t>(eval.baeGain),
                        };
                        if (eligibleTop.size() < kMaxSwapCandidates)
                        {
                            eligibleTop.insert(candidate);
                            continue;
                        }
                        ++probe.rejectedScanLimit;
                        const auto worst = std::prev(eligibleTop.end());
                        if (swapCandidateBetter(candidate, *worst))
                        {
                            eligibleTop.erase(worst);
                            eligibleTop.insert(candidate);
                        }
                    }
                    if (pairScanLimitReached)
                    {
                        break;
                    }
                }
                if (totalRhsPairs > probe.enumeratedRhs)
                {
                    const std::size_t skippedRhs = totalRhsPairs - probe.enumeratedRhs;
                    if (skippedRhs > std::numeric_limits<std::size_t>::max() -
                                         probe.rejectedScanLimit)
                    {
                        probe.rejectedScanLimit =
                            std::numeric_limits<std::size_t>::max();
                    }
                    else
                    {
                        probe.rejectedScanLimit += skippedRhs;
                    }
                }
                const std::vector<SwapProbeCandidate> eligible(eligibleTop.begin(),
                                                               eligibleTop.end());
                probe.rawEligible = eligible.size();
                for (const auto &candidate : eligible)
                {
                    probe.eligibleBaeGain += candidate.baeGain;
                    ++probe.eligibleByClusterOps[candidate.clusterOps];
                }
                perf.postDpRefineCandidates = probe.rawEligible;

                std::vector<uint8_t> selectedClusters(view.members.size(), 0U);
                std::vector<uint8_t> selectedSegments(segments.size(), 0U);
                std::vector<SwapProbeCandidate> selected;
                for (const auto &candidate : eligible)
                {
                    if (selectedClusters[candidate.lhs] != 0 ||
                        selectedClusters[candidate.rhs] != 0 ||
                        selectedSegments[candidate.lhsFrom] != 0 ||
                        selectedSegments[candidate.lhsTo] != 0)
                    {
                        ++probe.rejectedConflict;
                        continue;
                    }
                    const std::size_t movedOps = candidate.clusterOps * 2;
                    if (probe.selectedMovedClusters + 2 >
                            options.postDpRefineMaxMoves ||
                        probe.selectedMovedOps + movedOps > movedOpBudget)
                    {
                        ++probe.rejectedBudget;
                        continue;
                    }
                    selected.push_back(candidate);
                    selectedClusters[candidate.lhs] = 1U;
                    selectedClusters[candidate.rhs] = 1U;
                    selectedSegments[candidate.lhsFrom] = 1U;
                    selectedSegments[candidate.lhsTo] = 1U;
                    probe.selectedMovedClusters += 2;
                    probe.selectedMovedOps += movedOps;
                    probe.projectedBaeGain += candidate.baeGain;
                }
                probe.selected = selected.size();

                std::vector<std::vector<uint32_t>> candidateSegments = segments;
                for (const auto &candidate : selected)
                {
                    auto &fromMembers = candidateSegments[candidate.lhsFrom];
                    auto &toMembers = candidateSegments[candidate.lhsTo];
                    const auto lhsIt =
                        std::find(fromMembers.begin(), fromMembers.end(), candidate.lhs);
                    const auto rhsIt =
                        std::find(toMembers.begin(), toMembers.end(), candidate.rhs);
                    if (lhsIt == fromMembers.end() || rhsIt == toMembers.end())
                    {
                        continue;
                    }
                    *lhsIt = candidate.rhs;
                    *rhsIt = candidate.lhs;
                    std::sort(fromMembers.begin(), fromMembers.end());
                    std::sort(toMembers.begin(), toMembers.end());
                }

                const std::vector<uint32_t> candidateOwners =
                    postDpSegmentOwners(view, candidateSegments);
                probe.computeBaeCandidate = recountPostDpComputeBae(
                    valueEdges, candidateOwners, candidateSegments.size());
                probe.boundaryValuesCandidate =
                    recountPostDpComputeBoundaryValues(valueEdges, candidateOwners);
                const PostDpDagState candidateDag = buildPostDpDagState(
                    view, valueEdges, candidateOwners, candidateSegments.size());
                probe.dagEdgesCandidate = candidateDag.edges;
                probe.segmentCountValid = candidateSegments.size() == segments.size();
                std::vector<std::size_t> candidateSegmentOps(candidateSegments.size(), 0);
                for (uint32_t segmentId = 0; segmentId < candidateSegments.size(); ++segmentId)
                {
                    for (const uint32_t clusterId : candidateSegments[segmentId])
                    {
                        if (clusterId < clusterOps.size())
                        {
                            candidateSegmentOps[segmentId] += clusterOps[clusterId];
                        }
                    }
                }
                probe.segmentOpsValid = candidateSegmentOps == segmentOps;
                probe.segmentShapeValid = validateComputeSupernodeSegments(
                    view, candidateSegments, nodeOpSizes, maxOps);
                probe.dagSupportValid = equalPostDpDagSupport(dagState, candidateDag);
                probe.topoValid =
                    std::find(candidateOwners.begin(),
                              candidateOwners.end(),
                              kInvalidActivitySupernodeId) == candidateOwners.end();
                if (probe.topoValid)
                {
                    for (uint32_t fromCluster = 0;
                         fromCluster < view.succs.size() && probe.topoValid;
                         ++fromCluster)
                    {
                        for (const uint32_t toCluster : view.succs[fromCluster])
                        {
                            if (fromCluster >= candidateOwners.size() ||
                                toCluster >= candidateOwners.size())
                            {
                                probe.topoValid = false;
                                break;
                            }
                            const uint32_t from = candidateOwners[fromCluster];
                            const uint32_t to = candidateOwners[toCluster];
                            if (from != to && from >= to)
                            {
                                probe.topoValid = false;
                                break;
                            }
                        }
                    }
                }
                if (probe.computeBaeCandidate <= baselineBae)
                {
                    probe.actualBaeGain = baselineBae - probe.computeBaeCandidate;
                }
                probe.projectedActualValid =
                    probe.actualBaeGain == probe.projectedBaeGain;
                probe.valid = probe.segmentCountValid && probe.segmentOpsValid &&
                              probe.segmentShapeValid && probe.dagSupportValid &&
                              probe.topoValid && probe.projectedActualValid;

                perf.postDpRefineRounds =
                    options.postDpRefineMaxRounds == 0 ? 0 : 1;
                perf.postDpRefineAfterComputeBae = baselineBae;
                perf.postDpRefineAfterDagEdges = baselineDag;
                return true;
            }

            for (std::size_t round = 0;
                 round < options.postDpRefineMaxRounds &&
                 movedClusters < options.postDpRefineMaxMoves &&
                 perf.postDpRefineMovedOps < movedOpBudget;
                 ++round)
            {
                std::vector<TopPeerDestinations> valuePeers(
                    valueEdges.valueFanouts.size());
                for (const auto &[packed, count] : valueTargetSegmentRefs)
                {
                    const uint32_t valueId = static_cast<uint32_t>(packed >> 32);
                    const uint32_t segmentId = static_cast<uint32_t>(packed);
                    if (valueId < valuePeers.size())
                    {
                        addTopPeer(valuePeers[valueId], segmentId, count);
                    }
                }
                std::vector<TopPeerDestinations> commitPeers(commitCount);
                for (const auto &[packed, count] : commitSegmentRefs)
                {
                    const uint32_t commitId = static_cast<uint32_t>(packed >> 32);
                    const uint32_t segmentId = static_cast<uint32_t>(packed);
                    if (commitId < commitPeers.size())
                    {
                        addTopPeer(commitPeers[commitId], segmentId, count);
                    }
                }
                std::vector<MoveCandidate> candidates;
                std::vector<BlockedMove> blockedMoves;
                for (uint32_t clusterId = 0; clusterId < view.members.size(); ++clusterId)
                {
                    if (locked[clusterId] != 0 || moved[clusterId] != 0)
                    {
                        continue;
                    }
                    const uint32_t from = ownerByCluster[clusterId];
                    if (from >= segments.size())
                    {
                        continue;
                    }
                    std::optional<MoveCandidate> bestCandidate;
                    std::optional<BlockedMove> bestBlockedMove;
                    std::unordered_map<uint32_t, std::size_t> affinity;
                    const auto addDestination = [&](uint32_t destination, std::size_t amount)
                    {
                        if (destination != kInvalidActivitySupernodeId &&
                            destination < segments.size() && destination != from &&
                            splitSensitiveSegments[destination] == 0)
                        {
                            affinity[destination] += amount;
                        }
                    };
                    const auto addValuePeerDestinations = [&](uint32_t valueId)
                    {
                        if (valueId >= valuePeers.size())
                        {
                            return;
                        }
                        const auto &peers = valuePeers[valueId];
                        for (std::size_t i = 0; i < peers.size; ++i)
                        {
                            addDestination(peers.segments[i], peers.counts[i]);
                        }
                    };
                    for (const uint32_t valueId : valueEdges.sourceValuesByCluster[clusterId])
                    {
                        addValuePeerDestinations(valueId);
                    }
                    for (const uint32_t valueId : valueEdges.targetValuesByCluster[clusterId])
                    {
                        if (valueId >= valueEdges.valueFanouts.size())
                        {
                            continue;
                        }
                        const uint32_t sourceCluster =
                            valueEdges.valueFanouts[valueId].sourceCluster;
                        if (sourceCluster < ownerByCluster.size())
                        {
                            addDestination(ownerByCluster[sourceCluster], 1);
                        }
                        addValuePeerDestinations(valueId);
                    }
                    if (clusterId < valueEdges.commitSuccsByCluster.size())
                    {
                        for (const uint32_t rawCommit :
                             valueEdges.commitSuccsByCluster[clusterId])
                        {
                            if (rawCommit < clusterCount)
                            {
                                continue;
                            }
                            const uint32_t commitId = rawCommit - clusterCount;
                            if (commitId >= commitPeers.size())
                            {
                                continue;
                            }
                            const auto &peers = commitPeers[commitId];
                            for (std::size_t i = 0; i < peers.size; ++i)
                            {
                                addDestination(peers.segments[i], peers.counts[i]);
                            }
                        }
                    }
                    for (const uint32_t pred : view.preds[clusterId])
                    {
                        if (pred < ownerByCluster.size())
                        {
                            addDestination(ownerByCluster[pred], 1);
                        }
                    }
                    for (const uint32_t succ : view.succs[clusterId])
                    {
                        if (succ < ownerByCluster.size())
                        {
                            addDestination(ownerByCluster[succ], 1);
                        }
                    }
                    std::vector<std::pair<uint32_t, std::size_t>> destinations(
                        affinity.begin(), affinity.end());
                    std::sort(destinations.begin(),
                              destinations.end(),
                              [](const auto &lhs, const auto &rhs)
                              {
                                  if (lhs.second != rhs.second)
                                  {
                                      return lhs.second > rhs.second;
                                  }
                                  return lhs.first < rhs.first;
                              });
                    if (destinations.size() > kTopDestinations)
                    {
                        destinations.resize(kTopDestinations);
                    }
                    for (const auto &[to, score] : destinations)
                    {
                        if (!proposalPreservesTopo(clusterId,
                                                   to,
                                                   kInvalidActivitySupernodeId,
                                                   kInvalidActivitySupernodeId))
                        {
                            ++perf.postDpRefineRejectedTopo;
                            continue;
                        }
                        ProposalEval eval = evaluateProposal(
                            clusterId,
                            to,
                            kInvalidActivitySupernodeId,
                            kInvalidActivitySupernodeId,
                            false);
                        if (!policyAccepts(eval))
                        {
                            ++perf.postDpRefineRejectedPolicy;
                            continue;
                        }
                        if (segments[from].size() <= 1 ||
                            segmentOps[to] + clusterOps[clusterId] > maxOps)
                        {
                            ++perf.postDpRefineRejectedCapacity;
                            BlockedMove blocked{clusterId, from, to, score};
                            if (!bestBlockedMove ||
                                blocked.affinity > bestBlockedMove->affinity ||
                                (blocked.affinity == bestBlockedMove->affinity &&
                                 blocked.to < bestBlockedMove->to))
                            {
                                bestBlockedMove = blocked;
                            }
                            continue;
                        }
                        const long double scoreValue = proposalScore(eval);
                        MoveCandidate candidate{clusterId,
                                                from,
                                                to,
                                                eval.baeGain,
                                                eval.dagGain,
                                                scoreValue};
                        if (!bestCandidate ||
                            candidate.score > bestCandidate->score ||
                            (candidate.score == bestCandidate->score &&
                             (candidate.baeGain > bestCandidate->baeGain ||
                              (candidate.baeGain == bestCandidate->baeGain &&
                               (candidate.dagGain > bestCandidate->dagGain ||
                                (candidate.dagGain == bestCandidate->dagGain &&
                                 candidate.to < bestCandidate->to))))))
                        {
                            bestCandidate = candidate;
                        }
                    }
                    if (bestCandidate)
                    {
                        candidates.push_back(*bestCandidate);
                    }
                    if (bestBlockedMove)
                    {
                        blockedMoves.push_back(*bestBlockedMove);
                    }
                }
                perf.postDpRefineCandidates += candidates.size();
                std::sort(candidates.begin(),
                          candidates.end(),
                          [](const MoveCandidate &lhs, const MoveCandidate &rhs)
                          {
                              if (lhs.score != rhs.score)
                              {
                                  return lhs.score > rhs.score;
                              }
                              if (lhs.baeGain != rhs.baeGain)
                              {
                                  return lhs.baeGain > rhs.baeGain;
                              }
                              if (lhs.dagGain != rhs.dagGain)
                              {
                                  return lhs.dagGain > rhs.dagGain;
                              }
                              if (lhs.cluster != rhs.cluster)
                              {
                                  return lhs.cluster < rhs.cluster;
                              }
                              return lhs.to < rhs.to;
                          });
                std::sort(blockedMoves.begin(),
                          blockedMoves.end(),
                          [](const BlockedMove &lhs, const BlockedMove &rhs)
                          {
                              if (lhs.affinity != rhs.affinity)
                              {
                                  return lhs.affinity > rhs.affinity;
                              }
                              if (lhs.cluster != rhs.cluster)
                              {
                                  return lhs.cluster < rhs.cluster;
                              }
                              return lhs.to < rhs.to;
                          });
                if (blockedMoves.size() > kMaxBlockedMoves)
                {
                    blockedMoves.resize(kMaxBlockedMoves);
                }

                std::size_t acceptedThisRound = 0;
                for (const auto &candidate : candidates)
                {
                    const uint32_t clusterId = candidate.cluster;
                    if (movedClusters >= options.postDpRefineMaxMoves ||
                        moved[clusterId] != 0 ||
                        ownerByCluster[clusterId] != candidate.from ||
                        segmentOps[candidate.to] + clusterOps[clusterId] > maxOps ||
                        segments[candidate.from].size() <= 1 ||
                        perf.postDpRefineMovedOps + clusterOps[clusterId] > movedOpBudget)
                    {
                        continue;
                    }
                    if (!proposalPreservesTopo(clusterId,
                                               candidate.to,
                                               kInvalidActivitySupernodeId,
                                               kInvalidActivitySupernodeId))
                    {
                        ++perf.postDpRefineRejectedTopo;
                        continue;
                    }
                    ProposalEval eval = evaluateProposal(
                        clusterId,
                        candidate.to,
                        kInvalidActivitySupernodeId,
                        kInvalidActivitySupernodeId,
                        true);
                    if (!policyAccepts(eval))
                    {
                        ++perf.postDpRefineRejectedPolicy;
                        continue;
                    }
                    auto &fromMembers = segments[candidate.from];
                    const auto it = std::find(fromMembers.begin(), fromMembers.end(), clusterId);
                    if (it == fromMembers.end())
                    {
                        continue;
                    }
                    fromMembers.erase(it);
                    segments[candidate.to].push_back(clusterId);
                    std::sort(segments[candidate.to].begin(), segments[candidate.to].end());
                    applyTargetClusterMove(clusterId, candidate.from, candidate.to);
                    applyCommitClusterMove(clusterId, candidate.from, candidate.to);
                    ownerByCluster[clusterId] = candidate.to;
                    segmentOps[candidate.from] -= clusterOps[clusterId];
                    segmentOps[candidate.to] += clusterOps[clusterId];
                    applyDagDeltas(eval);
                    currentBae = static_cast<std::size_t>(
                        static_cast<std::int64_t>(currentBae) - eval.baeGain);
                    moved[clusterId] = 1U;
                    ++movedClusters;
                    ++perf.postDpRefineMoves;
                    perf.postDpRefineMovedOps += clusterOps[clusterId];
                    ++acceptedThisRound;
                }

                std::vector<SwapCandidate> swapCandidates;
                for (const auto &blocked : blockedMoves)
                {
                    const uint32_t lhs = blocked.cluster;
                    if (lhs >= ownerByCluster.size() || moved[lhs] != 0 ||
                        ownerByCluster[lhs] != blocked.from ||
                        blocked.to >= segments.size())
                    {
                        continue;
                    }
                    const std::size_t overflow =
                        segmentOps[blocked.to] + clusterOps[lhs] > maxOps
                            ? segmentOps[blocked.to] + clusterOps[lhs] - maxOps
                            : 0;
                    const std::size_t lhsFromAfter =
                        segmentOps[blocked.from] - clusterOps[lhs];
                    for (const uint32_t rhs : segments[blocked.to])
                    {
                        if (rhs >= ownerByCluster.size() || moved[rhs] != 0 ||
                            locked[rhs] != 0 || rhs == lhs ||
                            clusterOps[rhs] < overflow ||
                            lhsFromAfter + clusterOps[rhs] > maxOps)
                        {
                            continue;
                        }
                        if (!proposalPreservesTopo(lhs,
                                                   blocked.to,
                                                   rhs,
                                                   blocked.from))
                        {
                            ++perf.postDpRefineRejectedTopo;
                            continue;
                        }
                        ProposalEval eval = evaluateProposal(
                            lhs,
                            blocked.to,
                            rhs,
                            blocked.from,
                            false);
                        if (!policyAccepts(eval))
                        {
                            ++perf.postDpRefineRejectedPolicy;
                            continue;
                        }
                        const long double scoreValue = proposalScore(eval);
                        swapCandidates.push_back({lhs,
                                                  rhs,
                                                  blocked.from,
                                                  blocked.to,
                                                  eval.baeGain,
                                                  eval.dagGain,
                                                  scoreValue});
                        if (swapCandidates.size() >= kMaxSwapCandidates)
                        {
                            break;
                        }
                    }
                    if (swapCandidates.size() >= kMaxSwapCandidates)
                    {
                        break;
                    }
                }
                perf.postDpRefineCandidates += swapCandidates.size();
                std::sort(swapCandidates.begin(),
                          swapCandidates.end(),
                          [](const SwapCandidate &lhs, const SwapCandidate &rhs)
                          {
                              if (lhs.score != rhs.score)
                              {
                                  return lhs.score > rhs.score;
                              }
                              if (lhs.baeGain != rhs.baeGain)
                              {
                                  return lhs.baeGain > rhs.baeGain;
                              }
                              if (lhs.dagGain != rhs.dagGain)
                              {
                                  return lhs.dagGain > rhs.dagGain;
                              }
                              if (lhs.lhs != rhs.lhs)
                              {
                                  return lhs.lhs < rhs.lhs;
                              }
                              return lhs.rhs < rhs.rhs;
                          });
                for (const auto &candidate : swapCandidates)
                {
                    if (movedClusters + 2 > options.postDpRefineMaxMoves ||
                        moved[candidate.lhs] != 0 || moved[candidate.rhs] != 0 ||
                        ownerByCluster[candidate.lhs] != candidate.lhsFrom ||
                        ownerByCluster[candidate.rhs] != candidate.lhsTo ||
                        perf.postDpRefineMovedOps + clusterOps[candidate.lhs] +
                                clusterOps[candidate.rhs] >
                            movedOpBudget)
                    {
                        continue;
                    }
                    const std::size_t nextFromOps =
                        segmentOps[candidate.lhsFrom] - clusterOps[candidate.lhs] +
                        clusterOps[candidate.rhs];
                    const std::size_t nextToOps =
                        segmentOps[candidate.lhsTo] - clusterOps[candidate.rhs] +
                        clusterOps[candidate.lhs];
                    if (nextFromOps > maxOps || nextToOps > maxOps)
                    {
                        ++perf.postDpRefineRejectedCapacity;
                        continue;
                    }
                    if (!proposalPreservesTopo(candidate.lhs,
                                               candidate.lhsTo,
                                               candidate.rhs,
                                               candidate.lhsFrom))
                    {
                        ++perf.postDpRefineRejectedTopo;
                        continue;
                    }
                    ProposalEval eval = evaluateProposal(candidate.lhs,
                                                         candidate.lhsTo,
                                                         candidate.rhs,
                                                         candidate.lhsFrom,
                                                         true);
                    if (!policyAccepts(eval))
                    {
                        ++perf.postDpRefineRejectedPolicy;
                        continue;
                    }
                    auto &fromMembers = segments[candidate.lhsFrom];
                    auto &toMembers = segments[candidate.lhsTo];
                    const auto lhsIt =
                        std::find(fromMembers.begin(), fromMembers.end(), candidate.lhs);
                    const auto rhsIt =
                        std::find(toMembers.begin(), toMembers.end(), candidate.rhs);
                    if (lhsIt == fromMembers.end() || rhsIt == toMembers.end())
                    {
                        continue;
                    }
                    *lhsIt = candidate.rhs;
                    *rhsIt = candidate.lhs;
                    std::sort(fromMembers.begin(), fromMembers.end());
                    std::sort(toMembers.begin(), toMembers.end());
                    applyTargetClusterMove(candidate.lhs,
                                           candidate.lhsFrom,
                                           candidate.lhsTo);
                    applyTargetClusterMove(candidate.rhs,
                                           candidate.lhsTo,
                                           candidate.lhsFrom);
                    applyCommitClusterMove(candidate.lhs,
                                           candidate.lhsFrom,
                                           candidate.lhsTo);
                    applyCommitClusterMove(candidate.rhs,
                                           candidate.lhsTo,
                                           candidate.lhsFrom);
                    ownerByCluster[candidate.lhs] = candidate.lhsTo;
                    ownerByCluster[candidate.rhs] = candidate.lhsFrom;
                    segmentOps[candidate.lhsFrom] = nextFromOps;
                    segmentOps[candidate.lhsTo] = nextToOps;
                    applyDagDeltas(eval);
                    currentBae = static_cast<std::size_t>(
                        static_cast<std::int64_t>(currentBae) - eval.baeGain);
                    moved[candidate.lhs] = 1U;
                    moved[candidate.rhs] = 1U;
                    movedClusters += 2;
                    ++perf.postDpRefineSwaps;
                    perf.postDpRefineMovedOps +=
                        clusterOps[candidate.lhs] + clusterOps[candidate.rhs];
                    ++acceptedThisRound;
                }

                if (acceptedThisRound == 0)
                {
                    break;
                }
                ++perf.postDpRefineRounds;
                const std::size_t recountedBae =
                    recountPostDpComputeBae(valueEdges, ownerByCluster, segments.size());
                const PostDpDagState recountedDag =
                    buildPostDpDagState(view, valueEdges, ownerByCluster, segments.size());
                if (recountedBae != currentBae ||
                    !equalPostDpDagStates(recountedDag, dagState))
                {
                    error = "activity-schedule post-DP refine exact-delta recount mismatch";
                    return false;
                }
            }

            perf.postDpRefineAfterComputeBae = currentBae;
            perf.postDpRefineAfterDagEdges = dagState.edges;
            return true;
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

        struct LocalTopoScratch
        {
            std::vector<uint32_t> opIndexToLocal;
            std::vector<wolvrix::lib::grh::OperationId> uniqueOps;
            std::vector<std::vector<uint32_t>> outEdges;
            std::vector<uint32_t> indegree;
            std::vector<uint32_t> frontier;
            std::vector<uint32_t> nextFrontier;
        };

        bool topoSortLocalOpsFast(const wolvrix::lib::grh::Graph &graph,
                                  const std::vector<wolvrix::lib::grh::OperationId> &ops,
                                  std::vector<wolvrix::lib::grh::OperationId> &out,
                                  LocalTopoScratch &scratch,
                                  std::string &error)
        {
            out.clear();
            if (ops.empty())
            {
                return true;
            }
            scratch.uniqueOps.clear();
            scratch.uniqueOps.reserve(ops.size());
            for (const auto opId : ops)
            {
                if (opId.index >= scratch.opIndexToLocal.size())
                {
                    scratch.opIndexToLocal.resize(opId.index + 1, kInvalidActivitySupernodeId);
                }
                if (scratch.opIndexToLocal[opId.index] == kInvalidActivitySupernodeId)
                {
                    scratch.opIndexToLocal[opId.index] = static_cast<uint32_t>(scratch.uniqueOps.size());
                    scratch.uniqueOps.push_back(opId);
                }
            }
            const std::size_t n = scratch.uniqueOps.size();
            if (n < 2)
            {
                for (const auto opId : scratch.uniqueOps)
                {
                    scratch.opIndexToLocal[opId.index] = kInvalidActivitySupernodeId;
                }
                out = scratch.uniqueOps;
                return true;
            }

            if (scratch.outEdges.size() < n)
            {
                scratch.outEdges.resize(n);
            }
            for (std::size_t i = 0; i < n; ++i)
            {
                scratch.outEdges[i].clear();
            }
            scratch.indegree.assign(n, 0);

            for (uint32_t to = 0; to < n; ++to)
            {
                const auto opId = scratch.uniqueOps[to];
                for (const auto operand : graph.opOperands(opId))
                {
                    const auto defOp = graph.valueDef(operand);
                    if (!defOp.valid() || defOp.index >= scratch.opIndexToLocal.size())
                    {
                        continue;
                    }
                    const uint32_t from = scratch.opIndexToLocal[defOp.index];
                    if (from == kInvalidActivitySupernodeId || from == to)
                    {
                        continue;
                    }
                    auto &adj = scratch.outEdges[from];
                    if (adj.empty() || adj.back() != to)
                    {
                        adj.push_back(to);
                        ++scratch.indegree[to];
                    }
                }
            }

            for (const auto opId : scratch.uniqueOps)
            {
                scratch.opIndexToLocal[opId.index] = kInvalidActivitySupernodeId;
            }

            scratch.frontier.clear();
            for (uint32_t i = 0; i < n; ++i)
            {
                if (scratch.indegree[i] == 0)
                {
                    scratch.frontier.push_back(i);
                }
            }

            out.reserve(n);
            while (!scratch.frontier.empty())
            {
                std::sort(scratch.frontier.begin(),
                          scratch.frontier.end(),
                          [&](uint32_t lhs, uint32_t rhs)
                          {
                              return scratch.uniqueOps[lhs].index < scratch.uniqueOps[rhs].index;
                          });
                scratch.nextFrontier.clear();
                for (const uint32_t u : scratch.frontier)
                {
                    out.push_back(scratch.uniqueOps[u]);
                    for (const uint32_t v : scratch.outEdges[u])
                    {
                        if (--scratch.indegree[v] == 0)
                        {
                            scratch.nextFrontier.push_back(v);
                        }
                    }
                }
                scratch.frontier.swap(scratch.nextFrontier);
            }

            if (out.size() == n)
            {
                return true;
            }

            std::ostringstream oss;
            oss << "activity-schedule local op topo failed: graph contains a cycle"
                << " ops=" << n;
            const std::size_t limit = std::min<std::size_t>(n, 12);
            oss << " sample=[";
            for (std::size_t i = 0; i < limit; ++i)
            {
                if (i != 0)
                {
                    oss << ",";
                }
                oss << describeOp(graph, scratch.uniqueOps[i]);
            }
            if (n > limit)
            {
                oss << ",...";
            }
            oss << "]";
            error = oss.str();
            return false;
        }

        bool topoSortLocalOps(const wolvrix::lib::grh::Graph &graph,
                              const std::vector<wolvrix::lib::grh::OperationId> &ops,
                              std::vector<wolvrix::lib::grh::OperationId> &out,
                              std::string &error)
        {
            LocalTopoScratch scratch;
            return topoSortLocalOpsFast(graph, ops, out, scratch, error);
        }

        bool buildComputeNodeRewrite(wolvrix::lib::grh::Graph &graph,
                                     const ActivityScheduleOptions &options,
                                     const ActivityOpData &opData,
                                     std::vector<ActivityOpClass> &opClasses,
                                     const ValueCanonicalMap &canonicalValues,
                                     ComputeRewriteBuild &out,
                                     std::string &error,
                                     const ComputeRewriteBuild *fixedCommitPartition = nullptr)
        {
            out = ComputeRewriteBuild{};
            out.canonicalValues = canonicalValues;
            out.declaredValueComputeNodeBoundary = options.declaredValueComputeNodeBoundary;
            out.computeNodeOfOp.assign(opClasses.size(), kInvalidActivitySupernodeId);
            ComputeNodeBuilder builder(graph, options, opData, opClasses, out, error);

            if (!validateMemoryWritePriorityGroups(graph, error))
            {
                return false;
            }

            std::vector<uint32_t> intentNodeIds;
            for (auto &intentGroup : collectRegToMemIntentComputeGroups(graph, opClasses))
            {
                auto nodeId = builder.createIntentGroupNode(std::move(intentGroup.group), std::move(intentGroup.ops));
                if (!error.empty())
                {
                    return false;
                }
                if (nodeId)
                {
                    intentNodeIds.push_back(*nodeId);
                }
            }
            for (uint32_t nodeId : intentNodeIds)
            {
                if (!builder.processIntentGroupNode(nodeId))
                {
                    return false;
                }
            }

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
            if (fixedCommitPartition != nullptr)
            {
                using wolvrix::lib::grh::OperationId;
                using wolvrix::lib::grh::OperationIdHash;

                std::unordered_set<OperationId, OperationIdHash> candidateSinkOps;
                candidateSinkOps.reserve(sinkTopoPositions.size());
                for (const uint32_t topoPos : sinkTopoPositions)
                {
                    candidateSinkOps.insert(opData.topoOps[topoPos]);
                }
                std::unordered_set<OperationId, OperationIdHash> copiedSinkOps;
                copiedSinkOps.reserve(candidateSinkOps.size());
                std::vector<uint32_t> seenInputStamp;
                uint32_t seenInputEpoch = 0;
                for (std::size_t nodeIndex = 0;
                     nodeIndex < fixedCommitPartition->commitNodes.size();
                     ++nodeIndex)
                {
                    const auto &copied = fixedCommitPartition->commitNodes[nodeIndex];
                    std::vector<wolvrix::lib::grh::ValueId> rebuiltInputs;
                    if (++seenInputEpoch == 0)
                    {
                        std::fill(seenInputStamp.begin(), seenInputStamp.end(), 0);
                        seenInputEpoch = 1;
                    }
                    for (const OperationId opId : copied.ops)
                    {
                        if (!opId.valid() || opId.graph != graph.id() ||
                            opId.index >= opClasses.size() ||
                            opClasses[opId.index] != ActivityOpClass::Sink ||
                            candidateSinkOps.find(opId) == candidateSinkOps.end())
                        {
                            error = "activity-schedule fixed commit partition contains invalid or non-sink op node=" +
                                    std::to_string(nodeIndex) + " op=" +
                                    std::to_string(opId.index);
                            return false;
                        }
                        if (!copiedSinkOps.insert(opId).second)
                        {
                            error = "activity-schedule fixed commit partition contains duplicate sink op=" +
                                    std::to_string(opId.index);
                            return false;
                        }
                        for (const auto operand : graph.opOperands(opId))
                        {
                            if (operand.index >= seenInputStamp.size())
                            {
                                seenInputStamp.resize(operand.index + 1, 0);
                            }
                            if (seenInputStamp[operand.index] != seenInputEpoch)
                            {
                                seenInputStamp[operand.index] = seenInputEpoch;
                                rebuiltInputs.push_back(operand);
                            }
                        }
                    }
                    if (rebuiltInputs != copied.inputValues)
                    {
                        error = "activity-schedule fixed commit partition input values changed node=" +
                                std::to_string(nodeIndex) + " copied=" +
                                std::to_string(copied.inputValues.size()) + " rebuilt=" +
                                std::to_string(rebuiltInputs.size());
                        return false;
                    }
                }
                if (copiedSinkOps != candidateSinkOps)
                {
                    error = "activity-schedule fixed commit partition does not exactly cover candidate sinks copied=" +
                            std::to_string(copiedSinkOps.size()) + " candidate=" +
                            std::to_string(candidateSinkOps.size());
                    return false;
                }

                const auto normalizedFixedPartition = [&]()
                {
                    std::vector<std::vector<uint32_t>> partition;
                    partition.reserve(fixedCommitPartition->commitNodes.size());
                    for (const auto &node : fixedCommitPartition->commitNodes)
                    {
                        std::vector<uint32_t> ids;
                        ids.reserve(node.ops.size());
                        for (const OperationId opId : node.ops)
                        {
                            ids.push_back(opId.index);
                        }
                        std::sort(ids.begin(), ids.end());
                        partition.push_back(std::move(ids));
                    }
                    std::sort(partition.begin(), partition.end());
                    return partition;
                }();
                const auto normalizedCandidatePartition = [&]()
                {
                    std::vector<std::vector<uint32_t>> partition;
                    partition.reserve(sinkPartition.clusters.size());
                    for (const auto &cluster : sinkPartition.clusters)
                    {
                        std::vector<uint32_t> ids;
                        ids.reserve(cluster.size());
                        for (const uint32_t topoPos : cluster)
                        {
                            ids.push_back(opData.topoOps[topoPos].index);
                        }
                        std::sort(ids.begin(), ids.end());
                        partition.push_back(std::move(ids));
                    }
                    std::sort(partition.begin(), partition.end());
                    return partition;
                }();
                if (normalizedFixedPartition != normalizedCandidatePartition)
                {
                    error = "activity-schedule fixed commit partition violates candidate cap/event grouping";
                    return false;
                }

                out.commitNodes = fixedCommitPartition->commitNodes;
                out.stats.commitSinkOps = fixedCommitPartition->stats.commitSinkOps;
                out.stats.commitEventKeyRuns = fixedCommitPartition->stats.commitEventKeyRuns;
                out.stats.commitEventKeys = fixedCommitPartition->stats.commitEventKeys;
                out.stats.commitInputRootValues =
                    fixedCommitPartition->stats.commitInputRootValues;
            }
            else
            {
                out.stats.commitSinkOps = sinkTopoPositions.size();
                out.stats.commitEventKeyRuns = sinkPartition.clusters.size();
                {
                    std::unordered_set<std::string> uniqueEventKeys;
                    uniqueEventKeys.reserve(sinkTopoPositions.size());
                    for (const auto topoPos : sinkTopoPositions)
                    {
                        uniqueEventKeys.insert(
                            normalizedSinkEventKeyFast(graph, opData.topoOps[topoPos], &canonicalValues));
                    }
                    out.stats.commitEventKeys = uniqueEventKeys.size();
                }
                std::vector<uint32_t> seenInputStamp;
                uint32_t seenInputEpoch = 0;
                for (const auto &cluster : sinkPartition.clusters)
                {
                    CommitNode commit;
                    commit.ops.reserve(cluster.size());
                    if (++seenInputEpoch == 0)
                    {
                        std::fill(seenInputStamp.begin(), seenInputStamp.end(), 0);
                        seenInputEpoch = 1;
                    }
                    for (const auto topoPos : cluster)
                    {
                        const auto sinkOp = opData.topoOps[topoPos];
                        commit.ops.push_back(sinkOp);
                        for (const auto operand : graph.opOperands(sinkOp))
                        {
                            if (operand.index >= seenInputStamp.size())
                            {
                                seenInputStamp.resize(operand.index + 1, 0);
                            }
                            if (seenInputStamp[operand.index] != seenInputEpoch)
                            {
                                seenInputStamp[operand.index] = seenInputEpoch;
                                commit.inputValues.push_back(operand);
                                ++out.stats.commitInputRootValues;
                            }
                        }
                    }
                    out.commitNodes.push_back(std::move(commit));
                }
            }

            if (!stage_trace::directory().empty()) {
                auto trace = stage_trace::open("commit-roots.bin");
                stage_trace::word(trace, static_cast<uint32_t>(out.commitNodes.size()));
                for (const auto& node : out.commitNodes) {
                    stage_trace::ids(trace, node.ops);
                    stage_trace::ids(trace, node.inputValues);
                }
            }

            auto ensureRootValue = [&](wolvrix::lib::grh::ValueId value, bool commitRoot) {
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

            stage_trace::nodes(out.computeNodes, "nodes-created");
            if (!splitDeclaredCutComputeNodes(out, graph, opData))
            {
                error = "activity-schedule declared-value compute-node boundary invariant failed";
                return false;
            }

            stage_trace::nodes(out.computeNodes, "nodes-declared-split");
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
                    stage_trace::order(cycle, "cycle-" + std::to_string(cycleSplitIters));
                    if (cycleSplitIters < kMaxComputeNodeCycleSplitIters &&
                        splitCycleComputeNodesToSingletons(out, graph, opData, cycle))
                    {
                        ++cycleSplitIters;
                        stage_trace::nodes(out.computeNodes, "nodes-cycle-split-" + std::to_string(cycleSplitIters));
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
            stage_trace::nodes(out.computeNodes, "nodes-final");
            stage_trace::order(out.computeTopoOrder, "nodes-final-topo");
            out.stats.computeNodes = out.computeNodes.size();
            out.stats.computeNodeCycleSplitIters = cycleSplitIters;
            out.stats.computeNodeOpsTotal = 0;
            for (const auto &node : out.computeNodes)
            {
                out.stats.computeNodeOpsTotal += node.ops.size();
            }
            return true;
        }

        bool isCloneableLocalSharedComputeOpKind(wolvrix::lib::grh::OperationKind kind) noexcept
        {
            using wolvrix::lib::grh::OperationKind;
            switch (kind)
            {
            case OperationKind::kAdd:
            case OperationKind::kSub:
            case OperationKind::kEq:
            case OperationKind::kNe:
            case OperationKind::kCaseEq:
            case OperationKind::kCaseNe:
            case OperationKind::kWildcardEq:
            case OperationKind::kWildcardNe:
            case OperationKind::kLt:
            case OperationKind::kLe:
            case OperationKind::kGt:
            case OperationKind::kGe:
            case OperationKind::kAnd:
            case OperationKind::kOr:
            case OperationKind::kXor:
            case OperationKind::kXnor:
            case OperationKind::kNot:
            case OperationKind::kLogicAnd:
            case OperationKind::kLogicOr:
            case OperationKind::kLogicNot:
            case OperationKind::kReduceAnd:
            case OperationKind::kReduceOr:
            case OperationKind::kReduceXor:
            case OperationKind::kReduceNor:
            case OperationKind::kReduceNand:
            case OperationKind::kReduceXnor:
            case OperationKind::kShl:
            case OperationKind::kLShr:
            case OperationKind::kAShr:
            case OperationKind::kMux:
            case OperationKind::kAssign:
            case OperationKind::kConcat:
            case OperationKind::kReplicate:
            case OperationKind::kSliceStatic:
            case OperationKind::kSliceDynamic:
                return true;
            default:
                return false;
            }
        }

        bool hasLocalSharedCloneForbiddenAttr(const wolvrix::lib::grh::Operation &op)
        {
            for (const auto &attr : op.attrs())
            {
                if (std::string_view(attr.key).starts_with("regToMem.intent."))
                {
                    return true;
                }
            }
            return false;
        }

        struct LocalSharedComputeCloneStats
        {
            std::size_t scanned = 0;
            std::size_t eligible = 0;
            std::size_t planned = 0;
            std::size_t applied = 0;
            std::size_t rejectedKind = 0;
            std::size_t rejectedShape = 0;
            std::size_t rejectedWidth = 0;
            std::size_t rejectedFanout = 0;
            std::size_t rejectedConsumerNodes = 0;
            std::size_t rejectedIntent = 0;
            std::size_t rejectedSideEffect = 0;
            std::size_t rejectedDeclaredOrPort = 0;
            std::size_t rejectedOperand = 0;
            std::size_t rejectedCapacity = 0;
            std::size_t rejectedBudget = 0;
            std::size_t cloneLimit = 0;
        };

        struct LocalSharedComputeCommonOwnerProbeStats
        {
            using CountMap = ActivityScheduleSummaryStats::KindCountMap;

            std::size_t scanned = 0;
            std::size_t preUserGuardEligible = 0;
            std::size_t rejectedKind = 0;
            std::size_t rejectedShape = 0;
            std::size_t rejectedWidth = 0;
            std::size_t rejectedIntent = 0;
            std::size_t rejectedSideEffect = 0;
            std::size_t rejectedDeclaredOrPort = 0;
            std::size_t invalidOrNonComputeUser = 0;
            std::size_t distinctUserOpsNotTwo = 0;
            std::size_t consumerNodeCountZero = 0;
            std::size_t consumerNodeCountOne = 0;
            std::size_t consumerNodeCountTwo = 0;
            std::size_t consumerNodeCountMoreThanTwo = 0;
            std::size_t sourceOwnerInvalid = 0;
            std::size_t sourceOwnerIsConsumer = 0;
            std::size_t sourceOwnerThirdCommon = 0;
            std::size_t sourceOwnerThirdNonCommon = 0;
            std::size_t thirdCommonSingleton = 0;
            std::size_t thirdCommonMultiOp = 0;
            std::size_t thirdCommonSourceIntentOrIndivisible = 0;
            std::size_t thirdCommonLeftIntentOrIndivisible = 0;
            std::size_t thirdCommonRightIntentOrIndivisible = 0;
            std::size_t thirdCommonAnyIntentOrIndivisible = 0;
            std::size_t resultBoundaryBoth = 0;
            std::size_t resultBoundaryLeftOnly = 0;
            std::size_t resultBoundaryRightOnly = 0;
            std::size_t resultBoundaryNeither = 0;
            std::size_t operandLocalityBoth = 0;
            std::size_t operandLocalityLeftOnly = 0;
            std::size_t operandLocalityRightOnly = 0;
            std::size_t operandLocalityNeither = 0;
            std::size_t capacityBothPass = 0;
            std::size_t capacityLeftFail = 0;
            std::size_t capacityRightFail = 0;
            std::size_t capacityBothFail = 0;
            std::size_t exactEligible = 0;
            std::size_t projectedRemovedPairs = 0;
            CountMap thirdCommonByKind;
            CountMap thirdCommonByResultWidth;
            CountMap thirdCommonByOperandBits;
            CountMap thirdCommonByLeftHeadroom;
            CountMap thirdCommonByRightHeadroom;
            CountMap eligibleByKind;
            CountMap eligibleByResultWidth;
            CountMap eligibleByOperandBits;
        };

        std::string localSharedProbeSizeBucket(std::size_t value)
        {
            if (value == 0)
            {
                return "0";
            }
            if (value == 1)
            {
                return "1";
            }
            if (value <= 4)
            {
                return "2-4";
            }
            if (value <= 16)
            {
                return "5-16";
            }
            if (value <= 64)
            {
                return "17-64";
            }
            if (value <= 256)
            {
                return "65-256";
            }
            if (value <= 1024)
            {
                return "257-1024";
            }
            return ">1024";
        }

        bool localSharedProbeOperandAvailable(
            const wolvrix::lib::grh::Graph &graph,
            const std::vector<ActivityOpClass> &opClasses,
            const ComputeRewriteBuild &rewrite,
            uint32_t nodeId,
            wolvrix::lib::grh::ValueId operand)
        {
            if (nodeId >= rewrite.computeNodes.size())
            {
                return false;
            }
            const auto defOp = graph.valueDef(operand);
            if (defOp.valid() && defOp.index < opClasses.size() &&
                opClasses[defOp.index] == ActivityOpClass::Compute &&
                defOp.index < rewrite.computeNodeOfOp.size() &&
                rewrite.computeNodeOfOp[defOp.index] == nodeId)
            {
                return true;
            }
            return vectorContainsValue(rewrite.computeNodes[nodeId].boundaryInputs, operand);
        }

        std::size_t localSharedCloneEstimatedOpCost(
            wolvrix::lib::grh::OperationKind kind) noexcept
        {
            using wolvrix::lib::grh::OperationKind;
            switch (kind)
            {
            case OperationKind::kAssign:
            case OperationKind::kNot:
            case OperationKind::kLogicNot:
            case OperationKind::kReduceAnd:
            case OperationKind::kReduceOr:
            case OperationKind::kReduceXor:
            case OperationKind::kReduceNor:
            case OperationKind::kReduceNand:
            case OperationKind::kReduceXnor:
            case OperationKind::kSliceStatic:
            case OperationKind::kSliceDynamic:
                return 1;
            case OperationKind::kMux:
                return 3;
            default:
                return 2;
            }
        }

        struct LocalSharedComputeCommonOwnerCandidate
        {
            wolvrix::lib::grh::OperationId sourceOp;
            wolvrix::lib::grh::ValueId sourceValue;
            uint32_t sourceNode = kInvalidActivitySupernodeId;
            uint32_t leftNode = kInvalidActivitySupernodeId;
            uint32_t rightNode = kInvalidActivitySupernodeId;
            std::vector<wolvrix::lib::grh::ValueUser> leftUses;
            std::vector<wolvrix::lib::grh::ValueUser> rightUses;
            std::size_t estimatedOpCost = 0;
            std::size_t operandBits = 0;
            std::size_t resultWidth = 0;
            uint32_t sourceTopoPos = kInvalidActivitySupernodeId;
        };

        LocalSharedComputeCommonOwnerProbeStats probeLocalSharedComputeCommonOwners(
            const wolvrix::lib::grh::Graph &graph,
            const ActivityScheduleOptions &options,
            const ActivityOpData &opData,
            const std::vector<ActivityOpClass> &opClasses,
            const ComputeRewriteBuild &rewrite,
            std::vector<LocalSharedComputeCommonOwnerCandidate> *eligibleCandidates = nullptr)
        {
            using wolvrix::lib::grh::OperationId;
            using wolvrix::lib::grh::OperationIdHash;
            using wolvrix::lib::grh::ValueId;
            using wolvrix::lib::grh::ValueUser;

            LocalSharedComputeCommonOwnerProbeStats stats;
            const auto nodeRestricted = [](const ComputeNode &node)
            {
                return node.indivisible || !node.intentGroup.empty();
            };
            const auto classifySides = [](bool left,
                                          bool right,
                                          std::size_t &both,
                                          std::size_t &leftOnly,
                                          std::size_t &rightOnly,
                                          std::size_t &neither)
            {
                if (left && right)
                {
                    ++both;
                }
                else if (left)
                {
                    ++leftOnly;
                }
                else if (right)
                {
                    ++rightOnly;
                }
                else
                {
                    ++neither;
                }
            };

            for (const OperationId opId : opData.topoOps)
            {
                if (opId.index >= opClasses.size() ||
                    opClasses[opId.index] != ActivityOpClass::Compute)
                {
                    continue;
                }
                ++stats.scanned;
                if (!isCloneableLocalSharedComputeOpKind(graph.opKind(opId)))
                {
                    ++stats.rejectedKind;
                    continue;
                }
                const auto op = graph.getOperation(opId);
                if (opHasSideEffects(op))
                {
                    ++stats.rejectedSideEffect;
                    continue;
                }
                if (hasLocalSharedCloneForbiddenAttr(op))
                {
                    ++stats.rejectedIntent;
                    continue;
                }
                if (op.results().size() != 1)
                {
                    ++stats.rejectedShape;
                    continue;
                }
                const ValueId value = op.results().front();
                const auto valueInfo = graph.getValue(value);
                if (valueInfo.type() != wolvrix::lib::grh::ValueType::Logic ||
                    valueInfo.width() <= 0 ||
                    static_cast<std::size_t>(valueInfo.width()) >
                        options.localSharedComputeMaxWidth)
                {
                    ++stats.rejectedWidth;
                    continue;
                }
                if (isDeclaredValue(graph, value) || valueInfo.isInput() ||
                    valueInfo.isOutput() || valueInfo.isInout())
                {
                    ++stats.rejectedDeclaredOrPort;
                    continue;
                }
                ++stats.preUserGuardEligible;

                std::map<uint32_t, std::vector<ValueUser>> usesByNode;
                std::unordered_set<OperationId, OperationIdHash> uniqueUserOps;
                bool invalidUser = false;
                for (const auto &user : valueInfo.users())
                {
                    if (!user.operation.valid() || user.operation.index >= opClasses.size() ||
                        opClasses[user.operation.index] != ActivityOpClass::Compute ||
                        user.operation.index >= rewrite.computeNodeOfOp.size())
                    {
                        invalidUser = true;
                        continue;
                    }
                    const uint32_t nodeId = rewrite.computeNodeOfOp[user.operation.index];
                    if (nodeId == kInvalidActivitySupernodeId ||
                        nodeId >= rewrite.computeNodes.size())
                    {
                        invalidUser = true;
                        continue;
                    }
                    uniqueUserOps.insert(user.operation);
                    usesByNode[nodeId].push_back(user);
                }
                if (invalidUser)
                {
                    ++stats.invalidOrNonComputeUser;
                    continue;
                }
                switch (usesByNode.size())
                {
                case 0:
                    ++stats.consumerNodeCountZero;
                    break;
                case 1:
                    ++stats.consumerNodeCountOne;
                    break;
                case 2:
                    ++stats.consumerNodeCountTwo;
                    break;
                default:
                    ++stats.consumerNodeCountMoreThanTwo;
                    break;
                }
                if (uniqueUserOps.size() != 2)
                {
                    ++stats.distinctUserOpsNotTwo;
                    continue;
                }
                if (usesByNode.size() != 2)
                {
                    continue;
                }
                if (opId.index >= rewrite.computeNodeOfOp.size())
                {
                    ++stats.sourceOwnerInvalid;
                    continue;
                }
                const uint32_t sourceNode = rewrite.computeNodeOfOp[opId.index];
                if (sourceNode == kInvalidActivitySupernodeId ||
                    sourceNode >= rewrite.computeNodes.size())
                {
                    ++stats.sourceOwnerInvalid;
                    continue;
                }
                if (usesByNode.contains(sourceNode))
                {
                    ++stats.sourceOwnerIsConsumer;
                    continue;
                }
                const auto &sourceNodeInfo = rewrite.computeNodes[sourceNode];
                if (!sourceNodeInfo.commonExpr)
                {
                    ++stats.sourceOwnerThirdNonCommon;
                    continue;
                }
                ++stats.sourceOwnerThirdCommon;

                auto nodeIt = usesByNode.begin();
                const uint32_t leftNode = nodeIt->first;
                ++nodeIt;
                const uint32_t rightNode = nodeIt->first;
                const auto &leftNodeInfo = rewrite.computeNodes[leftNode];
                const auto &rightNodeInfo = rewrite.computeNodes[rightNode];
                const bool singleton = sourceNodeInfo.ops.size() == 1 &&
                                       sourceNodeInfo.ops.front() == opId;
                if (singleton)
                {
                    ++stats.thirdCommonSingleton;
                }
                else
                {
                    ++stats.thirdCommonMultiOp;
                }

                const bool sourceRestricted = nodeRestricted(sourceNodeInfo);
                const bool leftRestricted = nodeRestricted(leftNodeInfo);
                const bool rightRestricted = nodeRestricted(rightNodeInfo);
                stats.thirdCommonSourceIntentOrIndivisible += sourceRestricted ? 1 : 0;
                stats.thirdCommonLeftIntentOrIndivisible += leftRestricted ? 1 : 0;
                stats.thirdCommonRightIntentOrIndivisible += rightRestricted ? 1 : 0;
                stats.thirdCommonAnyIntentOrIndivisible +=
                    sourceRestricted || leftRestricted || rightRestricted ? 1 : 0;

                const bool resultBoundaryLeft =
                    vectorContainsValue(leftNodeInfo.boundaryInputs, value);
                const bool resultBoundaryRight =
                    vectorContainsValue(rightNodeInfo.boundaryInputs, value);
                classifySides(resultBoundaryLeft,
                              resultBoundaryRight,
                              stats.resultBoundaryBoth,
                              stats.resultBoundaryLeftOnly,
                              stats.resultBoundaryRightOnly,
                              stats.resultBoundaryNeither);

                bool operandsLocalLeft = true;
                bool operandsLocalRight = true;
                std::size_t operandBits = 0;
                for (const ValueId operand : op.operands())
                {
                    operandsLocalLeft &= localSharedProbeOperandAvailable(
                        graph, opClasses, rewrite, leftNode, operand);
                    operandsLocalRight &= localSharedProbeOperandAvailable(
                        graph, opClasses, rewrite, rightNode, operand);
                    const int32_t width = graph.getValue(operand).width();
                    if (width > 0)
                    {
                        const std::size_t add = static_cast<std::size_t>(width);
                        operandBits = add > std::numeric_limits<std::size_t>::max() - operandBits
                                          ? std::numeric_limits<std::size_t>::max()
                                          : operandBits + add;
                    }
                }
                classifySides(operandsLocalLeft,
                              operandsLocalRight,
                              stats.operandLocalityBoth,
                              stats.operandLocalityLeftOnly,
                              stats.operandLocalityRightOnly,
                              stats.operandLocalityNeither);

                const std::size_t maxNodeOps =
                    options.maxOpInComputeNode == 0
                        ? std::numeric_limits<std::size_t>::max()
                        : options.maxOpInComputeNode;
                const bool capacityLeft = leftNodeInfo.ops.size() < maxNodeOps;
                const bool capacityRight = rightNodeInfo.ops.size() < maxNodeOps;
                if (capacityLeft && capacityRight)
                {
                    ++stats.capacityBothPass;
                }
                else if (!capacityLeft && capacityRight)
                {
                    ++stats.capacityLeftFail;
                }
                else if (capacityLeft && !capacityRight)
                {
                    ++stats.capacityRightFail;
                }
                else
                {
                    ++stats.capacityBothFail;
                }

                const std::string kind(wolvrix::lib::grh::toString(op.kind()));
                const std::string resultWidth = widthBucket(
                    static_cast<std::size_t>(valueInfo.width()));
                const std::string operandBitsBucket = localSharedProbeSizeBucket(operandBits);
                const auto headroomBucket = [&](std::size_t nodeOps)
                {
                    return options.maxOpInComputeNode == 0
                               ? std::string("unlimited")
                               : localSharedProbeSizeBucket(
                                     nodeOps < options.maxOpInComputeNode
                                         ? options.maxOpInComputeNode - nodeOps
                                         : 0);
                };
                ++stats.thirdCommonByKind[kind];
                ++stats.thirdCommonByResultWidth[resultWidth];
                ++stats.thirdCommonByOperandBits[operandBitsBucket];
                ++stats.thirdCommonByLeftHeadroom[headroomBucket(leftNodeInfo.ops.size())];
                ++stats.thirdCommonByRightHeadroom[headroomBucket(rightNodeInfo.ops.size())];

                const bool exactEligible = singleton &&
                                           options.localSharedComputeMaxFanout >= 2 &&
                                           !sourceRestricted &&
                                           !leftRestricted &&
                                           !rightRestricted &&
                                           resultBoundaryLeft &&
                                           resultBoundaryRight &&
                                           operandsLocalLeft &&
                                           operandsLocalRight &&
                                           capacityLeft &&
                                           capacityRight;
                if (exactEligible)
                {
                    ++stats.exactEligible;
                    stats.projectedRemovedPairs += 2;
                    ++stats.eligibleByKind[kind];
                    ++stats.eligibleByResultWidth[resultWidth];
                    ++stats.eligibleByOperandBits[operandBitsBucket];
                    if (eligibleCandidates != nullptr)
                    {
                        LocalSharedComputeCommonOwnerCandidate candidate;
                        candidate.sourceOp = opId;
                        candidate.sourceValue = value;
                        candidate.sourceNode = sourceNode;
                        candidate.leftNode = leftNode;
                        candidate.rightNode = rightNode;
                        candidate.leftUses = usesByNode.at(leftNode);
                        candidate.rightUses = usesByNode.at(rightNode);
                        candidate.estimatedOpCost =
                            localSharedCloneEstimatedOpCost(op.kind());
                        candidate.operandBits = operandBits;
                        candidate.resultWidth =
                            static_cast<std::size_t>(valueInfo.width());
                        candidate.sourceTopoPos =
                            opId.index < opData.topoPosByOpIndex.size()
                                ? opData.topoPosByOpIndex[opId.index]
                                : kInvalidActivitySupernodeId;
                        eligibleCandidates->push_back(std::move(candidate));
                    }
                }
            }
            return stats;
        }

        struct LocalSharedComputeCommonOwnerCloneStats
        {
            std::size_t rawEligible = 0;
            std::size_t selected = 0;
            std::size_t applied = 0;
            std::size_t cloneLimit = 0;
            std::size_t rejectedBudget = 0;
            std::size_t rejectedCapacity = 0;
            std::size_t rejectedRole = 0;
            std::size_t rejectedDependency = 0;
            std::size_t rejectedStale = 0;
            std::size_t projectedRemovedPairs = 0;
            std::size_t actualLocalizedPairs = 0;
            std::size_t graphOpsBefore = 0;
            std::size_t graphValuesBefore = 0;
        };

        struct LocalSharedComputeCommonOwnerClonePlan
        {
            wolvrix::lib::grh::OperationId sourceOp;
            wolvrix::lib::grh::ValueId sourceValue;
            wolvrix::lib::grh::OperationId cloneOp;
            wolvrix::lib::grh::ValueId cloneValue;
            uint32_t originalTargetNode = kInvalidActivitySupernodeId;
            uint32_t cloneTargetNode = kInvalidActivitySupernodeId;
            std::vector<wolvrix::lib::grh::ValueUser> originalUses;
            std::vector<wolvrix::lib::grh::ValueUser> cloneUses;
            wolvrix::lib::grh::OperationKind kind;
            std::vector<wolvrix::lib::grh::ValueId> operands;
            std::vector<wolvrix::lib::grh::AttrKV> attrs;
            std::optional<wolvrix::lib::grh::SrcLoc> opSrcLoc;
            int32_t resultWidth = 0;
            bool resultSigned = false;
            wolvrix::lib::grh::ValueType resultType =
                wolvrix::lib::grh::ValueType::Logic;
            std::optional<wolvrix::lib::grh::SrcLoc> resultSrcLoc;
        };

        std::size_t localSharedCommonOwnerCloneLimit(
            const ActivityScheduleOptions &options,
            const ActivityOpData &opData,
            const std::vector<ActivityOpClass> &opClasses)
        {
            const std::uint64_t computeOps = static_cast<std::uint64_t>(std::count_if(
                opData.topoOps.begin(),
                opData.topoOps.end(),
                [&](wolvrix::lib::grh::OperationId opId)
                {
                    return opId.index < opClasses.size() &&
                           opClasses[opId.index] == ActivityOpClass::Compute;
                }));
            const std::uint64_t ppm = static_cast<std::uint64_t>(
                options.localSharedComputeCommonOwnerMaxClonedOpPpm);
            const bool overflow =
                ppm != 0 && computeOps > std::numeric_limits<std::uint64_t>::max() / ppm;
            const std::uint64_t numerator =
                overflow ? std::numeric_limits<std::uint64_t>::max() : computeOps * ppm;
            const std::uint64_t ppmLimit = numerator / 1000000ULL;
            const std::size_t boundedPpmLimit =
                ppmLimit > std::numeric_limits<std::size_t>::max()
                    ? std::numeric_limits<std::size_t>::max()
                    : static_cast<std::size_t>(ppmLimit);
            return std::min(options.localSharedComputeCommonOwnerMaxClones,
                            boundedPpmLimit);
        }

        bool applyLocalSharedComputeCommonOwnerClones(
            wolvrix::lib::grh::Graph &graph,
            const ActivityScheduleOptions &options,
            const ActivityOpData &opData,
            const std::vector<ActivityOpClass> &opClasses,
            const ComputeRewriteBuild &rewrite,
            std::vector<LocalSharedComputeCommonOwnerCandidate> candidates,
            LocalSharedComputeCommonOwnerCloneStats &stats,
            std::vector<LocalSharedComputeCommonOwnerClonePlan> &plans,
            std::string &error)
        {
            using wolvrix::lib::grh::OperationId;
            using wolvrix::lib::grh::OperationIdHash;
            using wolvrix::lib::grh::ValueId;

            stats = LocalSharedComputeCommonOwnerCloneStats{};
            plans.clear();
            stats.rawEligible = candidates.size();
            stats.cloneLimit = localSharedCommonOwnerCloneLimit(options, opData, opClasses);
            stats.graphOpsBefore = graph.operations().size();
            stats.graphValuesBefore = graph.values().size();

            std::vector<uint32_t> nodeTopoPos(rewrite.computeNodes.size(),
                                              kInvalidActivitySupernodeId);
            for (uint32_t pos = 0; pos < rewrite.computeTopoOrder.size(); ++pos)
            {
                const uint32_t nodeId = rewrite.computeTopoOrder[pos];
                if (nodeId < nodeTopoPos.size())
                {
                    nodeTopoPos[nodeId] = pos;
                }
            }
            const auto orderedTargets = [&](const LocalSharedComputeCommonOwnerCandidate &candidate)
            {
                const auto key = [&](uint32_t nodeId)
                {
                    return std::pair{
                        nodeId < nodeTopoPos.size() ? nodeTopoPos[nodeId]
                                                   : kInvalidActivitySupernodeId,
                        nodeId};
                };
                return key(candidate.leftNode) <= key(candidate.rightNode)
                           ? std::pair{candidate.leftNode, candidate.rightNode}
                           : std::pair{candidate.rightNode, candidate.leftNode};
            };
            std::stable_sort(
                candidates.begin(),
                candidates.end(),
                [&](const auto &lhs, const auto &rhs)
                {
                    const auto lhsTargets = orderedTargets(lhs);
                    const auto rhsTargets = orderedTargets(rhs);
                    return std::tuple{lhs.estimatedOpCost,
                                      lhs.operandBits,
                                      lhs.resultWidth,
                                      lhs.sourceTopoPos,
                                      lhs.sourceOp.index,
                                      lhsTargets.first,
                                      lhsTargets.second} <
                           std::tuple{rhs.estimatedOpCost,
                                      rhs.operandBits,
                                      rhs.resultWidth,
                                      rhs.sourceTopoPos,
                                      rhs.sourceOp.index,
                                      rhsTargets.first,
                                      rhsTargets.second};
                });

            std::vector<std::size_t> plannedAddsByNode(rewrite.computeNodes.size(), 0);
            std::unordered_set<uint32_t> selectedSourceNodes;
            std::unordered_set<uint32_t> selectedTargetNodes;
            std::unordered_set<OperationId, OperationIdHash> selectedSourceOps;
            std::unordered_set<OperationId, OperationIdHash> selectedUserOps;
            const std::size_t maxNodeOps =
                options.maxOpInComputeNode == 0
                    ? std::numeric_limits<std::size_t>::max()
                    : options.maxOpInComputeNode;

            for (const auto &candidate : candidates)
            {
                const auto [earlyNode, lateNode] = orderedTargets(candidate);
                if (selectedTargetNodes.contains(candidate.sourceNode) ||
                    selectedSourceNodes.contains(earlyNode) ||
                    selectedSourceNodes.contains(lateNode))
                {
                    ++stats.rejectedDependency;
                    continue;
                }
                std::unordered_set<OperationId, OperationIdHash> candidateUsers;
                for (const auto &use : candidate.leftUses)
                {
                    candidateUsers.insert(use.operation);
                }
                for (const auto &use : candidate.rightUses)
                {
                    candidateUsers.insert(use.operation);
                }
                bool roleConflict = selectedUserOps.contains(candidate.sourceOp);
                for (const OperationId userOp : candidateUsers)
                {
                    roleConflict |= selectedSourceOps.contains(userOp);
                }
                if (roleConflict)
                {
                    ++stats.rejectedRole;
                    continue;
                }
                const auto noCapacity = [&](uint32_t nodeId)
                {
                    return nodeId >= rewrite.computeNodes.size() ||
                           plannedAddsByNode[nodeId] >= maxNodeOps ||
                           rewrite.computeNodes[nodeId].ops.size() >=
                               maxNodeOps - plannedAddsByNode[nodeId];
                };
                if (noCapacity(earlyNode) || noCapacity(lateNode))
                {
                    ++stats.rejectedCapacity;
                    continue;
                }
                if (plans.size() >= stats.cloneLimit)
                {
                    ++stats.rejectedBudget;
                    continue;
                }

                const auto op = graph.getOperation(candidate.sourceOp);
                const auto value = graph.getValue(candidate.sourceValue);
                LocalSharedComputeCommonOwnerClonePlan plan;
                plan.sourceOp = candidate.sourceOp;
                plan.sourceValue = candidate.sourceValue;
                plan.originalTargetNode = earlyNode;
                plan.cloneTargetNode = lateNode;
                plan.originalUses = earlyNode == candidate.leftNode
                                        ? candidate.leftUses
                                        : candidate.rightUses;
                plan.cloneUses = lateNode == candidate.leftNode
                                     ? candidate.leftUses
                                     : candidate.rightUses;
                plan.kind = op.kind();
                plan.operands.assign(op.operands().begin(), op.operands().end());
                plan.attrs.assign(op.attrs().begin(), op.attrs().end());
                plan.opSrcLoc = op.srcLoc();
                plan.resultWidth = value.width();
                plan.resultSigned = value.isSigned();
                plan.resultType = value.type();
                plan.resultSrcLoc = value.srcLoc();
                plans.push_back(std::move(plan));
                ++plannedAddsByNode[earlyNode];
                ++plannedAddsByNode[lateNode];
                selectedSourceNodes.insert(candidate.sourceNode);
                selectedTargetNodes.insert(earlyNode);
                selectedTargetNodes.insert(lateNode);
                selectedSourceOps.insert(candidate.sourceOp);
                selectedUserOps.insert(candidateUsers.begin(), candidateUsers.end());
            }
            stats.selected = plans.size();
            stats.projectedRemovedPairs = plans.size() * 2;

            for (auto &plan : plans)
            {
                try
                {
                    plan.cloneOp = graph.createOperation(plan.kind, graph.makeInternalOpSym());
                    if (plan.opSrcLoc)
                    {
                        graph.setOpSrcLoc(plan.cloneOp, *plan.opSrcLoc);
                    }
                    for (const auto &attr : plan.attrs)
                    {
                        graph.setAttr(plan.cloneOp, attr.key, attr.value);
                    }
                    for (const ValueId operand : plan.operands)
                    {
                        graph.addOperand(plan.cloneOp, operand);
                    }
                    plan.cloneValue = graph.createValue(graph.makeInternalValSym(),
                                                        plan.resultWidth,
                                                        plan.resultSigned,
                                                        plan.resultType);
                    if (plan.resultSrcLoc)
                    {
                        graph.setValueSrcLoc(plan.cloneValue, *plan.resultSrcLoc);
                    }
                    graph.addResult(plan.cloneOp, plan.cloneValue);
                    for (const auto &use : plan.cloneUses)
                    {
                        const auto operands = graph.opOperands(use.operation);
                        if (use.operandIndex >= operands.size() ||
                            operands[use.operandIndex] != plan.sourceValue)
                        {
                            ++stats.rejectedStale;
                            error = "activity-schedule common-owner clone selected use became stale";
                            return false;
                        }
                        graph.replaceOperand(use.operation,
                                             use.operandIndex,
                                             plan.cloneValue);
                    }
                }
                catch (const std::exception &ex)
                {
                    error = "activity-schedule common-owner clone apply failed source=" +
                            describeOp(graph, plan.sourceOp) + ": " + ex.what();
                    return false;
                }
                ++stats.applied;
            }
            return true;
        }

        struct LocalSharedComputeCloneRecord
        {
            wolvrix::lib::grh::OperationId sourceOp;
            wolvrix::lib::grh::ValueId sourceValue;
            wolvrix::lib::grh::OperationId cloneOp;
            wolvrix::lib::grh::ValueId cloneValue;
            std::vector<wolvrix::lib::grh::OperationId> originalUsers;
            std::vector<wolvrix::lib::grh::OperationId> cloneUsers;
        };

        bool applyLocalSharedComputeClones(
            wolvrix::lib::grh::Graph &graph,
            const ActivityScheduleOptions &options,
            const ActivityOpData &opData,
            const std::vector<ActivityOpClass> &opClasses,
            const ComputeRewriteBuild &rewrite,
            LocalSharedComputeCloneStats &stats,
            std::vector<LocalSharedComputeCloneRecord> &records,
            std::string &error)
        {
            using wolvrix::lib::grh::OperationId;
            using wolvrix::lib::grh::OperationIdHash;
            using wolvrix::lib::grh::ValueId;
            using wolvrix::lib::grh::ValueUser;

            stats = LocalSharedComputeCloneStats{};
            records.clear();
            const std::uint64_t baselineComputeOpCount =
                static_cast<std::uint64_t>(std::count_if(
                    opData.topoOps.begin(),
                    opData.topoOps.end(),
                    [&](OperationId opId)
                    {
                        return opId.index < opClasses.size() &&
                               opClasses[opId.index] == ActivityOpClass::Compute;
                    }));
            const std::uint64_t clonePpm =
                static_cast<std::uint64_t>(options.localSharedComputeMaxClonedOpPpm);
            const bool ppmProductOverflows =
                clonePpm != 0 &&
                baselineComputeOpCount >
                    std::numeric_limits<std::uint64_t>::max() / clonePpm;
            const std::uint64_t ppmNumerator =
                ppmProductOverflows
                    ? std::numeric_limits<std::uint64_t>::max()
                    : baselineComputeOpCount * clonePpm;
            const std::uint64_t ppmLimit = ppmNumerator / 1000000ULL;
            stats.cloneLimit = std::min<std::size_t>(
                options.localSharedComputeMaxClones,
                ppmLimit > std::numeric_limits<std::size_t>::max()
                    ? std::numeric_limits<std::size_t>::max()
                    : static_cast<std::size_t>(ppmLimit));
            if (!options.enableLocalSharedCompute)
            {
                return true;
            }

            struct Plan
            {
                OperationId sourceOp;
                ValueId sourceValue;
                uint32_t cloneNode = kInvalidActivitySupernodeId;
                std::vector<ValueUser> originalUses;
                std::vector<ValueUser> cloneUses;
                wolvrix::lib::grh::OperationKind kind;
                std::vector<ValueId> operands;
                std::vector<wolvrix::lib::grh::AttrKV> attrs;
                std::optional<wolvrix::lib::grh::SrcLoc> opSrcLoc;
                int32_t resultWidth = 0;
                bool resultSigned = false;
                wolvrix::lib::grh::ValueType resultType =
                    wolvrix::lib::grh::ValueType::Logic;
                std::optional<wolvrix::lib::grh::SrcLoc> resultSrcLoc;
            };
            std::vector<Plan> plans;
            plans.reserve(stats.cloneLimit);
            std::vector<std::size_t> plannedAddsByNode(rewrite.computeNodes.size(), 0);

            for (const OperationId opId : opData.topoOps)
            {
                if (opId.index >= opClasses.size() ||
                    opClasses[opId.index] != ActivityOpClass::Compute)
                {
                    continue;
                }
                ++stats.scanned;
                if (!isCloneableLocalSharedComputeOpKind(graph.opKind(opId)))
                {
                    ++stats.rejectedKind;
                    continue;
                }
                const auto op = graph.getOperation(opId);
                if (opHasSideEffects(op))
                {
                    ++stats.rejectedSideEffect;
                    continue;
                }
                if (hasLocalSharedCloneForbiddenAttr(op))
                {
                    ++stats.rejectedIntent;
                    continue;
                }
                if (op.results().size() != 1)
                {
                    ++stats.rejectedShape;
                    continue;
                }
                const ValueId value = op.results().front();
                const auto valueInfo = graph.getValue(value);
                if (valueInfo.type() != wolvrix::lib::grh::ValueType::Logic ||
                    valueInfo.width() <= 0 ||
                    static_cast<std::size_t>(valueInfo.width()) >
                        options.localSharedComputeMaxWidth)
                {
                    ++stats.rejectedWidth;
                    continue;
                }
                if (isDeclaredValue(graph, value) || valueInfo.isInput() ||
                    valueInfo.isOutput() || valueInfo.isInout())
                {
                    ++stats.rejectedDeclaredOrPort;
                    continue;
                }

                const std::vector<ValueUser> users(valueInfo.users().begin(),
                                                   valueInfo.users().end());
                std::map<uint32_t, std::vector<ValueUser>> usesByNode;
                std::unordered_set<OperationId, OperationIdHash> uniqueUserOps;
                bool invalidUser = false;
                for (const auto &user : users)
                {
                    if (!user.operation.valid() || user.operation.index >= opClasses.size() ||
                        opClasses[user.operation.index] != ActivityOpClass::Compute ||
                        user.operation.index >= rewrite.computeNodeOfOp.size())
                    {
                        invalidUser = true;
                        break;
                    }
                    const uint32_t nodeId = rewrite.computeNodeOfOp[user.operation.index];
                    if (nodeId == kInvalidActivitySupernodeId ||
                        nodeId >= rewrite.computeNodes.size())
                    {
                        invalidUser = true;
                        break;
                    }
                    uniqueUserOps.insert(user.operation);
                    usesByNode[nodeId].push_back(user);
                }
                if (uniqueUserOps.size() < 2 ||
                    uniqueUserOps.size() > options.localSharedComputeMaxFanout)
                {
                    ++stats.rejectedFanout;
                    continue;
                }
                if (invalidUser || usesByNode.size() != 2)
                {
                    ++stats.rejectedConsumerNodes;
                    continue;
                }
                if (opId.index >= rewrite.computeNodeOfOp.size())
                {
                    ++stats.rejectedConsumerNodes;
                    continue;
                }
                const uint32_t sourceNode = rewrite.computeNodeOfOp[opId.index];
                if (sourceNode == kInvalidActivitySupernodeId ||
                    sourceNode >= rewrite.computeNodes.size() ||
                    usesByNode.find(sourceNode) == usesByNode.end())
                {
                    ++stats.rejectedConsumerNodes;
                    continue;
                }

                auto nodeIt = usesByNode.begin();
                const uint32_t firstNode = nodeIt->first;
                ++nodeIt;
                const uint32_t secondNode = nodeIt->first;
                const uint32_t cloneNode = sourceNode == firstNode ? secondNode : firstNode;
                const uint32_t originalNode = sourceNode;
                const auto &sourceNodeInfo = rewrite.computeNodes[sourceNode];
                const auto &cloneNodeInfo = rewrite.computeNodes[cloneNode];
                const auto &originalNodeInfo = rewrite.computeNodes[originalNode];
                if (sourceNodeInfo.indivisible || !sourceNodeInfo.intentGroup.empty() ||
                    cloneNodeInfo.indivisible || !cloneNodeInfo.intentGroup.empty() ||
                    originalNodeInfo.indivisible || !originalNodeInfo.intentGroup.empty())
                {
                    ++stats.rejectedIntent;
                    continue;
                }
                const std::size_t maxNodeOps =
                    options.maxOpInComputeNode == 0
                        ? std::numeric_limits<std::size_t>::max()
                        : options.maxOpInComputeNode;
                if (plannedAddsByNode[cloneNode] >= maxNodeOps ||
                    cloneNodeInfo.ops.size() > maxNodeOps - plannedAddsByNode[cloneNode] ||
                    cloneNodeInfo.ops.size() + plannedAddsByNode[cloneNode] >= maxNodeOps)
                {
                    ++stats.rejectedCapacity;
                    continue;
                }

                bool invalidOperand = false;
                for (const ValueId operand : op.operands())
                {
                    const OperationId defOp = graph.valueDef(operand);
                    bool local = false;
                    if (defOp.valid() && defOp.index < opClasses.size() &&
                        opClasses[defOp.index] == ActivityOpClass::Compute &&
                        defOp.index < rewrite.computeNodeOfOp.size())
                    {
                        local = rewrite.computeNodeOfOp[defOp.index] == cloneNode;
                    }
                    if (!local && !vectorContainsValue(cloneNodeInfo.boundaryInputs, operand))
                    {
                        invalidOperand = true;
                        break;
                    }
                }
                if (invalidOperand)
                {
                    ++stats.rejectedOperand;
                    continue;
                }

                ++stats.eligible;
                if (plans.size() >= stats.cloneLimit)
                {
                    ++stats.rejectedBudget;
                    continue;
                }
                Plan plan;
                plan.sourceOp = opId;
                plan.sourceValue = value;
                plan.cloneNode = cloneNode;
                plan.cloneUses = usesByNode.at(cloneNode);
                for (const auto &[nodeId, nodeUses] : usesByNode)
                {
                    if (nodeId != cloneNode)
                    {
                        plan.originalUses.insert(plan.originalUses.end(),
                                                 nodeUses.begin(),
                                                 nodeUses.end());
                    }
                }
                plan.kind = op.kind();
                plan.operands.assign(op.operands().begin(), op.operands().end());
                plan.attrs.assign(op.attrs().begin(), op.attrs().end());
                plan.opSrcLoc = op.srcLoc();
                plan.resultWidth = valueInfo.width();
                plan.resultSigned = valueInfo.isSigned();
                plan.resultType = valueInfo.type();
                plan.resultSrcLoc = valueInfo.srcLoc();
                plans.push_back(std::move(plan));
                ++plannedAddsByNode[cloneNode];
            }
            stats.planned = plans.size();

            records.reserve(plans.size());
            for (const Plan &plan : plans)
            {
                OperationId cloneOp;
                ValueId cloneValue;
                try
                {
                    cloneOp = graph.createOperation(plan.kind, graph.makeInternalOpSym());
                    if (plan.opSrcLoc)
                    {
                        graph.setOpSrcLoc(cloneOp, *plan.opSrcLoc);
                    }
                    for (const auto &attr : plan.attrs)
                    {
                        graph.setAttr(cloneOp, attr.key, attr.value);
                    }
                    for (const ValueId operand : plan.operands)
                    {
                        graph.addOperand(cloneOp, operand);
                    }
                    cloneValue = graph.createValue(graph.makeInternalValSym(),
                                                   plan.resultWidth,
                                                   plan.resultSigned,
                                                   plan.resultType);
                    if (plan.resultSrcLoc)
                    {
                        graph.setValueSrcLoc(cloneValue, *plan.resultSrcLoc);
                    }
                    graph.addResult(cloneOp, cloneValue);
                    for (const auto &use : plan.cloneUses)
                    {
                        graph.replaceOperand(use.operation, use.operandIndex, cloneValue);
                    }
                }
                catch (const std::exception &ex)
                {
                    error = "activity-schedule local shared compute clone apply failed source=" +
                            describeOp(graph, plan.sourceOp) + ": " + ex.what();
                    return false;
                }

                LocalSharedComputeCloneRecord record;
                record.sourceOp = plan.sourceOp;
                record.sourceValue = plan.sourceValue;
                record.cloneOp = cloneOp;
                record.cloneValue = cloneValue;
                for (const auto &use : plan.originalUses)
                {
                    record.originalUsers.push_back(use.operation);
                }
                for (const auto &use : plan.cloneUses)
                {
                    record.cloneUsers.push_back(use.operation);
                }
                record.originalUsers = uniqueOpsPreservingOrder(record.originalUsers);
                record.cloneUsers = uniqueOpsPreservingOrder(record.cloneUsers);
                records.push_back(std::move(record));
                ++stats.applied;
            }
            return true;
        }

        bool validateLocalSharedComputeCloneRewrite(
            const ActivityScheduleOptions &options,
            const ComputeRewriteBuild &baseline,
            const ComputeRewriteBuild &candidate,
            const std::vector<LocalSharedComputeCloneRecord> &records,
            std::string &error)
        {
            const auto opIds = [](const std::vector<wolvrix::lib::grh::OperationId> &ops)
            {
                std::vector<uint32_t> out;
                out.reserve(ops.size());
                for (const auto opId : ops)
                {
                    out.push_back(opId.index);
                }
                return out;
            };
            const auto valueIds = [](const std::vector<wolvrix::lib::grh::ValueId> &values)
            {
                std::vector<uint32_t> out;
                out.reserve(values.size());
                for (const auto valueId : values)
                {
                    out.push_back(valueId.index);
                }
                return out;
            };
            const auto asSet = [](std::vector<uint32_t> ids)
            {
                std::sort(ids.begin(), ids.end());
                ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
                return ids;
            };
            const auto sampleIds = [](const std::vector<uint32_t> &ids)
            {
                std::ostringstream out;
                out << "[";
                const std::size_t limit = std::min<std::size_t>(ids.size(), 8);
                for (std::size_t i = 0; i < limit; ++i)
                {
                    if (i != 0)
                    {
                        out << ",";
                    }
                    out << ids[i];
                }
                if (ids.size() > limit)
                {
                    out << ",...";
                }
                out << "]";
                return out.str();
            };
            const auto firstDiff = [](const std::vector<uint32_t> &lhs,
                                      const std::vector<uint32_t> &rhs)
            {
                const std::size_t common = std::min(lhs.size(), rhs.size());
                std::size_t pos = 0;
                while (pos < common && lhs[pos] == rhs[pos])
                {
                    ++pos;
                }
                std::ostringstream out;
                out << "pos=" << pos << " baseline=";
                if (pos < lhs.size())
                {
                    out << lhs[pos];
                }
                else
                {
                    out << "<end>";
                }
                out << " candidate=";
                if (pos < rhs.size())
                {
                    out << rhs[pos];
                }
                else
                {
                    out << "<end>";
                }
                return out.str();
            };
            const auto globalOpSet = [&](const ComputeRewriteBuild &build)
            {
                std::vector<uint32_t> ids;
                for (const auto &node : build.commitNodes)
                {
                    const auto nodeIds = opIds(node.ops);
                    ids.insert(ids.end(), nodeIds.begin(), nodeIds.end());
                }
                return asSet(std::move(ids));
            };
            const auto globalInputSet = [&](const ComputeRewriteBuild &build)
            {
                std::vector<uint32_t> ids;
                for (const auto &node : build.commitNodes)
                {
                    const auto nodeIds = valueIds(node.inputValues);
                    ids.insert(ids.end(), nodeIds.begin(), nodeIds.end());
                }
                return asSet(std::move(ids));
            };
            const auto normalizedOpPartition = [&](const ComputeRewriteBuild &build)
            {
                std::vector<std::vector<uint32_t>> partition;
                partition.reserve(build.commitNodes.size());
                for (const auto &node : build.commitNodes)
                {
                    auto ids = opIds(node.ops);
                    std::sort(ids.begin(), ids.end());
                    partition.push_back(std::move(ids));
                }
                std::sort(partition.begin(), partition.end());
                return partition;
            };
            const auto normalizedInputPartition = [&](const ComputeRewriteBuild &build)
            {
                std::vector<std::vector<uint32_t>> partition;
                partition.reserve(build.commitNodes.size());
                for (const auto &node : build.commitNodes)
                {
                    auto ids = valueIds(node.inputValues);
                    std::sort(ids.begin(), ids.end());
                    partition.push_back(std::move(ids));
                }
                std::sort(partition.begin(), partition.end());
                return partition;
            };
            const auto appendGlobalCommitDiagnostics = [&](std::ostringstream &out)
            {
                const auto baselineOps = globalOpSet(baseline);
                const auto candidateOps = globalOpSet(candidate);
                const auto baselineInputs = globalInputSet(baseline);
                const auto candidateInputs = globalInputSet(candidate);
                out << " global_sink_op_set_equal=" << (baselineOps == candidateOps ? "true" : "false")
                    << " global_sink_op_counts=" << baselineOps.size() << "/" << candidateOps.size()
                    << " global_input_value_set_equal="
                    << (baselineInputs == candidateInputs ? "true" : "false")
                    << " global_input_value_counts=" << baselineInputs.size() << "/"
                    << candidateInputs.size()
                    << " normalized_op_partition_equal="
                    << (normalizedOpPartition(baseline) == normalizedOpPartition(candidate)
                            ? "true"
                            : "false")
                    << " normalized_input_partition_equal="
                    << (normalizedInputPartition(baseline) == normalizedInputPartition(candidate)
                            ? "true"
                            : "false");
            };
            if (baseline.commitNodes.size() != candidate.commitNodes.size())
            {
                std::ostringstream out;
                out << "activity-schedule local shared compute clone changed commit node count"
                    << " baseline_nodes=" << baseline.commitNodes.size()
                    << " candidate_nodes=" << candidate.commitNodes.size();
                appendGlobalCommitDiagnostics(out);
                error = out.str();
                return false;
            }
            for (std::size_t i = 0; i < baseline.commitNodes.size(); ++i)
            {
                const bool opsEqual = baseline.commitNodes[i].ops == candidate.commitNodes[i].ops;
                const bool inputsEqual =
                    baseline.commitNodes[i].inputValues == candidate.commitNodes[i].inputValues;
                if (!opsEqual || !inputsEqual)
                {
                    const auto baselineOps = opIds(baseline.commitNodes[i].ops);
                    const auto candidateOps = opIds(candidate.commitNodes[i].ops);
                    const auto baselineInputs = valueIds(baseline.commitNodes[i].inputValues);
                    const auto candidateInputs = valueIds(candidate.commitNodes[i].inputValues);
                    std::ostringstream out;
                    out << "activity-schedule local shared compute clone changed commit partition"
                        << " node=" << i
                        << " ops_equal=" << (opsEqual ? "true" : "false")
                        << " inputs_equal=" << (inputsEqual ? "true" : "false")
                        << " op_sizes=" << baselineOps.size() << "/" << candidateOps.size()
                        << " input_sizes=" << baselineInputs.size() << "/"
                        << candidateInputs.size()
                        << " op_set_equal="
                        << (asSet(baselineOps) == asSet(candidateOps) ? "true" : "false")
                        << " input_set_equal="
                        << (asSet(baselineInputs) == asSet(candidateInputs) ? "true" : "false")
                        << " baseline_ops=" << sampleIds(baselineOps)
                        << " candidate_ops=" << sampleIds(candidateOps)
                        << " op_first_diff={" << firstDiff(baselineOps, candidateOps) << "}"
                        << " baseline_inputs=" << sampleIds(baselineInputs)
                        << " candidate_inputs=" << sampleIds(candidateInputs)
                        << " input_first_diff={" << firstDiff(baselineInputs, candidateInputs) << "}";
                    appendGlobalCommitDiagnostics(out);
                    error = out.str();
                    return false;
                }
            }
            if (candidate.stats.computeNodeCycleSplitIters >
                baseline.stats.computeNodeCycleSplitIters)
            {
                error = "activity-schedule local shared compute clone increased compute-node cycle splitting";
                return false;
            }

            std::unordered_map<wolvrix::lib::grh::OperationId,
                               std::string,
                               wolvrix::lib::grh::OperationIdHash>
                baselineIntent;
            for (const auto &node : baseline.computeNodes)
            {
                if (node.intentGroup.empty())
                {
                    continue;
                }
                for (const auto opId : node.ops)
                {
                    baselineIntent.emplace(opId, node.intentGroup);
                }
            }
            std::unordered_map<wolvrix::lib::grh::OperationId,
                               std::string,
                               wolvrix::lib::grh::OperationIdHash>
                candidateIntent;
            for (const auto &node : candidate.computeNodes)
            {
                if (node.intentGroup.empty())
                {
                    continue;
                }
                for (const auto opId : node.ops)
                {
                    candidateIntent.emplace(opId, node.intentGroup);
                }
            }
            if (baselineIntent != candidateIntent)
            {
                error = "activity-schedule local shared compute clone changed intent groups";
                return false;
            }

            const auto ownerOf = [&](wolvrix::lib::grh::OperationId opId) -> uint32_t {
                return opId.valid() && opId.index < candidate.computeNodeOfOp.size()
                           ? candidate.computeNodeOfOp[opId.index]
                           : kInvalidActivitySupernodeId;
            };
            for (const auto &record : records)
            {
                const uint32_t sourceNode = ownerOf(record.sourceOp);
                const uint32_t cloneNode = ownerOf(record.cloneOp);
                if (sourceNode == kInvalidActivitySupernodeId ||
                    cloneNode == kInvalidActivitySupernodeId || sourceNode == cloneNode)
                {
                    error = "activity-schedule local shared compute clone did not split source owners";
                    return false;
                }
                for (const auto userOp : record.originalUsers)
                {
                    if (ownerOf(userOp) != sourceNode)
                    {
                        error = "activity-schedule local shared compute original is not local to retained consumer";
                        return false;
                    }
                }
                for (const auto userOp : record.cloneUsers)
                {
                    if (ownerOf(userOp) != cloneNode)
                    {
                        error = "activity-schedule local shared compute clone is not local to rewritten consumer";
                        return false;
                    }
                }
            }
            if (options.maxOpInComputeNode != 0)
            {
                for (const auto &node : candidate.computeNodes)
                {
                    if (!node.indivisible && node.ops.size() > options.maxOpInComputeNode)
                    {
                        error = "activity-schedule local shared compute clone exceeded compute node cap";
                        return false;
                    }
                }
            }
            return true;
        }

        bool localSharedCloneSrcLocEqual(
            const std::optional<wolvrix::lib::grh::SrcLoc> &lhs,
            const std::optional<wolvrix::lib::grh::SrcLoc> &rhs)
        {
            if (lhs.has_value() != rhs.has_value())
            {
                return false;
            }
            if (!lhs)
            {
                return true;
            }
            return lhs->file == rhs->file && lhs->line == rhs->line &&
                   lhs->column == rhs->column && lhs->endLine == rhs->endLine &&
                   lhs->endColumn == rhs->endColumn && lhs->origin == rhs->origin &&
                   lhs->pass == rhs->pass && lhs->note == rhs->note;
        }

        bool localSharedCloneAttrsEqual(
            std::span<const wolvrix::lib::grh::AttrKV> lhs,
            const std::vector<wolvrix::lib::grh::AttrKV> &rhs)
        {
            if (lhs.size() != rhs.size())
            {
                return false;
            }
            for (std::size_t i = 0; i < lhs.size(); ++i)
            {
                if (lhs[i].key != rhs[i].key || lhs[i].value != rhs[i].value)
                {
                    return false;
                }
            }
            return true;
        }

        bool localSharedCloneUsersEqual(
            std::span<const wolvrix::lib::grh::ValueUser> actual,
            const std::vector<wolvrix::lib::grh::ValueUser> &expected)
        {
            const auto key = [](const wolvrix::lib::grh::ValueUser &user)
            {
                return std::tuple{user.operation.index,
                                  user.operation.generation,
                                  user.operandIndex};
            };
            std::vector<std::tuple<uint32_t, uint32_t, uint32_t>> actualKeys;
            std::vector<std::tuple<uint32_t, uint32_t, uint32_t>> expectedKeys;
            actualKeys.reserve(actual.size());
            expectedKeys.reserve(expected.size());
            for (const auto &user : actual)
            {
                actualKeys.push_back(key(user));
            }
            for (const auto &user : expected)
            {
                expectedKeys.push_back(key(user));
            }
            std::sort(actualKeys.begin(), actualKeys.end());
            std::sort(expectedKeys.begin(), expectedKeys.end());
            return actualKeys == expectedKeys;
        }

        bool validateLocalSharedComputeCommonOwnerCloneRewrite(
            const wolvrix::lib::grh::Graph &graph,
            const ActivityScheduleOptions &options,
            const ComputeRewriteBuild &baseline,
            const ComputeRewriteBuild &candidate,
            const std::vector<LocalSharedComputeCommonOwnerClonePlan> &plans,
            LocalSharedComputeCommonOwnerCloneStats &stats,
            std::string &error)
        {
            std::vector<LocalSharedComputeCloneRecord> records;
            records.reserve(plans.size());
            for (const auto &plan : plans)
            {
                LocalSharedComputeCloneRecord record;
                record.sourceOp = plan.sourceOp;
                record.sourceValue = plan.sourceValue;
                record.cloneOp = plan.cloneOp;
                record.cloneValue = plan.cloneValue;
                for (const auto &use : plan.originalUses)
                {
                    record.originalUsers.push_back(use.operation);
                }
                for (const auto &use : plan.cloneUses)
                {
                    record.cloneUsers.push_back(use.operation);
                }
                record.originalUsers = uniqueOpsPreservingOrder(record.originalUsers);
                record.cloneUsers = uniqueOpsPreservingOrder(record.cloneUsers);
                records.push_back(std::move(record));
            }
            if (!validateLocalSharedComputeCloneRewrite(options,
                                                        baseline,
                                                        candidate,
                                                        records,
                                                        error))
            {
                return false;
            }
            if (graph.operations().size() != stats.graphOpsBefore + plans.size() ||
                graph.values().size() != stats.graphValuesBefore + plans.size())
            {
                error = "activity-schedule common-owner clone graph growth mismatch";
                return false;
            }

            const auto ownerOf = [&](wolvrix::lib::grh::OperationId opId) -> uint32_t
            {
                return opId.valid() && opId.index < candidate.computeNodeOfOp.size()
                           ? candidate.computeNodeOfOp[opId.index]
                           : kInvalidActivitySupernodeId;
            };
            stats.actualLocalizedPairs = 0;
            for (const auto &plan : plans)
            {
                const auto sourceOp = graph.getOperation(plan.sourceOp);
                const auto cloneOp = graph.getOperation(plan.cloneOp);
                const auto sourceValue = graph.getValue(plan.sourceValue);
                const auto cloneValue = graph.getValue(plan.cloneValue);
                if (sourceOp.kind() != plan.kind || cloneOp.kind() != plan.kind ||
                    std::vector<wolvrix::lib::grh::ValueId>(sourceOp.operands().begin(),
                                                           sourceOp.operands().end()) != plan.operands ||
                    std::vector<wolvrix::lib::grh::ValueId>(cloneOp.operands().begin(),
                                                           cloneOp.operands().end()) != plan.operands ||
                    !localSharedCloneAttrsEqual(sourceOp.attrs(), plan.attrs) ||
                    !localSharedCloneAttrsEqual(cloneOp.attrs(), plan.attrs) ||
                    !localSharedCloneSrcLocEqual(sourceOp.srcLoc(), plan.opSrcLoc) ||
                    !localSharedCloneSrcLocEqual(cloneOp.srcLoc(), plan.opSrcLoc) ||
                    sourceValue.width() != plan.resultWidth ||
                    cloneValue.width() != plan.resultWidth ||
                    sourceValue.isSigned() != plan.resultSigned ||
                    cloneValue.isSigned() != plan.resultSigned ||
                    sourceValue.type() != plan.resultType ||
                    cloneValue.type() != plan.resultType ||
                    !localSharedCloneSrcLocEqual(sourceValue.srcLoc(), plan.resultSrcLoc) ||
                    !localSharedCloneSrcLocEqual(cloneValue.srcLoc(), plan.resultSrcLoc))
                {
                    error = "activity-schedule common-owner clone metadata mismatch";
                    return false;
                }
                if (!localSharedCloneUsersEqual(sourceValue.users(), plan.originalUses) ||
                    !localSharedCloneUsersEqual(cloneValue.users(), plan.cloneUses))
                {
                    error = "activity-schedule common-owner clone user set mismatch";
                    return false;
                }
                const uint32_t sourceOwner = ownerOf(plan.sourceOp);
                const uint32_t cloneOwner = ownerOf(plan.cloneOp);
                if (sourceOwner == kInvalidActivitySupernodeId ||
                    cloneOwner == kInvalidActivitySupernodeId || sourceOwner == cloneOwner)
                {
                    error = "activity-schedule common-owner clone owner mismatch";
                    return false;
                }
                stats.actualLocalizedPairs += 2;
            }

            if (candidate.computeTopoOrder.size() != candidate.computeNodes.size())
            {
                error = "activity-schedule common-owner clone compute topo size mismatch";
                return false;
            }
            std::vector<uint32_t> topoPos(candidate.computeNodes.size(),
                                          kInvalidActivitySupernodeId);
            for (uint32_t pos = 0; pos < candidate.computeTopoOrder.size(); ++pos)
            {
                const uint32_t nodeId = candidate.computeTopoOrder[pos];
                if (nodeId >= topoPos.size() ||
                    topoPos[nodeId] != kInvalidActivitySupernodeId)
                {
                    error = "activity-schedule common-owner clone compute topo invalid";
                    return false;
                }
                topoPos[nodeId] = pos;
            }
            for (uint32_t source = 0; source < candidate.computeDag.size(); ++source)
            {
                for (const uint32_t target : candidate.computeDag[source])
                {
                    if (target >= topoPos.size() || topoPos[source] >= topoPos[target])
                    {
                        error = "activity-schedule common-owner clone compute topo edge invalid";
                        return false;
                    }
                }
            }
            return true;
        }

        bool exportComputeDagJson(const wolvrix::lib::grh::Graph &graph,
                                  const ActivityScheduleOptions &options,
                                  const ComputeRewriteBuild &rewrite,
                                  std::string &error)
        {
            if (options.exportComputeDagPath.empty())
            {
                return true;
            }

            using wolvrix::lib::grh::OperationId;
            using wolvrix::lib::grh::OperationIdHash;
            using wolvrix::lib::grh::ValueId;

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
                    << ",\"kind\":\"" << escapeJsonString(std::string(wolvrix::lib::grh::toString(op.kind())))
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

        bool materializeComputeNodeSchedule(const wolvrix::lib::grh::Graph &graph,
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
            const auto initialTarget = options.initialComputeSupernodeTarget
                ? options.initialComputeSupernodeTarget : maxOpsPerComputeSupernode;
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

            stage_trace::groups(clusters, "clusters-before-coarsen");
            const auto coarsenStart = std::chrono::steady_clock::now();
            const PrecomputedComputeBoundaries precompBoundaries =
                buildPrecomputedComputeBoundaries(rewrite, graph);
            if (options.enableCoarsen)
            {
                const std::size_t coarsenMaxOps = initialTarget;
                bool changed = true;
                std::size_t tailIterations = 0;
                std::vector<uint32_t> valueSeenStamp(precompBoundaries.maxValueIndex + 1, 0);
                uint32_t valueSeenEpoch = 0;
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
                                                       precompBoundaries,
                                                       valueSeenStamp,
                                                       valueSeenEpoch);
                        stage_trace::groups(clusters, "clusters-" + std::to_string(perf->coarsenIterations) + "-out1");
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
                                                     precompBoundaries,
                                                     valueSeenStamp,
                                                     valueSeenEpoch);
                        stage_trace::groups(clusters, "clusters-" + std::to_string(perf->coarsenIterations) + "-in1");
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
                    stage_trace::groups(clusters, "clusters-" + std::to_string(perf->coarsenIterations) + "-siblings");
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
                perf->topoAfterCoarsenMs = 0;
            }

            stage_trace::groups(clusters, "clusters-after-coarsen-topo");
            const auto buildClusterViewStart = std::chrono::steady_clock::now();
            NodeClusterView clusterView =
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
            ClusterValueEdges clusterValueEdges =
                buildClusterValueEdges(clusterView, rewrite, graph, &precompBoundaries);
            recordInitialComputeSupernodeStats(clusterView,
                                               clusterValueEdges,
                                               rewrite,
                                               graph,
                                               nodeOpSizes);
            std::vector<std::vector<uint32_t>> segments =
                buildComputeSupernodeSegments(clusterView,
                                              clusterValueEdges,
                                              nodeOpSizes,
                                              initialTarget,
                                              nullptr,
                                              static_cast<double>(options.dpSegmentPenaltyPpm) /
                                                  1000000.0,
                                              clusterActivityRates(clusterView, rewrite, graph, options));
            if (perf)
            {
                perf->dpSegmentMs = elapsedMs(dpSegmentStart);
                perf->segments = segments.size();
            }

            if (options.kahnLevelPackPolicy != "off")
            {
                const auto packStart = std::chrono::steady_clock::now();
                if (!packKahnLevelClusters(clusters,
                                           clusterView,
                                           clusterValueEdges,
                                           segments,
                                           nodeOpSizes,
                                           rewrite,
                                           graph,
                                           options,
                                           maxOpsPerComputeSupernode,
                                           maxOpsPerSplitComputeNode,
                                           *perf,
                                           error))
                {
                    return false;
                }
                perf->kahnLevelPackMs = elapsedMs(packStart);
                perf->segments = segments.size();
            }
            if (options.postDpRefinePolicy != "off")
            {
                const auto refineStart = std::chrono::steady_clock::now();
                if (!refinePostDpSegments(clusterView,
                                          clusterValueEdges,
                                          nodeOpSizes,
                                          rewrite,
                                          segments,
                                          options,
                                          maxOpsPerComputeSupernode,
                                          maxOpsPerSplitComputeNode,
                                          *perf,
                                          error))
                {
                    return false;
                }
                perf->postDpRefineMs = elapsedMs(refineStart);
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
            std::vector<uint32_t> slotsNeedingLocalTopo;
            slotsNeedingLocalTopo.reserve(computeSupernodes.size());
            auto noteNonSplitSupernode = [&]()
            {
                splitOwnerComputeNodeBySupernode.push_back(kInvalidActivitySupernodeId);
                splitOrdinalBySupernode.push_back(kInvalidActivitySupernodeId);
            };
            LocalTopoScratch splitScratch;
            splitScratch.opIndexToLocal.assign(opData.maxOpIndex + 1, kInvalidActivitySupernodeId);
            for (uint32_t segmentId = 0; segmentId < computeSupernodes.size(); ++segmentId)
            {
                std::vector<wolvrix::lib::grh::OperationId> ops;
                std::vector<uint32_t> supernodeComputeNodes;
                auto flushComputeSupernode = [&]() -> bool
                {
                    if (ops.empty())
                    {
                        return true;
                    }
                    const uint32_t slot = static_cast<uint32_t>(build.supernodeToOps.size());
                    build.supernodeToOps.push_back(std::move(ops));
                    build.supernodeKinds.push_back(ActivityScheduleSupernodeKind::Compute);
                    build.computeNodesBySupernode.push_back(std::move(supernodeComputeNodes));
                    noteNonSplitSupernode();
                    slotsNeedingLocalTopo.push_back(slot);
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
                        std::vector<wolvrix::lib::grh::OperationId> orderedNodeOps;
                        if (!topoSortLocalOpsFast(graph, nodeOps, orderedNodeOps, splitScratch, error))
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
                            std::vector<wolvrix::lib::grh::OperationId> chunkOps(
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
            {
                const std::size_t hwThreads =
                    std::max<std::size_t>(1u, static_cast<std::size_t>(std::thread::hardware_concurrency()));
                const std::size_t sortThreads = std::min<std::size_t>(16u, hwThreads);
                if (sortThreads <= 1 || slotsNeedingLocalTopo.size() < 256)
                {
                    std::vector<wolvrix::lib::grh::OperationId> orderedOps;
                    for (const uint32_t slot : slotsNeedingLocalTopo)
                    {
                        if (!topoSortLocalOpsFast(graph, build.supernodeToOps[slot], orderedOps, splitScratch, error))
                        {
                            return false;
                        }
                        build.supernodeToOps[slot].swap(orderedOps);
                    }
                }
                else
                {
                    // Ensure graph internal caches are materialized on the main thread before spawning workers.
                    (void)graph.operations();
                    std::atomic<std::size_t> nextIdx{0};
                    std::atomic<bool> failed{false};
                    std::mutex errMu;
                    std::string firstError;
                    std::vector<std::thread> workers;
                    workers.reserve(sortThreads);
                    for (std::size_t t = 0; t < sortThreads; ++t)
                    {
                        workers.emplace_back([&]() {
                            LocalTopoScratch localScratch;
                            localScratch.opIndexToLocal.assign(opData.maxOpIndex + 1, kInvalidActivitySupernodeId);
                            std::vector<wolvrix::lib::grh::OperationId> orderedOps;
                            std::string localErr;
                            constexpr std::size_t kChunk = 64;
                            while (!failed.load(std::memory_order_relaxed))
                            {
                                const std::size_t begin = nextIdx.fetch_add(kChunk, std::memory_order_relaxed);
                                if (begin >= slotsNeedingLocalTopo.size())
                                {
                                    break;
                                }
                                const std::size_t end = std::min(slotsNeedingLocalTopo.size(), begin + kChunk);
                                for (std::size_t i = begin; i < end; ++i)
                                {
                                    const uint32_t slot = slotsNeedingLocalTopo[i];
                                    if (!topoSortLocalOpsFast(graph, build.supernodeToOps[slot], orderedOps, localScratch, localErr))
                                    {
                                        std::lock_guard<std::mutex> lock(errMu);
                                        if (firstError.empty())
                                        {
                                            firstError = std::move(localErr);
                                        }
                                        failed.store(true, std::memory_order_relaxed);
                                        return;
                                    }
                                    build.supernodeToOps[slot].swap(orderedOps);
                                }
                            }
                        });
                    }
                    for (auto &w : workers)
                    {
                        w.join();
                    }
                    if (failed.load(std::memory_order_relaxed))
                    {
                        error = std::move(firstError);
                        return false;
                    }
                }
            }
            const uint32_t commitBase = static_cast<uint32_t>(build.supernodeToOps.size());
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

            const auto buildFinalDagStart = std::chrono::steady_clock::now();
            std::size_t maxOpIndex = 0;
            for (const auto opId : graph.operations())
            {
                maxOpIndex = std::max<std::size_t>(maxOpIndex, opId.index);
            }
            build.opToSupernode.assign(maxOpIndex, kInvalidActivitySupernodeId);
            std::vector<uint32_t> supernodeOfOp(maxOpIndex + 1, kInvalidActivitySupernodeId);
            const std::size_t totalSupernodes = build.supernodeToOps.size();
            for (uint32_t supernodeId = 0; supernodeId < totalSupernodes; ++supernodeId)
            {
                for (const auto opId : build.supernodeToOps[supernodeId])
                {
                    if (opId.index == 0 || opId.index > maxOpIndex)
                    {
                        continue;
                    }
                    build.opToSupernode[opId.index - 1] = supernodeId;
                    supernodeOfOp[opId.index] = supernodeId;
                }
            }

            build.dag.assign(totalSupernodes, {});
            if (!graph.values().empty())
            {
                build.valueFanout.assign(graph.values().back().index, {});
                build.valueSourceKind.assign(graph.values().back().index + 1,
                                             wolvrix::lib::grh::OperationKind::kConstant);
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
            std::vector<uint32_t> lastToForFrom(totalSupernodes, kInvalidActivitySupernodeId);
            const auto addValueFanoutMonotonic = [&](wolvrix::lib::grh::ValueId value, uint32_t to) {
                if (value.index > 0 && value.index <= build.valueFanout.size())
                {
                    auto &vf = build.valueFanout[value.index - 1];
                    if (vf.empty() || vf.back() != to)
                    {
                        vf.push_back(to);
                    }
                }
            };
            const auto addValueDependency = [&](wolvrix::lib::grh::ValueId value,
                                                uint32_t to,
                                                bool skipDagEdge = false) {
                if (!value.valid() || to >= totalSupernodes)
                {
                    return;
                }
                const auto defOp = graph.valueDef(value);
                if (!defOp.valid())
                {
                    if (!skipDagEdge)
                    {
                        addValueFanoutMonotonic(value, to);
                    }
                    return;
                }
                if (defOp.index >= supernodeOfOp.size())
                {
                    return;
                }
                const uint32_t from = supernodeOfOp[defOp.index];
                if (from == kInvalidActivitySupernodeId || from == to)
                {
                    return;
                }
                if (from < build.supernodeKinds.size() &&
                    build.supernodeKinds[from] == ActivityScheduleSupernodeKind::Commit)
                {
                    return;
                }
                if (!skipDagEdge)
                {
                    if (lastToForFrom[from] != to)
                    {
                        lastToForFrom[from] = to;
                        build.dag[from].push_back(to);
                    }
                    addValueFanoutMonotonic(value, to);
                }
            };
            const std::size_t computeNodeOfOpSize = rewrite.computeNodeOfOp.size();
            const bool hasSplitSupernodes = perf != nullptr && perf->splitOversizeComputeNodes != 0;
            for (uint32_t supernodeId = 0; supernodeId < totalSupernodes; ++supernodeId)
            {
                for (const auto toOpId : build.supernodeToOps[supernodeId])
                {
                    const uint32_t useComputeNode =
                        (toOpId.index < computeNodeOfOpSize) ? rewrite.computeNodeOfOp[toOpId.index]
                                                             : kInvalidActivitySupernodeId;
                    for (const auto operand : graph.opOperands(toOpId))
                    {
                        const auto defOp = graph.valueDef(operand);
                        if (!defOp.valid() || defOp.index >= supernodeOfOp.size())
                        {
                            continue;
                        }
                        const uint32_t from = supernodeOfOp[defOp.index];
                        if (from == kInvalidActivitySupernodeId || from == supernodeId)
                        {
                            continue;
                        }
                        if (from < build.supernodeKinds.size() &&
                            build.supernodeKinds[from] == ActivityScheduleSupernodeKind::Commit)
                        {
                            continue;
                        }
                        bool skipDagEdge = false;
                        if (useComputeNode != kInvalidActivitySupernodeId &&
                            defOp.index < computeNodeOfOpSize &&
                            rewrite.computeNodeOfOp[defOp.index] == useComputeNode)
                        {
                            const bool splitForward =
                                hasSplitSupernodes &&
                                from < splitOwnerComputeNodeBySupernode.size() &&
                                supernodeId < splitOwnerComputeNodeBySupernode.size() &&
                                splitOwnerComputeNodeBySupernode[from] == useComputeNode &&
                                splitOwnerComputeNodeBySupernode[supernodeId] == useComputeNode &&
                                from < splitOrdinalBySupernode.size() &&
                                supernodeId < splitOrdinalBySupernode.size() &&
                                splitOrdinalBySupernode[from] < splitOrdinalBySupernode[supernodeId];
                            skipDagEdge = !splitForward;
                        }
                        if (!skipDagEdge)
                        {
                            if (lastToForFrom[from] != supernodeId)
                            {
                                lastToForFrom[from] = supernodeId;
                                build.dag[from].push_back(supernodeId);
                            }
                            addValueFanoutMonotonic(operand, supernodeId);
                        }
                    }
                    if (isRegToMemIntentSliceFast(graph, toOpId))
                    {
                        const auto toOp = graph.getOperation(toOpId);
                        if (const auto indexValue = regToMemIntentSliceIndexValue(graph, toOp))
                        {
                            addValueDependency(*indexValue, supernodeId);
                        }
                    }
                }
            }
            if ((perf->postDpRefineEvaluated || perf->kahnLevelPackEvaluated) &&
                perf->splitOversizeComputeNodes == 0)
            {
                std::size_t finalComputeBae = 0;
                for (const auto &fanout : build.valueFanout)
                {
                    for (const uint32_t target : fanout)
                    {
                        if (target < build.supernodeKinds.size() &&
                            build.supernodeKinds[target] == ActivityScheduleSupernodeKind::Compute)
                        {
                            ++finalComputeBae;
                        }
                    }
                }
                std::size_t finalDagEdges = 0;
                for (const auto &succs : build.dag)
                {
                    finalDagEdges += succs.size();
                }
                const std::size_t expectedComputeBae =
                    perf->postDpRefineEvaluated
                        ? perf->postDpRefineAfterComputeBae
                        : perf->kahnLevelPackAfterComputeBae;
                const std::size_t expectedDagEdges =
                    perf->postDpRefineEvaluated
                        ? perf->postDpRefineAfterDagEdges
                        : perf->kahnLevelPackAfterDagEdges;
                if (finalComputeBae != expectedComputeBae ||
                    finalDagEdges != expectedDagEdges)
                {
                    error = std::string("activity-schedule ") +
                            (perf->postDpRefineEvaluated ? "post-DP refine" : "Kahn-level pack") +
                            " final recount mismatch: "
                            "predicted_compute_bae=" +
                            std::to_string(expectedComputeBae) +
                            " final_compute_bae=" + std::to_string(finalComputeBae) +
                            " predicted_dag_edges=" +
                            std::to_string(expectedDagEdges) +
                            " final_dag_edges=" + std::to_string(finalDagEdges);
                    return false;
                }
            }
            if (perf)
            {
                perf->buildFinalDagMs = elapsedMs(buildFinalDagStart);
            }

            const auto buildStateReadSetsStart = std::chrono::steady_clock::now();
            for (uint32_t supernodeId = 0; supernodeId < totalSupernodes; ++supernodeId)
            {
                if (supernodeId < build.supernodeKinds.size() &&
                    build.supernodeKinds[supernodeId] == ActivityScheduleSupernodeKind::Commit)
                {
                    continue;
                }
                for (const auto opId : build.supernodeToOps[supernodeId])
                {
                    if (const auto stateSymbol = stateSymbolForReadOpFast(graph, opId);
                        stateSymbol && !stateSymbol->empty())
                    {
                        auto &vec = build.stateReadSupernodes[std::string(*stateSymbol)];
                        if (vec.empty() || vec.back() != supernodeId)
                        {
                            vec.push_back(supernodeId);
                        }
                    }
                    if (isRegToMemIntentSliceFast(graph, opId))
                    {
                        const auto op = graph.getOperation(opId);
                        for (const auto &storageSymbol : regToMemIntentSliceStorageReadSymbols(graph, op))
                        {
                            auto &vec = build.stateReadSupernodes[storageSymbol];
                            if (vec.empty() || vec.back() != supernodeId)
                            {
                                vec.push_back(supernodeId);
                            }
                        }
                    }
                }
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
            (void)commitBase;
            return true;
        }

        struct FinalSiblingFusionSignature
        {
            std::size_t level = 0;
            std::vector<uint32_t> incomingValues;
            std::vector<uint32_t> inputValues;
            std::vector<uint32_t> stateReads;

            bool operator<(const FinalSiblingFusionSignature &other) const noexcept
            {
                return std::tie(level, incomingValues, inputValues, stateReads) <
                       std::tie(other.level,
                                other.incomingValues,
                                other.inputValues,
                                other.stateReads);
            }
        };

        struct FinalSiblingFusionCandidate
        {
            uint32_t lhs = kInvalidActivitySupernodeId;
            uint32_t rhs = kInvalidActivitySupernodeId;
            uint32_t lhsActiveId = kInvalidActivitySupernodeId;
            uint32_t rhsActiveId = kInvalidActivitySupernodeId;
            std::size_t gain = 0;
            std::size_t fusedOps = 0;
            std::size_t storageDistance = 0;
            std::size_t topoDistance = 0;
            std::size_t bucketOrder = 0;
            std::size_t pairOrder = 0;
        };

        struct FinalSiblingFusionPairEdge
        {
            std::size_t lhsPosition = 0;
            std::size_t rhsPosition = 0;
            std::size_t topoDistance = 0;
            std::size_t storageDistance = 0;
            uint32_t minNode = kInvalidActivitySupernodeId;
            uint32_t maxNode = kInvalidActivitySupernodeId;

            auto key() const noexcept
            {
                return std::tuple{
                    topoDistance, storageDistance, minNode, maxNode};
            }
        };

        struct FinalSiblingFusionPairEdgeGreater
        {
            bool operator()(const FinalSiblingFusionPairEdge &lhs,
                            const FinalSiblingFusionPairEdge &rhs) const noexcept
            {
                return lhs.key() > rhs.key();
            }
        };

        class FinalSiblingFusionMinOpTree
        {
        public:
            explicit FinalSiblingFusionMinOpTree(const std::vector<std::size_t> &opCounts)
            {
                while (leafCount_ < opCounts.size())
                {
                    leafCount_ *= 2;
                }
                minimum_.assign(leafCount_ * 2, kRemoved);
                for (std::size_t i = 0; i < opCounts.size(); ++i)
                {
                    minimum_[leafCount_ + i] = opCounts[i];
                }
                for (std::size_t i = leafCount_; i-- > 1;)
                {
                    minimum_[i] = std::min(minimum_[i * 2], minimum_[i * 2 + 1]);
                }
            }

            void erase(std::size_t position)
            {
                std::size_t node = leafCount_ + position;
                minimum_[node] = kRemoved;
                while (node > 1)
                {
                    node /= 2;
                    minimum_[node] = std::min(minimum_[node * 2],
                                              minimum_[node * 2 + 1]);
                }
            }

            std::size_t findFirst(std::size_t begin, std::size_t maxOps) const
            {
                return findFirst(1, 0, leafCount_, begin, maxOps);
            }

            static constexpr std::size_t npos = std::numeric_limits<std::size_t>::max();

        private:
            static constexpr std::size_t kRemoved = std::numeric_limits<std::size_t>::max();

            std::size_t findFirst(std::size_t node,
                                  std::size_t left,
                                  std::size_t right,
                                  std::size_t begin,
                                  std::size_t maxOps) const
            {
                if (right <= begin || minimum_[node] > maxOps)
                {
                    return npos;
                }
                if (right - left == 1)
                {
                    return left;
                }
                const std::size_t middle = left + (right - left) / 2;
                const std::size_t leftResult =
                    findFirst(node * 2, left, middle, begin, maxOps);
                return leftResult != npos
                           ? leftResult
                           : findFirst(node * 2 + 1, middle, right, begin, maxOps);
            }

            std::size_t leafCount_ = 1;
            std::vector<std::size_t> minimum_;
        };

        struct FinalSiblingFusionProbeStats
        {
            using CountMap = ActivityScheduleSummaryStats::KindCountMap;

            std::size_t computeSupernodes = 0;
            std::size_t signatureGroups = 0;
            std::size_t signatureGroupNodes = 0;
            std::size_t maxSignatureGroupNodes = 0;
            std::size_t emptyIncomingNodes = 0;
            std::size_t inputActivationNodes = 0;
            std::size_t stateActivationNodes = 0;
            std::size_t eventActivationNodes = 0;
            std::size_t unclassifiedActivationNodes = 0;
            std::size_t singletonSignatureNodes = 0;
            std::size_t rawExactPairs = 0;
            std::size_t capEligiblePairs = 0;
            std::size_t exactEligible = 0;
            std::size_t selected = 0;
            std::size_t eligibleProjectedBaeGain = 0;
            std::size_t projectedBaeGain = 0;
            std::size_t fusedOps = 0;
            std::size_t fusedOpLimit = 0;
            std::size_t rejectedCapacityPairs = 0;
            std::size_t rejectedMinGainPairs = 0;
            std::size_t rejectedOverlapPairs = 0;
            std::size_t stalePairRefreshes = 0;
            std::size_t rejectedSelectionPairLimit = 0;
            std::size_t rejectedSelectionBudget = 0;
            std::size_t adjacentPairsScanned = 0;
            std::size_t adjacentCapEligible = 0;
            std::size_t rejectedAdjacentTopo = 0;
            std::size_t rejectedAdjacentLevel = 0;
            std::size_t rejectedAdjacentValueSignature = 0;
            std::size_t rejectedAdjacentInputSignature = 0;
            std::size_t rejectedAdjacentStateSignature = 0;
            std::size_t rejectedAdjacentStateActivation = 0;
            std::size_t rejectedAdjacentEventActivation = 0;
            std::size_t rejectedAdjacentUnclassifiedActivation = 0;
            std::size_t rejectedAdjacentCapacity = 0;
            std::size_t rejectedAdjacentMinGain = 0;
            bool skippedOversize = false;
            bool skippedFinalTopo = false;
            CountMap eligibleByGain;
            CountMap eligibleByFusedOps;
            CountMap eligibleByStorageDistance;
            CountMap eligibleByTopoDistance;
            CountMap selectedByGain;
            CountMap selectedByFusedOps;
            CountMap selectedByStorageDistance;
            CountMap selectedByTopoDistance;
        };

        std::string finalSiblingFusionDistanceBucket(std::size_t distance)
        {
            if (distance <= 1)
            {
                return "1";
            }
            if (distance <= 4)
            {
                return "2-4";
            }
            if (distance <= 16)
            {
                return "5-16";
            }
            if (distance <= 64)
            {
                return "17-64";
            }
            if (distance <= 256)
            {
                return "65-256";
            }
            return ">256";
        }

        std::size_t saturatedAdd(std::size_t lhs, unsigned __int128 rhs) noexcept
        {
            const auto max = static_cast<unsigned __int128>(
                std::numeric_limits<std::size_t>::max());
            const auto sum = static_cast<unsigned __int128>(lhs) + rhs;
            return sum > max ? std::numeric_limits<std::size_t>::max()
                             : static_cast<std::size_t>(sum);
        }

        FinalSiblingFusionProbeStats evaluateFinalSiblingFusion(
            const wolvrix::lib::grh::Graph &graph,
            const ActivityScheduleOptions &options,
            const ActivityScheduleBuild &build,
            const ComputeNodeMaterializePerfStats &materializePerf,
            std::vector<FinalSiblingFusionCandidate> *selectedCandidates = nullptr)
        {
            FinalSiblingFusionProbeStats stats;
            if (selectedCandidates != nullptr)
            {
                selectedCandidates->clear();
            }
            if (materializePerf.splitOversizeComputeNodes != 0)
            {
                stats.skippedOversize = true;
                return stats;
            }
            if (options.finalTopoPolicy != "level-id")
            {
                stats.skippedFinalTopo = true;
                return stats;
            }

            const std::size_t supernodeCount = build.supernodeToOps.size();
            std::vector<uint32_t> topoPosition(supernodeCount,
                                               kInvalidActivitySupernodeId);
            std::vector<std::size_t> level(supernodeCount, 0);
            for (uint32_t position = 0; position < build.topoOrder.size(); ++position)
            {
                const uint32_t node = build.topoOrder[position];
                if (node >= supernodeCount)
                {
                    continue;
                }
                topoPosition[node] = position;
                for (const uint32_t succ : build.dag[node])
                {
                    if (succ < level.size())
                    {
                        level[succ] = std::max(level[succ], level[node] + 1);
                    }
                }
            }

            std::vector<std::vector<uint32_t>> incomingValues(supernodeCount);
            for (std::size_t valueIndex = 0; valueIndex < build.valueFanout.size(); ++valueIndex)
            {
                for (const uint32_t target : build.valueFanout[valueIndex])
                {
                    if (target < build.supernodeKinds.size() &&
                        build.supernodeKinds[target] == ActivityScheduleSupernodeKind::Compute)
                    {
                        incomingValues[target].push_back(
                            static_cast<uint32_t>(valueIndex + 1));
                    }
                }
            }

            const std::size_t maxValueIndex =
                graph.values().empty() ? 0 : graph.values().back().index;
            std::vector<uint8_t> isInputValue(maxValueIndex + 1, 0);
            const auto noteInputValue = [&](wolvrix::lib::grh::ValueId value)
            {
                if (value.valid() && value.index < isInputValue.size())
                {
                    isInputValue[value.index] = 1;
                }
            };
            for (const auto &port : graph.inputPorts())
            {
                noteInputValue(port.value);
            }
            for (const auto &port : graph.inoutPorts())
            {
                noteInputValue(port.in);
            }

            std::vector<std::vector<uint32_t>> inputValues(supernodeCount);
            std::vector<uint8_t> stateActivation(supernodeCount, 0);
            std::vector<uint8_t> eventActivation(supernodeCount, 0);
            std::vector<uint8_t> unclassifiedActivation(supernodeCount, 0);
            for (uint32_t supernode = 0; supernode < supernodeCount; ++supernode)
            {
                if (supernode >= build.supernodeKinds.size() ||
                    build.supernodeKinds[supernode] != ActivityScheduleSupernodeKind::Compute)
                {
                    continue;
                }
                for (const auto opId : build.supernodeToOps[supernode])
                {
                    const auto op = graph.getOperation(opId);
                    switch (op.kind())
                    {
                    case wolvrix::lib::grh::OperationKind::kRegisterReadPort:
                    case wolvrix::lib::grh::OperationKind::kLatchReadPort:
                    case wolvrix::lib::grh::OperationKind::kMemoryReadPort:
                        stateActivation[supernode] = 1;
                        break;
                    default:
                        break;
                    }
                    if (op.kind() == wolvrix::lib::grh::OperationKind::kSystemTask ||
                        op.kind() == wolvrix::lib::grh::OperationKind::kDpicCall ||
                        opHasSideEffects(op))
                    {
                        eventActivation[supernode] = 1;
                    }
                    if (isRegToMemIntentSlice(op))
                    {
                        stateActivation[supernode] = 1;
                    }
                    for (const auto operand : op.operands())
                    {
                        if (operand.valid() && operand.index < isInputValue.size() &&
                            isInputValue[operand.index] != 0)
                        {
                            inputValues[supernode].push_back(operand.index);
                        }
                        else if (operand.valid() && !graph.valueDef(operand).valid())
                        {
                            unclassifiedActivation[supernode] = 1;
                        }
                    }
                }
            }

            std::vector<std::string> stateSymbols;
            stateSymbols.reserve(build.stateReadSupernodes.size());
            for (const auto &[symbol, _] : build.stateReadSupernodes)
            {
                stateSymbols.push_back(symbol);
            }
            std::sort(stateSymbols.begin(), stateSymbols.end());
            std::vector<std::vector<uint32_t>> stateReads(supernodeCount);
            for (uint32_t symbolId = 0; symbolId < stateSymbols.size(); ++symbolId)
            {
                const auto it = build.stateReadSupernodes.find(stateSymbols[symbolId]);
                if (it == build.stateReadSupernodes.end())
                {
                    continue;
                }
                for (const uint32_t target : it->second)
                {
                    if (target < build.supernodeKinds.size() &&
                        build.supernodeKinds[target] == ActivityScheduleSupernodeKind::Compute)
                    {
                        stateReads[target].push_back(symbolId);
                    }
                }
            }

            std::map<FinalSiblingFusionSignature, std::vector<uint32_t>> groups;
            std::size_t computeOps = 0;
            for (uint32_t supernode = 0; supernode < supernodeCount; ++supernode)
            {
                if (supernode >= build.supernodeKinds.size() ||
                    build.supernodeKinds[supernode] != ActivityScheduleSupernodeKind::Compute)
                {
                    continue;
                }
                ++stats.computeSupernodes;
                computeOps += build.supernodeToOps[supernode].size();
                std::sort(incomingValues[supernode].begin(), incomingValues[supernode].end());
                incomingValues[supernode].erase(
                    std::unique(incomingValues[supernode].begin(),
                                incomingValues[supernode].end()),
                    incomingValues[supernode].end());
                std::sort(stateReads[supernode].begin(), stateReads[supernode].end());
                stateReads[supernode].erase(
                    std::unique(stateReads[supernode].begin(),
                                stateReads[supernode].end()),
                    stateReads[supernode].end());
                std::sort(inputValues[supernode].begin(), inputValues[supernode].end());
                inputValues[supernode].erase(
                    std::unique(inputValues[supernode].begin(),
                                inputValues[supernode].end()),
                    inputValues[supernode].end());
                if (!inputValues[supernode].empty())
                {
                    ++stats.inputActivationNodes;
                }
                if (stateActivation[supernode] != 0 || !stateReads[supernode].empty())
                {
                    ++stats.stateActivationNodes;
                    continue;
                }
                if (eventActivation[supernode] != 0)
                {
                    ++stats.eventActivationNodes;
                    continue;
                }
                if (unclassifiedActivation[supernode] != 0)
                {
                    ++stats.unclassifiedActivationNodes;
                    continue;
                }
                if (incomingValues[supernode].empty())
                {
                    ++stats.emptyIncomingNodes;
                    continue;
                }
                groups[FinalSiblingFusionSignature{
                           .level = level[supernode],
                           .incomingValues = incomingValues[supernode],
                           .inputValues = inputValues[supernode],
                           .stateReads = stateReads[supernode],
                       }]
                    .push_back(supernode);
            }

            const auto ppmLimit =
                (static_cast<unsigned __int128>(computeOps) *
                 options.finalSiblingFusionMaxFusedOpPpm) /
                1000000U;
            stats.fusedOpLimit =
                ppmLimit > std::numeric_limits<std::size_t>::max()
                    ? std::numeric_limits<std::size_t>::max()
                    : static_cast<std::size_t>(ppmLimit);

            const std::size_t computeCap = options.maxOpInComputeSupernode;
            std::vector<FinalSiblingFusionCandidate> candidates;
            std::size_t bucketOrder = 0;
            for (auto &[signature, nodes] : groups)
            {
                const std::size_t currentBucketOrder = bucketOrder++;
                std::stable_sort(nodes.begin(),
                                 nodes.end(),
                                 [&topoPosition](uint32_t lhs, uint32_t rhs)
                                 {
                                     return std::tuple{topoPosition[lhs], lhs} <
                                            std::tuple{topoPosition[rhs], rhs};
                                 });
                if (nodes.size() < 2)
                {
                    ++stats.singletonSignatureNodes;
                    continue;
                }
                ++stats.signatureGroups;
                stats.signatureGroupNodes += nodes.size();
                stats.maxSignatureGroupNodes =
                    std::max(stats.maxSignatureGroupNodes, nodes.size());
                const unsigned __int128 rawPairs =
                    static_cast<unsigned __int128>(nodes.size()) *
                    static_cast<unsigned __int128>(nodes.size() - 1) / 2;
                stats.rawExactPairs = saturatedAdd(stats.rawExactPairs, rawPairs);

                std::vector<std::size_t> sortedSizes;
                sortedSizes.reserve(nodes.size());
                for (const uint32_t node : nodes)
                {
                    sortedSizes.push_back(build.supernodeToOps[node].size());
                }
                std::sort(sortedSizes.begin(), sortedSizes.end());
                std::size_t capPairCount = 0;
                if (!sortedSizes.empty())
                {
                    std::size_t right = sortedSizes.size() - 1;
                    for (std::size_t left = 0; left < sortedSizes.size(); ++left)
                    {
                        if (left >= right)
                        {
                            break;
                        }
                        while (left < right &&
                               (sortedSizes[left] > computeCap ||
                                sortedSizes[right] > computeCap - sortedSizes[left]))
                        {
                            --right;
                        }
                        if (left >= right)
                        {
                            break;
                        }
                        capPairCount += right - left;
                    }
                }
                stats.capEligiblePairs = saturatedAdd(stats.capEligiblePairs, capPairCount);
                stats.rejectedCapacityPairs = saturatedAdd(
                    stats.rejectedCapacityPairs,
                    rawPairs - static_cast<unsigned __int128>(capPairCount));
                if (signature.incomingValues.size() < options.finalSiblingFusionMinGain)
                {
                    stats.rejectedMinGainPairs = saturatedAdd(
                        stats.rejectedMinGainPairs,
                        capPairCount);
                    continue;
                }

                std::vector<std::size_t> opCounts;
                opCounts.reserve(nodes.size());
                for (const uint32_t node : nodes)
                {
                    opCounts.push_back(build.supernodeToOps[node].size());
                }
                FinalSiblingFusionMinOpTree activeOps(opCounts);
                std::vector<uint8_t> active(nodes.size(), 1);
                std::priority_queue<FinalSiblingFusionPairEdge,
                                    std::vector<FinalSiblingFusionPairEdge>,
                                    FinalSiblingFusionPairEdgeGreater>
                    pairQueue;
                const auto makePairEdge = [&](std::size_t lhsPosition)
                    -> std::optional<FinalSiblingFusionPairEdge>
                {
                    if (lhsPosition >= nodes.size() || !active[lhsPosition])
                    {
                        return std::nullopt;
                    }
                    const std::size_t lhsOps = opCounts[lhsPosition];
                    if (lhsOps > computeCap)
                    {
                        return std::nullopt;
                    }
                    const std::size_t rhsPosition =
                        activeOps.findFirst(lhsPosition + 1, computeCap - lhsOps);
                    if (rhsPosition == FinalSiblingFusionMinOpTree::npos)
                    {
                        return std::nullopt;
                    }
                    const uint32_t lhs = nodes[lhsPosition];
                    const uint32_t rhs = nodes[rhsPosition];
                    return FinalSiblingFusionPairEdge{
                        .lhsPosition = lhsPosition,
                        .rhsPosition = rhsPosition,
                        .topoDistance = topoPosition[rhs] - topoPosition[lhs],
                        .storageDistance = lhs > rhs ? lhs - rhs : rhs - lhs,
                        .minNode = std::min(lhs, rhs),
                        .maxNode = std::max(lhs, rhs),
                    };
                };
                for (std::size_t lhsPosition = 0; lhsPosition < nodes.size(); ++lhsPosition)
                {
                    if (const auto edge = makePairEdge(lhsPosition))
                    {
                        pairQueue.push(*edge);
                    }
                }

                std::size_t pairOrder = 0;
                while (!pairQueue.empty())
                {
                    const FinalSiblingFusionPairEdge edge = pairQueue.top();
                    pairQueue.pop();
                    if (!active[edge.lhsPosition])
                    {
                        continue;
                    }
                    const auto currentEdge = makePairEdge(edge.lhsPosition);
                    if (!currentEdge)
                    {
                        continue;
                    }
                    if (currentEdge->rhsPosition != edge.rhsPosition)
                    {
                        ++stats.stalePairRefreshes;
                        pairQueue.push(*currentEdge);
                        continue;
                    }

                    active[edge.lhsPosition] = 0;
                    active[edge.rhsPosition] = 0;
                    activeOps.erase(edge.lhsPosition);
                    activeOps.erase(edge.rhsPosition);
                    const std::size_t fusedOps =
                        opCounts[edge.lhsPosition] + opCounts[edge.rhsPosition];
                    candidates.push_back(FinalSiblingFusionCandidate{
                        .lhs = edge.minNode,
                        .rhs = edge.maxNode,
                        .lhsActiveId = topoPosition[edge.minNode],
                        .rhsActiveId = topoPosition[edge.maxNode],
                        .gain = signature.incomingValues.size(),
                        .fusedOps = fusedOps,
                        .storageDistance = edge.storageDistance,
                        .topoDistance = edge.topoDistance,
                        .bucketOrder = currentBucketOrder,
                        .pairOrder = pairOrder++,
                    });
                    ++stats.exactEligible;
                    stats.eligibleProjectedBaeGain += signature.incomingValues.size();
                    ++stats.eligibleByGain[std::to_string(signature.incomingValues.size())];
                    ++stats.eligibleByFusedOps[std::to_string(fusedOps)];
                    ++stats.eligibleByStorageDistance[
                        finalSiblingFusionDistanceBucket(edge.storageDistance)];
                    ++stats.eligibleByTopoDistance[
                        finalSiblingFusionDistanceBucket(edge.topoDistance)];
                }
                stats.rejectedOverlapPairs = saturatedAdd(
                    stats.rejectedOverlapPairs,
                    static_cast<unsigned __int128>(capPairCount) - pairOrder);
            }

            for (uint32_t lhs = 0; lhs + 1 < supernodeCount; ++lhs)
            {
                const uint32_t rhs = lhs + 1;
                if (rhs >= build.supernodeKinds.size() ||
                    build.supernodeKinds[lhs] != ActivityScheduleSupernodeKind::Compute ||
                    build.supernodeKinds[rhs] != ActivityScheduleSupernodeKind::Compute)
                {
                    continue;
                }
                ++stats.adjacentPairsScanned;
                if (level[lhs] != level[rhs])
                {
                    ++stats.rejectedAdjacentLevel;
                    continue;
                }
                if (topoPosition[lhs] == kInvalidActivitySupernodeId ||
                    topoPosition[rhs] != topoPosition[lhs] + 1)
                {
                    ++stats.rejectedAdjacentTopo;
                    continue;
                }
                if (incomingValues[lhs] != incomingValues[rhs])
                {
                    ++stats.rejectedAdjacentValueSignature;
                    continue;
                }
                if (inputValues[lhs] != inputValues[rhs])
                {
                    ++stats.rejectedAdjacentInputSignature;
                    continue;
                }
                if (stateActivation[lhs] != 0 || stateActivation[rhs] != 0)
                {
                    ++stats.rejectedAdjacentStateActivation;
                    continue;
                }
                if (stateReads[lhs] != stateReads[rhs])
                {
                    ++stats.rejectedAdjacentStateSignature;
                    continue;
                }
                if (eventActivation[lhs] != 0 || eventActivation[rhs] != 0)
                {
                    ++stats.rejectedAdjacentEventActivation;
                    continue;
                }
                if (unclassifiedActivation[lhs] != 0 ||
                    unclassifiedActivation[rhs] != 0)
                {
                    ++stats.rejectedAdjacentUnclassifiedActivation;
                    continue;
                }
                const std::size_t lhsOps = build.supernodeToOps[lhs].size();
                const std::size_t rhsOps = build.supernodeToOps[rhs].size();
                if (lhsOps > computeCap || rhsOps > computeCap - lhsOps)
                {
                    ++stats.rejectedAdjacentCapacity;
                    continue;
                }
                ++stats.adjacentCapEligible;
                if (incomingValues[lhs].size() < options.finalSiblingFusionMinGain)
                {
                    ++stats.rejectedAdjacentMinGain;
                    continue;
                }
            }

            std::stable_sort(candidates.begin(),
                             candidates.end(),
                             [](const auto &lhs, const auto &rhs)
                             {
                                 if (lhs.gain != rhs.gain)
                                 {
                                     return lhs.gain > rhs.gain;
                                 }
                                 return std::tuple{lhs.bucketOrder,
                                                   lhs.pairOrder,
                                                   lhs.fusedOps,
                                                   lhs.lhs,
                                                   lhs.rhs} <
                                        std::tuple{rhs.bucketOrder,
                                                   rhs.pairOrder,
                                                   rhs.fusedOps,
                                                   rhs.lhs,
                                                   rhs.rhs};
                             });
            for (const auto &candidate : candidates)
            {
                if (stats.selected >= options.finalSiblingFusionMaxPairs)
                {
                    ++stats.rejectedSelectionPairLimit;
                    continue;
                }
                if (candidate.fusedOps >
                    stats.fusedOpLimit - std::min(stats.fusedOps, stats.fusedOpLimit))
                {
                    ++stats.rejectedSelectionBudget;
                    continue;
                }
                ++stats.selected;
                stats.fusedOps += candidate.fusedOps;
                stats.projectedBaeGain += candidate.gain;
                if (selectedCandidates != nullptr)
                {
                    selectedCandidates->push_back(candidate);
                }
                ++stats.selectedByGain[std::to_string(candidate.gain)];
                ++stats.selectedByFusedOps[std::to_string(candidate.fusedOps)];
                ++stats.selectedByStorageDistance[
                    finalSiblingFusionDistanceBucket(candidate.storageDistance)];
                ++stats.selectedByTopoDistance[
                    finalSiblingFusionDistanceBucket(candidate.topoDistance)];
            }
            return stats;
        }

        struct FinalFaninPullbackCandidate
        {
            uint32_t computeNode = kInvalidActivitySupernodeId;
            uint32_t source = kInvalidActivitySupernodeId;
            uint32_t target = kInvalidActivitySupernodeId;
            std::size_t opCount = 0;
            std::size_t maxValueWidth = 0;
            std::size_t removableInputs = 0;
            std::size_t gain = 0;
            std::vector<wolvrix::lib::grh::OperationId> touchedOps;
            std::vector<wolvrix::lib::grh::ValueId> touchedValues;
        };

        struct FinalFaninPullbackProbeStats
        {
            using CountMap = ActivityScheduleSummaryStats::KindCountMap;

            std::size_t scanned = 0;
            std::size_t pure = 0;
            std::size_t commonSource = 0;
            std::size_t exactEligible = 0;
            std::size_t selected = 0;
            std::size_t eligibleProjectedBaeGain = 0;
            std::size_t projectedBaeGain = 0;
            std::size_t movedOps = 0;
            std::size_t movedOpLimit = 0;
            std::size_t rejectedOwner = 0;
            std::size_t rejectedNodeSize = 0;
            std::size_t rejectedRestricted = 0;
            std::size_t rejectedKind = 0;
            std::size_t rejectedSideEffect = 0;
            std::size_t rejectedCloneForbidden = 0;
            std::size_t rejectedShape = 0;
            std::size_t rejectedWidth = 0;
            std::size_t rejectedPortOrDeclared = 0;
            std::size_t rejectedLiveoutCount = 0;
            std::size_t rejectedCone = 0;
            std::size_t rejectedNoDef = 0;
            std::size_t rejectedTargetPredecessor = 0;
            std::size_t rejectedThirdSource = 0;
            std::size_t rejectedSourceKind = 0;
            std::size_t rejectedExternalConsumer = 0;
            std::size_t rejectedTargetEmpty = 0;
            std::size_t rejectedCapacity = 0;
            std::size_t rejectedNoRemovableInput = 0;
            std::size_t rejectedMinGain = 0;
            std::size_t rejectedSelectionMoveLimit = 0;
            std::size_t rejectedSelectionBudget = 0;
            std::size_t rejectedSelectionCapacity = 0;
            std::size_t rejectedSelectionTargetEmpty = 0;
            std::size_t rejectedSelectionNodeOverlap = 0;
            std::size_t rejectedSelectionValueOverlap = 0;
            bool skippedOversize = false;
            bool skippedFinalTopo = false;
            CountMap eligibleByGain;
            CountMap eligibleByNodeOps;
            CountMap eligibleByMaxWidth;
            CountMap selectedByGain;
            CountMap selectedByNodeOps;
            CountMap selectedByMaxWidth;
        };

        FinalFaninPullbackProbeStats evaluateFinalFaninPullback(
            const wolvrix::lib::grh::Graph &graph,
            const ActivityScheduleOptions &options,
            const ComputeRewriteBuild &rewrite,
            const ActivityScheduleBuild &build,
            const ComputeNodeMaterializePerfStats &materializePerf,
            std::vector<FinalFaninPullbackCandidate> *selectedCandidates = nullptr)
        {
            using wolvrix::lib::grh::OperationId;
            using wolvrix::lib::grh::OperationIdHash;
            using wolvrix::lib::grh::ValueId;
            using wolvrix::lib::grh::ValueIdHash;
            using wolvrix::lib::grh::ValueType;

            FinalFaninPullbackProbeStats stats;
            if (selectedCandidates != nullptr)
            {
                selectedCandidates->clear();
            }
            const std::size_t computeSupernodeCap =
                options.maxOpInComputeSupernode == 0
                    ? std::numeric_limits<std::size_t>::max()
                    : options.maxOpInComputeSupernode;
            const auto ppmLimit =
                (static_cast<unsigned __int128>(rewrite.stats.computeNodeOpsTotal) *
                 options.finalFaninPullbackMaxMovedOpPpm) /
                1000000U;
            stats.movedOpLimit =
                ppmLimit > std::numeric_limits<std::size_t>::max()
                    ? std::numeric_limits<std::size_t>::max()
                    : static_cast<std::size_t>(ppmLimit);

            if (materializePerf.splitOversizeComputeNodes != 0)
            {
                stats.skippedOversize = true;
                return stats;
            }
            if (options.finalTopoPolicy != "level-id")
            {
                stats.skippedFinalTopo = true;
                return stats;
            }

            const auto ownerOfOp = [&](OperationId opId)
            {
                if (!opId.valid() || opId.index - 1 >= build.opToSupernode.size())
                {
                    return kInvalidActivitySupernodeId;
                }
                return build.opToSupernode[opId.index - 1];
            };
            const auto isComputeSupernode = [&](uint32_t supernode)
            {
                return supernode < build.supernodeKinds.size() &&
                       build.supernodeKinds[supernode] == ActivityScheduleSupernodeKind::Compute;
            };

            std::vector<uint32_t> ownerByComputeNode(rewrite.computeNodes.size(),
                                                     kInvalidActivitySupernodeId);
            std::vector<bool> ambiguousComputeNodeOwner(rewrite.computeNodes.size(), false);
            for (uint32_t supernode = 0; supernode < build.computeNodesBySupernode.size(); ++supernode)
            {
                for (const uint32_t computeNode : build.computeNodesBySupernode[supernode])
                {
                    if (computeNode >= ownerByComputeNode.size())
                    {
                        continue;
                    }
                    if (ownerByComputeNode[computeNode] != kInvalidActivitySupernodeId &&
                        ownerByComputeNode[computeNode] != supernode)
                    {
                        ambiguousComputeNodeOwner[computeNode] = true;
                    }
                    else
                    {
                        ownerByComputeNode[computeNode] = supernode;
                    }
                }
            }

            std::unordered_set<ValueId, ValueIdHash> portValues;
            for (const auto &port : graph.outputPorts())
            {
                portValues.insert(port.value);
            }
            for (const auto &port : graph.inoutPorts())
            {
                portValues.insert(port.in);
                portValues.insert(port.out);
                portValues.insert(port.oe);
            }

            std::unordered_map<ValueId, std::vector<OperationId>, ValueIdHash> implicitIndexUsers;
            for (const OperationId opId : graph.operations())
            {
                const auto op = graph.getOperation(opId);
                if (const auto indexValue = regToMemIntentSliceIndexValue(graph, op))
                {
                    implicitIndexUsers[*indexValue].push_back(opId);
                }
            }

            std::vector<FinalFaninPullbackCandidate> candidates;
            candidates.reserve(rewrite.computeNodes.size() / 16 + 1);
            for (uint32_t computeNodeId = 0; computeNodeId < rewrite.computeNodes.size(); ++computeNodeId)
            {
                ++stats.scanned;
                const auto &node = rewrite.computeNodes[computeNodeId];
                const uint32_t target = ownerByComputeNode[computeNodeId];
                if (ambiguousComputeNodeOwner[computeNodeId] ||
                    target == kInvalidActivitySupernodeId ||
                    !isComputeSupernode(target) ||
                    target >= build.supernodeToOps.size())
                {
                    ++stats.rejectedOwner;
                    continue;
                }
                if (node.ops.empty() || node.ops.size() > options.finalFaninPullbackMaxNodeOps)
                {
                    ++stats.rejectedNodeSize;
                    continue;
                }
                if (node.indivisible || !node.intentGroup.empty())
                {
                    ++stats.rejectedRestricted;
                    continue;
                }

                std::unordered_set<OperationId, OperationIdHash> nodeOps(node.ops.begin(), node.ops.end());
                bool invalidOwner = false;
                bool invalidKind = false;
                bool sideEffect = false;
                bool cloneForbidden = false;
                bool invalidShape = false;
                bool invalidWidth = false;
                bool anchoredResult = false;
                std::size_t maxValueWidth = 0;
                std::unordered_set<ValueId, ValueIdHash> nodeResults;
                std::unordered_set<ValueId, ValueIdHash> touchedValues;
                for (const OperationId opId : node.ops)
                {
                    invalidOwner |= ownerOfOp(opId) != target;
                    const auto op = graph.getOperation(opId);
                    invalidKind |= !isCloneableLocalSharedComputeOpKind(op.kind());
                    sideEffect |= opHasSideEffects(op);
                    cloneForbidden |= hasLocalSharedCloneForbiddenAttr(op);
                    invalidShape |= op.results().empty();
                    for (const ValueId value : op.operands())
                    {
                        touchedValues.insert(value);
                        const auto valueInfo = graph.getValue(value);
                        if (valueInfo.type() != ValueType::Logic || valueInfo.width() <= 0)
                        {
                            invalidWidth = true;
                            continue;
                        }
                        const std::size_t width = static_cast<std::size_t>(valueInfo.width());
                        maxValueWidth = std::max(maxValueWidth, width);
                        invalidWidth |= width > options.finalFaninPullbackMaxValueWidth;
                    }
                    for (const ValueId value : op.results())
                    {
                        nodeResults.insert(value);
                        touchedValues.insert(value);
                        const auto valueInfo = graph.getValue(value);
                        if (valueInfo.type() != ValueType::Logic || valueInfo.width() <= 0)
                        {
                            invalidWidth = true;
                        }
                        else
                        {
                            const std::size_t width = static_cast<std::size_t>(valueInfo.width());
                            maxValueWidth = std::max(maxValueWidth, width);
                            invalidWidth |= width > options.finalFaninPullbackMaxValueWidth;
                        }
                        anchoredResult |= isDeclaredCutValue(graph, rewrite.canonicalValues, value) ||
                                          valueInfo.isInput() || valueInfo.isOutput() ||
                                          valueInfo.isInout() || portValues.contains(value);
                    }
                }
                if (invalidOwner)
                {
                    ++stats.rejectedOwner;
                    continue;
                }
                if (invalidKind)
                {
                    ++stats.rejectedKind;
                    continue;
                }
                if (sideEffect)
                {
                    ++stats.rejectedSideEffect;
                    continue;
                }
                if (cloneForbidden)
                {
                    ++stats.rejectedCloneForbidden;
                    continue;
                }
                if (invalidShape)
                {
                    ++stats.rejectedShape;
                    continue;
                }
                if (invalidWidth)
                {
                    ++stats.rejectedWidth;
                    continue;
                }
                ++stats.pure;
                if (anchoredResult)
                {
                    ++stats.rejectedPortOrDeclared;
                    continue;
                }

                std::vector<ValueId> liveouts;
                for (const ValueId value : nodeResults)
                {
                    bool external = false;
                    const auto usersOwner_value = graph.getValue(value);
                    for (const auto &user : usersOwner_value.users())
                    {
                        if (!user.operation.valid() || !nodeOps.contains(user.operation))
                        {
                            external = true;
                            break;
                        }
                    }
                    if (!external)
                    {
                        const auto implicitIt = implicitIndexUsers.find(value);
                        if (implicitIt != implicitIndexUsers.end())
                        {
                            external = std::any_of(
                                implicitIt->second.begin(),
                                implicitIt->second.end(),
                                [&](OperationId user) { return !nodeOps.contains(user); });
                        }
                    }
                    if (external)
                    {
                        liveouts.push_back(value);
                    }
                }
                if (liveouts.size() != 1)
                {
                    ++stats.rejectedLiveoutCount;
                    continue;
                }
                const ValueId liveout = liveouts.front();

                std::unordered_set<OperationId, OperationIdHash> reverseCovered;
                std::vector<OperationId> reverseWorklist;
                const OperationId root = graph.valueDef(liveout);
                if (root.valid() && nodeOps.contains(root))
                {
                    reverseCovered.insert(root);
                    reverseWorklist.push_back(root);
                }
                while (!reverseWorklist.empty())
                {
                    const OperationId current = reverseWorklist.back();
                    reverseWorklist.pop_back();
                    for (const ValueId operand : graph.opOperands(current))
                    {
                        const OperationId def = graph.valueDef(operand);
                        if (def.valid() && nodeOps.contains(def) && reverseCovered.insert(def).second)
                        {
                            reverseWorklist.push_back(def);
                        }
                    }
                }
                if (reverseCovered.size() != node.ops.size())
                {
                    ++stats.rejectedCone;
                    continue;
                }

                std::unordered_set<ValueId, ValueIdHash> boundarySet;
                for (const OperationId opId : node.ops)
                {
                    for (const ValueId operand : graph.opOperands(opId))
                    {
                        const OperationId def = graph.valueDef(operand);
                        if (!def.valid() || !nodeOps.contains(def))
                        {
                            boundarySet.insert(operand);
                        }
                    }
                }
                std::vector<ValueId> boundaryInputs(boundarySet.begin(), boundarySet.end());
                std::sort(boundaryInputs.begin(),
                          boundaryInputs.end(),
                          [](ValueId lhs, ValueId rhs) { return lhs.index < rhs.index; });
                uint32_t source = kInvalidActivitySupernodeId;
                bool noDef = false;
                bool targetPredecessor = false;
                bool thirdSource = false;
                bool sourceKind = false;
                for (const ValueId value : boundaryInputs)
                {
                    const OperationId def = graph.valueDef(value);
                    if (!def.valid())
                    {
                        noDef = true;
                        continue;
                    }
                    const uint32_t owner = ownerOfOp(def);
                    if (owner == kInvalidActivitySupernodeId)
                    {
                        noDef = true;
                        continue;
                    }
                    if (owner == target)
                    {
                        targetPredecessor = true;
                        continue;
                    }
                    if (!isComputeSupernode(owner))
                    {
                        sourceKind = true;
                        continue;
                    }
                    if (source == kInvalidActivitySupernodeId)
                    {
                        source = owner;
                    }
                    else if (source != owner)
                    {
                        thirdSource = true;
                    }
                }
                if (noDef)
                {
                    ++stats.rejectedNoDef;
                    continue;
                }
                if (targetPredecessor)
                {
                    ++stats.rejectedTargetPredecessor;
                    continue;
                }
                if (thirdSource)
                {
                    ++stats.rejectedThirdSource;
                    continue;
                }
                if (sourceKind || source == kInvalidActivitySupernodeId || source == target)
                {
                    ++stats.rejectedSourceKind;
                    continue;
                }
                ++stats.commonSource;

                bool invalidExternalConsumer = false;
                bool haveExternalConsumer = false;
                const auto usersOwner_liveout = graph.getValue(liveout);
                for (const auto &user : usersOwner_liveout.users())
                {
                    if (user.operation.valid() && nodeOps.contains(user.operation))
                    {
                        continue;
                    }
                    haveExternalConsumer = true;
                    if (!user.operation.valid() || ownerOfOp(user.operation) != target)
                    {
                        invalidExternalConsumer = true;
                    }
                }
                const auto implicitLiveoutIt = implicitIndexUsers.find(liveout);
                if (implicitLiveoutIt != implicitIndexUsers.end())
                {
                    for (const OperationId user : implicitLiveoutIt->second)
                    {
                        if (nodeOps.contains(user))
                        {
                            continue;
                        }
                        haveExternalConsumer = true;
                        if (ownerOfOp(user) != target)
                        {
                            invalidExternalConsumer = true;
                        }
                    }
                }
                if (!haveExternalConsumer || invalidExternalConsumer)
                {
                    ++stats.rejectedExternalConsumer;
                    continue;
                }
                if (build.supernodeToOps[target].size() <= node.ops.size())
                {
                    ++stats.rejectedTargetEmpty;
                    continue;
                }
                if (build.supernodeToOps[source].size() > computeSupernodeCap ||
                    node.ops.size() >
                        computeSupernodeCap - build.supernodeToOps[source].size())
                {
                    ++stats.rejectedCapacity;
                    continue;
                }

                std::size_t removableInputs = 0;
                for (const ValueId value : boundaryInputs)
                {
                    bool remainingTargetUse = false;
                    const auto usersOwner_value = graph.getValue(value);
                    for (const auto &user : usersOwner_value.users())
                    {
                        if (user.operation.valid() && !nodeOps.contains(user.operation) &&
                            ownerOfOp(user.operation) == target)
                        {
                            remainingTargetUse = true;
                            break;
                        }
                    }
                    if (!remainingTargetUse)
                    {
                        const auto implicitIt = implicitIndexUsers.find(value);
                        if (implicitIt != implicitIndexUsers.end())
                        {
                            remainingTargetUse = std::any_of(
                                implicitIt->second.begin(),
                                implicitIt->second.end(),
                                [&](OperationId user)
                                {
                                    return !nodeOps.contains(user) && ownerOfOp(user) == target;
                                });
                        }
                    }
                    removableInputs += remainingTargetUse ? 0 : 1;
                }
                if (removableInputs == 0)
                {
                    ++stats.rejectedNoRemovableInput;
                    continue;
                }
                const std::size_t gain = removableInputs - 1;
                if (gain < options.finalFaninPullbackMinGain)
                {
                    ++stats.rejectedMinGain;
                    continue;
                }

                FinalFaninPullbackCandidate candidate;
                candidate.computeNode = computeNodeId;
                candidate.source = source;
                candidate.target = target;
                candidate.opCount = node.ops.size();
                candidate.maxValueWidth = maxValueWidth;
                candidate.removableInputs = removableInputs;
                candidate.gain = gain;
                candidate.touchedOps = node.ops;
                candidate.touchedValues.assign(touchedValues.begin(), touchedValues.end());
                std::sort(candidate.touchedValues.begin(),
                          candidate.touchedValues.end(),
                          [](ValueId lhs, ValueId rhs) { return lhs.index < rhs.index; });
                candidates.push_back(std::move(candidate));
                ++stats.exactEligible;
                stats.eligibleProjectedBaeGain += gain;
                ++stats.eligibleByGain[std::to_string(gain)];
                ++stats.eligibleByNodeOps[std::to_string(node.ops.size())];
                ++stats.eligibleByMaxWidth[std::to_string(maxValueWidth)];
            }

            std::stable_sort(candidates.begin(),
                             candidates.end(),
                             [](const auto &lhs, const auto &rhs)
                             {
                                 if (lhs.gain != rhs.gain)
                                 {
                                     return lhs.gain > rhs.gain;
                                 }
                                 return std::tuple{lhs.opCount,
                                                   lhs.maxValueWidth,
                                                   lhs.computeNode} <
                                        std::tuple{rhs.opCount,
                                                   rhs.maxValueWidth,
                                                   rhs.computeNode};
                             });

            std::vector<std::size_t> projectedOps;
            projectedOps.reserve(build.supernodeToOps.size());
            for (const auto &ops : build.supernodeToOps)
            {
                projectedOps.push_back(ops.size());
            }
            std::unordered_set<OperationId, OperationIdHash> selectedOps;
            std::unordered_set<ValueId, ValueIdHash> selectedValues;
            for (const auto &candidate : candidates)
            {
                if (stats.selected >= options.finalFaninPullbackMaxMoves)
                {
                    ++stats.rejectedSelectionMoveLimit;
                    continue;
                }
                if (candidate.opCount > stats.movedOpLimit -
                                            std::min(stats.movedOps, stats.movedOpLimit))
                {
                    ++stats.rejectedSelectionBudget;
                    continue;
                }
                if (std::any_of(candidate.touchedOps.begin(),
                                candidate.touchedOps.end(),
                                [&](OperationId op) { return selectedOps.contains(op); }))
                {
                    ++stats.rejectedSelectionNodeOverlap;
                    continue;
                }
                if (std::any_of(candidate.touchedValues.begin(),
                                candidate.touchedValues.end(),
                                [&](ValueId value) { return selectedValues.contains(value); }))
                {
                    ++stats.rejectedSelectionValueOverlap;
                    continue;
                }
                if (candidate.source >= projectedOps.size() ||
                    projectedOps[candidate.source] > computeSupernodeCap ||
                    candidate.opCount >
                        computeSupernodeCap - projectedOps[candidate.source])
                {
                    ++stats.rejectedSelectionCapacity;
                    continue;
                }
                if (candidate.target >= projectedOps.size() ||
                    projectedOps[candidate.target] <= candidate.opCount)
                {
                    ++stats.rejectedSelectionTargetEmpty;
                    continue;
                }

                projectedOps[candidate.source] += candidate.opCount;
                projectedOps[candidate.target] -= candidate.opCount;
                selectedOps.insert(candidate.touchedOps.begin(), candidate.touchedOps.end());
                selectedValues.insert(candidate.touchedValues.begin(), candidate.touchedValues.end());
                ++stats.selected;
                stats.movedOps += candidate.opCount;
                stats.projectedBaeGain += candidate.gain;
                if (selectedCandidates != nullptr)
                {
                    selectedCandidates->push_back(candidate);
                }
                ++stats.selectedByGain[std::to_string(candidate.gain)];
                ++stats.selectedByNodeOps[std::to_string(candidate.opCount)];
                ++stats.selectedByMaxWidth[std::to_string(candidate.maxValueWidth)];
            }
            return stats;
        }

        bool isTerminalPushforwardOpKind(wolvrix::lib::grh::OperationKind kind) noexcept
        {
            using wolvrix::lib::grh::OperationKind;
            switch (kind)
            {
            case OperationKind::kEq:
            case OperationKind::kNe:
            case OperationKind::kCaseEq:
            case OperationKind::kCaseNe:
            case OperationKind::kWildcardEq:
            case OperationKind::kWildcardNe:
            case OperationKind::kLt:
            case OperationKind::kLe:
            case OperationKind::kGt:
            case OperationKind::kGe:
            case OperationKind::kAnd:
            case OperationKind::kOr:
            case OperationKind::kXor:
            case OperationKind::kXnor:
            case OperationKind::kNot:
            case OperationKind::kLogicAnd:
            case OperationKind::kLogicOr:
            case OperationKind::kLogicNot:
            case OperationKind::kReduceAnd:
            case OperationKind::kReduceOr:
            case OperationKind::kReduceXor:
            case OperationKind::kReduceNor:
            case OperationKind::kReduceNand:
            case OperationKind::kReduceXnor:
            case OperationKind::kAssign:
            case OperationKind::kSliceStatic:
                return true;
            default:
                return false;
            }
        }

        struct FinalTerminalPushforwardProfile
        {
            bool enabled = false;
            bool valid = true;
            std::size_t computeRows = 0;
            std::size_t ignoredCommitRows = 0;
            std::vector<std::uint64_t> computeFire;
            std::string error = "none";
        };

        std::vector<std::string_view> splitTerminalPushforwardProfileRow(
            const std::string &line)
        {
            std::vector<std::string_view> fields;
            std::size_t start = 0;
            while (true)
            {
                const std::size_t end = line.find('\t', start);
                fields.emplace_back(line.data() + start,
                                    (end == std::string::npos ? line.size() : end) -
                                        start);
                if (end == std::string::npos)
                {
                    break;
                }
                start = end + 1;
            }
            return fields;
        }

        bool parseTerminalPushforwardProfileUnsigned(std::string_view text,
                                                     std::uint64_t &value)
        {
            if (text.empty() ||
                text.find_first_not_of("0123456789") != std::string_view::npos)
            {
                return false;
            }
            try
            {
                value = static_cast<std::uint64_t>(
                    std::stoull(std::string(text)));
            }
            catch (const std::exception &)
            {
                return false;
            }
            return true;
        }

        FinalTerminalPushforwardProfile loadFinalTerminalPushforwardProfile(
            const ActivityScheduleOptions &options,
            const ActivityScheduleBuild &build)
        {
            FinalTerminalPushforwardProfile profile;
            if (options.finalTerminalPushforwardProfilePath.empty())
            {
                return profile;
            }
            profile.enabled = true;

            const std::size_t computeSupernodes = static_cast<std::size_t>(
                std::count(build.supernodeKinds.begin(),
                           build.supernodeKinds.end(),
                           ActivityScheduleSupernodeKind::Compute));
            profile.computeFire.resize(computeSupernodes);
            for (std::size_t supernode = 0;
                 supernode < build.supernodeKinds.size();
                 ++supernode)
            {
                const bool expectedCompute = supernode < computeSupernodes;
                const bool actualCompute =
                    build.supernodeKinds[supernode] ==
                    ActivityScheduleSupernodeKind::Compute;
                if (expectedCompute != actualCompute)
                {
                    profile.valid = false;
                    profile.error = "non_contiguous_compute_ids";
                    return profile;
                }
            }

            std::ifstream input(options.finalTerminalPushforwardProfilePath);
            if (!input.is_open())
            {
                profile.valid = false;
                profile.error = "open_failed";
                return profile;
            }

            std::vector<bool> seen(computeSupernodes, false);
            bool haveHeader = false;
            std::string line;
            std::size_t lineNumber = 0;
            while (std::getline(input, line))
            {
                ++lineNumber;
                if (!line.empty() && line.back() == '\r')
                {
                    line.pop_back();
                }
                if (line.empty() || line.front() == '#')
                {
                    continue;
                }
                const auto fields = splitTerminalPushforwardProfileRow(line);
                if (!haveHeader)
                {
                    haveHeader = true;
                    if (fields.size() != 3 || fields[0] != "supernode_id" ||
                        fields[1] != "phase" || fields[2] != "f")
                    {
                        profile.valid = false;
                        profile.error = "invalid_header";
                        return profile;
                    }
                    continue;
                }
                if (fields.size() != 3)
                {
                    profile.valid = false;
                    profile.error = "line_" + std::to_string(lineNumber) +
                                    "_column_count";
                    return profile;
                }
                if (fields[1] != "compute" && fields[1] != "commit")
                {
                    profile.valid = false;
                    profile.error = "line_" + std::to_string(lineNumber) +
                                    "_invalid_phase";
                    return profile;
                }

                std::uint64_t supernode = 0;
                std::uint64_t fire = 0;
                if (!parseTerminalPushforwardProfileUnsigned(fields[0], supernode))
                {
                    profile.valid = false;
                    profile.error = "line_" + std::to_string(lineNumber) +
                                    "_invalid_id";
                    return profile;
                }
                if (!parseTerminalPushforwardProfileUnsigned(fields[2], fire))
                {
                    profile.valid = false;
                    profile.error = "line_" + std::to_string(lineNumber) +
                                    "_invalid_fire";
                    return profile;
                }
                if (fields[1] == "commit")
                {
                    ++profile.ignoredCommitRows;
                    continue;
                }
                if (supernode >= computeSupernodes)
                {
                    profile.valid = false;
                    profile.error = "line_" + std::to_string(lineNumber) +
                                    "_compute_id_out_of_range";
                    return profile;
                }
                const std::size_t index = static_cast<std::size_t>(supernode);
                if (seen[index])
                {
                    profile.valid = false;
                    profile.error = "line_" + std::to_string(lineNumber) +
                                    "_duplicate_compute_id";
                    return profile;
                }
                seen[index] = true;
                profile.computeFire[index] = fire;
                ++profile.computeRows;
            }
            if (input.bad())
            {
                profile.valid = false;
                profile.error = "read_failed";
                return profile;
            }
            if (!haveHeader)
            {
                profile.valid = false;
                profile.error = "missing_header";
                return profile;
            }
            if (profile.computeRows != computeSupernodes ||
                std::find(seen.begin(), seen.end(), false) != seen.end())
            {
                profile.valid = false;
                profile.error = "missing_compute_ids";
                return profile;
            }
            return profile;
        }

        struct FinalTerminalPushforwardCandidate
        {
            uint32_t computeNode = kInvalidActivitySupernodeId;
            uint32_t source = kInvalidActivitySupernodeId;
            uint32_t target = kInvalidActivitySupernodeId;
            std::size_t opCount = 0;
            std::size_t sourceOps = 0;
            std::size_t targetOps = 0;
            std::size_t maxValueWidth = 0;
            std::size_t pairMultiplicity = 0;
            std::size_t removedBae = 0;
            std::size_t addedBae = 0;
            std::size_t baeGain = 0;
            std::size_t removedBoundaryValues = 0;
            std::size_t addedBoundaryValues = 0;
            std::size_t boundaryValueGain = 0;
            std::size_t removedBytes = 0;
            std::size_t addedBytes = 0;
            std::size_t byteGain = 0;
            std::size_t topoDistance = 0;
            std::size_t storageDistance = 0;
            std::uint64_t sourceFire = 0;
            std::uint64_t targetFire = 0;
            wolvrix::lib::grh::OperationKind outputKind =
                wolvrix::lib::grh::OperationKind::kConstant;
            std::vector<wolvrix::lib::grh::ValueId> inputs;
            std::vector<wolvrix::lib::grh::ValueId> outputs;
        };

        struct FinalTerminalPushforwardProbeStats
        {
            using CountMap = ActivityScheduleSummaryStats::KindCountMap;

            std::size_t scanned = 0;
            std::size_t pure = 0;
            std::size_t exactEligible = 0;
            std::size_t selected = 0;
            std::size_t eligibleBaeGain = 0;
            std::size_t selectedBaeGain = 0;
            std::size_t eligibleBoundaryValueGain = 0;
            std::size_t selectedBoundaryValueGain = 0;
            std::size_t eligibleByteGain = 0;
            std::size_t selectedByteGain = 0;
            std::size_t movedOps = 0;
            std::size_t movedOpLimit = 0;
            std::size_t rejectedOwner = 0;
            std::size_t rejectedNodeSize = 0;
            std::size_t rejectedRestricted = 0;
            std::size_t rejectedKind = 0;
            std::size_t rejectedSideEffect = 0;
            std::size_t rejectedCloneForbidden = 0;
            std::size_t rejectedShape = 0;
            std::size_t rejectedWidth = 0;
            std::size_t rejectedPortOrDeclared = 0;
            std::size_t rejectedNoInputs = 0;
            std::size_t rejectedTooManyInputs = 0;
            std::size_t rejectedInputOwner = 0;
            std::size_t rejectedNoOutputs = 0;
            std::size_t rejectedTooManyOutputs = 0;
            std::size_t rejectedInvalidConsumer = 0;
            std::size_t rejectedThirdTarget = 0;
            std::size_t rejectedHiddenConsumer = 0;
            std::size_t rejectedSourceEmpty = 0;
            std::size_t rejectedCapacity = 0;
            std::size_t rejectedFanoutMismatch = 0;
            std::size_t rejectedBaeGain = 0;
            std::size_t rejectedBoundaryValueGain = 0;
            std::size_t rejectedByteGain = 0;
            std::size_t rejectedStrictNonZeroAdd = 0;
            std::size_t rejectedProfileInvalid = 0;
            std::size_t rejectedProfileMinSourceFire = 0;
            std::size_t rejectedProfileTargetFireGtSource = 0;
            std::size_t rejectedSelectionMoveLimit = 0;
            std::size_t rejectedSelectionBudget = 0;
            std::size_t rejectedSelectionTouchedSupernode = 0;
            bool skippedOversize = false;
            bool profileEnabled = false;
            bool profileValid = true;
            std::size_t profileComputeRows = 0;
            std::size_t profileIgnoredCommitRows = 0;
            std::string profileError = "none";
            CountMap eligibleByBaeGain;
            CountMap eligibleByBoundaryValueGain;
            CountMap eligibleByNodeOps;
            CountMap eligibleByOutputKind;
            CountMap eligibleByPairMultiplicity;
            CountMap selectedByBaeGain;
            CountMap selectedByBoundaryValueGain;
            CountMap selectedByNodeOps;
            CountMap selectedByOutputKind;
            CountMap selectedByPairMultiplicity;
        };

        // Stage 27 deliberately reuses the strict, fail-closed TSV parser used
        // by the Stage 26 terminal probe.  Keeping the parser's validation in
        // one place is important: a peer probe must never silently turn a
        // missing or malformed fire row into a zero-fire candidate.
        FinalTerminalPushforwardProfile loadFinalSharedInputPeerProfile(
            const ActivityScheduleOptions &options,
            const ActivityScheduleBuild &build)
        {
            if (options.finalSharedInputPeerProfilePath.empty())
            {
                return {};
            }
            ActivityScheduleOptions profileOptions = options;
            profileOptions.finalTerminalPushforwardProfilePath =
                options.finalSharedInputPeerProfilePath;
            return loadFinalTerminalPushforwardProfile(profileOptions, build);
        }

        struct FinalSharedInputPeerCandidate
        {
            uint32_t computeNode = kInvalidActivitySupernodeId;
            uint32_t source = kInvalidActivitySupernodeId;
            uint32_t peer = kInvalidActivitySupernodeId;
            std::size_t opCount = 0;
            std::size_t sourceOps = 0;
            std::size_t peerOps = 0;
            std::size_t inputCount = 0;
            std::size_t outputCount = 0;
            std::size_t sharedInputCount = 0;
            std::size_t removedBae = 0;
            std::size_t addedBae = 0;
            std::size_t baeGain = 0;
            std::size_t removedBoundaryValues = 0;
            std::size_t addedBoundaryValues = 0;
            std::size_t boundaryValueGain = 0;
            std::size_t removedBytes = 0;
            std::size_t addedBytes = 0;
            std::size_t byteGain = 0;
            // These are conservative emitter-independent proxies.  The
            // schedule pass has no active-word/CPP batch map, so they use
            // logical input bytes and 8-byte chunks as upper bounds rather
            // than exact generated-byte savings.
            std::size_t activeByteGainUpperBound = 0;
            std::size_t activeChunkGainUpperBound = 0;
            std::size_t dagDelta = 0;
            std::size_t topoDistance = 0;
            std::size_t storageDistance = 0;
            std::uint64_t sourceFire = 0;
            std::uint64_t peerFire = 0;
            std::int64_t workProxy = 0;
            std::vector<wolvrix::lib::grh::ValueId> inputs;
            std::vector<wolvrix::lib::grh::ValueId> outputs;
        };

        struct FinalSharedInputPeerProbeStats
        {
            using CountMap = ActivityScheduleSummaryStats::KindCountMap;

            std::size_t scanned = 0;
            std::size_t pure = 0;
            std::size_t exactEligible = 0;
            std::size_t selected = 0;
            std::size_t eligibleBaeGain = 0;
            std::size_t selectedBaeGain = 0;
            std::size_t eligibleBoundaryValueGain = 0;
            std::size_t selectedBoundaryValueGain = 0;
            std::size_t eligibleByteGain = 0;
            std::size_t selectedByteGain = 0;
            std::size_t eligibleActiveByteGainUpperBound = 0;
            std::size_t selectedActiveByteGainUpperBound = 0;
            std::size_t eligibleActiveChunkGainUpperBound = 0;
            std::size_t selectedActiveChunkGainUpperBound = 0;
            std::int64_t eligibleWorkProxy = 0;
            std::int64_t selectedWorkProxy = 0;
            std::size_t movedOps = 0;
            std::size_t movedOpLimit = 0;
            std::size_t rejectedOwner = 0;
            std::size_t rejectedSplitOrNodeSize = 0;
            std::size_t rejectedSourceEmpty = 0;
            std::size_t rejectedRestricted = 0;
            std::size_t rejectedKind = 0;
            std::size_t rejectedSideEffect = 0;
            std::size_t rejectedCloneForbidden = 0;
            std::size_t rejectedWidth = 0;
            std::size_t rejectedDeclaredOrPort = 0;
            std::size_t rejectedNoInputs = 0;
            std::size_t rejectedInputNoDef = 0;
            std::size_t rejectedInputTooMany = 0;
            std::size_t rejectedNoCommonPeer = 0;
            std::size_t rejectedPeerInvalid = 0;
            std::size_t rejectedCapacity = 0;
            std::size_t rejectedPeerScanLimit = 0;
            std::size_t rejectedOutputConsumer = 0;
            std::size_t rejectedTerminal = 0;
            std::size_t rejectedOutputTooMany = 0;
            std::size_t rejectedNoRemovableInput = 0;
            std::size_t rejectedInputOwnerSource = 0;
            std::size_t rejectedFanoutMismatch = 0;
            std::size_t rejectedDagSupport = 0;
            std::size_t rejectedProfileInvalid = 0;
            std::size_t rejectedProfileMinSourceFire = 0;
            std::size_t rejectedProfilePeerFireGtSource = 0;
            std::size_t rejectedSelectionMoveLimit = 0;
            std::size_t rejectedSelectionBudget = 0;
            std::size_t rejectedSelectionTouchedSupernode = 0;
            std::size_t rejectedSelectionCandidateLimit = 0;
            std::size_t candidateScanLimit = 0;
            bool truncated = false;
            bool skippedOversize = false;
            bool profileEnabled = false;
            bool profileValid = true;
            std::size_t profileComputeRows = 0;
            std::size_t profileIgnoredCommitRows = 0;
            std::string profileError = "none";
            CountMap eligibleByNodeOps;
            CountMap eligibleByInputs;
            CountMap eligibleByOutputs;
            CountMap eligibleBySharedInputs;
            CountMap selectedByNodeOps;
            CountMap selectedByInputs;
            CountMap selectedByOutputs;
            CountMap selectedBySharedInputs;
        };

        std::string formatTerminalPushforwardValueIds(
            const std::vector<wolvrix::lib::grh::ValueId> &values)
        {
            std::ostringstream out;
            for (std::size_t index = 0; index < values.size(); ++index)
            {
                if (index != 0)
                {
                    out << ",";
                }
                out << values[index].index;
            }
            return out.str();
        }

        FinalTerminalPushforwardProbeStats evaluateFinalTerminalPushforward(
            const wolvrix::lib::grh::Graph &graph,
            const ActivityScheduleOptions &options,
            const ComputeRewriteBuild &rewrite,
            const ActivityScheduleBuild &build,
            const ComputeNodeMaterializePerfStats &materializePerf,
            std::vector<FinalTerminalPushforwardCandidate> *selectedCandidates = nullptr)
        {
            using wolvrix::lib::grh::OperationId;
            using wolvrix::lib::grh::OperationIdHash;
            using wolvrix::lib::grh::ValueId;
            using wolvrix::lib::grh::ValueIdHash;
            using wolvrix::lib::grh::ValueType;

            FinalTerminalPushforwardProbeStats stats;
            if (selectedCandidates != nullptr)
            {
                selectedCandidates->clear();
            }
            const FinalTerminalPushforwardProfile profile =
                loadFinalTerminalPushforwardProfile(options, build);
            stats.profileEnabled = profile.enabled;
            stats.profileValid = profile.valid;
            stats.profileComputeRows = profile.computeRows;
            stats.profileIgnoredCommitRows = profile.ignoredCommitRows;
            stats.profileError = profile.error;
            if (profile.enabled && !profile.valid)
            {
                ++stats.rejectedProfileInvalid;
                return stats;
            }
            if (materializePerf.splitOversizeComputeNodes != 0)
            {
                stats.skippedOversize = true;
                return stats;
            }

            const std::size_t computeSupernodeCap =
                options.maxOpInComputeSupernode == 0
                    ? std::numeric_limits<std::size_t>::max()
                    : options.maxOpInComputeSupernode;
            const auto ppmLimit =
                (static_cast<unsigned __int128>(rewrite.stats.computeNodeOpsTotal) *
                 options.finalTerminalPushforwardMaxMovedOpPpm) /
                1000000U;
            stats.movedOpLimit =
                ppmLimit > std::numeric_limits<std::size_t>::max()
                    ? std::numeric_limits<std::size_t>::max()
                    : static_cast<std::size_t>(ppmLimit);

            const auto ownerOfOp = [&](OperationId opId)
            {
                if (!opId.valid() || opId.index - 1 >= build.opToSupernode.size())
                {
                    return kInvalidActivitySupernodeId;
                }
                return build.opToSupernode[opId.index - 1];
            };
            const auto isComputeSupernode = [&](uint32_t supernode)
            {
                return supernode < build.supernodeKinds.size() &&
                       build.supernodeKinds[supernode] ==
                           ActivityScheduleSupernodeKind::Compute;
            };

            std::vector<uint32_t> ownerByComputeNode(rewrite.computeNodes.size(),
                                                     kInvalidActivitySupernodeId);
            std::vector<bool> ambiguousComputeNodeOwner(rewrite.computeNodes.size(), false);
            for (uint32_t supernode = 0; supernode < build.computeNodesBySupernode.size();
                 ++supernode)
            {
                for (const uint32_t computeNode : build.computeNodesBySupernode[supernode])
                {
                    if (computeNode >= ownerByComputeNode.size())
                    {
                        continue;
                    }
                    if (ownerByComputeNode[computeNode] != kInvalidActivitySupernodeId &&
                        ownerByComputeNode[computeNode] != supernode)
                    {
                        ambiguousComputeNodeOwner[computeNode] = true;
                    }
                    else
                    {
                        ownerByComputeNode[computeNode] = supernode;
                    }
                }
            }

            std::unordered_set<ValueId, ValueIdHash> portValues;
            for (const auto &port : graph.outputPorts())
            {
                portValues.insert(port.value);
            }
            for (const auto &port : graph.inoutPorts())
            {
                portValues.insert(port.in);
                portValues.insert(port.out);
                portValues.insert(port.oe);
            }

            std::unordered_map<ValueId, std::vector<OperationId>, ValueIdHash>
                implicitIndexUsers;
            for (const OperationId opId : graph.operations())
            {
                const auto op = graph.getOperation(opId);
                if (const auto indexValue = regToMemIntentSliceIndexValue(graph, op))
                {
                    implicitIndexUsers[*indexValue].push_back(opId);
                }
            }

            std::unordered_map<uint64_t, std::size_t> pairMultiplicity;
            for (std::size_t valueIndex = 0; valueIndex < build.valueFanout.size();
                 ++valueIndex)
            {
                const uint32_t source =
                    valueIndex + 1 < build.valueSourceSupernode.size()
                        ? build.valueSourceSupernode[valueIndex + 1]
                        : kInvalidActivitySupernodeId;
                if (source == kInvalidActivitySupernodeId)
                {
                    continue;
                }
                for (const uint32_t target : build.valueFanout[valueIndex])
                {
                    ++pairMultiplicity[(static_cast<uint64_t>(source) << 32) | target];
                }
            }

            std::vector<std::size_t> topoPosition(build.supernodeToOps.size(),
                                                  std::numeric_limits<std::size_t>::max());
            for (std::size_t position = 0; position < build.topoOrder.size(); ++position)
            {
                const uint32_t supernode = build.topoOrder[position];
                if (supernode < topoPosition.size())
                {
                    topoPosition[supernode] = position;
                }
            }

            const auto valueBytes = [&](ValueId value)
            {
                const auto info = graph.getValue(value);
                if (info.type() != ValueType::Logic || info.width() <= 0)
                {
                    return std::size_t{0};
                }
                return (static_cast<std::size_t>(info.width()) + 7U) / 8U;
            };

            std::vector<FinalTerminalPushforwardCandidate> candidates;
            candidates.reserve(rewrite.computeNodes.size() / 32 + 1);
            for (uint32_t computeNodeId = 0; computeNodeId < rewrite.computeNodes.size();
                 ++computeNodeId)
            {
                ++stats.scanned;
                const auto &node = rewrite.computeNodes[computeNodeId];
                const uint32_t source = ownerByComputeNode[computeNodeId];
                if (ambiguousComputeNodeOwner[computeNodeId] ||
                    source == kInvalidActivitySupernodeId || !isComputeSupernode(source) ||
                    source >= build.supernodeToOps.size())
                {
                    ++stats.rejectedOwner;
                    continue;
                }
                if (node.ops.empty() ||
                    node.ops.size() > options.finalTerminalPushforwardMaxNodeOps)
                {
                    ++stats.rejectedNodeSize;
                    continue;
                }
                if (node.indivisible || !node.intentGroup.empty())
                {
                    ++stats.rejectedRestricted;
                    continue;
                }

                std::unordered_set<OperationId, OperationIdHash> nodeOps(node.ops.begin(),
                                                                         node.ops.end());
                std::unordered_set<ValueId, ValueIdHash> nodeResults;
                std::unordered_set<ValueId, ValueIdHash> inputSet;
                bool invalidOwner = false;
                bool invalidKind = false;
                bool sideEffect = false;
                bool cloneForbidden = false;
                bool invalidShape = false;
                bool invalidWidth = false;
                bool anchoredResult = false;
                std::size_t maxValueWidth = 0;
                for (const OperationId opId : node.ops)
                {
                    invalidOwner |= ownerOfOp(opId) != source;
                    const auto op = graph.getOperation(opId);
                    invalidKind |= !isTerminalPushforwardOpKind(op.kind());
                    sideEffect |= opHasSideEffects(op);
                    cloneForbidden |= hasLocalSharedCloneForbiddenAttr(op);
                    invalidShape |= op.results().empty();
                    for (const ValueId value : op.operands())
                    {
                        const OperationId def = graph.valueDef(value);
                        if (!def.valid() || !nodeOps.contains(def))
                        {
                            inputSet.insert(value);
                        }
                        const auto info = graph.getValue(value);
                        if (info.type() != ValueType::Logic || info.width() <= 0)
                        {
                            invalidWidth = true;
                        }
                        else
                        {
                            const std::size_t width =
                                static_cast<std::size_t>(info.width());
                            maxValueWidth = std::max(maxValueWidth, width);
                            invalidWidth |=
                                width > options.finalTerminalPushforwardMaxValueWidth;
                        }
                    }
                    for (const ValueId value : op.results())
                    {
                        nodeResults.insert(value);
                        const auto info = graph.getValue(value);
                        if (info.type() != ValueType::Logic || info.width() <= 0)
                        {
                            invalidWidth = true;
                        }
                        else
                        {
                            const std::size_t width =
                                static_cast<std::size_t>(info.width());
                            maxValueWidth = std::max(maxValueWidth, width);
                            invalidWidth |=
                                width > options.finalTerminalPushforwardMaxValueWidth;
                        }
                        anchoredResult |=
                            isDeclaredCutValue(graph, rewrite.canonicalValues, value) ||
                            info.isInput() || info.isOutput() || info.isInout() ||
                            portValues.contains(value);
                    }
                }
                if (invalidOwner)
                {
                    ++stats.rejectedOwner;
                    continue;
                }
                if (invalidKind)
                {
                    ++stats.rejectedKind;
                    continue;
                }
                if (sideEffect)
                {
                    ++stats.rejectedSideEffect;
                    continue;
                }
                if (cloneForbidden)
                {
                    ++stats.rejectedCloneForbidden;
                    continue;
                }
                if (invalidShape)
                {
                    ++stats.rejectedShape;
                    continue;
                }
                if (invalidWidth)
                {
                    ++stats.rejectedWidth;
                    continue;
                }
                ++stats.pure;
                if (anchoredResult)
                {
                    ++stats.rejectedPortOrDeclared;
                    continue;
                }
                if (inputSet.empty())
                {
                    ++stats.rejectedNoInputs;
                    continue;
                }
                if (inputSet.size() > options.finalTerminalPushforwardMaxInputs)
                {
                    ++stats.rejectedTooManyInputs;
                    continue;
                }

                bool invalidInputOwner = false;
                for (const ValueId input : inputSet)
                {
                    const OperationId def = graph.valueDef(input);
                    invalidInputOwner |= !def.valid() || nodeOps.contains(def) ||
                                         ownerOfOp(def) != source;
                }
                if (invalidInputOwner)
                {
                    ++stats.rejectedInputOwner;
                    continue;
                }

                uint32_t target = kInvalidActivitySupernodeId;
                bool invalidConsumer = false;
                bool thirdTarget = false;
                bool hiddenConsumer = false;
                std::vector<ValueId> outputs;
                for (const ValueId resultValue : nodeResults)
                {
                    bool external = false;
                    const auto usersOwner_resultValue = graph.getValue(resultValue);
                    for (const auto &user : usersOwner_resultValue.users())
                    {
                        if (user.operation.valid() && nodeOps.contains(user.operation))
                        {
                            continue;
                        }
                        external = true;
                        if (!user.operation.valid())
                        {
                            invalidConsumer = true;
                            continue;
                        }
                        const uint32_t owner = ownerOfOp(user.operation);
                        if (!isComputeSupernode(owner) || owner == source)
                        {
                            invalidConsumer = true;
                            continue;
                        }
                        if (target == kInvalidActivitySupernodeId)
                        {
                            target = owner;
                        }
                        else if (target != owner)
                        {
                            thirdTarget = true;
                        }
                    }
                    const auto implicitIt = implicitIndexUsers.find(resultValue);
                    if (implicitIt != implicitIndexUsers.end())
                    {
                        hiddenConsumer |= std::any_of(
                            implicitIt->second.begin(),
                            implicitIt->second.end(),
                            [&](OperationId user) { return !nodeOps.contains(user); });
                    }
                    if (external)
                    {
                        outputs.push_back(resultValue);
                    }
                }
                if (outputs.empty())
                {
                    ++stats.rejectedNoOutputs;
                    continue;
                }
                if (invalidConsumer || target == kInvalidActivitySupernodeId)
                {
                    ++stats.rejectedInvalidConsumer;
                    continue;
                }
                if (thirdTarget)
                {
                    ++stats.rejectedThirdTarget;
                    continue;
                }
                if (hiddenConsumer)
                {
                    ++stats.rejectedHiddenConsumer;
                    continue;
                }
                if (outputs.size() > options.finalTerminalPushforwardMaxOutputs)
                {
                    ++stats.rejectedTooManyOutputs;
                    continue;
                }
                std::sort(outputs.begin(),
                          outputs.end(),
                          [](ValueId lhs, ValueId rhs) { return lhs.index < rhs.index; });
                outputs.erase(std::unique(outputs.begin(), outputs.end()), outputs.end());

                if (build.supernodeToOps[source].size() <= node.ops.size())
                {
                    ++stats.rejectedSourceEmpty;
                    continue;
                }
                if (target >= build.supernodeToOps.size() ||
                    build.supernodeToOps[target].size() > computeSupernodeCap ||
                    node.ops.size() >
                        computeSupernodeCap - build.supernodeToOps[target].size())
                {
                    ++stats.rejectedCapacity;
                    continue;
                }

                bool fanoutMismatch = false;
                std::size_t removedBae = 0;
                std::size_t removedBoundaryValues = 0;
                std::size_t removedBytes = 0;
                for (const ValueId output : outputs)
                {
                    if (output.index == 0 || output.index > build.valueFanout.size())
                    {
                        fanoutMismatch = true;
                        continue;
                    }
                    const auto &fanout = build.valueFanout[output.index - 1];
                    if (fanout.size() != 1 || fanout.front() != target)
                    {
                        fanoutMismatch = true;
                        continue;
                    }
                    ++removedBae;
                    ++removedBoundaryValues;
                    removedBytes += valueBytes(output);
                }
                if (fanoutMismatch)
                {
                    ++stats.rejectedFanoutMismatch;
                    continue;
                }

                std::vector<ValueId> inputs(inputSet.begin(), inputSet.end());
                std::sort(inputs.begin(),
                          inputs.end(),
                          [](ValueId lhs, ValueId rhs) { return lhs.index < rhs.index; });
                std::size_t addedBae = 0;
                std::size_t addedBoundaryValues = 0;
                std::size_t addedBytes = 0;
                for (const ValueId input : inputs)
                {
                    if (input.index == 0 || input.index > build.valueFanout.size())
                    {
                        fanoutMismatch = true;
                        continue;
                    }
                    const auto &fanout = build.valueFanout[input.index - 1];
                    if (std::find(fanout.begin(), fanout.end(), target) == fanout.end())
                    {
                        ++addedBae;
                    }
                    if (fanout.empty())
                    {
                        ++addedBoundaryValues;
                        addedBytes += valueBytes(input);
                    }
                }
                if (fanoutMismatch)
                {
                    ++stats.rejectedFanoutMismatch;
                    continue;
                }
                if (removedBae < addedBae ||
                    removedBae - addedBae <
                        options.finalTerminalPushforwardMinBaeGain)
                {
                    ++stats.rejectedBaeGain;
                    continue;
                }
                if (removedBoundaryValues < addedBoundaryValues ||
                    removedBoundaryValues - addedBoundaryValues <
                        options.finalTerminalPushforwardMinBoundaryValueGain)
                {
                    ++stats.rejectedBoundaryValueGain;
                    continue;
                }
                if (removedBytes <= addedBytes)
                {
                    ++stats.rejectedByteGain;
                    continue;
                }
                if (options.finalTerminalPushforwardPolicy == "strict" &&
                    (addedBae != 0 || addedBoundaryValues != 0 ||
                     addedBytes != 0))
                {
                    ++stats.rejectedStrictNonZeroAdd;
                    continue;
                }

                std::uint64_t sourceFire = 0;
                std::uint64_t targetFire = 0;
                if (profile.enabled)
                {
                    if (source >= profile.computeFire.size() ||
                        target >= profile.computeFire.size())
                    {
                        ++stats.rejectedProfileInvalid;
                        continue;
                    }
                    sourceFire = profile.computeFire[source];
                    targetFire = profile.computeFire[target];
                    if (sourceFire <
                        static_cast<std::uint64_t>(
                            options.finalTerminalPushforwardProfileMinSourceFire))
                    {
                        ++stats.rejectedProfileMinSourceFire;
                        continue;
                    }
                    if (targetFire > sourceFire)
                    {
                        ++stats.rejectedProfileTargetFireGtSource;
                        continue;
                    }
                }

                FinalTerminalPushforwardCandidate candidate;
                candidate.computeNode = computeNodeId;
                candidate.source = source;
                candidate.target = target;
                candidate.opCount = node.ops.size();
                candidate.sourceOps = build.supernodeToOps[source].size();
                candidate.targetOps = build.supernodeToOps[target].size();
                candidate.maxValueWidth = maxValueWidth;
                candidate.pairMultiplicity =
                    pairMultiplicity[(static_cast<uint64_t>(source) << 32) | target];
                candidate.removedBae = removedBae;
                candidate.addedBae = addedBae;
                candidate.baeGain = removedBae - addedBae;
                candidate.removedBoundaryValues = removedBoundaryValues;
                candidate.addedBoundaryValues = addedBoundaryValues;
                candidate.boundaryValueGain =
                    removedBoundaryValues - addedBoundaryValues;
                candidate.removedBytes = removedBytes;
                candidate.addedBytes = addedBytes;
                candidate.byteGain =
                    removedBytes >= addedBytes ? removedBytes - addedBytes : 0;
                candidate.storageDistance =
                    source > target ? source - target : target - source;
                candidate.sourceFire = sourceFire;
                candidate.targetFire = targetFire;
                if (source < topoPosition.size() && target < topoPosition.size() &&
                    topoPosition[source] != std::numeric_limits<std::size_t>::max() &&
                    topoPosition[target] != std::numeric_limits<std::size_t>::max())
                {
                    candidate.topoDistance =
                        topoPosition[source] > topoPosition[target]
                            ? topoPosition[source] - topoPosition[target]
                            : topoPosition[target] - topoPosition[source];
                }
                candidate.inputs = std::move(inputs);
                candidate.outputs = std::move(outputs);
                const OperationId outputDef = graph.valueDef(candidate.outputs.front());
                if (outputDef.valid())
                {
                    candidate.outputKind = graph.opKind(outputDef);
                }
                candidates.push_back(candidate);
                ++stats.exactEligible;
                stats.eligibleBaeGain += candidate.baeGain;
                stats.eligibleBoundaryValueGain += candidate.boundaryValueGain;
                stats.eligibleByteGain += candidate.byteGain;
                ++stats.eligibleByBaeGain[std::to_string(candidate.baeGain)];
                ++stats.eligibleByBoundaryValueGain[
                    std::to_string(candidate.boundaryValueGain)];
                ++stats.eligibleByNodeOps[std::to_string(candidate.opCount)];
                ++stats.eligibleByOutputKind[
                    std::string(wolvrix::lib::grh::toString(candidate.outputKind))];
                ++stats.eligibleByPairMultiplicity[
                    std::to_string(candidate.pairMultiplicity)];
            }

            std::stable_sort(candidates.begin(),
                             candidates.end(),
                             [](const auto &lhs, const auto &rhs)
                             {
                                 if (lhs.baeGain != rhs.baeGain)
                                 {
                                     return lhs.baeGain > rhs.baeGain;
                                 }
                                 if (lhs.boundaryValueGain != rhs.boundaryValueGain)
                                 {
                                     return lhs.boundaryValueGain > rhs.boundaryValueGain;
                                 }
                                 if (lhs.byteGain != rhs.byteGain)
                                 {
                                     return lhs.byteGain > rhs.byteGain;
                                 }
                                 return std::tuple{lhs.opCount,
                                                   lhs.maxValueWidth,
                                                   lhs.computeNode,
                                                   lhs.source,
                                                   lhs.target} <
                                        std::tuple{rhs.opCount,
                                                   rhs.maxValueWidth,
                                                   rhs.computeNode,
                                                   rhs.source,
                                                   rhs.target};
                             });

            std::unordered_set<uint32_t> touchedSupernodes;
            for (const auto &candidate : candidates)
            {
                if (stats.selected >= options.finalTerminalPushforwardMaxMoves)
                {
                    ++stats.rejectedSelectionMoveLimit;
                    continue;
                }
                if (candidate.opCount >
                    stats.movedOpLimit - std::min(stats.movedOps, stats.movedOpLimit))
                {
                    ++stats.rejectedSelectionBudget;
                    continue;
                }
                if (touchedSupernodes.contains(candidate.source) ||
                    touchedSupernodes.contains(candidate.target))
                {
                    ++stats.rejectedSelectionTouchedSupernode;
                    continue;
                }
                touchedSupernodes.insert(candidate.source);
                touchedSupernodes.insert(candidate.target);
                ++stats.selected;
                stats.movedOps += candidate.opCount;
                stats.selectedBaeGain += candidate.baeGain;
                stats.selectedBoundaryValueGain += candidate.boundaryValueGain;
                stats.selectedByteGain += candidate.byteGain;
                ++stats.selectedByBaeGain[std::to_string(candidate.baeGain)];
                ++stats.selectedByBoundaryValueGain[
                    std::to_string(candidate.boundaryValueGain)];
                ++stats.selectedByNodeOps[std::to_string(candidate.opCount)];
                ++stats.selectedByOutputKind[
                    std::string(wolvrix::lib::grh::toString(candidate.outputKind))];
                ++stats.selectedByPairMultiplicity[
                    std::to_string(candidate.pairMultiplicity)];
                if (selectedCandidates != nullptr)
                {
                    selectedCandidates->push_back(candidate);
                }
            }
            return stats;
        }

        FinalSharedInputPeerProbeStats evaluateFinalSharedInputPeer(
            const wolvrix::lib::grh::Graph &graph,
            const ActivityScheduleOptions &options,
            const ComputeRewriteBuild &rewrite,
            const ActivityScheduleBuild &build,
            const ComputeNodeMaterializePerfStats &materializePerf,
            std::vector<FinalSharedInputPeerCandidate> *selectedCandidates = nullptr)
        {
            using wolvrix::lib::grh::OperationId;
            using wolvrix::lib::grh::OperationIdHash;
            using wolvrix::lib::grh::ValueId;
            using wolvrix::lib::grh::ValueIdHash;
            using wolvrix::lib::grh::ValueType;

            FinalSharedInputPeerProbeStats stats;
            if (selectedCandidates != nullptr)
            {
                selectedCandidates->clear();
            }

            const FinalTerminalPushforwardProfile profile =
                loadFinalSharedInputPeerProfile(options, build);
            stats.profileEnabled = profile.enabled;
            stats.profileValid = profile.valid;
            stats.profileComputeRows = profile.computeRows;
            stats.profileIgnoredCommitRows = profile.ignoredCommitRows;
            stats.profileError = profile.error;
            if (profile.enabled && !profile.valid)
            {
                ++stats.rejectedProfileInvalid;
                return stats;
            }
            if (materializePerf.splitOversizeComputeNodes != 0)
            {
                stats.skippedOversize = true;
                return stats;
            }

            const std::size_t computeSupernodeCap =
                options.maxOpInComputeSupernode == 0
                    ? std::numeric_limits<std::size_t>::max()
                    : options.maxOpInComputeSupernode;
            const auto movedOpLimit128 =
                (static_cast<unsigned __int128>(rewrite.stats.computeNodeOpsTotal) *
                 options.finalSharedInputPeerMaxMovedOpPpm) /
                1000000U;
            stats.movedOpLimit =
                movedOpLimit128 > std::numeric_limits<std::size_t>::max()
                    ? std::numeric_limits<std::size_t>::max()
                    : static_cast<std::size_t>(movedOpLimit128);

            const auto ownerOfOp = [&](OperationId opId)
            {
                if (!opId.valid() || opId.index - 1 >= build.opToSupernode.size())
                {
                    return kInvalidActivitySupernodeId;
                }
                return build.opToSupernode[opId.index - 1];
            };
            const auto isComputeSupernode = [&](uint32_t supernode)
            {
                return supernode < build.supernodeKinds.size() &&
                       build.supernodeKinds[supernode] ==
                           ActivityScheduleSupernodeKind::Compute;
            };
            std::vector<uint32_t> ownerByComputeNode(
                rewrite.computeNodes.size(), kInvalidActivitySupernodeId);
            std::vector<bool> ambiguousComputeNodeOwner(rewrite.computeNodes.size(), false);
            for (uint32_t supernode = 0;
                 supernode < build.computeNodesBySupernode.size(); ++supernode)
            {
                for (const uint32_t computeNode : build.computeNodesBySupernode[supernode])
                {
                    if (computeNode >= ownerByComputeNode.size())
                    {
                        continue;
                    }
                    if (ownerByComputeNode[computeNode] != kInvalidActivitySupernodeId &&
                        ownerByComputeNode[computeNode] != supernode)
                    {
                        ambiguousComputeNodeOwner[computeNode] = true;
                    }
                    else
                    {
                        ownerByComputeNode[computeNode] = supernode;
                    }
                }
            }

            std::unordered_set<ValueId, ValueIdHash> portValues;
            for (const auto &port : graph.outputPorts())
            {
                portValues.insert(port.value);
            }
            for (const auto &port : graph.inoutPorts())
            {
                portValues.insert(port.in);
                portValues.insert(port.out);
                portValues.insert(port.oe);
            }

            std::unordered_map<ValueId, std::vector<OperationId>, ValueIdHash>
                implicitIndexUsers;
            for (const OperationId opId : graph.operations())
            {
                const auto op = graph.getOperation(opId);
                if (const auto indexValue = regToMemIntentSliceIndexValue(graph, op))
                {
                    implicitIndexUsers[*indexValue].push_back(opId);
                }
            }

            // Quotient DAG support refcounts.  The probe only accepts a peel
            // whose set of present source->target keys is unchanged after the
            // hypothetical ownership update; this is stronger than comparing
            // a raw edge count.
            std::unordered_map<uint64_t, std::size_t> dagSupport;
            dagSupport.reserve(build.valueFanout.size() * 2 + 1);
            for (std::size_t valueIndex = 0;
                 valueIndex < build.valueFanout.size(); ++valueIndex)
            {
                const uint32_t source =
                    valueIndex + 1 < build.valueSourceSupernode.size()
                        ? build.valueSourceSupernode[valueIndex + 1]
                        : kInvalidActivitySupernodeId;
                if (source == kInvalidActivitySupernodeId ||
                    !isComputeSupernode(source))
                {
                    continue;
                }
                for (const uint32_t target : build.valueFanout[valueIndex])
                {
                    if (target >= build.supernodeKinds.size() || source == target)
                    {
                        continue;
                    }
                    ++dagSupport[(static_cast<uint64_t>(source) << 32) | target];
                }
            }

            const auto supportKey = [](uint32_t source, uint32_t target)
            {
                return (static_cast<uint64_t>(source) << 32) | target;
            };

            std::vector<std::size_t> topoPosition(
                build.supernodeToOps.size(),
                std::numeric_limits<std::size_t>::max());
            for (std::size_t position = 0; position < build.topoOrder.size(); ++position)
            {
                const uint32_t supernode = build.topoOrder[position];
                if (supernode < topoPosition.size())
                {
                    topoPosition[supernode] = position;
                }
            }

            const auto logicValueBytes = [&](ValueId value)
            {
                const auto info = graph.getValue(value);
                if (info.type() != ValueType::Logic || info.width() <= 0)
                {
                    return std::size_t{0};
                }
                return (static_cast<std::size_t>(info.width()) + 7U) / 8U;
            };

            std::vector<FinalSharedInputPeerCandidate> candidates;
            candidates.reserve(std::min<std::size_t>(
                rewrite.computeNodes.size(), options.finalSharedInputPeerMaxCandidates));
            for (uint32_t computeNodeId = 0;
                 computeNodeId < rewrite.computeNodes.size(); ++computeNodeId)
            {
                ++stats.scanned;
                if (candidates.size() >= options.finalSharedInputPeerMaxCandidates)
                {
                    stats.truncated = true;
                    ++stats.candidateScanLimit;
                    ++stats.rejectedSelectionCandidateLimit;
                    continue;
                }
                const auto &node = rewrite.computeNodes[computeNodeId];
                const uint32_t source = ownerByComputeNode[computeNodeId];
                if (ambiguousComputeNodeOwner[computeNodeId] ||
                    source == kInvalidActivitySupernodeId ||
                    !isComputeSupernode(source) ||
                    source >= build.supernodeToOps.size())
                {
                    ++stats.rejectedOwner;
                    continue;
                }
                if (node.ops.empty() ||
                    node.ops.size() > options.finalSharedInputPeerMaxNodeOps)
                {
                    ++stats.rejectedSplitOrNodeSize;
                    continue;
                }
                if (build.supernodeToOps[source].size() <= node.ops.size())
                {
                    ++stats.rejectedSourceEmpty;
                    continue;
                }
                if (node.indivisible || !node.intentGroup.empty())
                {
                    ++stats.rejectedRestricted;
                    continue;
                }

                std::unordered_set<OperationId, OperationIdHash> nodeOps(
                    node.ops.begin(), node.ops.end());
                std::unordered_set<ValueId, ValueIdHash> nodeResults;
                std::unordered_set<ValueId, ValueIdHash> inputSet;
                bool invalidOwner = false;
                bool invalidKind = false;
                bool sideEffect = false;
                bool cloneForbidden = false;
                bool invalidShape = false;
                bool invalidWidth = false;
                bool anchoredValue = false;
                for (const OperationId opId : node.ops)
                {
                    invalidOwner |= ownerOfOp(opId) != source;
                    const auto op = graph.getOperation(opId);
                    invalidKind |= !isCloneableLocalSharedComputeOpKind(op.kind());
                    sideEffect |= opHasSideEffects(op);
                    cloneForbidden |= hasLocalSharedCloneForbiddenAttr(op);
                    invalidShape |= op.results().empty();
                    for (const ValueId operand : op.operands())
                    {
                        const OperationId def = graph.valueDef(operand);
                        if (!def.valid() || !nodeOps.contains(def))
                        {
                            inputSet.insert(operand);
                        }
                        const auto info = graph.getValue(operand);
                        if (info.type() != ValueType::Logic || info.width() <= 0 ||
                            static_cast<std::size_t>(info.width()) >
                                options.finalSharedInputPeerMaxValueWidth)
                        {
                            invalidWidth = true;
                        }
                        anchoredValue |= isDeclaredCutValue(
                                             graph, rewrite.canonicalValues, operand) ||
                                         operand.index == 0 || portValues.contains(operand);
                    }
                    if (const auto indexValue = regToMemIntentSliceIndexValue(graph, op))
                    {
                        inputSet.insert(*indexValue);
                    }
                    for (const ValueId result : op.results())
                    {
                        nodeResults.insert(result);
                        const auto info = graph.getValue(result);
                        if (info.type() != ValueType::Logic || info.width() <= 0 ||
                            static_cast<std::size_t>(info.width()) >
                                options.finalSharedInputPeerMaxValueWidth)
                        {
                            invalidWidth = true;
                        }
                        anchoredValue |= isDeclaredCutValue(
                                             graph, rewrite.canonicalValues, result) ||
                                         info.isInput() || info.isOutput() || info.isInout() ||
                                         portValues.contains(result);
                    }
                }
                for (const ValueId boundary : node.boundaryInputs)
                {
                    const OperationId def = graph.valueDef(boundary);
                    if (def.valid() && nodeOps.contains(def))
                    {
                        continue;
                    }
                    inputSet.insert(boundary);
                }
                if (invalidKind)
                {
                    ++stats.rejectedKind;
                    continue;
                }
                if (invalidOwner)
                {
                    ++stats.rejectedOwner;
                    continue;
                }
                if (sideEffect)
                {
                    ++stats.rejectedSideEffect;
                    continue;
                }
                if (cloneForbidden)
                {
                    ++stats.rejectedCloneForbidden;
                    continue;
                }
                if (invalidShape || invalidWidth)
                {
                    if (invalidWidth)
                    {
                        ++stats.rejectedWidth;
                    }
                    else
                    {
                        ++stats.rejectedKind;
                    }
                    continue;
                }
                ++stats.pure;
                if (anchoredValue)
                {
                    ++stats.rejectedDeclaredOrPort;
                    continue;
                }
                if (inputSet.empty())
                {
                    ++stats.rejectedNoInputs;
                    continue;
                }
                if (inputSet.size() > options.finalSharedInputPeerMaxInputs)
                {
                    ++stats.rejectedInputTooMany;
                    continue;
                }

                std::vector<ValueId> inputs(inputSet.begin(), inputSet.end());
                std::sort(inputs.begin(), inputs.end(),
                          [](ValueId lhs, ValueId rhs) { return lhs.index < rhs.index; });
                std::unordered_set<uint32_t> inputOwners;
                bool invalidInput = false;
                std::vector<std::vector<uint32_t>> inputFanouts;
                inputFanouts.reserve(inputs.size());
                for (const ValueId input : inputs)
                {
                    if (!input.valid() || input.index > build.valueFanout.size() ||
                        input.index >= build.valueSourceSupernode.size())
                    {
                        invalidInput = true;
                        break;
                    }
                    const OperationId def = graph.valueDef(input);
                    const uint32_t inputOwner = ownerOfOp(def);
                    if (!def.valid() || inputOwner == kInvalidActivitySupernodeId ||
                        !isComputeSupernode(inputOwner))
                    {
                        invalidInput = true;
                        break;
                    }
                    inputOwners.insert(inputOwner);
                    inputFanouts.push_back(build.valueFanout[input.index - 1]);
                }
                if (invalidInput)
                {
                    ++stats.rejectedInputNoDef;
                    continue;
                }

                // Intersect fanout sets by starting with the smallest one.
                std::size_t smallest = 0;
                for (std::size_t i = 1; i < inputFanouts.size(); ++i)
                {
                    if (inputFanouts[i].size() < inputFanouts[smallest].size())
                    {
                        smallest = i;
                    }
                }
                std::vector<uint32_t> commonPeers;
                for (const uint32_t peer : inputFanouts[smallest])
                {
                    bool common = true;
                    for (std::size_t i = 0; i < inputFanouts.size(); ++i)
                    {
                        if (i == smallest)
                        {
                            continue;
                        }
                        common &= std::binary_search(inputFanouts[i].begin(),
                                                     inputFanouts[i].end(),
                                                     peer);
                    }
                    if (common)
                    {
                        commonPeers.push_back(peer);
                    }
                }
                std::sort(commonPeers.begin(), commonPeers.end());
                commonPeers.erase(std::unique(commonPeers.begin(), commonPeers.end()),
                                  commonPeers.end());
                if (commonPeers.empty())
                {
                    ++stats.rejectedNoCommonPeer;
                    continue;
                }
                if (commonPeers.size() > options.finalSharedInputPeerMaxPeers)
                {
                    stats.rejectedPeerScanLimit +=
                        commonPeers.size() - options.finalSharedInputPeerMaxPeers;
                    commonPeers.resize(options.finalSharedInputPeerMaxPeers);
                    stats.truncated = true;
                }

                // Collect external outputs once; every accepted peer shares
                // the same output support transformation.
                std::vector<ValueId> outputs;
                bool invalidOutput = false;
                bool terminalShape = true;
                std::unordered_set<uint32_t> outputTargets;
                for (const ValueId result : nodeResults)
                {
                    bool external = false;
                    std::size_t resultComputeTargets = 0;
                    const auto usersOwner_result = graph.getValue(result);
                    for (const auto &user : usersOwner_result.users())
                    {
                        if (user.operation.valid() && nodeOps.contains(user.operation))
                        {
                            continue;
                        }
                        external = true;
                        if (!user.operation.valid())
                        {
                            invalidOutput = true;
                            continue;
                        }
                        const uint32_t userOwner = ownerOfOp(user.operation);
                        if (!isComputeSupernode(userOwner) || userOwner == source)
                        {
                            invalidOutput = true;
                            continue;
                        }
                        ++resultComputeTargets;
                        outputTargets.insert(userOwner);
                    }
                    const auto implicitIt = implicitIndexUsers.find(result);
                    if (implicitIt != implicitIndexUsers.end() &&
                        std::any_of(implicitIt->second.begin(),
                                    implicitIt->second.end(),
                                    [&](OperationId user) { return !nodeOps.contains(user); }))
                    {
                        invalidOutput = true;
                    }
                    if (external)
                    {
                        outputs.push_back(result);
                    }
                    if (resultComputeTargets != 1)
                    {
                        terminalShape = false;
                    }
                }
                std::sort(outputs.begin(), outputs.end(),
                          [](ValueId lhs, ValueId rhs) { return lhs.index < rhs.index; });
                outputs.erase(std::unique(outputs.begin(), outputs.end()), outputs.end());
                if (outputs.empty() || invalidOutput)
                {
                    ++stats.rejectedOutputConsumer;
                    continue;
                }
                if (outputs.size() > options.finalSharedInputPeerMaxOutputs)
                {
                    ++stats.rejectedOutputTooMany;
                    continue;
                }
                bool allInputsSourceOwned = true;
                for (const uint32_t inputOwner : inputOwners)
                {
                    allInputsSourceOwned &= inputOwner == source;
                }
                if (terminalShape && outputTargets.size() == 1 &&
                    allInputsSourceOwned)
                {
                    ++stats.rejectedTerminal;
                    continue;
                }

                // A value's S target is removable only when every explicit
                // (and implicit index) use in S belongs to C.  This is the
                // exact "last source user" condition; mere fanout overlap is
                // not enough.
                std::vector<ValueId> removableInputs;
                for (const ValueId input : inputs)
                {
                    const OperationId inputDef = graph.valueDef(input);
                    const uint32_t inputOwner = ownerOfOp(inputDef);
                    // A value defined in S is not a cross-supernode boundary
                    // support.  Moving C must not count its intra-S use as a
                    // projected BAE deletion (and the quotient DAG has no
                    // self-edge key for it).
                    if (inputOwner == source)
                    {
                        ++stats.rejectedInputOwnerSource;
                        continue;
                    }
                    bool hasSourceUse = false;
                    bool hasOtherSourceUse = false;
                    const auto usersOwner_input = graph.getValue(input);
                    for (const auto &user : usersOwner_input.users())
                    {
                        if (!user.operation.valid())
                        {
                            continue;
                        }
                        const uint32_t userOwner = ownerOfOp(user.operation);
                        if (userOwner == source)
                        {
                            hasSourceUse = true;
                            if (!nodeOps.contains(user.operation))
                            {
                                hasOtherSourceUse = true;
                            }
                        }
                    }
                    const auto implicitIt = implicitIndexUsers.find(input);
                    if (implicitIt != implicitIndexUsers.end())
                    {
                        for (const OperationId user : implicitIt->second)
                        {
                            if (ownerOfOp(user) == source)
                            {
                                hasSourceUse = true;
                                if (!nodeOps.contains(user))
                                {
                                    hasOtherSourceUse = true;
                                }
                            }
                        }
                    }
                    if (hasSourceUse && !hasOtherSourceUse)
                    {
                        removableInputs.push_back(input);
                    }
                }
                if (removableInputs.empty())
                {
                    ++stats.rejectedNoRemovableInput;
                    continue;
                }

                for (const uint32_t peer : commonPeers)
                {
                    if (peer == source || !isComputeSupernode(peer) ||
                        inputOwners.contains(peer) ||
                        peer >= build.supernodeToOps.size() ||
                        build.supernodeToOps[peer].size() > computeSupernodeCap)
                    {
                        ++stats.rejectedPeerInvalid;
                        continue;
                    }
                    if (node.ops.size() >
                        computeSupernodeCap - build.supernodeToOps[peer].size())
                    {
                        ++stats.rejectedCapacity;
                        continue;
                    }
                    bool outputUsesPeer = false;
                    for (const ValueId output : outputs)
                    {
                        const auto usersOwner_output = graph.getValue(output);
                        for (const auto &user : usersOwner_output.users())
                        {
                            if (user.operation.valid() &&
                                ownerOfOp(user.operation) == peer &&
                                !nodeOps.contains(user.operation))
                            {
                                outputUsesPeer = true;
                            }
                        }
                    }
                    if (outputUsesPeer)
                    {
                        ++stats.rejectedPeerInvalid;
                        continue;
                    }

                    bool fanoutMismatch = false;
                    for (const ValueId input : removableInputs)
                    {
                        const auto &fanout = build.valueFanout[input.index - 1];
                        if (std::find(fanout.begin(), fanout.end(), source) == fanout.end() ||
                            std::find(fanout.begin(), fanout.end(), peer) == fanout.end())
                        {
                            fanoutMismatch = true;
                        }
                    }
                    for (const ValueId output : outputs)
                    {
                        if (output.index == 0 || output.index > build.valueFanout.size() ||
                            build.valueFanout[output.index - 1].empty())
                        {
                            fanoutMismatch = true;
                        }
                    }
                    if (fanoutMismatch)
                    {
                        ++stats.rejectedFanoutMismatch;
                        continue;
                    }

                    std::unordered_map<uint64_t, std::int64_t> supportDelta;
                    supportDelta.reserve(removableInputs.size() + outputs.size() * 2 + 1);
                    const auto adjustSupport = [&](uint32_t from,
                                                   uint32_t to,
                                                   std::int64_t delta)
                    {
                        supportDelta[supportKey(from, to)] += delta;
                    };
                    for (const ValueId input : removableInputs)
                    {
                        const uint32_t inputOwner = ownerOfOp(graph.valueDef(input));
                        adjustSupport(inputOwner, source, -1);
                    }
                    for (const ValueId output : outputs)
                    {
                        for (const uint32_t target : build.valueFanout[output.index - 1])
                        {
                            adjustSupport(source, target, -1);
                            adjustSupport(peer, target, 1);
                        }
                    }
                    bool dagSupportMismatch = false;
                    std::size_t removedDagKeys = 0;
                    std::size_t addedDagKeys = 0;
                    for (const auto &[key, delta] : supportDelta)
                    {
                        const auto supportIt = dagSupport.find(key);
                        const std::int64_t before =
                            supportIt == dagSupport.end()
                                ? 0
                                : static_cast<std::int64_t>(supportIt->second);
                        const std::int64_t after = before + delta;
                        if (after < 0)
                        {
                            dagSupportMismatch = true;
                            break;
                        }
                        if ((before == 0) != (after == 0))
                        {
                            dagSupportMismatch = true;
                            if (before != 0)
                            {
                                ++removedDagKeys;
                            }
                            else
                            {
                                ++addedDagKeys;
                            }
                        }
                    }
                    if (dagSupportMismatch || removedDagKeys != 0 ||
                        addedDagKeys != 0)
                    {
                        ++stats.rejectedDagSupport;
                        continue;
                    }

                    std::uint64_t sourceFire = 0;
                    std::uint64_t peerFire = 0;
                    if (profile.enabled)
                    {
                        if (source >= profile.computeFire.size() ||
                            peer >= profile.computeFire.size())
                        {
                            ++stats.rejectedProfileInvalid;
                            continue;
                        }
                        sourceFire = profile.computeFire[source];
                        peerFire = profile.computeFire[peer];
                        const std::size_t minSourceFire =
                            options.finalSharedInputPeerProfileMinSourceFire;
                        if (sourceFire < minSourceFire)
                        {
                            ++stats.rejectedProfileMinSourceFire;
                            continue;
                        }
                        if (peerFire > sourceFire)
                        {
                            ++stats.rejectedProfilePeerFireGtSource;
                            continue;
                        }
                    }

                    FinalSharedInputPeerCandidate candidate;
                    candidate.computeNode = computeNodeId;
                    candidate.source = source;
                    candidate.peer = peer;
                    candidate.opCount = node.ops.size();
                    candidate.sourceOps = build.supernodeToOps[source].size();
                    candidate.peerOps = build.supernodeToOps[peer].size();
                    candidate.inputCount = inputs.size();
                    candidate.outputCount = outputs.size();
                    candidate.sharedInputCount = removableInputs.size();
                    candidate.removedBae = removableInputs.size();
                    candidate.addedBae = 0;
                    candidate.baeGain = candidate.removedBae;
                    for (const ValueId input : removableInputs)
                    {
                        const std::size_t bytes = logicValueBytes(input);
                        candidate.removedBytes += bytes;
                        candidate.activeByteGainUpperBound += bytes;
                        candidate.activeChunkGainUpperBound += (bytes + 7U) / 8U;
                    }
                    candidate.byteGain = candidate.removedBytes;
                    candidate.storageDistance =
                        source > peer ? source - peer : peer - source;
                    if (source < topoPosition.size() && peer < topoPosition.size() &&
                        topoPosition[source] != std::numeric_limits<std::size_t>::max() &&
                        topoPosition[peer] != std::numeric_limits<std::size_t>::max())
                    {
                        candidate.topoDistance =
                            topoPosition[source] > topoPosition[peer]
                                ? topoPosition[source] - topoPosition[peer]
                                : topoPosition[peer] - topoPosition[source];
                    }
                    candidate.sourceFire = sourceFire;
                    candidate.peerFire = peerFire;
                    const std::uint64_t fireDelta =
                        sourceFire >= peerFire ? sourceFire - peerFire : 0;
                    const unsigned __int128 work =
                        static_cast<unsigned __int128>(candidate.opCount) * fireDelta;
                    candidate.workProxy =
                        work > static_cast<unsigned __int128>(std::numeric_limits<std::int64_t>::max())
                            ? std::numeric_limits<std::int64_t>::max()
                            : static_cast<std::int64_t>(work);
                    candidate.inputs = inputs;
                    candidate.outputs = outputs;
                    candidates.push_back(candidate);
                    ++stats.exactEligible;
                    stats.eligibleBaeGain += candidate.baeGain;
                    stats.eligibleBoundaryValueGain += candidate.boundaryValueGain;
                    stats.eligibleByteGain += candidate.byteGain;
                    stats.eligibleActiveByteGainUpperBound +=
                        candidate.activeByteGainUpperBound;
                    stats.eligibleActiveChunkGainUpperBound +=
                        candidate.activeChunkGainUpperBound;
                    stats.eligibleWorkProxy += candidate.workProxy;
                    ++stats.eligibleByNodeOps[std::to_string(candidate.opCount)];
                    ++stats.eligibleByInputs[std::to_string(candidate.inputCount)];
                    ++stats.eligibleByOutputs[std::to_string(candidate.outputCount)];
                    ++stats.eligibleBySharedInputs[
                        std::to_string(candidate.sharedInputCount)];
                }
            }

            std::stable_sort(
                candidates.begin(), candidates.end(),
                [](const FinalSharedInputPeerCandidate &lhs,
                   const FinalSharedInputPeerCandidate &rhs)
                {
                    if (lhs.baeGain != rhs.baeGain)
                    {
                        return lhs.baeGain > rhs.baeGain;
                    }
                    if (lhs.activeByteGainUpperBound != rhs.activeByteGainUpperBound)
                    {
                        return lhs.activeByteGainUpperBound >
                               rhs.activeByteGainUpperBound;
                    }
                    if (lhs.workProxy != rhs.workProxy)
                    {
                        return lhs.workProxy > rhs.workProxy;
                    }
                    return std::tuple{lhs.source, lhs.peer, lhs.computeNode} <
                           std::tuple{rhs.source, rhs.peer, rhs.computeNode};
                });

            std::unordered_set<uint32_t> touchedSupernodes;
            for (const auto &candidate : candidates)
            {
                if (stats.selected >= options.finalSharedInputPeerMaxMoves)
                {
                    ++stats.rejectedSelectionMoveLimit;
                    continue;
                }
                if (candidate.opCount >
                    stats.movedOpLimit -
                        std::min(stats.movedOps, stats.movedOpLimit))
                {
                    ++stats.rejectedSelectionBudget;
                    continue;
                }
                if (touchedSupernodes.contains(candidate.source) ||
                    touchedSupernodes.contains(candidate.peer))
                {
                    ++stats.rejectedSelectionTouchedSupernode;
                    continue;
                }
                touchedSupernodes.insert(candidate.source);
                touchedSupernodes.insert(candidate.peer);
                ++stats.selected;
                stats.movedOps += candidate.opCount;
                stats.selectedBaeGain += candidate.baeGain;
                stats.selectedBoundaryValueGain += candidate.boundaryValueGain;
                stats.selectedByteGain += candidate.byteGain;
                stats.selectedActiveByteGainUpperBound +=
                    candidate.activeByteGainUpperBound;
                stats.selectedActiveChunkGainUpperBound +=
                    candidate.activeChunkGainUpperBound;
                stats.selectedWorkProxy += candidate.workProxy;
                ++stats.selectedByNodeOps[std::to_string(candidate.opCount)];
                ++stats.selectedByInputs[std::to_string(candidate.inputCount)];
                ++stats.selectedByOutputs[std::to_string(candidate.outputCount)];
                ++stats.selectedBySharedInputs[
                    std::to_string(candidate.sharedInputCount)];
                if (selectedCandidates != nullptr)
                {
                    selectedCandidates->push_back(candidate);
                }
            }
            return stats;
        }

        struct FinalFaninPullbackStrictStats
        {
            std::size_t applied = 0;
            std::size_t computeBaeBefore = 0;
            std::size_t computeBaeAfter = 0;
            std::size_t computeCommitBefore = 0;
            std::size_t computeCommitAfter = 0;
            std::size_t dagEdgesBefore = 0;
            std::size_t dagEdgesAfter = 0;
            std::size_t actualBaeGain = 0;
            bool supernodesValid = false;
            bool kindsValid = false;
            bool scheduledOpsValid = false;
            bool capacityValid = false;
            bool commitValid = false;
            bool computePartitionValid = false;
            bool dagValid = false;
            bool topoValid = false;
            bool stateReadValid = false;
            bool computeCommitValid = false;
            bool baeGainValid = false;
        };

        struct FinalTerminalPushforwardStrictStats
        {
            std::size_t applied = 0;
            std::size_t computeBaeBefore = 0;
            std::size_t computeBaeAfter = 0;
            std::size_t boundaryActivationEdgesBefore = 0;
            std::size_t boundaryActivationEdgesAfter = 0;
            std::size_t boundaryValuesBefore = 0;
            std::size_t boundaryValuesAfter = 0;
            std::size_t boundaryLogicalBytesBefore = 0;
            std::size_t boundaryLogicalBytesAfter = 0;
            std::size_t computeCommitBefore = 0;
            std::size_t computeCommitAfter = 0;
            std::size_t dagEdgesBefore = 0;
            std::size_t dagEdgesAfter = 0;
            std::size_t actualBaeGain = 0;
            std::size_t actualBoundaryActivationEdgeGain = 0;
            std::size_t actualBoundaryValueGain = 0;
            std::size_t actualBoundaryLogicalByteGain = 0;
            bool supernodesValid = false;
            bool kindsValid = false;
            bool scheduledOpsValid = false;
            bool capacityValid = false;
            bool commitValid = false;
            bool computePartitionValid = false;
            bool stableSpliceValid = false;
            bool dagValid = false;
            bool topoValid = false;
            bool stateReadValid = false;
            bool computeCommitValid = false;
            bool valueFanoutValid = false;
            bool valueSourceValid = false;
            bool baeGainValid = false;
            bool boundaryActivationEdgeGainValid = false;
            bool boundaryValueGainValid = false;
            bool boundaryLogicalByteGainValid = false;
        };

        std::size_t countFinalScheduleDagEdges(const ActivityScheduleBuild &build)
        {
            return std::accumulate(
                build.dag.begin(),
                build.dag.end(),
                std::size_t{0},
                [](std::size_t count, const auto &succs) { return count + succs.size(); });
        }

        std::vector<uint64_t> finalScheduleCommitValuePairs(const ActivityScheduleBuild &build)
        {
            std::vector<uint64_t> pairs;
            for (std::size_t valueIndex = 0; valueIndex < build.valueFanout.size(); ++valueIndex)
            {
                for (const uint32_t target : build.valueFanout[valueIndex])
                {
                    if (target < build.supernodeKinds.size() &&
                        build.supernodeKinds[target] == ActivityScheduleSupernodeKind::Commit)
                    {
                        pairs.push_back((static_cast<uint64_t>(valueIndex + 1) << 32) |
                                        target);
                    }
                }
            }
            std::sort(pairs.begin(), pairs.end());
            return pairs;
        }

        std::size_t countFinalScheduleBoundaryLogicalBytes(
            const wolvrix::lib::grh::Graph &graph,
            const ActivityScheduleBuild &build)
        {
            using wolvrix::lib::grh::ValueType;

            std::size_t bytes = 0;
            for (const auto value : graph.values())
            {
                if (!value.valid() || value.index > build.valueFanout.size() ||
                    build.valueFanout[value.index - 1].empty())
                {
                    continue;
                }
                const auto info = graph.getValue(value);
                if (info.type() == ValueType::Logic && info.width() > 0)
                {
                    bytes += (static_cast<std::size_t>(info.width()) + 7U) / 8U;
                }
            }
            return bytes;
        }

        bool rebuildFinalScheduleDerivedNoSplit(const wolvrix::lib::grh::Graph &graph,
                                                ActivityScheduleBuild &build,
                                                std::string &error)
        {
            using wolvrix::lib::grh::OperationId;
            using wolvrix::lib::grh::ValueId;

            if (build.supernodeToOps.size() != build.supernodeKinds.size() ||
                build.supernodeToOps.size() != build.computeNodesBySupernode.size())
            {
                error = "activity-schedule final schedule strict rebuild shape mismatch";
                return false;
            }

            std::size_t maxOpIndex = 0;
            for (const OperationId opId : graph.operations())
            {
                maxOpIndex = std::max<std::size_t>(maxOpIndex, opId.index);
            }
            build.opToSupernode.assign(maxOpIndex, kInvalidActivitySupernodeId);
            std::vector<uint32_t> supernodeOfOp(maxOpIndex + 1,
                                                kInvalidActivitySupernodeId);
            for (uint32_t supernode = 0; supernode < build.supernodeToOps.size(); ++supernode)
            {
                for (const OperationId opId : build.supernodeToOps[supernode])
                {
                    if (!opId.valid() || opId.index > maxOpIndex)
                    {
                        error = "activity-schedule final schedule strict rebuild invalid op";
                        return false;
                    }
                    if (supernodeOfOp[opId.index] != kInvalidActivitySupernodeId)
                    {
                        error = "activity-schedule final schedule strict rebuild duplicate op=" +
                                std::to_string(opId.index);
                        return false;
                    }
                    build.opToSupernode[opId.index - 1] = supernode;
                    supernodeOfOp[opId.index] = supernode;
                }
            }

            build.dag.assign(build.supernodeToOps.size(), {});
            build.valueFanout.clear();
            build.valueSourceKind.clear();
            build.valueSourceSupernode.clear();
            if (!graph.values().empty())
            {
                build.valueFanout.assign(graph.values().back().index, {});
                build.valueSourceKind.assign(graph.values().back().index + 1,
                                             wolvrix::lib::grh::OperationKind::kConstant);
                build.valueSourceSupernode.assign(graph.values().back().index + 1,
                                                  kInvalidActivitySupernodeId);
                for (const ValueId value : graph.values())
                {
                    if (!value.valid() || value.index >= build.valueSourceKind.size())
                    {
                        continue;
                    }
                    const OperationId def = graph.valueDef(value);
                    if (!def.valid())
                    {
                        continue;
                    }
                    build.valueSourceKind[value.index] = graph.opKind(def);
                    if (def.index < supernodeOfOp.size())
                    {
                        build.valueSourceSupernode[value.index] = supernodeOfOp[def.index];
                    }
                }
            }

            std::unordered_set<uint64_t> seenEdges;
            const auto addDependency = [&](ValueId value,
                                           uint32_t target,
                                           bool includeNoDefFanout)
            {
                if (!value.valid() || target >= build.supernodeToOps.size())
                {
                    return;
                }
                const OperationId def = graph.valueDef(value);
                if (!def.valid())
                {
                    if (includeNoDefFanout && value.index > 0 &&
                        value.index <= build.valueFanout.size())
                    {
                        build.valueFanout[value.index - 1].push_back(target);
                    }
                    return;
                }
                if (def.index >= supernodeOfOp.size())
                {
                    return;
                }
                const uint32_t source = supernodeOfOp[def.index];
                if (source == kInvalidActivitySupernodeId || source == target)
                {
                    return;
                }
                if (source < build.supernodeKinds.size() &&
                    build.supernodeKinds[source] == ActivityScheduleSupernodeKind::Commit)
                {
                    return;
                }
                const uint64_t packed = (static_cast<uint64_t>(source) << 32) | target;
                if (seenEdges.insert(packed).second)
                {
                    build.dag[source].push_back(target);
                }
                if (value.index > 0 && value.index <= build.valueFanout.size())
                {
                    build.valueFanout[value.index - 1].push_back(target);
                }
            };

            for (uint32_t supernode = 0; supernode < build.supernodeToOps.size(); ++supernode)
            {
                for (const OperationId opId : build.supernodeToOps[supernode])
                {
                    const auto op = graph.getOperation(opId);
                    for (const ValueId operand : op.operands())
                    {
                        if (graph.valueDef(operand).valid())
                        {
                            addDependency(operand, supernode, false);
                        }
                    }
                    if (isRegToMemIntentSlice(op))
                    {
                        if (const auto indexValue = regToMemIntentSliceIndexValue(graph, op))
                        {
                            addDependency(*indexValue, supernode, true);
                        }
                    }
                }
            }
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

            build.stateReadSupernodes.clear();
            for (uint32_t supernode = 0; supernode < build.supernodeToOps.size(); ++supernode)
            {
                if (build.supernodeKinds[supernode] == ActivityScheduleSupernodeKind::Commit)
                {
                    continue;
                }
                for (const OperationId opId : build.supernodeToOps[supernode])
                {
                    const auto op = graph.getOperation(opId);
                    const auto stateSymbol = stateSymbolForReadOp(op);
                    if (stateSymbol && !stateSymbol->empty())
                    {
                        build.stateReadSupernodes[*stateSymbol].push_back(supernode);
                    }
                    if (isRegToMemIntentSlice(op))
                    {
                        for (const auto &storageSymbol :
                             regToMemIntentSliceStorageReadSymbols(graph, op))
                        {
                            build.stateReadSupernodes[storageSymbol].push_back(supernode);
                        }
                    }
                }
            }
            for (auto &[_, supernodes] : build.stateReadSupernodes)
            {
                std::sort(supernodes.begin(), supernodes.end());
                supernodes.erase(std::unique(supernodes.begin(), supernodes.end()),
                                 supernodes.end());
            }

            try
            {
                build.topoOrder = topoOrderForDag(build.dag);
            }
            catch (const std::exception &ex)
            {
                error = std::string("activity-schedule final schedule strict topo rebuild failed: ") +
                        ex.what();
                return false;
            }
            if (build.topoOrder.size() != build.supernodeToOps.size())
            {
                error = "activity-schedule final schedule strict topo rebuild missing supernodes";
                return false;
            }
            return true;
        }

        struct EventRegionStats
        {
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

        bool orderEventRegionByUse(const wolvrix::lib::grh::Graph &graph,
                                   const ActivityScheduleBuild &baseline,
                                   std::vector<wolvrix::lib::grh::OperationId> &ordered,
                                   EventRegionStats &stats,
                                   std::string &error)
        {
            using namespace wolvrix::lib::grh;
            // Layer order makes many independent intermediates live
            // simultaneously in a large region. Emit dependencies at
            // first use, retaining one definition for shared producers.
            std::unordered_map<OperationId, std::size_t, OperationIdHash> positions;
            for (std::size_t i = 0; i < ordered.size(); ++i) positions.emplace(ordered[i], i);
            std::vector<std::vector<std::size_t>> dependencies(ordered.size());
            std::vector<bool> roots(ordered.size(), false);
            std::unordered_set<ValueId, ValueIdHash> observable;
            for (const auto &port : graph.outputPorts()) observable.insert(port.value);
            for (const auto &port : graph.inoutPorts())
            {
                observable.insert(port.out);
                observable.insert(port.oe);
            }
            for (std::size_t i = 0; i < ordered.size(); ++i)
            {
                const auto op = graph.getOperation(ordered[i]);
                for (const auto operand : op.operands())
                    if (const auto it = positions.find(graph.valueDef(operand)); it != positions.end())
                    {
                        if (it->second >= i)
                        {
                            error = "event-regions use order requires acyclic producer-before-consumer dependencies";
                            return false;
                        }
                        dependencies[i].push_back(it->second);
                    }
                for (const auto result : op.results())
                {
                    if (observable.contains(result)) roots[i] = true;
                    const auto usersOwner_result = graph.getValue(result);
                    for (const auto &use : usersOwner_result.users())
                        if (!positions.contains(use.operation) && use.operation.index > 0 &&
                            use.operation.index <= baseline.opToSupernode.size() &&
                            baseline.opToSupernode[use.operation.index - 1] != kInvalidActivitySupernodeId)
                            roots[i] = true;
                }
            }
            const auto liveSteps = [&](const std::vector<OperationId> &order) {
                std::unordered_map<OperationId, std::size_t, OperationIdHash> position;
                for (std::size_t i = 0; i < order.size(); ++i) position.emplace(order[i], i);
                std::size_t total = 0;
                for (std::size_t i = 0; i < order.size(); ++i)
                {
                    const auto op = graph.getOperation(order[i]);
                    if (op.kind() == OperationKind::kConstant || op.kind() == OperationKind::kRegisterReadPort) continue;
                    for (const auto result : op.results())
                    {
                        std::size_t last = i;
                        const auto usersOwner_result = graph.getValue(result);
                        for (const auto &use : usersOwner_result.users())
                            if (const auto it = position.find(use.operation); it != position.end())
                                last = std::max(last, it->second);
                        total += last - i;
                    }
                }
                return total;
            };
            std::vector<OperationId> byUse;
            std::vector<bool> emitted(ordered.size(), false);
            std::vector<std::pair<std::size_t, std::size_t>> stack;
            const auto emit = [&](std::size_t root) {
                if (emitted[root]) return;
                stack.emplace_back(root, 0);
                while (!stack.empty())
                {
                    auto &[index, next] = stack.back();
                    if (next < dependencies[index].size())
                    {
                        const auto dependency = dependencies[index][next++];
                        if (!emitted[dependency]) stack.emplace_back(dependency, 0);
                    }
                    else
                    {
                        byUse.push_back(ordered[index]);
                        emitted[index] = true;
                        stack.pop_back();
                    }
                }
            };
            for (std::size_t i = 0; i < ordered.size(); ++i) if (roots[i]) emit(i);
            for (std::size_t i = 0; i < ordered.size(); ++i) emit(i);
            stats.liveStepsBefore += liveSteps(ordered);
            stats.liveStepsAfter += liveSteps(byUse);
            ordered = std::move(byUse);
            return true;
        }

        bool buildEventRegions(const wolvrix::lib::grh::Graph &graph,
                               const ComputeRewriteBuild &rewrite,
                               ActivityScheduleBuild &build,
                               EventRegionStats &stats,
                               std::string &error)
        {
            using namespace wolvrix::lib::grh;
            constexpr int64_t empty = -1;
            constexpr int64_t barrier = -2;
            constexpr std::size_t maxRegionOps = 8192;
            const ActivityScheduleBuild baseline = build;
            const std::size_t count = rewrite.computeNodes.size();
            std::vector<int64_t> terminal(count, empty);
            const auto join = [&](uint32_t node, int64_t target) {
                if (node >= count || target == empty) return;
                auto &current = terminal[node];
                if (current == empty) current = target;
                else if (current != target) current = barrier;
            };
            const auto owner = [&](ValueId value) {
                const auto def = graph.valueDef(value);
                return def.valid() && def.index < rewrite.computeNodeOfOp.size()
                    ? rewrite.computeNodeOfOp[def.index] : kInvalidActivitySupernodeId;
            };
            // These are execution barriers, not just public names. Region-local
            // values are still evaluated before all commits, on the old snapshot.
            for (uint32_t node = 0; node < count; ++node)
            {
                const auto &record = rewrite.computeNodes[node];
                if (record.indivisible || !record.intentGroup.empty()) join(node, barrier);
                for (const auto id : record.ops)
                {
                    const auto op = graph.getOperation(id);
                    const auto kind = op.kind();
                    if (opHasSideEffects(op) ||
                        (!isLocalSharedComputeOpKind(kind) &&
                         kind != OperationKind::kConstant && kind != OperationKind::kRegisterReadPort))
                        join(node, barrier);
                    for (const auto &attr : op.attrs())
                        if (std::string_view(attr.key).starts_with("regToMem.intent.")) join(node, barrier);
                    for (const auto result : op.results())
                        if (graph.valueType(result) != ValueType::Logic) join(node, barrier);
                }
            }
            for (const auto &port : graph.outputPorts()) join(owner(port.value), barrier);
            for (const auto &port : graph.inoutPorts())
            {
                join(owner(port.out), barrier);
                join(owner(port.oe), barrier);
            }
            // Do not change the activation context of observable compute effects,
            // even by extracting a pure sibling from their original supernode.
            for (uint32_t group = 0; group < baseline.supernodeToOps.size(); ++group)
            {
                if (baseline.supernodeKinds[group] != ActivityScheduleSupernodeKind::Compute) continue;
                const bool effect = std::any_of(baseline.supernodeToOps[group].begin(),
                    baseline.supernodeToOps[group].end(), [&](OperationId id) {
                        const auto op = graph.getOperation(id);
                        return opHasSideEffects(op) || op.kind() == OperationKind::kSystemFunction ||
                               op.kind() == OperationKind::kDpicCall || op.kind() == OperationKind::kSystemTask;
                    });
                if (effect)
                    for (const auto node : baseline.computeNodesBySupernode[group]) join(node, barrier);
            }
            for (uint32_t group = 0; group < baseline.supernodeToOps.size(); ++group)
            {
                if (baseline.supernodeKinds[group] != ActivityScheduleSupernodeKind::Commit) continue;
                bool eligible = !baseline.supernodeToOps[group].empty();
                std::vector<std::string> eventEdges;
                std::vector<ValueId> eventValues;
                for (const auto id : baseline.supernodeToOps[group])
                {
                    const auto op = graph.getOperation(id);
                    const auto edges = getAttrValue<std::vector<std::string>>(op, "eventEdge")
                        .value_or(std::vector<std::string>{});
                    const auto operands = op.operands();
                    if (op.kind() != OperationKind::kRegisterWritePort || edges.empty() ||
                        operands.size() < edges.size() || opHasSideEffects(op))
                    {
                        eligible = false;
                        continue;
                    }
                    const std::vector<ValueId> events(operands.end() - edges.size(), operands.end());
                    if (eventEdges.empty()) { eventEdges = edges; eventValues = events; }
                    else if (eventEdges != edges || eventValues != events) eligible = false;
                }
                for (const auto id : baseline.supernodeToOps[group])
                {
                    const auto op = graph.getOperation(id);
                    const auto edges = getAttrValue<std::vector<std::string>>(op, "eventEdge")
                        .value_or(std::vector<std::string>{});
                    const auto operands = op.operands();
                    for (std::size_t i = 0; i < operands.size(); ++i)
                    {
                        const bool isEvent = edges.size() <= operands.size() &&
                                             i >= operands.size() - edges.size();
                        join(owner(operands[i]), eligible && !isEvent ? int64_t{group} : barrier);
                    }
                }
            }
            // A single-terminal set is closed towards its consumers. Therefore
            // coalescing the whole set cannot introduce a compute quotient cycle.
            // Multi-terminal and barrier cones retain their original grouping.
            for (auto it = rewrite.computeTopoOrder.rbegin(); it != rewrite.computeTopoOrder.rend(); ++it)
            {
                for (const auto successor : rewrite.computeDag[*it]) join(*it, terminal[successor]);
                if (terminal[*it] == empty) terminal[*it] = barrier;
            }
            std::vector<uint32_t> oldGroup(count, kInvalidActivitySupernodeId);
            for (uint32_t group = 0; group < baseline.computeNodesBySupernode.size(); ++group)
                for (const auto node : baseline.computeNodesBySupernode[group])
                {
                    if (node >= count || oldGroup[node] != kInvalidActivitySupernodeId)
                    {
                        error = "event-regions requires whole compute nodes (disable oversize-node splitting)";
                        return false;
                    }
                    oldGroup[node] = group;
                }
            std::map<int64_t, std::vector<uint32_t>> regions;
            for (uint32_t node = 0; node < count; ++node)
                if (terminal[node] >= 0 && oldGroup[node] != kInvalidActivitySupernodeId)
                    regions[terminal[node]].push_back(node);
            std::vector<bool> moved(count, false);
            for (auto it = regions.begin(); it != regions.end();)
            {
                std::size_t size = 0;
                std::set<uint32_t> groups;
                for (const auto node : it->second)
                {
                    size += rewrite.computeNodes[node].ops.size();
                    groups.insert(oldGroup[node]);
                }
                if (size > maxRegionOps || groups.size() < 2)
                {
                    if (size > maxRegionOps) ++stats.oversized;
                    it = regions.erase(it);
                    continue;
                }
                ++stats.regions;
                stats.nodes += it->second.size();
                stats.ops += size;
                for (const auto node : it->second) moved[node] = true;
                ++it;
            }
            const auto boundaryCount = [](const ActivityScheduleBuild &s) {
                return std::count_if(s.valueFanout.begin(), s.valueFanout.end(),
                                     [](const auto &targets) { return !targets.empty(); });
            };
            stats.boundaryBefore = boundaryCount(baseline);
            if (regions.empty()) { stats.boundaryAfter = stats.boundaryBefore; return true; }
            ActivityScheduleBuild candidate;
            const auto appendCompute = [&](std::vector<uint32_t> nodes, bool region = false) -> bool {
                if (nodes.empty()) return true;
                std::vector<OperationId> ops;
                for (const auto node : nodes)
                    ops.insert(ops.end(), rewrite.computeNodes[node].ops.begin(), rewrite.computeNodes[node].ops.end());
                std::vector<OperationId> ordered;
                if (!topoSortLocalOps(graph, ops, ordered, error)) return false;
                if (region && !orderEventRegionByUse(graph, baseline, ordered, stats, error)) return false;
                candidate.supernodeToOps.push_back(std::move(ordered));
                candidate.computeNodesBySupernode.push_back(std::move(nodes));
                candidate.supernodeKinds.push_back(ActivityScheduleSupernodeKind::Compute);
                return true;
            };
            for (uint32_t group = 0; group < baseline.supernodeToOps.size(); ++group)
            {
                if (baseline.supernodeKinds[group] != ActivityScheduleSupernodeKind::Compute) continue;
                std::vector<uint32_t> remaining;
                for (const auto node : baseline.computeNodesBySupernode[group])
                    if (!moved[node]) remaining.push_back(node);
                const bool unchanged = remaining.size() == baseline.computeNodesBySupernode[group].size();
                const bool nonempty = !remaining.empty();
                if (!appendCompute(std::move(remaining))) return false;
                if (unchanged && nonempty) candidate.supernodeToOps.back() = baseline.supernodeToOps[group];
            }
            for (const auto &[target, nodes] : regions)
            {
                (void)target;
                if (!appendCompute(nodes, true)) return false;
            }
            std::vector<uint32_t> commitOrder;
            for (const auto group : baseline.topoOrder)
            {
                if (baseline.supernodeKinds[group] != ActivityScheduleSupernodeKind::Commit) continue;
                commitOrder.push_back(static_cast<uint32_t>(candidate.supernodeToOps.size()));
                candidate.supernodeToOps.push_back(baseline.supernodeToOps[group]);
                candidate.computeNodesBySupernode.push_back({});
                candidate.supernodeKinds.push_back(ActivityScheduleSupernodeKind::Commit);
            }
            if (!rebuildFinalScheduleDerivedNoSplit(graph, candidate, error)) return false;
            // No scheduled operation is created, lost or duplicated. Commit lists
            // are copied verbatim, and preserve baseline inter-group ordering.
            const auto allOps = [](const ActivityScheduleBuild &s) {
                std::vector<uint32_t> ids;
                for (const auto &group : s.supernodeToOps)
                    for (const auto id : group) ids.push_back(id.index);
                std::sort(ids.begin(), ids.end());
                return ids;
            };
            if (allOps(candidate) != allOps(baseline))
            {
                error = "event-regions changed the scheduled operation set";
                return false;
            }
            candidate.topoOrder.erase(std::remove_if(candidate.topoOrder.begin(), candidate.topoOrder.end(),
                [&](uint32_t group) { return candidate.supernodeKinds[group] == ActivityScheduleSupernodeKind::Commit; }),
                candidate.topoOrder.end());
            candidate.topoOrder.insert(candidate.topoOrder.end(), commitOrder.begin(), commitOrder.end());
            stats.boundaryAfter = boundaryCount(candidate);
            build = std::move(candidate);
            return true;
        }

        struct SharedEventRegionCost
        {
            std::size_t computeGroups = 0;
            std::size_t boundaryValues = 0;
            std::size_t boundaryActivationEdges = 0;
            std::size_t stateReadActivationEdges = 0;
        };

        SharedEventRegionCost sharedEventRegionCost(const ActivityScheduleBuild &build)
        {
            SharedEventRegionCost cost;
            for (const auto kind : build.supernodeKinds)
                if (kind == ActivityScheduleSupernodeKind::Compute) ++cost.computeGroups;
            for (const auto &fanout : build.valueFanout)
            {
                if (!fanout.empty()) ++cost.boundaryValues;
                cost.boundaryActivationEdges += fanout.size();
            }
            for (const auto &[_, supernodes] : build.stateReadSupernodes)
                cost.stateReadActivationEdges += supernodes.size();
            return cost;
        }

        bool buildSharedEventRegions(const wolvrix::lib::grh::Graph &graph,
                                     const ComputeRewriteBuild &rewrite,
                                     ActivityScheduleBuild &build,
                                     EventRegionStats &stats,
                                     std::string &error,
                                     bool cycleRefinement = false,
                                     bool connected = false)
        {
            using namespace wolvrix::lib::grh;
            constexpr std::size_t maxRegionOps = 8192;
            constexpr std::size_t maxTerminals = 32;
            const ActivityScheduleBuild baseline = build;
            const std::size_t count = rewrite.computeNodes.size();
            std::vector<bool> blocked(count, false);
            std::vector<std::vector<uint32_t>> terminals(count);
            std::vector<uint32_t> oldGroup(count, kInvalidActivitySupernodeId);
            const auto owner = [&](ValueId value) {
                const auto def = graph.valueDef(value);
                return def.valid() && def.index < rewrite.computeNodeOfOp.size()
                    ? rewrite.computeNodeOfOp[def.index] : kInvalidActivitySupernodeId;
            };
            const auto block = [&](uint32_t node) {
                if (node < count) { blocked[node] = true; terminals[node].clear(); }
            };
            const auto join = [&](uint32_t node, uint32_t terminal) {
                if (node >= count || blocked[node]) return;
                auto &set = terminals[node];
                const auto it = std::lower_bound(set.begin(), set.end(), terminal);
                if (it != set.end() && *it == terminal) return;
                if (set.size() == maxTerminals) { block(node); ++stats.terminalLimit; }
                else set.insert(it, terminal);
            };
            for (uint32_t node = 0; node < count; ++node)
            {
                const auto &record = rewrite.computeNodes[node];
                if (record.indivisible || !record.intentGroup.empty()) block(node);
                for (const auto id : record.ops)
                {
                    const auto op = graph.getOperation(id);
                    if (opHasSideEffects(op) ||
                        (!isLocalSharedComputeOpKind(op.kind()) && op.kind() != OperationKind::kConstant &&
                         op.kind() != OperationKind::kRegisterReadPort)) block(node);
                    for (const auto &attr : op.attrs())
                        if (std::string_view(attr.key).starts_with("regToMem.intent.")) block(node);
                    for (const auto result : op.results())
                        if (graph.valueType(result) != ValueType::Logic) block(node);
                }
            }
            for (uint32_t group = 0; group < baseline.supernodeToOps.size(); ++group)
            {
                if (baseline.supernodeKinds[group] != ActivityScheduleSupernodeKind::Compute) continue;
                const auto &ops = baseline.supernodeToOps[group];
                const bool effect = std::any_of(ops.begin(), ops.end(), [&](OperationId id) {
                    const auto op = graph.getOperation(id);
                    return opHasSideEffects(op) || op.kind() == OperationKind::kSystemFunction ||
                        op.kind() == OperationKind::kSystemTask || op.kind() == OperationKind::kDpicCall;
                });
                for (const auto node : baseline.computeNodesBySupernode[group])
                {
                    if (node >= count || oldGroup[node] != kInvalidActivitySupernodeId)
                    { error = "shared event-regions requires whole compute nodes"; return false; }
                    oldGroup[node] = group;
                    if (effect) block(node);
                }
            }
            // Ports are observable endpoints, not clock-qualified execution.
            // Event producers remain hard barriers. Data/enable/address inputs
            // of every commit are endpoints; the commits themselves never move.
            uint32_t endpoint = static_cast<uint32_t>(baseline.supernodeToOps.size());
            for (const auto &port : graph.outputPorts()) join(owner(port.value), endpoint++);
            for (const auto &port : graph.inoutPorts())
            {
                join(owner(port.out), endpoint++);
                join(owner(port.oe), endpoint++);
            }
            for (uint32_t group = 0; group < baseline.supernodeToOps.size(); ++group)
            {
                if (baseline.supernodeKinds[group] != ActivityScheduleSupernodeKind::Commit) continue;
                for (const auto id : baseline.supernodeToOps[group])
                {
                    const auto op = graph.getOperation(id);
                    const auto edges = getAttrValue<std::vector<std::string>>(op, "eventEdge")
                        .value_or(std::vector<std::string>{});
                    const auto operands = op.operands();
                    for (std::size_t i = 0; i < operands.size(); ++i)
                    {
                        const bool event = edges.size() <= operands.size() && i >= operands.size() - edges.size();
                        if (!event) join(owner(operands[i]), group);
                        else block(owner(operands[i]));
                    }
                }
            }
            // Preserve the complete original context of every hard boundary.
            // Its pure inputs may form regions, but the boundary is a distinct
            // endpoint rather than poisoning its entire combinational fanin.
            std::vector<uint32_t> barrierEndpoint(count, kInvalidActivitySupernodeId);
            for (uint32_t group = 0; group < baseline.computeNodesBySupernode.size(); ++group)
            {
                const auto &nodes = baseline.computeNodesBySupernode[group];
                if (!std::any_of(nodes.begin(), nodes.end(), [&](uint32_t n) { return blocked[n]; })) continue;
                const auto token = endpoint++;
                for (const auto node : nodes) { block(node); barrierEndpoint[node] = token; }
            }
            for (auto it = rewrite.computeTopoOrder.rbegin(); it != rewrite.computeTopoOrder.rend(); ++it)
            {
                const auto node = *it;
                if (barrierEndpoint[node] != kInvalidActivitySupernodeId) continue;
                for (const auto successor : rewrite.computeDag[node])
                {
                    if (barrierEndpoint[successor] != kInvalidActivitySupernodeId)
                        join(node, barrierEndpoint[successor]);
                    else if (blocked[successor]) block(node);
                    else for (const auto terminal : terminals[successor]) join(node, terminal);
                }
                if (terminals[node].empty()) block(node);
            }
            // Endpoint sets only shrink along compute-node edges. Contract all
            // nodes in an equal-set class; partition every unmerged remainder by
            // the same classes. Leaving mixed remainders could create a quotient
            // cycle despite an acyclic node DAG. Effect groups are wholly blocked
            // and retain their original membership, order and activation context.
            std::map<std::vector<uint32_t>, std::vector<uint32_t>> terminalClasses;
            for (uint32_t node = 0; node < count; ++node)
                if (!blocked[node] && terminals[node].size() > 1 && oldGroup[node] != kInvalidActivitySupernodeId)
                    terminalClasses[terminals[node]].push_back(node);
            std::vector<std::vector<uint32_t>> regions;
            for (const auto &[key, nodes] : terminalClasses) regions.push_back(nodes);
            if (connected)
            {
                std::vector<detail::SharedComponentNode> nodes(count);
                std::vector<std::vector<uint32_t>> workDag(count);
                std::map<std::string, uint64_t> states;
                const auto isWork = [](OperationKind kind) {
                    return kind != OperationKind::kConstant && kind != OperationKind::kRegisterReadPort;
                };
                for (uint32_t node = 0; node < count; ++node)
                    for (const auto id : rewrite.computeNodes[node].ops)
                    {
                        const auto op = graph.getOperation(id);
                        nodes[node].work = nodes[node].work || isWork(op.kind());
                        if (op.kind() == OperationKind::kRegisterReadPort)
                        {
                            const auto state = getAttrValue<std::string>(op, "regSymbol");
                            if (!state) nodes[node].activationKnown = false;
                            else
                            {
                                const auto [it, inserted] = states.emplace(*state, states.size());
                                nodes[node].states.push_back((uint64_t{1} << 63) | it->second);
                            }
                        }
                        for (const auto value : op.operands())
                        {
                            const auto def = graph.valueDef(value);
                            if (def.valid() && graph.getOperation(def).kind() == OperationKind::kConstant) continue;
                            const auto source = owner(value);
                            if (source != node) nodes[node].inputs.emplace_back(source, value.index);
                            if (source < count && source != node && isWork(op.kind()) && def.valid() &&
                                isWork(graph.getOperation(def).kind())) workDag[source].push_back(node);
                        }
                    }
                const auto selected = detail::connectedSharedClasses(rewrite.computeDag, workDag, oldGroup, regions, nodes);
                regions = selected.classes;
                stats.workComponents = selected.workComponents;
                stats.equalActivationJoins = selected.equalActivationJoins;
                stats.noContraction = selected.noContraction;
            }
            std::vector<bool> moved(count, false);
            std::set<uint32_t> allSources;
            for (auto it = regions.begin(); it != regions.end();)
            {
                std::size_t ops = 0;
                std::set<uint32_t> sources;
                for (const auto node : *it)
                { ops += rewrite.computeNodes[node].ops.size(); sources.insert(oldGroup[node]); }
                if (sources.size() < 2 || ops > maxRegionOps)
                {
                    if (ops > maxRegionOps) ++stats.oversized;
                    it = regions.erase(it); continue;
                }
                ++stats.regions; stats.ops += ops; stats.nodes += it->size();
                allSources.insert(sources.begin(), sources.end());
                for (const auto node : *it) moved[node] = true;
                ++it;
            }
            stats.sourceGroups = allSources.size();
            const auto boundaries = [](const ActivityScheduleBuild &s) {
                return std::count_if(s.valueFanout.begin(), s.valueFanout.end(),
                    [](const auto &fanout) { return !fanout.empty(); });
            };
            stats.boundaryBefore = stats.boundaryAfter = boundaries(baseline);
            if (regions.empty()) return true;
            ActivityScheduleBuild candidate;
            const auto append = [&](std::vector<OperationId> ops, std::vector<uint32_t> nodes) {
                candidate.supernodeToOps.push_back(std::move(ops));
                candidate.computeNodesBySupernode.push_back(std::move(nodes));
                candidate.supernodeKinds.push_back(ActivityScheduleSupernodeKind::Compute);
            };
            if (cycleRefinement || connected)
            {
                std::vector<std::vector<uint32_t>> classes;
                for (const auto &nodes : regions) classes.push_back(nodes);
                const auto refined = detail::refineSharedPartitions(
                    rewrite.computeDag, baseline.computeNodesBySupernode, terminals, classes);
                stats.regions = stats.nodes = stats.ops = 0;
                stats.splitGroups = refined.splitGroups;
                stats.cycleRounds = refined.rounds;
                stats.cycleRejected = refined.rejected;
                allSources.clear();
                for (const auto &partition : refined.partitions)
                {
                    std::vector<OperationId> ops, ordered;
                    if (partition.originalGroup != detail::noSharedGroup)
                    {
                        const auto group = partition.originalGroup;
                        if (partition.nodes == baseline.computeNodesBySupernode[group])
                            ops = baseline.supernodeToOps[group];
                        else
                        {
                            std::unordered_set<OperationId, OperationIdHash> membership;
                            for (const auto node : partition.nodes)
                                membership.insert(rewrite.computeNodes[node].ops.begin(), rewrite.computeNodes[node].ops.end());
                            for (const auto id : baseline.supernodeToOps[group])
                                if (membership.contains(id)) ops.push_back(id);
                        }
                    }
                    else
                    {
                        ++stats.regions;
                        stats.nodes += partition.nodes.size();
                        for (const auto node : partition.nodes)
                        {
                            allSources.insert(oldGroup[node]);
                            ops.insert(ops.end(), rewrite.computeNodes[node].ops.begin(), rewrite.computeNodes[node].ops.end());
                        }
                        stats.ops += ops.size();
                        if (!topoSortLocalOps(graph, ops, ordered, error) ||
                            !orderEventRegionByUse(graph, baseline, ordered, stats, error)) return false;
                        ops = std::move(ordered);
                    }
                    append(std::move(ops), partition.nodes);
                }
                stats.sourceGroups = allSources.size();
                // Preserve exact IDs and all derived data if every class fell back.
                if (stats.regions == 0) return true;
            }
            else
            {
                for (uint32_t group = 0; group < baseline.supernodeToOps.size(); ++group)
                {
                    if (baseline.supernodeKinds[group] != ActivityScheduleSupernodeKind::Compute) continue;
                    std::map<std::vector<uint32_t>, std::vector<uint32_t>> fragments;
                    for (const auto node : baseline.computeNodesBySupernode[group])
                        if (!moved[node]) fragments[terminals[node]].push_back(node);
                    if (fragments.size() > 1) ++stats.splitGroups;
                    for (auto &[key, nodes] : fragments)
                    {
                        (void)key;
                        if (nodes.size() == baseline.computeNodesBySupernode[group].size())
                        { append(baseline.supernodeToOps[group], std::move(nodes)); continue; }
                        std::unordered_set<OperationId, OperationIdHash> membership;
                        for (const auto node : nodes)
                            membership.insert(rewrite.computeNodes[node].ops.begin(), rewrite.computeNodes[node].ops.end());
                        std::vector<OperationId> ops;
                        for (const auto op : baseline.supernodeToOps[group])
                            if (membership.contains(op)) ops.push_back(op);
                        append(std::move(ops), std::move(nodes));
                    }
                }
                for (auto &nodes : regions)
                {
                    std::vector<OperationId> ops, ordered;
                    for (const auto node : nodes)
                        ops.insert(ops.end(), rewrite.computeNodes[node].ops.begin(), rewrite.computeNodes[node].ops.end());
                    if (!topoSortLocalOps(graph, ops, ordered, error) ||
                        !orderEventRegionByUse(graph, baseline, ordered, stats, error)) return false;
                    append(std::move(ordered), std::move(nodes));
                }
            }
            std::vector<uint32_t> commitOrder;
            for (const auto group : baseline.topoOrder)
                if (baseline.supernodeKinds[group] == ActivityScheduleSupernodeKind::Commit)
                {
                    commitOrder.push_back(static_cast<uint32_t>(candidate.supernodeToOps.size()));
                    candidate.supernodeToOps.push_back(baseline.supernodeToOps[group]);
                    candidate.computeNodesBySupernode.push_back({});
                    candidate.supernodeKinds.push_back(ActivityScheduleSupernodeKind::Commit);
                }
            if (!rebuildFinalScheduleDerivedNoSplit(graph, candidate, error)) return false;
            const auto allOps = [](const ActivityScheduleBuild &s) {
                std::vector<uint32_t> ids;
                for (const auto &ops : s.supernodeToOps) for (const auto id : ops) ids.push_back(id.index);
                std::sort(ids.begin(), ids.end()); return ids;
            };
            if (allOps(candidate) != allOps(baseline))
            { error = "shared event-regions changed the scheduled operation set"; return false; }
            candidate.topoOrder.erase(std::remove_if(candidate.topoOrder.begin(), candidate.topoOrder.end(),
                [&](uint32_t group) { return candidate.supernodeKinds[group] == ActivityScheduleSupernodeKind::Commit; }),
                candidate.topoOrder.end());
            candidate.topoOrder.insert(candidate.topoOrder.end(), commitOrder.begin(), commitOrder.end());
            stats.boundaryAfter = boundaries(candidate);
            build = std::move(candidate);
            return true;
        }

        bool applyFinalFaninPullbackStrict(
            const wolvrix::lib::grh::Graph &graph,
            const ActivityScheduleOptions &options,
            const ActivityOpData &opData,
            const ComputeRewriteBuild &rewrite,
            const ActivityScheduleBuild &baseline,
            const std::vector<FinalFaninPullbackCandidate> &selected,
            std::size_t projectedBaeGain,
            ActivityScheduleBuild &build,
            FinalFaninPullbackStrictStats &stats,
            std::string &error)
        {
            using wolvrix::lib::grh::OperationId;
            using wolvrix::lib::grh::OperationIdHash;

            stats = FinalFaninPullbackStrictStats{};
            ActivityScheduleBuild candidate = baseline;
            const std::size_t computeSupernodeCap =
                options.maxOpInComputeSupernode == 0
                    ? std::numeric_limits<std::size_t>::max()
                    : options.maxOpInComputeSupernode;
            std::set<uint32_t> touchedSupernodes;

            for (const auto &move : selected)
            {
                if (move.computeNode >= rewrite.computeNodes.size() ||
                    move.source >= candidate.supernodeToOps.size() ||
                    move.target >= candidate.supernodeToOps.size() ||
                    move.source == move.target ||
                    candidate.supernodeKinds[move.source] != ActivityScheduleSupernodeKind::Compute ||
                    candidate.supernodeKinds[move.target] != ActivityScheduleSupernodeKind::Compute)
                {
                    error = "activity-schedule final-fanin pullback strict invalid selected owner node=" +
                            std::to_string(move.computeNode);
                    return false;
                }
                const auto &nodeOps = rewrite.computeNodes[move.computeNode].ops;
                if (nodeOps.size() != move.opCount || nodeOps != move.touchedOps)
                {
                    error = "activity-schedule final-fanin pullback strict stale selected node=" +
                            std::to_string(move.computeNode);
                    return false;
                }

                auto &sourceOps = candidate.supernodeToOps[move.source];
                auto &targetOps = candidate.supernodeToOps[move.target];
                std::unordered_set<OperationId, OperationIdHash> moveOps(nodeOps.begin(),
                                                                         nodeOps.end());
                const std::size_t targetMatches = static_cast<std::size_t>(std::count_if(
                    targetOps.begin(),
                    targetOps.end(),
                    [&](OperationId op) { return moveOps.contains(op); }));
                const bool sourceAlreadyContains = std::any_of(
                    sourceOps.begin(),
                    sourceOps.end(),
                    [&](OperationId op) { return moveOps.contains(op); });
                if (targetMatches != nodeOps.size() || sourceAlreadyContains ||
                    targetOps.size() <= nodeOps.size() ||
                    sourceOps.size() > computeSupernodeCap ||
                    nodeOps.size() > computeSupernodeCap - sourceOps.size())
                {
                    error = "activity-schedule final-fanin pullback strict move precondition failed node=" +
                            std::to_string(move.computeNode) +
                            " source=" + std::to_string(move.source) +
                            " target=" + std::to_string(move.target);
                    return false;
                }

                auto &sourceNodes = candidate.computeNodesBySupernode[move.source];
                auto &targetNodes = candidate.computeNodesBySupernode[move.target];
                const std::size_t targetNodeMatches = static_cast<std::size_t>(
                    std::count(targetNodes.begin(), targetNodes.end(), move.computeNode));
                if (targetNodeMatches != 1 ||
                    std::find(sourceNodes.begin(), sourceNodes.end(), move.computeNode) !=
                        sourceNodes.end())
                {
                    error = "activity-schedule final-fanin pullback strict node partition precondition failed node=" +
                            std::to_string(move.computeNode);
                    return false;
                }

                targetOps.erase(std::remove_if(targetOps.begin(),
                                               targetOps.end(),
                                               [&](OperationId op) { return moveOps.contains(op); }),
                                targetOps.end());
                sourceOps.insert(sourceOps.end(), nodeOps.begin(), nodeOps.end());
                targetNodes.erase(std::remove(targetNodes.begin(),
                                              targetNodes.end(),
                                              move.computeNode),
                                  targetNodes.end());
                sourceNodes.push_back(move.computeNode);
                touchedSupernodes.insert(move.source);
                touchedSupernodes.insert(move.target);
                ++stats.applied;
            }

            for (const uint32_t supernode : touchedSupernodes)
            {
                std::vector<OperationId> orderedOps;
                if (!topoSortLocalOps(graph,
                                      candidate.supernodeToOps[supernode],
                                      orderedOps,
                                      error))
                {
                    error = "activity-schedule final-fanin pullback strict local topo failed supernode=" +
                            std::to_string(supernode) + ": " + error;
                    return false;
                }
                if (orderedOps.size() != candidate.supernodeToOps[supernode].size())
                {
                    error = "activity-schedule final-fanin pullback strict local topo lost ops supernode=" +
                            std::to_string(supernode);
                    return false;
                }
                candidate.supernodeToOps[supernode] = std::move(orderedOps);
            }

            if (!rebuildFinalScheduleDerivedNoSplit(graph, candidate, error))
            {
                return false;
            }

            stats.supernodesValid =
                candidate.supernodeToOps.size() == baseline.supernodeToOps.size();
            if (!stats.supernodesValid)
            {
                error = "activity-schedule final-fanin pullback strict invariant failed: supernode count";
                return false;
            }
            stats.kindsValid = candidate.supernodeKinds == baseline.supernodeKinds;
            if (!stats.kindsValid)
            {
                error = "activity-schedule final-fanin pullback strict invariant failed: supernode kinds";
                return false;
            }

            std::vector<OperationId> baselineOps;
            std::vector<OperationId> candidateOps;
            std::unordered_set<OperationId, OperationIdHash> uniqueCandidateOps;
            bool candidateHasDuplicate = false;
            for (const auto &ops : baseline.supernodeToOps)
            {
                baselineOps.insert(baselineOps.end(), ops.begin(), ops.end());
            }
            for (const auto &ops : candidate.supernodeToOps)
            {
                candidateOps.insert(candidateOps.end(), ops.begin(), ops.end());
                for (const OperationId op : ops)
                {
                    candidateHasDuplicate |= !uniqueCandidateOps.insert(op).second;
                }
            }
            const auto opLess = [](OperationId lhs, OperationId rhs)
            {
                return lhs.index < rhs.index;
            };
            std::sort(baselineOps.begin(), baselineOps.end(), opLess);
            std::sort(candidateOps.begin(), candidateOps.end(), opLess);
            stats.scheduledOpsValid = !candidateHasDuplicate && baselineOps == candidateOps;
            if (!stats.scheduledOpsValid)
            {
                error = "activity-schedule final-fanin pullback strict invariant failed: scheduled ops";
                return false;
            }

            stats.capacityValid = true;
            stats.commitValid = true;
            for (uint32_t supernode = 0; supernode < candidate.supernodeToOps.size(); ++supernode)
            {
                if (candidate.supernodeKinds[supernode] == ActivityScheduleSupernodeKind::Compute)
                {
                    stats.capacityValid &= !candidate.supernodeToOps[supernode].empty() &&
                                           candidate.supernodeToOps[supernode].size() <=
                                               computeSupernodeCap;
                }
                else
                {
                    stats.commitValid &= candidate.supernodeToOps[supernode] ==
                                         baseline.supernodeToOps[supernode];
                }
            }
            if (!stats.capacityValid)
            {
                error = "activity-schedule final-fanin pullback strict invariant failed: compute capacity";
                return false;
            }
            if (!stats.commitValid)
            {
                error = "activity-schedule final-fanin pullback strict invariant failed: commit partition";
                return false;
            }

            std::vector<std::size_t> computeNodeUses(rewrite.computeNodes.size(), 0);
            stats.computePartitionValid =
                candidate.computeNodesBySupernode.size() == candidate.supernodeToOps.size();
            for (uint32_t supernode = 0;
                 stats.computePartitionValid &&
                 supernode < candidate.computeNodesBySupernode.size();
                 ++supernode)
            {
                const auto &nodeIds = candidate.computeNodesBySupernode[supernode];
                if (candidate.supernodeKinds[supernode] == ActivityScheduleSupernodeKind::Commit)
                {
                    stats.computePartitionValid &= nodeIds.empty();
                    continue;
                }
                std::unordered_set<OperationId, OperationIdHash> expectedOps;
                for (const uint32_t nodeId : nodeIds)
                {
                    if (nodeId >= rewrite.computeNodes.size())
                    {
                        stats.computePartitionValid = false;
                        break;
                    }
                    ++computeNodeUses[nodeId];
                    for (const OperationId op : rewrite.computeNodes[nodeId].ops)
                    {
                        stats.computePartitionValid &= expectedOps.insert(op).second;
                    }
                }
                std::unordered_set<OperationId, OperationIdHash> actualOps(
                    candidate.supernodeToOps[supernode].begin(),
                    candidate.supernodeToOps[supernode].end());
                stats.computePartitionValid &= expectedOps == actualOps &&
                                               actualOps.size() ==
                                                   candidate.supernodeToOps[supernode].size();
            }
            stats.computePartitionValid &= std::all_of(
                computeNodeUses.begin(),
                computeNodeUses.end(),
                [](std::size_t uses) { return uses == 1; });
            for (const auto &move : selected)
            {
                const auto &sourceNodes = candidate.computeNodesBySupernode[move.source];
                const auto &targetNodes = candidate.computeNodesBySupernode[move.target];
                stats.computePartitionValid &=
                    std::count(sourceNodes.begin(), sourceNodes.end(), move.computeNode) == 1 &&
                    std::find(targetNodes.begin(), targetNodes.end(), move.computeNode) ==
                        targetNodes.end();
            }
            if (!stats.computePartitionValid)
            {
                error = "activity-schedule final-fanin pullback strict invariant failed: compute-node partition";
                return false;
            }

            stats.dagEdgesBefore = countFinalScheduleDagEdges(baseline);
            stats.dagEdgesAfter = countFinalScheduleDagEdges(candidate);
            stats.dagValid = candidate.dag == baseline.dag;
            stats.topoValid = candidate.topoOrder == baseline.topoOrder;
            stats.stateReadValid =
                candidate.stateReadSupernodes == baseline.stateReadSupernodes;
            if (!stats.dagValid)
            {
                error = "activity-schedule final-fanin pullback strict invariant failed: DAG before=" +
                        std::to_string(stats.dagEdgesBefore) +
                        " after=" + std::to_string(stats.dagEdgesAfter);
                return false;
            }
            if (!stats.topoValid)
            {
                error = "activity-schedule final-fanin pullback strict invariant failed: topo order";
                return false;
            }
            if (!stats.stateReadValid)
            {
                error = "activity-schedule final-fanin pullback strict invariant failed: state-read sets";
                return false;
            }

            const ActivityScheduleSummaryStats baselineSummary =
                buildActivityScheduleSummaryStats(baseline, rewrite, opData, graph);
            const ActivityScheduleSummaryStats candidateSummary =
                buildActivityScheduleSummaryStats(candidate, rewrite, opData, graph);
            stats.computeBaeBefore = baselineSummary.computeComputeValuePairs;
            stats.computeBaeAfter = candidateSummary.computeComputeValuePairs;
            stats.computeCommitBefore = baselineSummary.computeCommitValuePairs;
            stats.computeCommitAfter = candidateSummary.computeCommitValuePairs;
            stats.computeCommitValid =
                stats.computeCommitBefore == stats.computeCommitAfter &&
                finalScheduleCommitValuePairs(baseline) ==
                    finalScheduleCommitValuePairs(candidate);
            if (!stats.computeCommitValid)
            {
                error = "activity-schedule final-fanin pullback strict invariant failed: compute-commit before=" +
                        std::to_string(stats.computeCommitBefore) +
                        " after=" + std::to_string(stats.computeCommitAfter);
                return false;
            }
            stats.actualBaeGain =
                stats.computeBaeBefore >= stats.computeBaeAfter
                    ? stats.computeBaeBefore - stats.computeBaeAfter
                    : 0;
            stats.baeGainValid = stats.computeBaeBefore >= stats.computeBaeAfter &&
                                 stats.actualBaeGain == projectedBaeGain;
            if (!stats.baeGainValid)
            {
                error = "activity-schedule final-fanin pullback strict invariant failed: BAE predicted=" +
                        std::to_string(projectedBaeGain) +
                        " actual=" + std::to_string(stats.actualBaeGain) +
                        " before=" + std::to_string(stats.computeBaeBefore) +
                        " after=" + std::to_string(stats.computeBaeAfter);
                return false;
            }

            build = std::move(candidate);
            return true;
        }

        bool validateStableFinalLocalOpOrder(
            const wolvrix::lib::grh::Graph &graph,
            const std::vector<wolvrix::lib::grh::OperationId> &ops,
            std::string &error)
        {
            using wolvrix::lib::grh::OperationId;
            using wolvrix::lib::grh::OperationIdHash;
            using wolvrix::lib::grh::ValueId;

            std::unordered_map<OperationId, std::size_t, OperationIdHash> position;
            position.reserve(ops.size());
            for (std::size_t index = 0; index < ops.size(); ++index)
            {
                if (!position.emplace(ops[index], index).second)
                {
                    error =
                        "activity-schedule final schedule stable local order duplicate op=" +
                        std::to_string(ops[index].index);
                    return false;
                }
            }
            const auto validateDependency = [&](ValueId value,
                                                OperationId user,
                                                std::size_t userPosition)
            {
                const OperationId def = graph.valueDef(value);
                const auto defIt = position.find(def);
                if (!def.valid() || def == user || defIt == position.end())
                {
                    return true;
                }
                if (defIt->second < userPosition)
                {
                    return true;
                }
                error =
                    "activity-schedule final schedule stable local order dependency violation def=" +
                    std::to_string(def.index) +
                    " user=" + std::to_string(user.index) +
                    " value=" + std::to_string(value.index);
                return false;
            };
            for (std::size_t index = 0; index < ops.size(); ++index)
            {
                const OperationId opId = ops[index];
                for (const ValueId operand : graph.opOperands(opId))
                {
                    if (!validateDependency(operand, opId, index))
                    {
                        return false;
                    }
                }
                const auto op = graph.getOperation(opId);
                if (isRegToMemIntentSlice(op))
                {
                    if (const auto indexValue =
                            regToMemIntentSliceIndexValue(graph, op))
                    {
                        if (!validateDependency(*indexValue, opId, index))
                        {
                            return false;
                        }
                    }
                }
            }
            return true;
        }

        bool applyFinalTerminalPushforwardStrict(
            const wolvrix::lib::grh::Graph &graph,
            const ActivityScheduleOptions &options,
            const ActivityOpData &opData,
            const ComputeRewriteBuild &rewrite,
            const ActivityScheduleBuild &baseline,
            const std::vector<FinalTerminalPushforwardCandidate> &selected,
            std::size_t projectedBaeGain,
            std::size_t projectedBoundaryValueGain,
            std::size_t projectedBoundaryLogicalByteGain,
            ActivityScheduleBuild &build,
            FinalTerminalPushforwardStrictStats &stats,
            std::string &error)
        {
            using wolvrix::lib::grh::OperationId;
            using wolvrix::lib::grh::OperationIdHash;

            stats = FinalTerminalPushforwardStrictStats{};
            ActivityScheduleBuild candidate = baseline;
            const std::size_t computeSupernodeCap =
                options.maxOpInComputeSupernode == 0
                    ? std::numeric_limits<std::size_t>::max()
                    : options.maxOpInComputeSupernode;
            std::set<uint32_t> touchedSupernodes;
            auto expectedValueFanout = baseline.valueFanout;
            auto expectedValueSourceSupernode = baseline.valueSourceSupernode;
            auto expectedSupernodeToOps = baseline.supernodeToOps;
            auto expectedComputeNodesBySupernode =
                baseline.computeNodesBySupernode;
            std::size_t selectedBaeGain = 0;
            std::size_t selectedBoundaryValueGain = 0;
            std::size_t selectedBoundaryLogicalByteGain = 0;

            const auto baselineOwnerOfOp = [&](OperationId opId)
            {
                if (!opId.valid() || opId.index > baseline.opToSupernode.size())
                {
                    return kInvalidActivitySupernodeId;
                }
                return baseline.opToSupernode[opId.index - 1];
            };

            for (const auto &move : selected)
            {
                if (move.computeNode >= rewrite.computeNodes.size() ||
                    move.source >= candidate.supernodeToOps.size() ||
                    move.target >= candidate.supernodeToOps.size() ||
                    move.source == move.target ||
                    candidate.supernodeKinds[move.source] !=
                        ActivityScheduleSupernodeKind::Compute ||
                    candidate.supernodeKinds[move.target] !=
                        ActivityScheduleSupernodeKind::Compute)
                {
                    error =
                        "activity-schedule final terminal pushforward strict invalid selected owner node=" +
                        std::to_string(move.computeNode);
                    return false;
                }
                const auto &nodeOps = rewrite.computeNodes[move.computeNode].ops;
                if (nodeOps.empty() || nodeOps.size() != move.opCount ||
                    move.addedBae != 0 || move.addedBoundaryValues != 0 ||
                    move.addedBytes != 0)
                {
                    error =
                        "activity-schedule final terminal pushforward strict stale or non-zero-add selected node=" +
                        std::to_string(move.computeNode);
                    return false;
                }
                if (!touchedSupernodes.insert(move.source).second ||
                    !touchedSupernodes.insert(move.target).second)
                {
                    error =
                        "activity-schedule final terminal pushforward strict overlapping selected supernode node=" +
                        std::to_string(move.computeNode);
                    return false;
                }

                auto &sourceOps = candidate.supernodeToOps[move.source];
                auto &targetOps = candidate.supernodeToOps[move.target];
                std::unordered_set<OperationId, OperationIdHash> moveOps(nodeOps.begin(),
                                                                         nodeOps.end());
                const std::size_t sourceMatches = static_cast<std::size_t>(std::count_if(
                    sourceOps.begin(),
                    sourceOps.end(),
                    [&](OperationId op) { return moveOps.contains(op); }));
                const bool targetAlreadyContains = std::any_of(
                    targetOps.begin(),
                    targetOps.end(),
                    [&](OperationId op) { return moveOps.contains(op); });
                if (sourceMatches != nodeOps.size() || targetAlreadyContains ||
                    sourceOps.size() <= nodeOps.size() ||
                    targetOps.size() > computeSupernodeCap ||
                    nodeOps.size() > computeSupernodeCap - targetOps.size())
                {
                    error =
                        "activity-schedule final terminal pushforward strict move precondition failed node=" +
                        std::to_string(move.computeNode) +
                        " source=" + std::to_string(move.source) +
                        " target=" + std::to_string(move.target);
                    return false;
                }

                auto &sourceNodes = candidate.computeNodesBySupernode[move.source];
                auto &targetNodes = candidate.computeNodesBySupernode[move.target];
                const std::size_t sourceNodeMatches = static_cast<std::size_t>(
                    std::count(sourceNodes.begin(), sourceNodes.end(), move.computeNode));
                if (sourceNodeMatches != 1 ||
                    std::find(targetNodes.begin(), targetNodes.end(), move.computeNode) !=
                        targetNodes.end())
                {
                    error =
                        "activity-schedule final terminal pushforward strict node partition precondition failed node=" +
                        std::to_string(move.computeNode);
                    return false;
                }

                bool invalidInput = false;
                for (const auto input : move.inputs)
                {
                    const OperationId def = graph.valueDef(input);
                    invalidInput |= !def.valid() || moveOps.contains(def) ||
                                    baselineOwnerOfOp(def) != move.source ||
                                    input.index == 0 ||
                                    input.index > baseline.valueFanout.size();
                    if (!invalidInput)
                    {
                        const auto &fanout = baseline.valueFanout[input.index - 1];
                        invalidInput |= std::find(fanout.begin(),
                                                  fanout.end(),
                                                  move.target) == fanout.end();
                    }
                }
                std::unordered_set<wolvrix::lib::grh::ValueId,
                                   wolvrix::lib::grh::ValueIdHash>
                    outputValues(move.outputs.begin(), move.outputs.end());
                bool invalidOutput = move.outputs.empty();
                for (const auto output : move.outputs)
                {
                    const OperationId def = graph.valueDef(output);
                    invalidOutput |= !def.valid() || !moveOps.contains(def) ||
                                     output.index == 0 ||
                                     output.index > baseline.valueFanout.size() ||
                                     output.index >=
                                         baseline.valueSourceSupernode.size();
                    if (!invalidOutput)
                    {
                        const auto &fanout = baseline.valueFanout[output.index - 1];
                        invalidOutput |= fanout.size() != 1 ||
                                         fanout.front() != move.target ||
                                         baseline.valueSourceSupernode[output.index] !=
                                             move.source;
                    }
                }
                if (invalidInput || invalidOutput)
                {
                    error =
                        "activity-schedule final terminal pushforward strict input/output precondition failed node=" +
                        std::to_string(move.computeNode);
                    return false;
                }

                std::vector<OperationId> movedOps;
                movedOps.reserve(nodeOps.size());
                for (const OperationId opId : sourceOps)
                {
                    if (moveOps.contains(opId))
                    {
                        movedOps.push_back(opId);
                    }
                }
                if (movedOps.size() != nodeOps.size())
                {
                    error =
                        "activity-schedule final terminal pushforward strict stable source extraction failed node=" +
                        std::to_string(move.computeNode);
                    return false;
                }

                std::size_t firstConsumerPosition = targetOps.size();
                OperationId firstConsumer;
                for (std::size_t index = 0; index < targetOps.size(); ++index)
                {
                    const auto operands = graph.opOperands(targetOps[index]);
                    if (std::any_of(operands.begin(),
                                    operands.end(),
                                    [&](const auto value) {
                                        return outputValues.contains(value);
                                    }))
                    {
                        firstConsumerPosition = index;
                        firstConsumer = targetOps[index];
                        break;
                    }
                }
                if (!firstConsumer.valid())
                {
                    error =
                        "activity-schedule final terminal pushforward strict target consumer not found node=" +
                        std::to_string(move.computeNode);
                    return false;
                }
                const auto targetNodeIt = std::find_if(
                    targetNodes.begin(),
                    targetNodes.end(),
                    [&](uint32_t nodeId)
                    {
                        if (nodeId >= rewrite.computeNodes.size())
                        {
                            return false;
                        }
                        const auto &ops = rewrite.computeNodes[nodeId].ops;
                        return std::find(ops.begin(), ops.end(), firstConsumer) != ops.end();
                    });
                if (targetNodeIt == targetNodes.end())
                {
                    error =
                        "activity-schedule final terminal pushforward strict target consumer node not found node=" +
                        std::to_string(move.computeNode);
                    return false;
                }
                const std::size_t targetNodePosition = static_cast<std::size_t>(
                    std::distance(targetNodes.begin(), targetNodeIt));

                auto &expectedSourceOps = expectedSupernodeToOps[move.source];
                auto &expectedTargetOps = expectedSupernodeToOps[move.target];
                expectedSourceOps.erase(
                    std::remove_if(expectedSourceOps.begin(),
                                   expectedSourceOps.end(),
                                   [&](OperationId op) { return moveOps.contains(op); }),
                    expectedSourceOps.end());
                expectedTargetOps.insert(
                    expectedTargetOps.begin() + firstConsumerPosition,
                    movedOps.begin(),
                    movedOps.end());
                auto &expectedSourceNodes =
                    expectedComputeNodesBySupernode[move.source];
                auto &expectedTargetNodes =
                    expectedComputeNodesBySupernode[move.target];
                expectedSourceNodes.erase(
                    std::remove(expectedSourceNodes.begin(),
                                expectedSourceNodes.end(),
                                move.computeNode),
                    expectedSourceNodes.end());
                expectedTargetNodes.insert(
                    expectedTargetNodes.begin() + targetNodePosition,
                    move.computeNode);

                sourceOps.erase(std::remove_if(sourceOps.begin(),
                                               sourceOps.end(),
                                               [&](OperationId op) {
                                                   return moveOps.contains(op);
                                               }),
                                sourceOps.end());
                targetOps.insert(targetOps.begin() + firstConsumerPosition,
                                 movedOps.begin(),
                                 movedOps.end());
                sourceNodes.erase(std::remove(sourceNodes.begin(),
                                              sourceNodes.end(),
                                              move.computeNode),
                                  sourceNodes.end());
                targetNodes.insert(targetNodeIt, move.computeNode);

                for (const auto output : move.outputs)
                {
                    expectedValueFanout[output.index - 1].clear();
                }
                for (const OperationId opId : movedOps)
                {
                    const auto op = graph.getOperation(opId);
                    for (const wolvrix::lib::grh::ValueId result : op.results())
                    {
                        if (result.index == 0 ||
                            result.index >= expectedValueSourceSupernode.size())
                        {
                            error =
                                "activity-schedule final terminal pushforward strict result source out of range node=" +
                                std::to_string(move.computeNode) +
                                " result=" + std::to_string(result.index) +
                                " source_size=" +
                                std::to_string(expectedValueSourceSupernode.size());
                            return false;
                        }
                        expectedValueSourceSupernode[result.index] = move.target;
                    }
                }
                selectedBaeGain += move.baeGain;
                selectedBoundaryValueGain += move.boundaryValueGain;
                selectedBoundaryLogicalByteGain += move.byteGain;
                ++stats.applied;
            }

            if (selectedBaeGain != projectedBaeGain ||
                selectedBoundaryValueGain != projectedBoundaryValueGain ||
                selectedBoundaryLogicalByteGain !=
                    projectedBoundaryLogicalByteGain)
            {
                error =
                    "activity-schedule final terminal pushforward strict selected gain sum mismatch";
                return false;
            }
            for (const uint32_t supernode : touchedSupernodes)
            {
                if (!validateStableFinalLocalOpOrder(
                        graph, candidate.supernodeToOps[supernode], error))
                {
                    error =
                        "activity-schedule final terminal pushforward strict stable local order failed supernode=" +
                        std::to_string(supernode) + ": " + error;
                    return false;
                }
            }

            if (!rebuildFinalScheduleDerivedNoSplit(graph, candidate, error))
            {
                return false;
            }

            stats.supernodesValid =
                candidate.supernodeToOps.size() == baseline.supernodeToOps.size();
            if (!stats.supernodesValid)
            {
                error =
                    "activity-schedule final terminal pushforward strict invariant failed: supernode count";
                return false;
            }
            stats.kindsValid = candidate.supernodeKinds == baseline.supernodeKinds;
            if (!stats.kindsValid)
            {
                error =
                    "activity-schedule final terminal pushforward strict invariant failed: supernode kinds";
                return false;
            }
            stats.stableSpliceValid =
                candidate.supernodeToOps == expectedSupernodeToOps &&
                candidate.computeNodesBySupernode ==
                    expectedComputeNodesBySupernode;
            if (!stats.stableSpliceValid)
            {
                error =
                    "activity-schedule final terminal pushforward strict invariant failed: stable splice";
                return false;
            }

            std::vector<OperationId> baselineOps;
            std::vector<OperationId> candidateOps;
            std::unordered_set<OperationId, OperationIdHash> uniqueCandidateOps;
            bool candidateHasDuplicate = false;
            for (const auto &ops : baseline.supernodeToOps)
            {
                baselineOps.insert(baselineOps.end(), ops.begin(), ops.end());
            }
            for (const auto &ops : candidate.supernodeToOps)
            {
                candidateOps.insert(candidateOps.end(), ops.begin(), ops.end());
                for (const OperationId op : ops)
                {
                    candidateHasDuplicate |= !uniqueCandidateOps.insert(op).second;
                }
            }
            const auto opLess = [](OperationId lhs, OperationId rhs) {
                return lhs.index < rhs.index;
            };
            std::sort(baselineOps.begin(), baselineOps.end(), opLess);
            std::sort(candidateOps.begin(), candidateOps.end(), opLess);
            stats.scheduledOpsValid = !candidateHasDuplicate && baselineOps == candidateOps;
            if (!stats.scheduledOpsValid)
            {
                error =
                    "activity-schedule final terminal pushforward strict invariant failed: scheduled ops";
                return false;
            }

            stats.capacityValid = true;
            stats.commitValid = true;
            for (uint32_t supernode = 0; supernode < candidate.supernodeToOps.size();
                 ++supernode)
            {
                if (candidate.supernodeKinds[supernode] ==
                    ActivityScheduleSupernodeKind::Compute)
                {
                    stats.capacityValid &=
                        !candidate.supernodeToOps[supernode].empty() &&
                        candidate.supernodeToOps[supernode].size() <=
                            computeSupernodeCap;
                }
                else
                {
                    stats.commitValid &= candidate.supernodeToOps[supernode] ==
                                         baseline.supernodeToOps[supernode];
                }
            }
            if (!stats.capacityValid)
            {
                error =
                    "activity-schedule final terminal pushforward strict invariant failed: compute capacity";
                return false;
            }
            if (!stats.commitValid)
            {
                error =
                    "activity-schedule final terminal pushforward strict invariant failed: commit partition";
                return false;
            }

            std::vector<std::size_t> computeNodeUses(rewrite.computeNodes.size(), 0);
            stats.computePartitionValid =
                candidate.computeNodesBySupernode.size() ==
                candidate.supernodeToOps.size();
            for (uint32_t supernode = 0;
                 stats.computePartitionValid &&
                 supernode < candidate.computeNodesBySupernode.size();
                 ++supernode)
            {
                const auto &nodeIds = candidate.computeNodesBySupernode[supernode];
                if (candidate.supernodeKinds[supernode] ==
                    ActivityScheduleSupernodeKind::Commit)
                {
                    stats.computePartitionValid &= nodeIds.empty();
                    continue;
                }
                std::unordered_set<OperationId, OperationIdHash> expectedOps;
                for (const uint32_t nodeId : nodeIds)
                {
                    if (nodeId >= rewrite.computeNodes.size())
                    {
                        stats.computePartitionValid = false;
                        break;
                    }
                    ++computeNodeUses[nodeId];
                    for (const OperationId op : rewrite.computeNodes[nodeId].ops)
                    {
                        stats.computePartitionValid &= expectedOps.insert(op).second;
                    }
                }
                std::unordered_set<OperationId, OperationIdHash> actualOps(
                    candidate.supernodeToOps[supernode].begin(),
                    candidate.supernodeToOps[supernode].end());
                stats.computePartitionValid &=
                    expectedOps == actualOps &&
                    actualOps.size() == candidate.supernodeToOps[supernode].size();
            }
            stats.computePartitionValid &= std::all_of(
                computeNodeUses.begin(),
                computeNodeUses.end(),
                [](std::size_t uses) { return uses == 1; });
            for (const auto &move : selected)
            {
                const auto &sourceNodes = candidate.computeNodesBySupernode[move.source];
                const auto &targetNodes = candidate.computeNodesBySupernode[move.target];
                stats.computePartitionValid &=
                    std::find(sourceNodes.begin(), sourceNodes.end(), move.computeNode) ==
                        sourceNodes.end() &&
                    std::count(targetNodes.begin(), targetNodes.end(), move.computeNode) == 1;
            }
            if (!stats.computePartitionValid)
            {
                error =
                    "activity-schedule final terminal pushforward strict invariant failed: compute-node partition";
                return false;
            }

            stats.dagEdgesBefore = countFinalScheduleDagEdges(baseline);
            stats.dagEdgesAfter = countFinalScheduleDagEdges(candidate);
            stats.dagValid = candidate.dag == baseline.dag;
            stats.topoValid = candidate.topoOrder == baseline.topoOrder;
            stats.stateReadValid =
                candidate.stateReadSupernodes == baseline.stateReadSupernodes;
            if (!stats.dagValid)
            {
                error =
                    "activity-schedule final terminal pushforward strict invariant failed: DAG before=" +
                    std::to_string(stats.dagEdgesBefore) +
                    " after=" + std::to_string(stats.dagEdgesAfter);
                return false;
            }
            if (!stats.topoValid)
            {
                error =
                    "activity-schedule final terminal pushforward strict invariant failed: topo order";
                return false;
            }
            if (!stats.stateReadValid)
            {
                error =
                    "activity-schedule final terminal pushforward strict invariant failed: state-read sets";
                return false;
            }
            stats.valueFanoutValid = candidate.valueFanout == expectedValueFanout;
            stats.valueSourceValid =
                candidate.valueSourceKind == baseline.valueSourceKind &&
                candidate.valueSourceSupernode == expectedValueSourceSupernode;
            if (!stats.valueFanoutValid)
            {
                error =
                    "activity-schedule final terminal pushforward strict invariant failed: value fanout";
                return false;
            }
            if (!stats.valueSourceValid)
            {
                error =
                    "activity-schedule final terminal pushforward strict invariant failed: value source";
                return false;
            }

            const ActivityScheduleSummaryStats baselineSummary =
                buildActivityScheduleSummaryStats(baseline, rewrite, opData, graph);
            const ActivityScheduleSummaryStats candidateSummary =
                buildActivityScheduleSummaryStats(candidate, rewrite, opData, graph);
            stats.computeBaeBefore = baselineSummary.computeComputeValuePairs;
            stats.computeBaeAfter = candidateSummary.computeComputeValuePairs;
            stats.boundaryActivationEdgesBefore =
                baselineSummary.boundaryActivationEdges;
            stats.boundaryActivationEdgesAfter =
                candidateSummary.boundaryActivationEdges;
            stats.boundaryValuesBefore = baselineSummary.boundaryValues;
            stats.boundaryValuesAfter = candidateSummary.boundaryValues;
            stats.boundaryLogicalBytesBefore =
                countFinalScheduleBoundaryLogicalBytes(graph, baseline);
            stats.boundaryLogicalBytesAfter =
                countFinalScheduleBoundaryLogicalBytes(graph, candidate);
            stats.computeCommitBefore = baselineSummary.computeCommitValuePairs;
            stats.computeCommitAfter = candidateSummary.computeCommitValuePairs;
            stats.computeCommitValid =
                stats.computeCommitBefore == stats.computeCommitAfter &&
                finalScheduleCommitValuePairs(baseline) ==
                    finalScheduleCommitValuePairs(candidate);
            if (!stats.computeCommitValid)
            {
                error =
                    "activity-schedule final terminal pushforward strict invariant failed: compute-commit before=" +
                    std::to_string(stats.computeCommitBefore) +
                    " after=" + std::to_string(stats.computeCommitAfter);
                return false;
            }

            stats.actualBaeGain =
                stats.computeBaeBefore >= stats.computeBaeAfter
                    ? stats.computeBaeBefore - stats.computeBaeAfter
                    : 0;
            stats.baeGainValid = stats.computeBaeBefore >= stats.computeBaeAfter &&
                                 stats.actualBaeGain == projectedBaeGain;
            stats.actualBoundaryActivationEdgeGain =
                stats.boundaryActivationEdgesBefore >=
                        stats.boundaryActivationEdgesAfter
                    ? stats.boundaryActivationEdgesBefore -
                          stats.boundaryActivationEdgesAfter
                    : 0;
            stats.boundaryActivationEdgeGainValid =
                stats.boundaryActivationEdgesBefore >=
                    stats.boundaryActivationEdgesAfter &&
                stats.actualBoundaryActivationEdgeGain == projectedBaeGain;
            stats.actualBoundaryValueGain =
                stats.boundaryValuesBefore >= stats.boundaryValuesAfter
                    ? stats.boundaryValuesBefore - stats.boundaryValuesAfter
                    : 0;
            stats.boundaryValueGainValid =
                stats.boundaryValuesBefore >= stats.boundaryValuesAfter &&
                stats.actualBoundaryValueGain == projectedBoundaryValueGain;
            stats.actualBoundaryLogicalByteGain =
                stats.boundaryLogicalBytesBefore >= stats.boundaryLogicalBytesAfter
                    ? stats.boundaryLogicalBytesBefore -
                          stats.boundaryLogicalBytesAfter
                    : 0;
            stats.boundaryLogicalByteGainValid =
                stats.boundaryLogicalBytesBefore >=
                    stats.boundaryLogicalBytesAfter &&
                stats.actualBoundaryLogicalByteGain ==
                    projectedBoundaryLogicalByteGain;
            if (!stats.baeGainValid || !stats.boundaryActivationEdgeGainValid ||
                !stats.boundaryValueGainValid ||
                !stats.boundaryLogicalByteGainValid)
            {
                error =
                    "activity-schedule final terminal pushforward strict invariant failed: gains predicted_bae=" +
                    std::to_string(projectedBaeGain) +
                    " actual_bae=" + std::to_string(stats.actualBaeGain) +
                    " actual_boundary_edges=" +
                    std::to_string(stats.actualBoundaryActivationEdgeGain) +
                    " predicted_boundary_values=" +
                    std::to_string(projectedBoundaryValueGain) +
                    " actual_boundary_values=" +
                    std::to_string(stats.actualBoundaryValueGain) +
                    " predicted_boundary_logical_bytes=" +
                    std::to_string(projectedBoundaryLogicalByteGain) +
                    " actual_boundary_logical_bytes=" +
                    std::to_string(stats.actualBoundaryLogicalByteGain);
                return false;
            }

            build = std::move(candidate);
            return true;
        }

    } // namespace

    ActivitySchedulePass::ActivitySchedulePass()
        : Pass("activity-schedule",
               "activity-schedule",
               "Build activity schedule for a single graph"),
          options_({})
    {
    }

    ActivitySchedulePass::ActivitySchedulePass(ActivityScheduleOptions options)
        : Pass("activity-schedule",
               "activity-schedule",
               "Build activity schedule for a single graph"),
          options_(std::move(options))
    {
    }

    PassResult ActivitySchedulePass::run()
    {
        PassResult result;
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
        if (options_.finalFaninPullbackPolicy != "off" &&
            options_.finalFaninPullbackPolicy != "probe" &&
            options_.finalFaninPullbackPolicy != "strict")
        {
            error("activity-schedule final_fanin_pullback_policy must be off, probe, or strict");
            result.failed = true;
            return result;
        }
        if (options_.finalFaninPullbackPolicy == "strict" &&
            options_.finalTopoPolicy != "level-id")
        {
            error("activity-schedule strict final-fanin pullback requires final_topo_policy=level-id");
            result.failed = true;
            return result;
        }
        if (options_.finalTerminalPushforwardPolicy != "off" &&
            options_.finalTerminalPushforwardPolicy != "probe" &&
            options_.finalTerminalPushforwardPolicy != "strict")
        {
            error("activity-schedule final_terminal_pushforward_policy must be off, probe, or strict");
            result.failed = true;
            return result;
        }
        if (options_.finalTerminalPushforwardPolicy == "strict" &&
            options_.finalTopoPolicy != "level-id")
        {
            error("activity-schedule strict final terminal pushforward requires final_topo_policy=level-id");
            result.failed = true;
            return result;
        }
        if (options_.finalTerminalPushforwardPolicy == "strict" &&
            options_.finalFaninPullbackPolicy == "strict")
        {
            error("activity-schedule final terminal pushforward and final-fanin pullback cannot both be strict");
            result.failed = true;
            return result;
        }
        if (options_.finalSharedInputPeerPolicy != "off" &&
            options_.finalSharedInputPeerPolicy != "probe")
        {
            error("activity-schedule final_shared_input_peer_policy must be off or probe");
            result.failed = true;
            return result;
        }
        if (options_.finalSiblingFusionPolicy != "off" &&
            options_.finalSiblingFusionPolicy != "probe")
        {
            error("activity-schedule final_sibling_fusion_policy must be off or probe");
            result.failed = true;
            return result;
        }
        if (options_.postDpRefinePolicy != "off" &&
            options_.postDpRefinePolicy != "strict" &&
            options_.postDpRefinePolicy != "bae-budget" &&
            options_.postDpRefinePolicy != "balanced" &&
            options_.postDpRefinePolicy != "swap-probe")
        {
            error("activity-schedule post_dp_refine_policy must be off, strict, bae-budget, balanced, or swap-probe");
            result.failed = true;
            return result;
        }
        if (options_.kahnLevelPackPolicy != "off" &&
            options_.kahnLevelPackPolicy != "strict" &&
            options_.kahnLevelPackPolicy != "bae-budget" &&
            options_.kahnLevelPackPolicy != "balanced")
        {
            error("activity-schedule kahn_level_pack_policy must be off, strict, bae-budget, or balanced");
            result.failed = true;
            return result;
        }
        if (options_.localSharedComputeCommonOwnerPolicy != "off" &&
            options_.localSharedComputeCommonOwnerPolicy != "probe" &&
            options_.localSharedComputeCommonOwnerPolicy != "strict")
        {
            error("activity-schedule local_shared_compute_common_owner_policy must be off, probe, or strict");
            result.failed = true;
            return result;
        }
        if (options_.localSharedComputeCommonOwnerPolicy == "strict" &&
            (!options_.enableLocalSharedCompute ||
             options_.localSharedComputeMaxClones != 0))
        {
            error("activity-schedule strict common-owner cloning requires enable_local_shared_compute=true and local_shared_compute_max_clones=0");
            result.failed = true;
            return result;
        }
        if (options_.postDpRefineMaxMovedOpPpm > 1000000 ||
            options_.postDpRefineMaxRegressionPpm > 1000000)
        {
            error("activity-schedule post-DP refine ppm options must be <= 1000000");
            result.failed = true;
            return result;
        }
        if (options_.kahnLevelPackMaxMovedOpPpm > 1000000 ||
            options_.kahnLevelPackMaxRegressionPpm > 1000000)
        {
            error("activity-schedule Kahn-level pack ppm options must be <= 1000000");
            result.failed = true;
            return result;
        }
        if (options_.localSharedComputeMaxClonedOpPpm > 1000000)
        {
            error("activity-schedule local shared compute cloned-op ppm must be <= 1000000");
            result.failed = true;
            return result;
        }
        if (options_.localSharedComputeCommonOwnerMaxClonedOpPpm > 1000000)
        {
            error("activity-schedule common-owner cloned-op ppm must be <= 1000000");
            result.failed = true;
            return result;
        }
        if (options_.finalTerminalPushforwardMaxMovedOpPpm > 1000000)
        {
            error("activity-schedule final terminal pushforward moved-op ppm must be <= 1000000");
            result.failed = true;
            return result;
        }
        if (options_.finalSharedInputPeerMaxMovedOpPpm > 1000000)
        {
            error("activity-schedule final shared-input peer moved-op ppm must be <= 1000000");
            result.failed = true;
            return result;
        }
        if (options_.dpSegmentPenaltyPpm > 1000000000)
        {
            error("activity-schedule dp_segment_penalty_ppm must be <= 1000000000");
            result.failed = true;
            return result;
        }
        if (options_.finalFaninPullbackMaxMovedOpPpm > 1000000)
        {
            error("activity-schedule final_fanin_pullback_max_moved_op_ppm must be <= 1000000");
            result.failed = true;
            return result;
        }
        if (options_.finalSiblingFusionMaxFusedOpPpm > 1000000)
        {
            error("activity-schedule final_sibling_fusion_max_fused_op_ppm must be <= 1000000");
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
        if (options_.initialComputeSupernodeTarget > maxOpsPerComputeSupernode)
        {
            error("activity-schedule initial_compute_supernode_target exceeds max_op_in_compute_supernode");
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
        // Canonicalize valueUsers order once upfront before reading/cloning if graph is unfrozen.
        if (!graph->frozen())
        {
            graph->freeze();
        }
        std::vector<wolvrix::lib::grh::OperationId> opsNeedingSymbol;
        opsNeedingSymbol.reserve(graph->operations().size());
        for (const auto opId : graph->operations())
        {
            const auto kind = graph->opKind(opId);
            if (isHierLikeOpKind(kind))
            {
                error(*graph,
                      graph->getOperation(opId),
                      "activity-schedule guard: target graph must not contain hierarchical ops kind=" +
                          std::string(wolvrix::lib::grh::toString(kind)));
                result.failed = true;
            }
            if (!graph->operationSymbol(opId).valid() && isPartitionableOpKind(kind))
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
                " topo_edges=" + std::to_string(opData.topoEdgeCount) +
                " elapsed_ms=" + std::to_string(buildOpDataMs));

        stage_trace::graph(*graph, opData, ValueCanonicalMap{}, "before-clone");
        std::vector<ActivityOpClass> opClasses = buildOpClasses(*graph, opData.maxOpIndex);
        ComputeNodeRewriteStats precloneStats;
        ValueCanonicalMap canonicalValues;
        bool sourceCloneGraphChanged = false;
        const auto sourceCloneStart = std::chrono::steady_clock::now();
        logInfo("activity-schedule progress: source_clone start");
        if (!cloneSourceUsesForCompute(*graph,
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
                    " topo_edges=" + std::to_string(opData.topoEdgeCount) +
                    " elapsed_ms=" + std::to_string(elapsedMs(refreezeStart)));
        }
        else if (!graph->frozen())
        {
            graph->freeze();
        }
        stage_trace::graph(*graph, opData, canonicalValues, "after-clone");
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

        if (options_.localSharedComputeCommonOwnerPolicy == "probe")
        {
            const auto commonOwnerProbeStart = std::chrono::steady_clock::now();
            logInfo("activity-schedule progress: local_shared_compute_common_owner_probe start");
            const LocalSharedComputeCommonOwnerProbeStats probe =
                probeLocalSharedComputeCommonOwners(*graph,
                                                    options_,
                                                    opData,
                                                    opClasses,
                                                    rewrite);
            logInfo(
                "activity-schedule local shared compute common-owner probe: scanned=" +
                std::to_string(probe.scanned) +
                " pre_user_guard_eligible=" + std::to_string(probe.preUserGuardEligible) +
                " rejected_kind=" + std::to_string(probe.rejectedKind) +
                " rejected_shape=" + std::to_string(probe.rejectedShape) +
                " rejected_width=" + std::to_string(probe.rejectedWidth) +
                " rejected_intent=" + std::to_string(probe.rejectedIntent) +
                " rejected_side_effect=" + std::to_string(probe.rejectedSideEffect) +
                " rejected_declared_or_port=" +
                std::to_string(probe.rejectedDeclaredOrPort) +
                " invalid_or_noncompute_user=" +
                std::to_string(probe.invalidOrNonComputeUser) +
                " distinct_user_ops_not_two=" +
                std::to_string(probe.distinctUserOpsNotTwo) +
                " consumer_nodes_0=" + std::to_string(probe.consumerNodeCountZero) +
                " consumer_nodes_1=" + std::to_string(probe.consumerNodeCountOne) +
                " consumer_nodes_2=" + std::to_string(probe.consumerNodeCountTwo) +
                " consumer_nodes_gt2=" +
                std::to_string(probe.consumerNodeCountMoreThanTwo) +
                " source_owner_invalid=" + std::to_string(probe.sourceOwnerInvalid) +
                " source_owner_is_consumer=" +
                std::to_string(probe.sourceOwnerIsConsumer) +
                " source_owner_third_common=" +
                std::to_string(probe.sourceOwnerThirdCommon) +
                " source_owner_third_noncommon=" +
                std::to_string(probe.sourceOwnerThirdNonCommon) +
                " third_common_singleton=" + std::to_string(probe.thirdCommonSingleton) +
                " third_common_multiop=" + std::to_string(probe.thirdCommonMultiOp) +
                " third_common_source_intent_or_indivisible=" +
                std::to_string(probe.thirdCommonSourceIntentOrIndivisible) +
                " third_common_left_intent_or_indivisible=" +
                std::to_string(probe.thirdCommonLeftIntentOrIndivisible) +
                " third_common_right_intent_or_indivisible=" +
                std::to_string(probe.thirdCommonRightIntentOrIndivisible) +
                " third_common_any_intent_or_indivisible=" +
                std::to_string(probe.thirdCommonAnyIntentOrIndivisible) +
                " result_boundary_both=" + std::to_string(probe.resultBoundaryBoth) +
                " result_boundary_left_only=" +
                std::to_string(probe.resultBoundaryLeftOnly) +
                " result_boundary_right_only=" +
                std::to_string(probe.resultBoundaryRightOnly) +
                " result_boundary_neither=" + std::to_string(probe.resultBoundaryNeither) +
                " operand_locality_both=" + std::to_string(probe.operandLocalityBoth) +
                " operand_locality_left_only=" +
                std::to_string(probe.operandLocalityLeftOnly) +
                " operand_locality_right_only=" +
                std::to_string(probe.operandLocalityRightOnly) +
                " operand_locality_neither=" +
                std::to_string(probe.operandLocalityNeither) +
                " capacity_both_pass=" + std::to_string(probe.capacityBothPass) +
                " capacity_left_fail=" + std::to_string(probe.capacityLeftFail) +
                " capacity_right_fail=" + std::to_string(probe.capacityRightFail) +
                " capacity_both_fail=" + std::to_string(probe.capacityBothFail) +
                " exact_eligible=" + std::to_string(probe.exactEligible) +
                " projected_removed_pairs=" +
                std::to_string(probe.projectedRemovedPairs));
            logInfo(
                "activity-schedule local shared compute common-owner probe detail: "
                "third_common_by_kind=" +
                formatTopCounts(probe.thirdCommonByKind, 32) +
                " third_common_by_result_width=" +
                formatTopCounts(probe.thirdCommonByResultWidth, 16) +
                " third_common_by_operand_bits=" +
                formatTopCounts(probe.thirdCommonByOperandBits, 16) +
                " third_common_by_left_headroom=" +
                formatTopCounts(probe.thirdCommonByLeftHeadroom, 16) +
                " third_common_by_right_headroom=" +
                formatTopCounts(probe.thirdCommonByRightHeadroom, 16) +
                " eligible_by_kind=" + formatTopCounts(probe.eligibleByKind, 32) +
                " eligible_by_result_width=" +
                formatTopCounts(probe.eligibleByResultWidth, 16) +
                " eligible_by_operand_bits=" +
                formatTopCounts(probe.eligibleByOperandBits, 16));
            logInfo(
                "activity-schedule progress: local_shared_compute_common_owner_probe done elapsed_ms=" +
                std::to_string(elapsedMs(commonOwnerProbeStart)));
        }

        if (options_.localSharedComputeCommonOwnerPolicy == "strict")
        {
            const auto commonOwnerCloneStart = std::chrono::steady_clock::now();
            logInfo("activity-schedule progress: local_shared_compute_common_owner_clone start");
            std::vector<LocalSharedComputeCommonOwnerCandidate> candidates;
            const LocalSharedComputeCommonOwnerProbeStats probe =
                probeLocalSharedComputeCommonOwners(*graph,
                                                    options_,
                                                    opData,
                                                    opClasses,
                                                    rewrite,
                                                    &candidates);
            LocalSharedComputeCommonOwnerCloneStats commonStats;
            std::vector<LocalSharedComputeCommonOwnerClonePlan> commonPlans;
            if (!applyLocalSharedComputeCommonOwnerClones(*graph,
                                                         options_,
                                                         opData,
                                                         opClasses,
                                                         rewrite,
                                                         std::move(candidates),
                                                         commonStats,
                                                         commonPlans,
                                                         buildError))
            {
                error(*graph, buildError);
                result.failed = true;
                return result;
            }
            if (!commonPlans.empty())
            {
                graphChanged = true;
                graph->freeze();
                ActivityOpData clonedOpData = buildActivityOpData(*graph, buildError);
                if (!buildError.empty())
                {
                    error(*graph, buildError);
                    result.failed = true;
                    return result;
                }
                std::vector<ActivityOpClass> clonedOpClasses =
                    buildOpClasses(*graph, clonedOpData.maxOpIndex);
                ComputeRewriteBuild clonedRewrite;
                if (!buildComputeNodeRewrite(*graph,
                                             options_,
                                             clonedOpData,
                                             clonedOpClasses,
                                             canonicalValues,
                                             clonedRewrite,
                                             buildError,
                                             &rewrite))
                {
                    error(*graph, buildError);
                    result.failed = true;
                    return result;
                }
                logInfo("activity-schedule local shared compute common-owner strict: fixed_commit_partition_seed_adopted=true commit_nodes=" +
                        std::to_string(clonedRewrite.commitNodes.size()));
                clonedRewrite.stats.sourceClonesInComputeNodes =
                    precloneStats.sourceClonesInComputeNodes;
                clonedRewrite.stats.localSharedComputeClonesInComputeNodes =
                    commonStats.applied;
                if (!validateLocalSharedComputeCommonOwnerCloneRewrite(*graph,
                                                                       options_,
                                                                       rewrite,
                                                                       clonedRewrite,
                                                                       commonPlans,
                                                                       commonStats,
                                                                       buildError))
                {
                    error(*graph, buildError);
                    result.failed = true;
                    return result;
                }
                opData = std::move(clonedOpData);
                opClasses = std::move(clonedOpClasses);
                rewrite = std::move(clonedRewrite);
            }
            logInfo(
                "activity-schedule local shared compute common-owner strict: raw_eligible=" +
                std::to_string(probe.exactEligible) +
                " selected=" + std::to_string(commonStats.selected) +
                " applied=" + std::to_string(commonStats.applied) +
                " clone_limit=" + std::to_string(commonStats.cloneLimit) +
                " rejected_budget=" + std::to_string(commonStats.rejectedBudget) +
                " rejected_capacity=" + std::to_string(commonStats.rejectedCapacity) +
                " rejected_role=" + std::to_string(commonStats.rejectedRole) +
                " rejected_dependency=" + std::to_string(commonStats.rejectedDependency) +
                " rejected_stale=" + std::to_string(commonStats.rejectedStale) +
                " projected_removed_pairs=" +
                std::to_string(commonStats.projectedRemovedPairs) +
                " actual_localized_pairs=" +
                std::to_string(commonStats.actualLocalizedPairs) +
                " graph_ops_before=" + std::to_string(commonStats.graphOpsBefore) +
                " graph_ops_after=" + std::to_string(graph->operations().size()) +
                " graph_ops_delta=" + std::to_string(commonStats.applied) +
                " graph_values_before=" + std::to_string(commonStats.graphValuesBefore) +
                " graph_values_after=" + std::to_string(graph->values().size()) +
                " graph_values_delta=" + std::to_string(commonStats.applied));
            logInfo(
                "activity-schedule progress: local_shared_compute_common_owner_clone done elapsed_ms=" +
                std::to_string(elapsedMs(commonOwnerCloneStart)));
        }

        LocalSharedComputeCloneStats localSharedCloneStats;
        std::vector<LocalSharedComputeCloneRecord> localSharedCloneRecords;
        const auto localSharedCloneStart = std::chrono::steady_clock::now();
        std::uint64_t localSharedCloneMs = 0;
        if (options_.enableLocalSharedCompute &&
            options_.localSharedComputeCommonOwnerPolicy != "strict")
        {
            logInfo("activity-schedule progress: local_shared_compute_clone start");
            if (!applyLocalSharedComputeClones(*graph,
                                               options_,
                                               opData,
                                               opClasses,
                                               rewrite,
                                               localSharedCloneStats,
                                               localSharedCloneRecords,
                                               buildError))
            {
                error(*graph, buildError);
                result.failed = true;
                return result;
            }
            if (!localSharedCloneRecords.empty())
            {
                graphChanged = true;
                graph->freeze();
                ActivityOpData clonedOpData = buildActivityOpData(*graph, buildError);
                if (!buildError.empty())
                {
                    error(*graph, buildError);
                    result.failed = true;
                    return result;
                }
                std::vector<ActivityOpClass> clonedOpClasses =
                    buildOpClasses(*graph, clonedOpData.maxOpIndex);
                ComputeRewriteBuild clonedRewrite;
                if (!buildComputeNodeRewrite(*graph,
                                             options_,
                                             clonedOpData,
                                             clonedOpClasses,
                                             canonicalValues,
                                             clonedRewrite,
                                             buildError))
                {
                    error(*graph, buildError);
                    result.failed = true;
                    return result;
                }
                clonedRewrite.stats.sourceClonesInComputeNodes =
                    precloneStats.sourceClonesInComputeNodes;
                clonedRewrite.stats.localSharedComputeClonesInComputeNodes =
                    localSharedCloneStats.applied;
                if (!validateLocalSharedComputeCloneRewrite(options_,
                                                            rewrite,
                                                            clonedRewrite,
                                                            localSharedCloneRecords,
                                                            buildError))
                {
                    error(*graph, buildError);
                    result.failed = true;
                    return result;
                }
                opData = std::move(clonedOpData);
                opClasses = std::move(clonedOpClasses);
                rewrite = std::move(clonedRewrite);
            }
            localSharedCloneMs = elapsedMs(localSharedCloneStart);
            logInfo("activity-schedule progress: local_shared_compute_clone done" +
                    std::string(" scanned=") + std::to_string(localSharedCloneStats.scanned) +
                    " eligible=" + std::to_string(localSharedCloneStats.eligible) +
                    " planned=" + std::to_string(localSharedCloneStats.planned) +
                    " applied=" + std::to_string(localSharedCloneStats.applied) +
                    " clone_limit=" + std::to_string(localSharedCloneStats.cloneLimit) +
                    " rejected_kind=" + std::to_string(localSharedCloneStats.rejectedKind) +
                    " rejected_shape=" + std::to_string(localSharedCloneStats.rejectedShape) +
                    " rejected_width=" + std::to_string(localSharedCloneStats.rejectedWidth) +
                    " rejected_fanout=" + std::to_string(localSharedCloneStats.rejectedFanout) +
                    " rejected_consumer_nodes=" +
                    std::to_string(localSharedCloneStats.rejectedConsumerNodes) +
                    " rejected_intent=" + std::to_string(localSharedCloneStats.rejectedIntent) +
                    " rejected_side_effect=" +
                    std::to_string(localSharedCloneStats.rejectedSideEffect) +
                    " rejected_declared_or_port=" +
                    std::to_string(localSharedCloneStats.rejectedDeclaredOrPort) +
                    " rejected_operand=" + std::to_string(localSharedCloneStats.rejectedOperand) +
                    " rejected_capacity=" +
                    std::to_string(localSharedCloneStats.rejectedCapacity) +
                    " rejected_budget=" + std::to_string(localSharedCloneStats.rejectedBudget) +
                    " elapsed_ms=" + std::to_string(localSharedCloneMs));
        }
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

        if (options_.finalTerminalPushforwardPolicy == "probe")
        {
            const auto probeStart = std::chrono::steady_clock::now();
            std::vector<FinalTerminalPushforwardCandidate> selectedCandidates;
            const FinalTerminalPushforwardProbeStats probe =
                evaluateFinalTerminalPushforward(
                    *graph, options_, rewrite, build, materializePerf, &selectedCandidates);
            const std::uint64_t probeMs = elapsedMs(probeStart);
            logInfo(
                "activity-schedule final terminal pushforward probe: policy=" +
                options_.finalTerminalPushforwardPolicy +
                " max_node_ops=" +
                std::to_string(options_.finalTerminalPushforwardMaxNodeOps) +
                " max_inputs=" +
                std::to_string(options_.finalTerminalPushforwardMaxInputs) +
                " max_outputs=" +
                std::to_string(options_.finalTerminalPushforwardMaxOutputs) +
                " max_value_width=" +
                std::to_string(options_.finalTerminalPushforwardMaxValueWidth) +
                " min_bae_gain=" +
                std::to_string(options_.finalTerminalPushforwardMinBaeGain) +
                " min_boundary_value_gain=" +
                std::to_string(
                    options_.finalTerminalPushforwardMinBoundaryValueGain) +
                " max_moves=" +
                std::to_string(options_.finalTerminalPushforwardMaxMoves) +
                " max_moved_op_ppm=" +
                std::to_string(options_.finalTerminalPushforwardMaxMovedOpPpm) +
                " profile_path=" +
                (options_.finalTerminalPushforwardProfilePath.empty()
                     ? std::string("<none>")
                     : options_.finalTerminalPushforwardProfilePath) +
                " profile_enabled=" +
                std::string(probe.profileEnabled ? "true" : "false") +
                " profile_valid=" +
                std::string(probe.profileValid ? "true" : "false") +
                " profile_compute_rows=" +
                std::to_string(probe.profileComputeRows) +
                " profile_ignored_commit_rows=" +
                std::to_string(probe.profileIgnoredCommitRows) +
                " profile_min_source_fire=" +
                std::to_string(
                    options_.finalTerminalPushforwardProfileMinSourceFire) +
                " profile_error=" + probe.profileError +
                " scanned=" + std::to_string(probe.scanned) +
                " pure=" + std::to_string(probe.pure) +
                " exact_eligible=" + std::to_string(probe.exactEligible) +
                " selected=" + std::to_string(probe.selected) +
                " eligible_bae_gain=" +
                std::to_string(probe.eligibleBaeGain) +
                " selected_bae_gain=" +
                std::to_string(probe.selectedBaeGain) +
                " eligible_boundary_value_gain=" +
                std::to_string(probe.eligibleBoundaryValueGain) +
                " selected_boundary_value_gain=" +
                std::to_string(probe.selectedBoundaryValueGain) +
                " eligible_byte_gain=" +
                std::to_string(probe.eligibleByteGain) +
                " selected_byte_gain=" +
                std::to_string(probe.selectedByteGain) +
                " moved_ops=" + std::to_string(probe.movedOps) +
                " moved_op_limit=" + std::to_string(probe.movedOpLimit) +
                " skipped_oversize=" +
                std::string(probe.skippedOversize ? "true" : "false") +
                " elapsed_ms=" + std::to_string(probeMs));
            logInfo(
                "activity-schedule final terminal pushforward probe rejects: "
                "rejected_owner=" +
                std::to_string(probe.rejectedOwner) +
                " rejected_node_size=" +
                std::to_string(probe.rejectedNodeSize) +
                " rejected_restricted=" +
                std::to_string(probe.rejectedRestricted) +
                " rejected_kind=" + std::to_string(probe.rejectedKind) +
                " rejected_side_effect=" +
                std::to_string(probe.rejectedSideEffect) +
                " rejected_clone_forbidden=" +
                std::to_string(probe.rejectedCloneForbidden) +
                " rejected_shape=" + std::to_string(probe.rejectedShape) +
                " rejected_width=" + std::to_string(probe.rejectedWidth) +
                " rejected_port_or_declared=" +
                std::to_string(probe.rejectedPortOrDeclared) +
                " rejected_no_inputs=" +
                std::to_string(probe.rejectedNoInputs) +
                " rejected_too_many_inputs=" +
                std::to_string(probe.rejectedTooManyInputs) +
                " rejected_input_owner=" +
                std::to_string(probe.rejectedInputOwner) +
                " rejected_no_outputs=" +
                std::to_string(probe.rejectedNoOutputs) +
                " rejected_too_many_outputs=" +
                std::to_string(probe.rejectedTooManyOutputs) +
                " rejected_invalid_consumer=" +
                std::to_string(probe.rejectedInvalidConsumer) +
                " rejected_third_target=" +
                std::to_string(probe.rejectedThirdTarget) +
                " rejected_hidden_consumer=" +
                std::to_string(probe.rejectedHiddenConsumer) +
                " rejected_source_empty=" +
                std::to_string(probe.rejectedSourceEmpty) +
                " rejected_capacity=" +
                std::to_string(probe.rejectedCapacity) +
                " rejected_fanout_mismatch=" +
                std::to_string(probe.rejectedFanoutMismatch) +
                " rejected_bae_gain=" +
                std::to_string(probe.rejectedBaeGain) +
                " rejected_boundary_value_gain=" +
                std::to_string(probe.rejectedBoundaryValueGain) +
                " rejected_byte_gain=" +
                std::to_string(probe.rejectedByteGain) +
                " rejected_strict_non_zero_add=" +
                std::to_string(probe.rejectedStrictNonZeroAdd) +
                " rejected_profile_invalid=" +
                std::to_string(probe.rejectedProfileInvalid) +
                " rejected_profile_min_source_fire=" +
                std::to_string(probe.rejectedProfileMinSourceFire) +
                " rejected_profile_target_fire_gt_source=" +
                std::to_string(probe.rejectedProfileTargetFireGtSource) +
                " rejected_selection_move_limit=" +
                std::to_string(probe.rejectedSelectionMoveLimit) +
                " rejected_selection_budget=" +
                std::to_string(probe.rejectedSelectionBudget) +
                " rejected_selection_touched_supernode=" +
                std::to_string(probe.rejectedSelectionTouchedSupernode));
            logInfo(
                "activity-schedule final terminal pushforward probe distribution: "
                "eligible_by_bae_gain=" +
                formatTopCounts(probe.eligibleByBaeGain, 32) +
                " eligible_by_boundary_value_gain=" +
                formatTopCounts(probe.eligibleByBoundaryValueGain, 32) +
                " eligible_by_node_ops=" +
                formatTopCounts(probe.eligibleByNodeOps, 32) +
                " eligible_by_output_kind=" +
                formatTopCounts(probe.eligibleByOutputKind, 32) +
                " eligible_by_pair_multiplicity=" +
                formatTopCounts(probe.eligibleByPairMultiplicity, 32) +
                " selected_by_bae_gain=" +
                formatTopCounts(probe.selectedByBaeGain, 32) +
                " selected_by_boundary_value_gain=" +
                formatTopCounts(probe.selectedByBoundaryValueGain, 32) +
                " selected_by_node_ops=" +
                formatTopCounts(probe.selectedByNodeOps, 32) +
                " selected_by_output_kind=" +
                formatTopCounts(probe.selectedByOutputKind, 32) +
                " selected_by_pair_multiplicity=" +
                formatTopCounts(probe.selectedByPairMultiplicity, 32));
            for (std::size_t rank = 0; rank < selectedCandidates.size(); ++rank)
            {
                const auto &candidate = selectedCandidates[rank];
                logInfo(
                    "activity-schedule final terminal pushforward probe candidate: rank=" +
                    std::to_string(rank) +
                    " compute_node=" + std::to_string(candidate.computeNode) +
                    " source=" + std::to_string(candidate.source) +
                    " target=" + std::to_string(candidate.target) +
                    " source_fire=" + std::to_string(candidate.sourceFire) +
                    " target_fire=" + std::to_string(candidate.targetFire) +
                    " source_ops=" + std::to_string(candidate.sourceOps) +
                    " target_ops=" + std::to_string(candidate.targetOps) +
                    " node_ops=" + std::to_string(candidate.opCount) +
                    " inputs=" + std::to_string(candidate.inputs.size()) +
                    " outputs=" + std::to_string(candidate.outputs.size()) +
                    " max_value_width=" +
                    std::to_string(candidate.maxValueWidth) +
                    " output_kind=" +
                    std::string(wolvrix::lib::grh::toString(candidate.outputKind)) +
                    " pair_multiplicity=" +
                    std::to_string(candidate.pairMultiplicity) +
                    " removed_bae=" + std::to_string(candidate.removedBae) +
                    " added_bae=" + std::to_string(candidate.addedBae) +
                    " bae_gain=" + std::to_string(candidate.baeGain) +
                    " removed_boundary_values=" +
                    std::to_string(candidate.removedBoundaryValues) +
                    " added_boundary_values=" +
                    std::to_string(candidate.addedBoundaryValues) +
                    " boundary_value_gain=" +
                    std::to_string(candidate.boundaryValueGain) +
                    " removed_bytes=" +
                    std::to_string(candidate.removedBytes) +
                    " added_bytes=" + std::to_string(candidate.addedBytes) +
                    " byte_gain=" + std::to_string(candidate.byteGain) +
                    " topo_distance=" +
                    std::to_string(candidate.topoDistance) +
                    " storage_distance=" +
                    std::to_string(candidate.storageDistance) +
                    " input_values=" +
                    formatTerminalPushforwardValueIds(candidate.inputs) +
                    " output_values=" +
                    formatTerminalPushforwardValueIds(candidate.outputs));
            }
        }
        else if (options_.finalTerminalPushforwardPolicy == "strict")
        {
            if (materializePerf.splitOversizeComputeNodes != 0)
            {
                error(*graph,
                      "activity-schedule strict final terminal pushforward does not support split compute nodes: split_nodes=" +
                          std::to_string(materializePerf.splitOversizeComputeNodes) +
                          " split_supernodes=" +
                          std::to_string(
                              materializePerf.splitOversizeComputeNodeSupernodes));
                result.failed = true;
                return result;
            }
            const auto strictStart = std::chrono::steady_clock::now();
            const ActivityScheduleBuild baselineBuild = build;
            std::vector<FinalTerminalPushforwardCandidate> selectedCandidates;
            const FinalTerminalPushforwardProbeStats evaluation =
                evaluateFinalTerminalPushforward(*graph,
                                                 options_,
                                                 rewrite,
                                                 baselineBuild,
                                                 materializePerf,
                                                 &selectedCandidates);
            if (evaluation.skippedOversize ||
                evaluation.selected != selectedCandidates.size())
            {
                error(*graph,
                      "activity-schedule strict final terminal pushforward evaluator gate failed: selected=" +
                          std::to_string(evaluation.selected) +
                          " plans=" +
                          std::to_string(selectedCandidates.size()) +
                          " skipped_oversize=" +
                          std::string(evaluation.skippedOversize ? "true" :
                                                                    "false"));
                result.failed = true;
                return result;
            }
            FinalTerminalPushforwardStrictStats strictStats;
            std::string strictError;
            if (!applyFinalTerminalPushforwardStrict(
                    *graph,
                    options_,
                    opData,
                    rewrite,
                    baselineBuild,
                    selectedCandidates,
                    evaluation.selectedBaeGain,
                    evaluation.selectedBoundaryValueGain,
                    evaluation.selectedByteGain,
                    build,
                    strictStats,
                    strictError))
            {
                logInfo(
                    "activity-schedule final terminal pushforward strict failed: " +
                    strictError);
                error(*graph, strictError);
                result.failed = true;
                return result;
            }
            if (strictStats.applied != evaluation.selected)
            {
                error(*graph,
                      "activity-schedule strict final terminal pushforward applied count mismatch: selected=" +
                          std::to_string(evaluation.selected) +
                          " applied=" + std::to_string(strictStats.applied));
                result.failed = true;
                return result;
            }
            const std::uint64_t strictMs = elapsedMs(strictStart);
            logInfo(
                "activity-schedule final terminal pushforward strict: policy=" +
                options_.finalTerminalPushforwardPolicy +
                " max_node_ops=" +
                std::to_string(options_.finalTerminalPushforwardMaxNodeOps) +
                " max_inputs=" +
                std::to_string(options_.finalTerminalPushforwardMaxInputs) +
                " max_outputs=" +
                std::to_string(options_.finalTerminalPushforwardMaxOutputs) +
                " max_value_width=" +
                std::to_string(options_.finalTerminalPushforwardMaxValueWidth) +
                " min_bae_gain=" +
                std::to_string(options_.finalTerminalPushforwardMinBaeGain) +
                " min_boundary_value_gain=" +
                std::to_string(
                    options_.finalTerminalPushforwardMinBoundaryValueGain) +
                " max_moves=" +
                std::to_string(options_.finalTerminalPushforwardMaxMoves) +
                " max_moved_op_ppm=" +
                std::to_string(options_.finalTerminalPushforwardMaxMovedOpPpm) +
                " profile_path=" +
                (options_.finalTerminalPushforwardProfilePath.empty()
                     ? std::string("<none>")
                     : options_.finalTerminalPushforwardProfilePath) +
                " profile_enabled=" +
                std::string(evaluation.profileEnabled ? "true" : "false") +
                " profile_valid=" +
                std::string(evaluation.profileValid ? "true" : "false") +
                " profile_compute_rows=" +
                std::to_string(evaluation.profileComputeRows) +
                " profile_ignored_commit_rows=" +
                std::to_string(evaluation.profileIgnoredCommitRows) +
                " profile_min_source_fire=" +
                std::to_string(
                    options_.finalTerminalPushforwardProfileMinSourceFire) +
                " profile_error=" + evaluation.profileError +
                " scanned=" + std::to_string(evaluation.scanned) +
                " pure=" + std::to_string(evaluation.pure) +
                " exact_eligible=" + std::to_string(evaluation.exactEligible) +
                " selected=" + std::to_string(evaluation.selected) +
                " applied=" + std::to_string(strictStats.applied) +
                " moved_ops=" + std::to_string(evaluation.movedOps) +
                " moved_op_limit=" + std::to_string(evaluation.movedOpLimit) +
                " eligible_bae_gain=" +
                std::to_string(evaluation.eligibleBaeGain) +
                " projected_bae_gain=" +
                std::to_string(evaluation.selectedBaeGain) +
                " actual_bae_gain=" +
                std::to_string(strictStats.actualBaeGain) +
                " actual_boundary_activation_edge_gain=" +
                std::to_string(
                    strictStats.actualBoundaryActivationEdgeGain) +
                " eligible_boundary_value_gain=" +
                std::to_string(evaluation.eligibleBoundaryValueGain) +
                " projected_boundary_value_gain=" +
                std::to_string(evaluation.selectedBoundaryValueGain) +
                " actual_boundary_value_gain=" +
                std::to_string(strictStats.actualBoundaryValueGain) +
                " eligible_boundary_logical_byte_gain=" +
                std::to_string(evaluation.eligibleByteGain) +
                " projected_boundary_logical_byte_gain=" +
                std::to_string(evaluation.selectedByteGain) +
                " actual_boundary_logical_byte_gain=" +
                std::to_string(strictStats.actualBoundaryLogicalByteGain) +
                " compute_bae_before=" +
                std::to_string(strictStats.computeBaeBefore) +
                " compute_bae_after=" +
                std::to_string(strictStats.computeBaeAfter) +
                " boundary_activation_edges_before=" +
                std::to_string(strictStats.boundaryActivationEdgesBefore) +
                " boundary_activation_edges_after=" +
                std::to_string(strictStats.boundaryActivationEdgesAfter) +
                " boundary_values_before=" +
                std::to_string(strictStats.boundaryValuesBefore) +
                " boundary_values_after=" +
                std::to_string(strictStats.boundaryValuesAfter) +
                " boundary_logical_bytes_before=" +
                std::to_string(strictStats.boundaryLogicalBytesBefore) +
                " boundary_logical_bytes_after=" +
                std::to_string(strictStats.boundaryLogicalBytesAfter) +
                " compute_commit_before=" +
                std::to_string(strictStats.computeCommitBefore) +
                " compute_commit_after=" +
                std::to_string(strictStats.computeCommitAfter) +
                " dag_edges_before=" +
                std::to_string(strictStats.dagEdgesBefore) +
                " dag_edges_after=" +
                std::to_string(strictStats.dagEdgesAfter) +
                " elapsed_ms=" + std::to_string(strictMs));
            logInfo(
                "activity-schedule final terminal pushforward strict validators: "
                "supernodes=" +
                std::string(strictStats.supernodesValid ? "true" : "false") +
                " kinds=" +
                std::string(strictStats.kindsValid ? "true" : "false") +
                " scheduled_ops=" +
                std::string(strictStats.scheduledOpsValid ? "true" : "false") +
                " capacity=" +
                std::string(strictStats.capacityValid ? "true" : "false") +
                " commit=" +
                std::string(strictStats.commitValid ? "true" : "false") +
                " compute_partition=" +
                std::string(strictStats.computePartitionValid ? "true" : "false") +
                " stable_splice=" +
                std::string(strictStats.stableSpliceValid ? "true" : "false") +
                " dag=" + std::string(strictStats.dagValid ? "true" : "false") +
                " topo=" +
                std::string(strictStats.topoValid ? "true" : "false") +
                " state_read=" +
                std::string(strictStats.stateReadValid ? "true" : "false") +
                " compute_commit=" +
                std::string(strictStats.computeCommitValid ? "true" : "false") +
                " value_fanout=" +
                std::string(strictStats.valueFanoutValid ? "true" : "false") +
                " value_source=" +
                std::string(strictStats.valueSourceValid ? "true" : "false") +
                " bae_gain=" +
                std::string(strictStats.baeGainValid ? "true" : "false") +
                " boundary_activation_edge_gain=" +
                std::string(strictStats.boundaryActivationEdgeGainValid ? "true" :
                                                                             "false") +
                " boundary_value_gain=" +
                std::string(strictStats.boundaryValueGainValid ? "true" :
                                                                     "false") +
                " boundary_logical_byte_gain=" +
                std::string(strictStats.boundaryLogicalByteGainValid ? "true" :
                                                                           "false"));
            logInfo(
                "activity-schedule final terminal pushforward strict selection: "
                "rejected_move_limit=" +
                std::to_string(evaluation.rejectedSelectionMoveLimit) +
                " rejected_budget=" +
                std::to_string(evaluation.rejectedSelectionBudget) +
                " rejected_touched_supernode=" +
                std::to_string(
                    evaluation.rejectedSelectionTouchedSupernode) +
                " rejected_strict_non_zero_add=" +
                std::to_string(evaluation.rejectedStrictNonZeroAdd) +
                " rejected_profile_invalid=" +
                std::to_string(evaluation.rejectedProfileInvalid) +
                " rejected_profile_min_source_fire=" +
                std::to_string(evaluation.rejectedProfileMinSourceFire) +
                " rejected_profile_target_fire_gt_source=" +
                std::to_string(
                    evaluation.rejectedProfileTargetFireGtSource) +
                " selected_by_bae_gain=" +
                formatTopCounts(evaluation.selectedByBaeGain, 32) +
                " selected_by_boundary_value_gain=" +
                formatTopCounts(evaluation.selectedByBoundaryValueGain, 32) +
                " selected_by_node_ops=" +
                formatTopCounts(evaluation.selectedByNodeOps, 32) +
                " selected_by_output_kind=" +
                formatTopCounts(evaluation.selectedByOutputKind, 32) +
                " selected_by_pair_multiplicity=" +
                formatTopCounts(evaluation.selectedByPairMultiplicity, 32));
        }

        if (options_.finalSharedInputPeerPolicy == "probe")
        {
            const auto probeStart = std::chrono::steady_clock::now();
            std::vector<FinalSharedInputPeerCandidate> selectedCandidates;
            const FinalSharedInputPeerProbeStats probe =
                evaluateFinalSharedInputPeer(*graph,
                                             options_,
                                             rewrite,
                                             build,
                                             materializePerf,
                                             &selectedCandidates);
            const std::uint64_t probeMs = elapsedMs(probeStart);
            logInfo(
                "activity-schedule final shared-input peer probe: policy=" +
                options_.finalSharedInputPeerPolicy +
                " max_node_ops=" +
                std::to_string(options_.finalSharedInputPeerMaxNodeOps) +
                " max_inputs=" +
                std::to_string(options_.finalSharedInputPeerMaxInputs) +
                " max_outputs=" +
                std::to_string(options_.finalSharedInputPeerMaxOutputs) +
                " max_value_width=" +
                std::to_string(options_.finalSharedInputPeerMaxValueWidth) +
                " max_peers=" +
                std::to_string(options_.finalSharedInputPeerMaxPeers) +
                " max_candidates=" +
                std::to_string(options_.finalSharedInputPeerMaxCandidates) +
                " max_moves=" +
                std::to_string(options_.finalSharedInputPeerMaxMoves) +
                " max_moved_op_ppm=" +
                std::to_string(options_.finalSharedInputPeerMaxMovedOpPpm) +
                " profile_path=" +
                (options_.finalSharedInputPeerProfilePath.empty()
                     ? std::string("<none>")
                     : options_.finalSharedInputPeerProfilePath) +
                " profile_enabled=" +
                std::string(probe.profileEnabled ? "true" : "false") +
                " profile_valid=" +
                std::string(probe.profileValid ? "true" : "false") +
                " profile_compute_rows=" +
                std::to_string(probe.profileComputeRows) +
                " profile_ignored_commit_rows=" +
                std::to_string(probe.profileIgnoredCommitRows) +
                " profile_min_source_fire=" +
                std::to_string(options_.finalSharedInputPeerProfileMinSourceFire) +
                " profile_error=" + probe.profileError +
                " scanned=" + std::to_string(probe.scanned) +
                " pure=" + std::to_string(probe.pure) +
                " exact_eligible=" + std::to_string(probe.exactEligible) +
                " selected=" + std::to_string(probe.selected) +
                " eligible_bae_gain=" +
                std::to_string(probe.eligibleBaeGain) +
                " selected_bae_gain=" +
                std::to_string(probe.selectedBaeGain) +
                " eligible_boundary_value_gain=" +
                std::to_string(probe.eligibleBoundaryValueGain) +
                " selected_boundary_value_gain=" +
                std::to_string(probe.selectedBoundaryValueGain) +
                " eligible_byte_gain=" +
                std::to_string(probe.eligibleByteGain) +
                " selected_byte_gain=" +
                std::to_string(probe.selectedByteGain) +
                " eligible_active_byte_gain_upper_bound=" +
                std::to_string(probe.eligibleActiveByteGainUpperBound) +
                " selected_active_byte_gain_upper_bound=" +
                std::to_string(probe.selectedActiveByteGainUpperBound) +
                " eligible_active_chunk_gain_upper_bound=" +
                std::to_string(probe.eligibleActiveChunkGainUpperBound) +
                " selected_active_chunk_gain_upper_bound=" +
                std::to_string(probe.selectedActiveChunkGainUpperBound) +
                " eligible_work_proxy=" +
                std::to_string(probe.eligibleWorkProxy) +
                " selected_work_proxy=" +
                std::to_string(probe.selectedWorkProxy) +
                " moved_ops=" + std::to_string(probe.movedOps) +
                " moved_op_limit=" + std::to_string(probe.movedOpLimit) +
                " truncated=" + std::string(probe.truncated ? "true" : "false") +
                " skipped_oversize=" +
                std::string(probe.skippedOversize ? "true" : "false") +
                " elapsed_ms=" + std::to_string(probeMs));
            logInfo(
                "activity-schedule final shared-input peer probe rejects: "
                "rejected_owner=" + std::to_string(probe.rejectedOwner) +
                " rejected_split_or_node_size=" +
                std::to_string(probe.rejectedSplitOrNodeSize) +
                " rejected_source_empty=" +
                std::to_string(probe.rejectedSourceEmpty) +
                " rejected_restricted=" +
                std::to_string(probe.rejectedRestricted) +
                " rejected_kind=" + std::to_string(probe.rejectedKind) +
                " rejected_side_effect=" +
                std::to_string(probe.rejectedSideEffect) +
                " rejected_clone_forbidden=" +
                std::to_string(probe.rejectedCloneForbidden) +
                " rejected_width=" + std::to_string(probe.rejectedWidth) +
                " rejected_declared_or_port=" +
                std::to_string(probe.rejectedDeclaredOrPort) +
                " rejected_no_inputs=" + std::to_string(probe.rejectedNoInputs) +
                " rejected_input_no_def=" +
                std::to_string(probe.rejectedInputNoDef) +
                " rejected_input_too_many=" +
                std::to_string(probe.rejectedInputTooMany) +
                " rejected_no_common_peer=" +
                std::to_string(probe.rejectedNoCommonPeer) +
                " rejected_peer_invalid=" +
                std::to_string(probe.rejectedPeerInvalid) +
                " rejected_capacity=" + std::to_string(probe.rejectedCapacity) +
                " rejected_peer_scan_limit=" +
                std::to_string(probe.rejectedPeerScanLimit) +
                " rejected_output_consumer=" +
                std::to_string(probe.rejectedOutputConsumer) +
                " rejected_terminal=" + std::to_string(probe.rejectedTerminal) +
                " rejected_output_too_many=" +
                std::to_string(probe.rejectedOutputTooMany) +
                " rejected_no_removable_input=" +
                std::to_string(probe.rejectedNoRemovableInput) +
                " rejected_input_owner_source=" +
                std::to_string(probe.rejectedInputOwnerSource) +
                " rejected_fanout_mismatch=" +
                std::to_string(probe.rejectedFanoutMismatch) +
                " rejected_dag_support=" +
                std::to_string(probe.rejectedDagSupport) +
                " rejected_profile_invalid=" +
                std::to_string(probe.rejectedProfileInvalid) +
                " rejected_profile_min_source_fire=" +
                std::to_string(probe.rejectedProfileMinSourceFire) +
                " rejected_profile_peer_fire_gt_source=" +
                std::to_string(probe.rejectedProfilePeerFireGtSource) +
                " rejected_selection_move_limit=" +
                std::to_string(probe.rejectedSelectionMoveLimit) +
                " rejected_selection_budget=" +
                std::to_string(probe.rejectedSelectionBudget) +
                " rejected_selection_touched_supernode=" +
                std::to_string(probe.rejectedSelectionTouchedSupernode) +
                " rejected_selection_candidate_limit=" +
                std::to_string(probe.rejectedSelectionCandidateLimit) +
                " candidate_scan_limit=" +
                std::to_string(probe.candidateScanLimit));
            logInfo(
                "activity-schedule final shared-input peer probe distribution: "
                "eligible_by_node_ops=" +
                formatTopCounts(probe.eligibleByNodeOps, 32) +
                " eligible_by_inputs=" +
                formatTopCounts(probe.eligibleByInputs, 32) +
                " eligible_by_outputs=" +
                formatTopCounts(probe.eligibleByOutputs, 32) +
                " eligible_by_shared_inputs=" +
                formatTopCounts(probe.eligibleBySharedInputs, 32) +
                " selected_by_node_ops=" +
                formatTopCounts(probe.selectedByNodeOps, 32) +
                " selected_by_inputs=" +
                formatTopCounts(probe.selectedByInputs, 32) +
                " selected_by_outputs=" +
                formatTopCounts(probe.selectedByOutputs, 32) +
                " selected_by_shared_inputs=" +
                formatTopCounts(probe.selectedBySharedInputs, 32));
            for (std::size_t rank = 0; rank < selectedCandidates.size(); ++rank)
            {
                const auto &candidate = selectedCandidates[rank];
                logInfo(
                    "activity-schedule final shared-input peer probe candidate: "
                    "rank=" + std::to_string(rank) +
                    " compute_node=" + std::to_string(candidate.computeNode) +
                    " source=" + std::to_string(candidate.source) +
                    " peer=" + std::to_string(candidate.peer) +
                    " source_fire=" + std::to_string(candidate.sourceFire) +
                    " peer_fire=" + std::to_string(candidate.peerFire) +
                    " source_ops=" + std::to_string(candidate.sourceOps) +
                    " peer_ops=" + std::to_string(candidate.peerOps) +
                    " node_ops=" + std::to_string(candidate.opCount) +
                    " inputs=" + std::to_string(candidate.inputCount) +
                    " outputs=" + std::to_string(candidate.outputCount) +
                    " shared_inputs=" +
                    std::to_string(candidate.sharedInputCount) +
                    " removed_bae=" + std::to_string(candidate.removedBae) +
                    " added_bae=" + std::to_string(candidate.addedBae) +
                    " bae_gain=" + std::to_string(candidate.baeGain) +
                    " removed_boundary_values=" +
                    std::to_string(candidate.removedBoundaryValues) +
                    " added_boundary_values=" +
                    std::to_string(candidate.addedBoundaryValues) +
                    " boundary_value_gain=" +
                    std::to_string(candidate.boundaryValueGain) +
                    " removed_bytes=" + std::to_string(candidate.removedBytes) +
                    " added_bytes=" + std::to_string(candidate.addedBytes) +
                    " byte_gain=" + std::to_string(candidate.byteGain) +
                    " dag_delta=" + std::to_string(candidate.dagDelta) +
                    " active_byte_gain_upper_bound=" +
                    std::to_string(candidate.activeByteGainUpperBound) +
                    " active_chunk_gain_upper_bound=" +
                    std::to_string(candidate.activeChunkGainUpperBound) +
                    " work_proxy=" + std::to_string(candidate.workProxy) +
                    " same_emitter_batch=unknown" +
                    " topo_distance=" + std::to_string(candidate.topoDistance) +
                    " storage_distance=" +
                    std::to_string(candidate.storageDistance) +
                    " input_values=" +
                    formatTerminalPushforwardValueIds(candidate.inputs) +
                    " output_values=" +
                    formatTerminalPushforwardValueIds(candidate.outputs));
            }
        }

        if (options_.finalFaninPullbackPolicy == "probe")
        {
            const auto probeStart = std::chrono::steady_clock::now();
            const FinalFaninPullbackProbeStats probe =
                evaluateFinalFaninPullback(*graph, options_, rewrite, build, materializePerf);
            const std::uint64_t probeMs = elapsedMs(probeStart);
            logInfo("activity-schedule final-fanin pullback probe: policy=" +
                    options_.finalFaninPullbackPolicy +
                    " max_node_ops=" +
                    std::to_string(options_.finalFaninPullbackMaxNodeOps) +
                    " max_value_width=" +
                    std::to_string(options_.finalFaninPullbackMaxValueWidth) +
                    " min_gain=" + std::to_string(options_.finalFaninPullbackMinGain) +
                    " max_moves=" + std::to_string(options_.finalFaninPullbackMaxMoves) +
                    " max_moved_op_ppm=" +
                    std::to_string(options_.finalFaninPullbackMaxMovedOpPpm) +
                    " scanned=" + std::to_string(probe.scanned) +
                    " pure=" + std::to_string(probe.pure) +
                    " common_source=" + std::to_string(probe.commonSource) +
                    " exact_eligible=" + std::to_string(probe.exactEligible) +
                    " selected=" + std::to_string(probe.selected) +
                    " eligible_projected_bae_gain=" +
                    std::to_string(probe.eligibleProjectedBaeGain) +
                    " projected_bae_gain=" + std::to_string(probe.projectedBaeGain) +
                    " moved_ops=" + std::to_string(probe.movedOps) +
                    " moved_op_limit=" + std::to_string(probe.movedOpLimit) +
                    " skipped_oversize=" +
                    std::string(probe.skippedOversize ? "true" : "false") +
                    " skipped_final_topo=" +
                    std::string(probe.skippedFinalTopo ? "true" : "false") +
                    " elapsed_ms=" + std::to_string(probeMs));
            logInfo("activity-schedule final-fanin pullback probe rejects: rejected_owner=" +
                    std::to_string(probe.rejectedOwner) +
                    " rejected_node_size=" + std::to_string(probe.rejectedNodeSize) +
                    " rejected_restricted=" + std::to_string(probe.rejectedRestricted) +
                    " rejected_kind=" + std::to_string(probe.rejectedKind) +
                    " rejected_side_effect=" + std::to_string(probe.rejectedSideEffect) +
                    " rejected_clone_forbidden=" + std::to_string(probe.rejectedCloneForbidden) +
                    " rejected_shape=" + std::to_string(probe.rejectedShape) +
                    " rejected_width=" + std::to_string(probe.rejectedWidth) +
                    " rejected_port_or_declared=" + std::to_string(probe.rejectedPortOrDeclared) +
                    " rejected_liveout_count=" + std::to_string(probe.rejectedLiveoutCount) +
                    " rejected_cone=" + std::to_string(probe.rejectedCone) +
                    " rejected_no_def=" + std::to_string(probe.rejectedNoDef) +
                    " rejected_target_predecessor=" +
                    std::to_string(probe.rejectedTargetPredecessor) +
                    " rejected_third_source=" + std::to_string(probe.rejectedThirdSource) +
                    " rejected_source_kind=" + std::to_string(probe.rejectedSourceKind) +
                    " rejected_external_consumer=" +
                    std::to_string(probe.rejectedExternalConsumer) +
                    " rejected_target_empty=" + std::to_string(probe.rejectedTargetEmpty) +
                    " rejected_capacity=" + std::to_string(probe.rejectedCapacity) +
                    " rejected_no_removable_input=" +
                    std::to_string(probe.rejectedNoRemovableInput) +
                    " rejected_min_gain=" + std::to_string(probe.rejectedMinGain) +
                    " rejected_selection_move_limit=" +
                    std::to_string(probe.rejectedSelectionMoveLimit) +
                    " rejected_selection_budget=" +
                    std::to_string(probe.rejectedSelectionBudget) +
                    " rejected_selection_capacity=" +
                    std::to_string(probe.rejectedSelectionCapacity) +
                    " rejected_selection_target_empty=" +
                    std::to_string(probe.rejectedSelectionTargetEmpty) +
                    " rejected_selection_node_overlap=" +
                    std::to_string(probe.rejectedSelectionNodeOverlap) +
                    " rejected_selection_value_overlap=" +
                    std::to_string(probe.rejectedSelectionValueOverlap));
            logInfo("activity-schedule final-fanin pullback probe distribution: eligible_by_gain=" +
                    formatTopCounts(probe.eligibleByGain, 32) +
                    " eligible_by_node_ops=" + formatTopCounts(probe.eligibleByNodeOps, 32) +
                    " eligible_by_max_width=" + formatTopCounts(probe.eligibleByMaxWidth, 32) +
                    " selected_by_gain=" + formatTopCounts(probe.selectedByGain, 32) +
                    " selected_by_node_ops=" + formatTopCounts(probe.selectedByNodeOps, 32) +
                    " selected_by_max_width=" + formatTopCounts(probe.selectedByMaxWidth, 32));
        }
        else if (options_.finalFaninPullbackPolicy == "strict")
        {
            if (materializePerf.splitOversizeComputeNodes != 0)
            {
                error(*graph,
                      "activity-schedule strict final-fanin pullback does not support split compute nodes: split_nodes=" +
                          std::to_string(materializePerf.splitOversizeComputeNodes) +
                          " split_supernodes=" +
                          std::to_string(materializePerf.splitOversizeComputeNodeSupernodes));
                result.failed = true;
                return result;
            }
            const auto strictStart = std::chrono::steady_clock::now();
            const ActivityScheduleBuild baselineBuild = build;
            std::vector<FinalFaninPullbackCandidate> selectedCandidates;
            const FinalFaninPullbackProbeStats evaluation =
                evaluateFinalFaninPullback(*graph,
                                           options_,
                                           rewrite,
                                           baselineBuild,
                                           materializePerf,
                                           &selectedCandidates);
            if (evaluation.skippedOversize || evaluation.skippedFinalTopo ||
                evaluation.selected != selectedCandidates.size())
            {
                error(*graph,
                      "activity-schedule strict final-fanin pullback evaluator gate failed: selected=" +
                          std::to_string(evaluation.selected) +
                          " plans=" + std::to_string(selectedCandidates.size()) +
                          " skipped_oversize=" +
                          std::string(evaluation.skippedOversize ? "true" : "false") +
                          " skipped_final_topo=" +
                          std::string(evaluation.skippedFinalTopo ? "true" : "false"));
                result.failed = true;
                return result;
            }
            FinalFaninPullbackStrictStats strictStats;
            std::string strictError;
            if (!applyFinalFaninPullbackStrict(*graph,
                                               options_,
                                               opData,
                                               rewrite,
                                               baselineBuild,
                                               selectedCandidates,
                                               evaluation.projectedBaeGain,
                                               build,
                                               strictStats,
                                               strictError))
            {
                error(*graph, strictError);
                result.failed = true;
                return result;
            }
            const std::uint64_t strictMs = elapsedMs(strictStart);
            logInfo("activity-schedule final-fanin pullback strict: policy=" +
                    options_.finalFaninPullbackPolicy +
                    " max_node_ops=" +
                    std::to_string(options_.finalFaninPullbackMaxNodeOps) +
                    " max_value_width=" +
                    std::to_string(options_.finalFaninPullbackMaxValueWidth) +
                    " min_gain=" + std::to_string(options_.finalFaninPullbackMinGain) +
                    " max_moves=" + std::to_string(options_.finalFaninPullbackMaxMoves) +
                    " max_moved_op_ppm=" +
                    std::to_string(options_.finalFaninPullbackMaxMovedOpPpm) +
                    " scanned=" + std::to_string(evaluation.scanned) +
                    " pure=" + std::to_string(evaluation.pure) +
                    " common_source=" + std::to_string(evaluation.commonSource) +
                    " exact_eligible=" + std::to_string(evaluation.exactEligible) +
                    " selected=" + std::to_string(evaluation.selected) +
                    " applied=" + std::to_string(strictStats.applied) +
                    " moved_ops=" + std::to_string(evaluation.movedOps) +
                    " moved_op_limit=" + std::to_string(evaluation.movedOpLimit) +
                    " eligible_projected_bae_gain=" +
                    std::to_string(evaluation.eligibleProjectedBaeGain) +
                    " projected_bae_gain=" +
                    std::to_string(evaluation.projectedBaeGain) +
                    " actual_bae_gain=" + std::to_string(strictStats.actualBaeGain) +
                    " compute_bae_before=" +
                    std::to_string(strictStats.computeBaeBefore) +
                    " compute_bae_after=" +
                    std::to_string(strictStats.computeBaeAfter) +
                    " compute_commit_before=" +
                    std::to_string(strictStats.computeCommitBefore) +
                    " compute_commit_after=" +
                    std::to_string(strictStats.computeCommitAfter) +
                    " dag_edges_before=" + std::to_string(strictStats.dagEdgesBefore) +
                    " dag_edges_after=" + std::to_string(strictStats.dagEdgesAfter) +
                    " elapsed_ms=" + std::to_string(strictMs));
            logInfo("activity-schedule final-fanin pullback strict validators: supernodes=" +
                    std::string(strictStats.supernodesValid ? "true" : "false") +
                    " kinds=" + std::string(strictStats.kindsValid ? "true" : "false") +
                    " scheduled_ops=" +
                    std::string(strictStats.scheduledOpsValid ? "true" : "false") +
                    " capacity=" + std::string(strictStats.capacityValid ? "true" : "false") +
                    " commit=" + std::string(strictStats.commitValid ? "true" : "false") +
                    " compute_partition=" +
                    std::string(strictStats.computePartitionValid ? "true" : "false") +
                    " dag=" + std::string(strictStats.dagValid ? "true" : "false") +
                    " topo=" + std::string(strictStats.topoValid ? "true" : "false") +
                    " state_read=" +
                    std::string(strictStats.stateReadValid ? "true" : "false") +
                    " compute_commit=" +
                    std::string(strictStats.computeCommitValid ? "true" : "false") +
                    " bae_gain=" + std::string(strictStats.baeGainValid ? "true" : "false"));
            logInfo("activity-schedule final-fanin pullback strict selection: rejected_move_limit=" +
                    std::to_string(evaluation.rejectedSelectionMoveLimit) +
                    " rejected_budget=" +
                    std::to_string(evaluation.rejectedSelectionBudget) +
                    " rejected_capacity=" +
                    std::to_string(evaluation.rejectedSelectionCapacity) +
                    " rejected_target_empty=" +
                    std::to_string(evaluation.rejectedSelectionTargetEmpty) +
                    " rejected_node_overlap=" +
                    std::to_string(evaluation.rejectedSelectionNodeOverlap) +
                    " rejected_value_overlap=" +
                    std::to_string(evaluation.rejectedSelectionValueOverlap) +
                    " eligible_by_gain=" + formatTopCounts(evaluation.eligibleByGain, 32) +
                    " selected_by_gain=" + formatTopCounts(evaluation.selectedByGain, 32) +
                    " selected_by_node_ops=" +
                    formatTopCounts(evaluation.selectedByNodeOps, 32) +
                    " selected_by_max_width=" +
                    formatTopCounts(evaluation.selectedByMaxWidth, 32));
        }

        if (options_.finalSiblingFusionPolicy == "probe")
        {
            const auto probeStart = std::chrono::steady_clock::now();
            std::vector<FinalSiblingFusionCandidate> selectedCandidates;
            const FinalSiblingFusionProbeStats probe =
                evaluateFinalSiblingFusion(
                    *graph, options_, build, materializePerf, &selectedCandidates);
            const std::uint64_t probeMs = elapsedMs(probeStart);
            logInfo("activity-schedule final sibling fusion probe: policy=" +
                    options_.finalSiblingFusionPolicy +
                    " min_gain=" + std::to_string(options_.finalSiblingFusionMinGain) +
                    " max_pairs=" + std::to_string(options_.finalSiblingFusionMaxPairs) +
                    " max_fused_op_ppm=" +
                    std::to_string(options_.finalSiblingFusionMaxFusedOpPpm) +
                    " compute_supernodes=" + std::to_string(probe.computeSupernodes) +
                    " signature_groups=" + std::to_string(probe.signatureGroups) +
                    " signature_group_nodes=" +
                    std::to_string(probe.signatureGroupNodes) +
                    " max_signature_group_nodes=" +
                    std::to_string(probe.maxSignatureGroupNodes) +
                    " empty_incoming_nodes=" +
                    std::to_string(probe.emptyIncomingNodes) +
                    " input_activation_nodes=" +
                    std::to_string(probe.inputActivationNodes) +
                    " state_activation_nodes=" +
                    std::to_string(probe.stateActivationNodes) +
                    " event_activation_nodes=" +
                    std::to_string(probe.eventActivationNodes) +
                    " unclassified_activation_nodes=" +
                    std::to_string(probe.unclassifiedActivationNodes) +
                    " singleton_signature_nodes=" +
                    std::to_string(probe.singletonSignatureNodes) +
                    " raw_exact_pairs=" + std::to_string(probe.rawExactPairs) +
                    " cap_eligible_pairs=" + std::to_string(probe.capEligiblePairs) +
                    " exact_eligible=" + std::to_string(probe.exactEligible) +
                    " selected=" + std::to_string(probe.selected) +
                    " eligible_projected_bae_gain=" +
                    std::to_string(probe.eligibleProjectedBaeGain) +
                    " projected_bae_gain=" +
                    std::to_string(probe.projectedBaeGain) +
                    " fused_ops=" + std::to_string(probe.fusedOps) +
                    " fused_op_limit=" + std::to_string(probe.fusedOpLimit) +
                    " adjacent_pairs_scanned=" +
                    std::to_string(probe.adjacentPairsScanned) +
                    " adjacent_cap_eligible=" +
                    std::to_string(probe.adjacentCapEligible) +
                    " skipped_oversize=" +
                    std::string(probe.skippedOversize ? "true" : "false") +
                    " skipped_final_topo=" +
                    std::string(probe.skippedFinalTopo ? "true" : "false") +
                    " elapsed_ms=" + std::to_string(probeMs));
            logInfo("activity-schedule final sibling fusion probe rejects: rejected_capacity_pairs=" +
                    std::to_string(probe.rejectedCapacityPairs) +
                    " rejected_min_gain_pairs=" +
                    std::to_string(probe.rejectedMinGainPairs) +
                    " rejected_overlap_pairs=" +
                    std::to_string(probe.rejectedOverlapPairs) +
                    " stale_pair_refreshes=" +
                    std::to_string(probe.stalePairRefreshes) +
                    " rejected_selection_pair_limit=" +
                    std::to_string(probe.rejectedSelectionPairLimit) +
                    " rejected_selection_budget=" +
                    std::to_string(probe.rejectedSelectionBudget) +
                    " rejected_adjacent_topo=" +
                    std::to_string(probe.rejectedAdjacentTopo) +
                    " rejected_adjacent_level=" +
                    std::to_string(probe.rejectedAdjacentLevel) +
                    " rejected_adjacent_value_signature=" +
                    std::to_string(probe.rejectedAdjacentValueSignature) +
                    " rejected_adjacent_input_signature=" +
                    std::to_string(probe.rejectedAdjacentInputSignature) +
                    " rejected_adjacent_state_signature=" +
                    std::to_string(probe.rejectedAdjacentStateSignature) +
                    " rejected_adjacent_state_activation=" +
                    std::to_string(probe.rejectedAdjacentStateActivation) +
                    " rejected_adjacent_event_activation=" +
                    std::to_string(probe.rejectedAdjacentEventActivation) +
                    " rejected_adjacent_unclassified_activation=" +
                    std::to_string(probe.rejectedAdjacentUnclassifiedActivation) +
                    " rejected_adjacent_capacity=" +
                    std::to_string(probe.rejectedAdjacentCapacity) +
                    " rejected_adjacent_min_gain=" +
                    std::to_string(probe.rejectedAdjacentMinGain));
            logInfo("activity-schedule final sibling fusion probe distribution: eligible_by_gain=" +
                    formatTopCounts(probe.eligibleByGain, 32) +
                    " eligible_by_fused_ops=" +
                    formatTopCounts(probe.eligibleByFusedOps, 32) +
                    " eligible_by_storage_distance=" +
                    formatTopCounts(probe.eligibleByStorageDistance, 32) +
                    " eligible_by_topo_distance=" +
                    formatTopCounts(probe.eligibleByTopoDistance, 32) +
                    " selected_by_gain=" +
                    formatTopCounts(probe.selectedByGain, 32) +
                    " selected_by_fused_ops=" +
                    formatTopCounts(probe.selectedByFusedOps, 32) +
                    " selected_by_storage_distance=" +
                    formatTopCounts(probe.selectedByStorageDistance, 32) +
                    " selected_by_topo_distance=" +
                    formatTopCounts(probe.selectedByTopoDistance, 32));
            for (std::size_t rank = 0; rank < selectedCandidates.size(); ++rank)
            {
                const auto &candidate = selectedCandidates[rank];
                logInfo("activity-schedule final sibling fusion probe pair: rank=" +
                        std::to_string(rank) +
                        " lhs=" + std::to_string(candidate.lhs) +
                        " rhs=" + std::to_string(candidate.rhs) +
                        " lhs_active_id=" +
                        std::to_string(candidate.lhsActiveId) +
                        " rhs_active_id=" +
                        std::to_string(candidate.rhsActiveId) +
                        " gain=" + std::to_string(candidate.gain) +
                        " fused_ops=" + std::to_string(candidate.fusedOps) +
                        " topo_distance=" + std::to_string(candidate.topoDistance) +
                        " storage_distance=" +
                        std::to_string(candidate.storageDistance));
            }
        }

        if (options_.eventRegions)
        {
            EventRegionStats regionStats;
            if (!buildEventRegions(*graph, rewrite, build, regionStats, buildError))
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
            if (!buildSharedEventRegions(*graph, rewrite, build, shared, buildError, options_.eventRegionsSharedCycleRefinement, options_.eventRegionsSharedConnected))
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
        std::string commitLocalityOrderError;
        if (!buildCommitLocalityGroupOrder(*graph,
                                           build,
                                           rewrite.commitLocalityGroupByOp,
                                           options_.finalTopoPolicy,
                                           commitLocalityGroupOrder,
                                           commitLocalityOrderError))
        {
            error(*graph, commitLocalityOrderError);
            result.failed = true;
            return result;
        }

        stage_trace::groups(build.supernodeToOps, "final-supernodes");
        stage_trace::groups(build.computeNodesBySupernode, "final-compute-members");
        stage_trace::groups(build.valueFanout, "final-value-fanout");
        stage_trace::order(build.topoOrder, "final-supernode-topo");
        const std::string keyPrefix = options_.path + ".activity_schedule.";
        const auto exportStart = std::chrono::steady_clock::now();
        logInfo("activity-schedule progress: export_session start");
        const ActivityScheduleSummaryStats summaryStats =
            buildActivityScheduleSummaryStats(build, rewrite, opData, *graph);
        const std::size_t totalSupernodeCount = build.supernodeToOps.size();
        const std::size_t stateReadSetCount = build.stateReadSupernodes.size();
        const std::size_t computeSupernodes =
            std::count(build.supernodeKinds.begin(),
                       build.supernodeKinds.end(),
                       ActivityScheduleSupernodeKind::Compute);
        const std::size_t commitSupernodes =
            std::count(build.supernodeKinds.begin(),
                       build.supernodeKinds.end(),
                       ActivityScheduleSupernodeKind::Commit);
        setSessionValue(keyPrefix + "supernode_to_ops",
                        std::move(build.supernodeToOps),
                        "activity-schedule.supernode-to-ops");
        setSessionValue(keyPrefix + "op_to_supernode",
                        std::move(build.opToSupernode),
                        "activity-schedule.op-to-supernode");
        setSessionValue(keyPrefix + "commit_locality_group_by_op",
                        std::move(rewrite.commitLocalityGroupByOp),
                        "activity-schedule.commit-locality-group-by-op");
        setSessionValue(keyPrefix + "commit_locality_group_order",
                        std::move(commitLocalityGroupOrder),
                        "activity-schedule.commit-locality-group-order");
        setSessionValue(keyPrefix + "dag", std::move(build.dag), "activity-schedule.dag");
        setSessionValue(keyPrefix + "supernode_kind",
                        std::move(build.supernodeKinds),
                        "activity-schedule.supernode-kind");
        setSessionValue(keyPrefix + "compute_nodes_by_supernode",
                        std::move(build.computeNodesBySupernode),
                        "activity-schedule.compute-nodes-by-supernode");
        setSessionValue(keyPrefix + "value_fanout", std::move(build.valueFanout), "activity-schedule.value-fanout");
        setSessionValue(keyPrefix + "topo_order", std::move(build.topoOrder), "activity-schedule.topo-order");
        setSessionValue(keyPrefix + "state_read_supernodes",
                        std::move(build.stateReadSupernodes),
                        "activity-schedule.state-read-supernodes");
        setSessionValue(keyPrefix + "summary_stats",
                        encodeActivityScheduleSummaryStatsJson(summaryStats),
                        "stats");
        const std::uint64_t exportMs = elapsedMs(exportStart);
        logInfo("activity-schedule progress: export_session done elapsed_ms=" +
                std::to_string(exportMs));

        logInfo("activity-schedule timing(ms): build_op_data=" + std::to_string(buildOpDataMs) +
                " compute_node_build=" + std::to_string(computeNodeMs) +
                " local_shared_compute_clone=" +
                std::to_string(localSharedCloneMs) +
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
        logInfo("activity-schedule DP segment penalty: ppm=" +
                std::to_string(options_.dpSegmentPenaltyPpm));
        logInfo("activity-schedule final topo policy: " + options_.finalTopoPolicy);
        if (options_.kahnLevelPackPolicy != "off")
        {
            logInfo("activity-schedule Kahn-level pack detail: policy=" +
                    options_.kahnLevelPackPolicy +
                    " elapsed_ms=" + std::to_string(materializePerf.kahnLevelPackMs) +
                    " levels=" + std::to_string(materializePerf.kahnLevelPackLevels) +
                    " locked_clusters=" +
                    std::to_string(materializePerf.kahnLevelPackLockedClusters) +
                    " shared_values=" +
                    std::to_string(materializePerf.kahnLevelPackSharedValues) +
                    " affinity_pairs=" +
                    std::to_string(materializePerf.kahnLevelPackAffinityPairs) +
                    " candidates=" + std::to_string(materializePerf.kahnLevelPackCandidates) +
                    " swaps=" + std::to_string(materializePerf.kahnLevelPackSwaps) +
                    " moved_clusters=" +
                    std::to_string(materializePerf.kahnLevelPackMovedClusters) +
                    " moved_ops=" + std::to_string(materializePerf.kahnLevelPackMovedOps) +
                    " rejected_budget=" +
                    std::to_string(materializePerf.kahnLevelPackRejectedBudget) +
                    " rejected_locked=" +
                    std::to_string(materializePerf.kahnLevelPackRejectedLocked) +
                    " rejected_topo=" +
                    std::to_string(materializePerf.kahnLevelPackRejectedTopo) +
                    " rejected_segment_count=" +
                    std::to_string(materializePerf.kahnLevelPackRejectedSegmentCount) +
                    " rejected_segment_shape=" +
                    std::to_string(materializePerf.kahnLevelPackRejectedSegmentShape) +
                    " rejected_policy=" +
                    std::to_string(materializePerf.kahnLevelPackRejectedPolicy) +
                    " baseline_segments=" +
                    std::to_string(materializePerf.kahnLevelPackBaselineSegments) +
                    " candidate_segments=" +
                    std::to_string(materializePerf.kahnLevelPackCandidateSegments) +
                    " compute_bae_before=" +
                    std::to_string(materializePerf.kahnLevelPackBeforeComputeBae) +
                    " compute_bae_candidate=" +
                    std::to_string(materializePerf.kahnLevelPackCandidateComputeBae) +
                    " compute_bae_after=" +
                    std::to_string(materializePerf.kahnLevelPackAfterComputeBae) +
                    " dag_edges_before=" +
                    std::to_string(materializePerf.kahnLevelPackBeforeDagEdges) +
                    " dag_edges_candidate=" +
                    std::to_string(materializePerf.kahnLevelPackCandidateDagEdges) +
                    " dag_edges_after=" +
                    std::to_string(materializePerf.kahnLevelPackAfterDagEdges) +
                    " candidate_built=" +
                    std::string(materializePerf.kahnLevelPackCandidateBuilt ? "true" : "false") +
                    " final_topo_valid=" +
                    std::string(materializePerf.kahnLevelPackFinalTopoValid ? "true" : "false") +
                    " skipped_oversize=" +
                    std::string(materializePerf.kahnLevelPackSkippedOversize ? "true" : "false") +
                    " skipped_split_sensitive=" +
                    std::string(materializePerf.kahnLevelPackSkippedSplitSensitive ? "true" : "false") +
                    " adopted=" +
                    std::string(materializePerf.kahnLevelPackAdopted ? "true" : "false"));
        }
        if (options_.postDpRefinePolicy != "off")
        {
            logInfo("activity-schedule post-DP refine detail: policy=" +
                    options_.postDpRefinePolicy +
                    " elapsed_ms=" + std::to_string(materializePerf.postDpRefineMs) +
                    " rounds=" + std::to_string(materializePerf.postDpRefineRounds) +
                    " candidates=" + std::to_string(materializePerf.postDpRefineCandidates) +
                    " moves=" + std::to_string(materializePerf.postDpRefineMoves) +
                    " swaps=" + std::to_string(materializePerf.postDpRefineSwaps) +
                    " moved_ops=" + std::to_string(materializePerf.postDpRefineMovedOps) +
                    " locked_clusters=" +
                    std::to_string(materializePerf.postDpRefineLockedClusters) +
                    " rejected_capacity=" +
                    std::to_string(materializePerf.postDpRefineRejectedCapacity) +
                    " rejected_topo=" +
                    std::to_string(materializePerf.postDpRefineRejectedTopo) +
                    " rejected_policy=" +
                    std::to_string(materializePerf.postDpRefineRejectedPolicy) +
                    " compute_bae_before=" +
                    std::to_string(materializePerf.postDpRefineBeforeComputeBae) +
                    " compute_bae_after=" +
                    std::to_string(materializePerf.postDpRefineAfterComputeBae) +
                    " dag_edges_before=" +
                    std::to_string(materializePerf.postDpRefineBeforeDagEdges) +
                    " dag_edges_after=" +
                    std::to_string(materializePerf.postDpRefineAfterDagEdges));
        }
        if (options_.postDpRefinePolicy == "swap-probe")
        {
            const auto &probe = materializePerf.postDpSwapProbe;
            std::ostringstream opDistribution;
            bool firstBucket = true;
            for (const auto &[ops, count] : probe.eligibleByClusterOps)
            {
                if (!firstBucket)
                {
                    opDistribution << ',';
                }
                firstBucket = false;
                opDistribution << ops << ':' << count;
            }
            logInfo(
                "activity-schedule post-DP swap probe: capacity_blocked_seeds=" +
                std::to_string(probe.capacityBlockedSeeds) +
                " enumerated_rhs=" + std::to_string(probe.enumeratedRhs) +
                " rejected_locked=" + std::to_string(probe.rejectedLocked) +
                " rejected_equal_load=" +
                std::to_string(probe.rejectedEqualLoad) +
                " swap_rejected_topo=" + std::to_string(probe.rejectedTopo) +
                " rejected_dag_support=" +
                std::to_string(probe.rejectedDagSupport) +
                " rejected_dag_edge_count=" +
                std::to_string(probe.rejectedDagEdgeCount) +
                " rejected_dag_support_key=" +
                std::to_string(probe.rejectedDagSupportKey) +
                " rejected_nonpositive_bae=" +
                std::to_string(probe.rejectedNonpositiveBae) +
                " rejected_scan_limit=" +
                std::to_string(probe.rejectedScanLimit) +
                " raw_eligible_swaps=" + std::to_string(probe.rawEligible) +
                " eligible_bae_gain=" + std::to_string(probe.eligibleBaeGain) +
                " eligible_cluster_ops=" + opDistribution.str() +
                " selected_swaps=" + std::to_string(probe.selected) +
                " selected_moved_clusters=" +
                std::to_string(probe.selectedMovedClusters) +
                " selected_moved_ops=" + std::to_string(probe.selectedMovedOps) +
                " rejected_conflict=" + std::to_string(probe.rejectedConflict) +
                " rejected_budget=" + std::to_string(probe.rejectedBudget) +
                " projected_bae_gain=" +
                std::to_string(probe.projectedBaeGain) +
                " actual_bae_gain=" + std::to_string(probe.actualBaeGain) +
                " swap_compute_bae_before=" +
                std::to_string(materializePerf.postDpRefineBeforeComputeBae) +
                " swap_compute_bae_candidate=" +
                std::to_string(probe.computeBaeCandidate) +
                " compute_boundary_values_before=" +
                std::to_string(probe.boundaryValuesBefore) +
                " compute_boundary_values_candidate=" +
                std::to_string(probe.boundaryValuesCandidate) +
                " swap_dag_edges_before=" +
                std::to_string(materializePerf.postDpRefineBeforeDagEdges) +
                " swap_dag_edges_candidate=" +
                std::to_string(probe.dagEdgesCandidate) +
                " segment_count_valid=" +
                std::string(probe.segmentCountValid ? "true" : "false") +
                " segment_ops_valid=" +
                std::string(probe.segmentOpsValid ? "true" : "false") +
                " segment_shape_valid=" +
                std::string(probe.segmentShapeValid ? "true" : "false") +
                " dag_support_valid=" +
                std::string(probe.dagSupportValid ? "true" : "false") +
                " topo_valid=" +
                std::string(probe.topoValid ? "true" : "false") +
                " projected_actual_valid=" +
                std::string(probe.projectedActualValid ? "true" : "false") +
                " valid=" + std::string(probe.valid ? "true" : "false"));
        }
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
                " topo_edges=" + std::to_string(opData.topoEdgeCount) +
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
                << " supernodes=" << totalSupernodeCount
                << " compute_supernodes=" << computeSupernodes
                << " commit_supernodes=" << commitSupernodes
                << " compute_nodes=" << rewrite.stats.computeNodes
                << " source_clones=" << rewrite.stats.sourceClonesInComputeNodes
                << " local_shared_compute_clones=" << rewrite.stats.localSharedComputeClonesInComputeNodes
                << " eligible_ops=" << opData.topoOps.size()
                << " state_read_sets=" << stateReadSetCount
                << " final_topo_policy=" << options_.finalTopoPolicy
                << " graph_changed=" << (graphChanged ? "true" : "false");
        logInfo(summary.str());

        result.changed = graphChanged;
        result.failed = false;
        return result;
    }

} // namespace wolvrix::lib::transform
