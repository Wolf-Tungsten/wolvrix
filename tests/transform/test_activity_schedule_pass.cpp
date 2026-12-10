#include "core/wolvrix.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/ops.hpp"
#include "core/transform.hpp"
#include "transform/activity_schedule.hpp"
#include "transform/pass_factory.hpp"

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace wolvrix::lib::transform;
using namespace wolvrix::lib::core;

namespace
{

    int fail(const std::string &message)
    {
        std::cerr << "[activity-schedule-tests] " << message << '\n';
        return 1;
    }

    template <typename T>
    const T *getSessionValue(const SessionStore &session, std::string_view key)
    {
        auto it = session.find(std::string(key));
        if (it == session.end())
        {
            return nullptr;
        }
        auto *typed = dynamic_cast<const SessionSlotValue<T> *>(it->second.get());
        return typed == nullptr ? nullptr : &typed->value;
    }

    wolvrix::lib::core::ValueId makeValue(wolvrix::lib::core::Graph &graph,
                                         const std::string &name,
                                         int32_t width,
                                         bool isSigned = false)
    {
        return graph.createValue(graph.internSymbol(name), width, isSigned);
    }

    wolvrix::lib::core::ValueId makeConstant(wolvrix::lib::core::Graph &graph,
                                            const std::string &opName,
                                            const std::string &valueName,
                                            int32_t width,
                                            std::string literal)
    {
        const auto value = makeValue(graph, valueName, width);
        const auto op = graph.createOperation(::wolvrix::lib::dialect::grh::op::constant,
                                              graph.internSymbol(opName));
        graph.addResult(op, value);
        graph.setAttr(op, "constValue", std::move(literal));
        return value;
    }

    bool isCommitPhaseOp(const wolvrix::lib::core::Operation &op)
    {
        using wolvrix::lib::core::OperationKind;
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

    struct ScheduleView
    {
        const ActivityScheduleSupernodeToOps *supernodeToOps = nullptr;
        const ActivityScheduleOpToSupernode *opToSupernode = nullptr;
        const ActivityScheduleDag *dag = nullptr;
        const ActivityScheduleValueFanout *valueFanout = nullptr;
        const ActivityScheduleTopoOrder *topoOrder = nullptr;
        const ActivityScheduleStateReadSupernodes *stateReadSupernodes = nullptr;
        const ActivityScheduleSupernodeKinds *supernodeKinds = nullptr;
        const ActivityScheduleComputeNodesBySupernode *computeNodesBySupernode = nullptr;
        const std::string *summaryStats = nullptr;
    };

    ScheduleView loadSchedule(const SessionStore &session, const std::string &graphName)
    {
        const std::string prefix = graphName + ".activity_schedule.";
        return ScheduleView{
            getSessionValue<ActivityScheduleSupernodeToOps>(session, prefix + "supernode_to_ops"),
            getSessionValue<ActivityScheduleOpToSupernode>(session, prefix + "op_to_supernode"),
            getSessionValue<ActivityScheduleDag>(session, prefix + "dag"),
            getSessionValue<ActivityScheduleValueFanout>(session, prefix + "value_fanout"),
            getSessionValue<ActivityScheduleTopoOrder>(session, prefix + "topo_order"),
            getSessionValue<ActivityScheduleStateReadSupernodes>(session, prefix + "state_read_supernodes"),
            getSessionValue<ActivityScheduleSupernodeKinds>(session, prefix + "supernode_kind"),
            getSessionValue<ActivityScheduleComputeNodesBySupernode>(session, prefix + "compute_nodes_by_supernode"),
            getSessionValue<std::string>(session, prefix + "summary_stats"),
        };
    }

    bool hasFanoutTo(const ActivityScheduleValueFanout &fanout,
                     wolvrix::lib::core::ValueId value,
                     uint32_t supernode)
    {
        if (value.index == 0 || value.index > fanout.size())
        {
            return false;
        }
        const auto &succs = fanout[value.index - 1];
        return std::find(succs.begin(), succs.end(), supernode) != succs.end();
    }

    bool supernodeContains(const ActivityScheduleSupernodeToOps &supernodeToOps,
                           uint32_t supernode,
                           wolvrix::lib::core::OperationId opId)
    {
        if (supernode == kInvalidActivitySupernodeId || supernode >= supernodeToOps.size())
        {
            return false;
        }
        const auto &ops = supernodeToOps[supernode];
        return std::find(ops.begin(), ops.end(), opId) != ops.end();
    }

    bool stateReadHasSupernode(const ActivityScheduleStateReadSupernodes &stateReadSupernodes,
                               const std::string &stateSymbol,
                               uint32_t supernode)
    {
        const auto it = stateReadSupernodes.find(stateSymbol);
        if (it == stateReadSupernodes.end())
        {
            return false;
        }
        const auto &supernodes = it->second;
        return std::find(supernodes.begin(), supernodes.end(), supernode) != supernodes.end();
    }

    std::size_t parseStatField(const std::string &stats, const std::string &name)
    {
        const std::string needle = name + "=";
        const std::size_t pos = stats.find(needle);
        if (pos == std::string::npos)
        {
            return 0;
        }
        std::size_t end = pos + needle.size();
        while (end < stats.size() && stats[end] >= '0' && stats[end] <= '9')
        {
            ++end;
        }
        return static_cast<std::size_t>(std::stoull(stats.substr(pos + needle.size(), end - pos - needle.size())));
    }

    double parseJsonDoubleField(const std::string &json, const std::string &name)
    {
        const std::string needle = "\"" + name + "\":";
        const std::size_t pos = json.find(needle);
        if (pos == std::string::npos)
        {
            return -1.0;
        }
        std::size_t end = pos + needle.size();
        while (end < json.size() &&
               (json[end] == '-' || json[end] == '+' || json[end] == '.' ||
                json[end] == 'e' || json[end] == 'E' ||
                (json[end] >= '0' && json[end] <= '9')))
        {
            ++end;
        }
        return std::stod(json.substr(pos + needle.size(), end - pos - needle.size()));
    }

    int validateCommonScheduleShape(const wolvrix::lib::core::Graph &graph,
                                    const ScheduleView &schedule)
    {
        if (schedule.supernodeToOps == nullptr || schedule.opToSupernode == nullptr ||
            schedule.dag == nullptr || schedule.valueFanout == nullptr ||
            schedule.topoOrder == nullptr || schedule.stateReadSupernodes == nullptr ||
            schedule.supernodeKinds == nullptr || schedule.computeNodesBySupernode == nullptr ||
            schedule.summaryStats == nullptr)
        {
            return fail("Expected all activity-schedule session outputs to exist");
        }
        if (schedule.supernodeToOps->size() != schedule.supernodeKinds->size() ||
            schedule.supernodeToOps->size() != schedule.topoOrder->size())
        {
            return fail("Expected supernode outputs to have matching sizes");
        }
        for (uint32_t supernodeId = 0; supernodeId < schedule.supernodeToOps->size(); ++supernodeId)
        {
            const bool commitKind =
                (*schedule.supernodeKinds)[supernodeId] == ActivityScheduleSupernodeKind::Commit;
            for (const auto opId : (*schedule.supernodeToOps)[supernodeId])
            {
                const bool commitOp = isCommitPhaseOp(graph.getOperation(opId));
                if (commitKind != commitOp)
                {
                    return fail("Expected explicit supernode_kind to match contained ops");
                }
            }
        }
        return 0;
    }

    int validateLevelOpTopoOrder(const ScheduleView &schedule)
    {
        const auto &supernodeToOps = *schedule.supernodeToOps;
        const auto &dag = *schedule.dag;
        const auto &topoOrder = *schedule.topoOrder;
        std::vector<std::size_t> minOpIndex(supernodeToOps.size(),
                                            std::numeric_limits<std::size_t>::max());
        for (std::size_t supernodeId = 0; supernodeId < supernodeToOps.size(); ++supernodeId)
        {
            for (const auto opId : supernodeToOps[supernodeId])
            {
                minOpIndex[supernodeId] =
                    std::min(minOpIndex[supernodeId], static_cast<std::size_t>(opId.index));
            }
        }

        std::vector<uint32_t> indegree(dag.size(), 0);
        for (const auto &succs : dag)
        {
            for (const uint32_t succ : succs)
            {
                if (succ >= indegree.size())
                {
                    return fail("Expected final topo DAG successors to be in range");
                }
                ++indegree[succ];
            }
        }
        std::vector<uint32_t> frontier;
        for (uint32_t node = 0; node < indegree.size(); ++node)
        {
            if (indegree[node] == 0)
            {
                frontier.push_back(node);
            }
        }

        std::size_t topoOffset = 0;
        while (!frontier.empty())
        {
            std::sort(frontier.begin(),
                      frontier.end(),
                      [&](uint32_t lhs, uint32_t rhs)
                      {
                          if (minOpIndex[lhs] != minOpIndex[rhs])
                          {
                              return minOpIndex[lhs] < minOpIndex[rhs];
                          }
                          return lhs < rhs;
                      });
            if (topoOffset + frontier.size() > topoOrder.size() ||
                !std::equal(frontier.begin(), frontier.end(), topoOrder.begin() + topoOffset))
            {
                return fail("Expected level-op final topo to sort each Kahn layer by minimum op index");
            }

            std::vector<uint32_t> nextFrontier;
            for (const uint32_t node : frontier)
            {
                for (const uint32_t succ : dag[node])
                {
                    if (--indegree[succ] == 0)
                    {
                        nextFrontier.push_back(succ);
                    }
                }
            }
            topoOffset += frontier.size();
            frontier = std::move(nextFrontier);
        }
        if (topoOffset != topoOrder.size())
        {
            return fail("Expected level-op final topo to contain every supernode");
        }
        return 0;
    }

    int validateReadyOpTopoOrder(const ScheduleView &schedule)
    {
        const auto &supernodeToOps = *schedule.supernodeToOps;
        const auto &dag = *schedule.dag;
        const auto &topoOrder = *schedule.topoOrder;
        std::vector<std::size_t> minOpIndex(supernodeToOps.size(),
                                            std::numeric_limits<std::size_t>::max());
        for (std::size_t supernodeId = 0; supernodeId < supernodeToOps.size(); ++supernodeId)
        {
            for (const auto opId : supernodeToOps[supernodeId])
            {
                minOpIndex[supernodeId] =
                    std::min(minOpIndex[supernodeId], static_cast<std::size_t>(opId.index));
            }
        }
        auto lessByKey = [&](uint32_t lhs, uint32_t rhs)
        {
            if (minOpIndex[lhs] != minOpIndex[rhs])
            {
                return minOpIndex[lhs] < minOpIndex[rhs];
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
                    return fail("Expected ready-op DAG successors to be in range");
                }
                ++indegree[succ];
            }
        }
        std::vector<uint32_t> readyStack;
        for (uint32_t node = 0; node < indegree.size(); ++node)
        {
            if (indegree[node] == 0)
            {
                readyStack.push_back(node);
            }
        }
        std::sort(readyStack.begin(), readyStack.end(), lessByKey);

        std::size_t topoOffset = 0;
        while (!readyStack.empty())
        {
            const uint32_t node = readyStack.back();
            readyStack.pop_back();
            if (topoOffset >= topoOrder.size() || topoOrder[topoOffset++] != node)
            {
                return fail("Expected ready-op final topo to follow stable ready-stack order");
            }
            std::vector<uint32_t> orderedSuccs = dag[node];
            std::sort(orderedSuccs.begin(), orderedSuccs.end(), lessByKey);
            for (const uint32_t succ : orderedSuccs)
            {
                if (indegree[succ] == 0)
                {
                    return fail("Expected ready-op DAG edges to be unique");
                }
                if (--indegree[succ] == 0)
                {
                    readyStack.push_back(succ);
                }
            }
        }
        if (topoOffset != topoOrder.size())
        {
            return fail("Expected ready-op final topo to contain every supernode");
        }
        return 0;
    }

    std::string readFile(const std::filesystem::path &path)
    {
        std::ifstream in(path);
        std::ostringstream ss;
        ss << in.rdbuf();
        return ss.str();
    }

} // namespace

int main()
{
    std::string currentCase;
    try
    {
    {
        currentCase = "top";
        wolvrix::lib::core::Design design;
        auto &graph = design.createGraph("top");
        design.markAsTop("top");

        const auto clk = makeValue(graph, "clk", 1);
        const auto en = makeValue(graph, "en", 1);
        const auto a = makeValue(graph, "a", 8);
        graph.bindInputPort("clk", clk);
        graph.bindInputPort("en", en);
        graph.bindInputPort("a", a);

        const auto regDecl = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl,
                                                   graph.internSymbol("q"));
        graph.setAttr(regDecl, "width", static_cast<int64_t>(8));
        graph.setAttr(regDecl, "isSigned", false);

        const auto qReadValue = makeValue(graph, "q_read", 8);
        const auto qReadOp = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerReadPort,
                                                   graph.internSymbol("q_read_op"));
        graph.addResult(qReadOp, qReadValue);
        graph.setAttr(qReadOp, "regSymbol", std::string("q"));

        const auto maskValue = makeValue(graph, "mask_all", 8);
        const auto maskOp = graph.createOperation(::wolvrix::lib::dialect::grh::op::constant,
                                                  graph.internSymbol("mask_const"));
        graph.addResult(maskOp, maskValue);
        graph.setAttr(maskOp, "constValue", std::string("8'hFF"));

        const auto sumValue = makeValue(graph, "sum", 8);
        const auto addOp = graph.createOperation(::wolvrix::lib::dialect::grh::op::add,
                                                 graph.internSymbol("sum_add"));
        graph.addOperand(addOp, qReadValue);
        graph.addOperand(addOp, a);
        graph.addResult(addOp, sumValue);
        graph.bindOutputPort("y", sumValue);

        const auto writeOp = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerWritePort,
                                                   graph.internSymbol("q_write"));
        graph.addOperand(writeOp, en);
        graph.addOperand(writeOp, sumValue);
        graph.addOperand(writeOp, maskValue);
        graph.addOperand(writeOp, clk);
        graph.setAttr(writeOp, "regSymbol", std::string("q"));
        graph.setAttr(writeOp, "eventEdge", std::vector<std::string>{"posedge"});

        SessionStore session;
        PassManager manager;
        manager.options().session = &session;
        const std::filesystem::path exportPath =
            std::filesystem::path(WOLF_SV_TEST_ARTIFACT_DIR) / "activity_schedule_top_compute_dag.json";
        manager.addPass(std::make_unique<ActivitySchedulePass>(
            ActivityScheduleOptions{.path = "top",
                                    .maxOpInComputeSupernode = 4,
                                    .exportComputeDagPath = exportPath.string()}));

        PassDiagnostics diags;
        const PassManagerResult runResult = manager.run(design, diags);
        if (!runResult.success || diags.hasError())
        {
            return fail("Expected activity-schedule pass to succeed");
        }
        const auto schedule = loadSchedule(session, "top");
        if (const int rc = validateCommonScheduleShape(graph, schedule); rc != 0)
        {
            return rc;
        }
        if (!std::filesystem::exists(exportPath))
        {
            return fail("Expected activity-schedule compute DAG export file to exist");
        }
        const std::string exportedDag = readFile(exportPath);
        if (exportedDag.find("\"format\":\"wolvrix.compute-op-dag.v1\"") == std::string::npos ||
            exportedDag.find("\"graph_id\":\"top.activity_compute\"") == std::string::npos ||
            exportedDag.find("\"nodes\"") == std::string::npos ||
            exportedDag.find("\"edges\"") == std::string::npos)
        {
            return fail("Expected compute DAG export to contain harness JSON fields");
        }

        const uint32_t addSupernode = (*schedule.opToSupernode)[addOp.index - 1];
        const uint32_t writeSupernode = (*schedule.opToSupernode)[writeOp.index - 1];
        if (addSupernode == kInvalidActivitySupernodeId || writeSupernode == kInvalidActivitySupernodeId ||
            addSupernode == writeSupernode)
        {
            return fail("Expected compute and commit ops to map to distinct supernodes");
        }
        if ((*schedule.opToSupernode)[regDecl.index - 1] != kInvalidActivitySupernodeId)
        {
            return fail("Expected declaration op to stay out of schedule");
        }
        if (!hasFanoutTo(*schedule.valueFanout, sumValue, writeSupernode))
        {
            return fail("Expected compute value fanout into commit supernode");
        }
        if (!hasFanoutTo(*schedule.valueFanout, maskValue, writeSupernode))
        {
            return fail("Expected direct source value dependency into commit supernode");
        }
        if (schedule.summaryStats->find("\"compute_commit_value_pairs\":2") == std::string::npos)
        {
            return fail("Expected summary_stats to report two compute->commit value pairs in top case");
        }
        if (schedule.summaryStats->find("\"compute_compute_value_pairs\":0") == std::string::npos)
        {
            return fail("Expected summary_stats to report zero compute->compute value pairs in top case");
        }
        if (schedule.summaryStats->find("\"state_read_activation_edges\":0") == std::string::npos)
        {
            return fail("Expected top case to avoid cross-supernode state-read propagation");
        }
        if (schedule.summaryStats->find("\"memory_read_activation_edges\":0") == std::string::npos)
        {
            return fail("Expected top case to report zero memory-read propagation");
        }
        if (schedule.summaryStats->find("\"constant_activation_edges\":1") == std::string::npos)
        {
            return fail("Expected top case to report one constant propagation edge");
        }
        if (schedule.summaryStats->find("\"other_compute_activation_edges\":1") == std::string::npos)
        {
            return fail("Expected top case to report one compute propagation edge");
        }
        const auto readersIt = schedule.stateReadSupernodes->find("q");
        if (readersIt == schedule.stateReadSupernodes->end() || readersIt->second.empty())
        {
            return fail("Expected register read state mapping to compute supernode");
        }
    }

    {
        currentCase = "indirect DPI and system function results";
        Design design;
        auto &graph = design.createGraph("call_results");
        design.markAsTop(graph.symbol());

        const auto clk = makeValue(graph, "clk", 1);
        graph.bindInputPort("clk", clk);
        const auto enabled = makeConstant(graph, "one", "enabled", 1, "1'b1");
        const auto dpiImport = graph.createOperation(::wolvrix::lib::dialect::grh::op::dpicImport, graph.internSymbol("sample"));
        graph.setAttr(dpiImport, "argsDirection", std::vector<std::string>{});
        graph.setAttr(dpiImport, "argsName", std::vector<std::string>{});
        graph.setAttr(dpiImport, "argsWidth", std::vector<int64_t>{});
        graph.setAttr(dpiImport, "argsSigned", std::vector<bool>{});
        graph.setAttr(dpiImport, "argsType", std::vector<std::string>{});
        graph.setAttr(dpiImport, "hasReturn", true);
        graph.setAttr(dpiImport, "returnWidth", int64_t{8});
        graph.setAttr(dpiImport, "returnSigned", false);
        graph.setAttr(dpiImport, "returnType", std::string("logic"));
        const auto sample = makeValue(graph, "sample_value", 8);
        const auto call = graph.createOperation(::wolvrix::lib::dialect::grh::op::dpicCall);
        graph.setAttr(call, "targetImportSymbol", std::string("sample"));
        graph.setAttr(call, "hasReturn", true);
        graph.setAttr(call, "inArgName", std::vector<std::string>{});
        graph.setAttr(call, "outArgName", std::vector<std::string>{});
        graph.setAttr(call, "eventEdge", std::vector<std::string>{"posedge"});
        graph.addOperand(call, enabled);
        graph.addOperand(call, clk);
        graph.addResult(call, sample);

        const auto width = makeValue(graph, "width", 32);
        const auto clog2 = graph.createOperation(::wolvrix::lib::dialect::grh::op::systemFunction);
        graph.setAttr(clog2, "name", std::string("clog2"));
        graph.setAttr(clog2, "hasSideEffects", false);
        graph.addOperand(clog2, sample);
        graph.addResult(clog2, width);
        const auto tagged = makeValue(graph, "tagged", 40);
        const auto concat = graph.createOperation(::wolvrix::lib::dialect::grh::op::concat);
        graph.addOperand(concat, width);
        graph.addOperand(concat, sample);
        graph.addResult(concat, tagged);
        graph.bindOutputPort("tagged", tagged);

        SessionStore session;
        PassManager manager;
        manager.options().session = &session;
        manager.addPass(std::make_unique<ActivitySchedulePass>(ActivityScheduleOptions{.path = graph.symbol()}));
        PassDiagnostics diagnostics;
        if (!manager.run(design, diagnostics).success)
        {
            return fail("Could not schedule indirect call results");
        }
        const auto schedule = loadSchedule(session, graph.symbol());
        if (const int rc = validateCommonScheduleShape(graph, schedule); rc != 0)
        {
            return rc;
        }
        std::vector<OperationId> callsAndConsumer;
        for (const auto node : *schedule.topoOrder)
        {
            for (const auto op : (*schedule.supernodeToOps)[node])
            {
                if (op == call || op == clog2 || op == concat)
                {
                    callsAndConsumer.push_back(op);
                }
            }
        }
        if (callsAndConsumer != std::vector<OperationId>{call, clog2, concat})
        {
            return fail("Expected the DPI call and pure system function exactly once before their consumers");
        }
    }

    {
        currentCase = "source_compute";
        wolvrix::lib::core::Design design;
        auto &graph = design.createGraph("source_compute");
        design.markAsTop("source_compute");

        const auto a = makeValue(graph, "a", 8);
        graph.bindInputPort("a", a);
        const auto c = makeValue(graph, "c", 8);
        const auto cOp = graph.createOperation(::wolvrix::lib::dialect::grh::op::constant,
                                               graph.internSymbol("const_source"));
        graph.addResult(cOp, c);
        graph.setAttr(cOp, "constValue", std::string("8'h01"));
        const auto y = makeValue(graph, "y", 8);
        const auto addOp = graph.createOperation(::wolvrix::lib::dialect::grh::op::add,
                                                 graph.internSymbol("add"));
        graph.addOperand(addOp, a);
        graph.addOperand(addOp, c);
        graph.addResult(addOp, y);
        graph.bindOutputPort("y", y);

        SessionStore session;
        PassManager manager;
        manager.options().session = &session;
        manager.addPass(std::make_unique<ActivitySchedulePass>(ActivityScheduleOptions{
            .path = "source_compute",
            .maxOpInComputeSupernode = 1,
            .enableCoarsen = false,
        }));
        PassDiagnostics diags;
        const PassManagerResult runResult = manager.run(design, diags);
        if (!runResult.success || diags.hasError())
        {
            return fail("Expected source-to-compute schedule to succeed");
        }
        const auto schedule = loadSchedule(session, "source_compute");
        if (const int rc = validateCommonScheduleShape(graph, schedule); rc != 0)
        {
            return rc;
        }
        const uint32_t addSupernode = (*schedule.opToSupernode)[addOp.index - 1];
        if (addSupernode == kInvalidActivitySupernodeId)
        {
            return fail("Expected compute op to map to a supernode");
        }
        bool foundLocalConstClone = false;
        wolvrix::lib::core::OperationId clonedConstOp = wolvrix::lib::core::OperationId::invalid();
        for (const auto opId : (*schedule.supernodeToOps)[addSupernode])
        {
            if (opId != cOp && graph.opKind(opId) == ::wolvrix::lib::dialect::grh::op::constant)
            {
                foundLocalConstClone = true;
                clonedConstOp = opId;
            }
        }
        if (!foundLocalConstClone)
        {
            for (const auto opId : graph.operations())
            {
                if (opId != cOp && graph.opKind(opId) == ::wolvrix::lib::dialect::grh::op::constant)
                {
                    const auto supernode = (*schedule.opToSupernode)[opId.index - 1];
                    if (supernode != kInvalidActivitySupernodeId)
                    {
                        foundLocalConstClone = true;
                        clonedConstOp = opId;
                        break;
                    }
                }
            }
        }
        if (!foundLocalConstClone || !clonedConstOp.valid())
        {
            return fail("Expected source constant clone to enter compute scheduling");
        }
        if (graph.opOperands(addOp).size() < 2 ||
            graph.valueDef(graph.opOperands(addOp)[1]) != clonedConstOp)
        {
            return fail("Expected compute op operand to be rewritten to source clone");
        }
    }

    {
        currentCase = "plain trigger equal chain";
        wolvrix::lib::core::Design design;
        auto &graph = design.createGraph("plain_trigger_equal_chain");
        design.markAsTop("plain_trigger_equal_chain");

        const auto a = makeValue(graph, "a", 1);
        graph.bindInputPort("a", a);

        const auto mid = makeValue(graph, "mid", 1);
        const auto first = graph.createOperation(::wolvrix::lib::dialect::grh::op::assign,
                                                 graph.internSymbol("first_assign"));
        graph.addOperand(first, a);
        graph.addResult(first, mid);

        const auto out = makeValue(graph, "out", 1);
        const auto second = graph.createOperation(::wolvrix::lib::dialect::grh::op::assign,
                                                  graph.internSymbol("second_assign"));
        graph.addOperand(second, mid);
        graph.addResult(second, out);
        graph.bindOutputPort("out", out);

        SessionStore session;
        PassManager manager;
        manager.options().session = &session;
        manager.addPass(std::make_unique<ActivitySchedulePass>(ActivityScheduleOptions{
            .path = "plain_trigger_equal_chain",
            .maxOpInComputeSupernode = 1,
            .maxOpInComputeNode = 1,
            .enableCoarsen = false,
        }));

        PassDiagnostics diags;
        const PassManagerResult runResult = manager.run(design, diags);
        if (!runResult.success || diags.hasError())
        {
            return fail("Expected plain trigger equal chain schedule to succeed");
        }
        const auto schedule = loadSchedule(session, "plain_trigger_equal_chain");
        if (const int rc = validateCommonScheduleShape(graph, schedule); rc != 0)
        {
            return rc;
        }
        const uint32_t firstSupernode = (*schedule.opToSupernode)[first.index - 1];
        const uint32_t secondSupernode = (*schedule.opToSupernode)[second.index - 1];
        if (firstSupernode == kInvalidActivitySupernodeId ||
            secondSupernode == kInvalidActivitySupernodeId ||
            firstSupernode == secondSupernode)
        {
            return fail("Expected trigger chain ops to stay in distinct compute supernodes");
        }
        if (!hasFanoutTo(*schedule.valueFanout, mid, secondSupernode))
        {
            return fail("Expected trigger chain to expose one compute->compute value target");
        }
    }

    {
        currentCase = "plain coarsen chain";
        wolvrix::lib::core::Design design;
        auto &graph = design.createGraph("plain_coarsen_chain");
        design.markAsTop("plain_coarsen_chain");

        const auto a = makeValue(graph, "a", 1);
        graph.bindInputPort("a", a);

        const auto mid = makeValue(graph, "mid", 1);
        const auto first = graph.createOperation(::wolvrix::lib::dialect::grh::op::assign,
                                                 graph.internSymbol("first_assign"));
        graph.addOperand(first, a);
        graph.addResult(first, mid);

        const auto out = makeValue(graph, "out", 1);
        const auto second = graph.createOperation(::wolvrix::lib::dialect::grh::op::assign,
                                                  graph.internSymbol("second_assign"));
        graph.addOperand(second, mid);
        graph.addResult(second, out);
        graph.bindOutputPort("out", out);

        SessionStore session;
        PassManager manager;
        manager.options().session = &session;
        manager.addPass(std::make_unique<ActivitySchedulePass>(ActivityScheduleOptions{
            .path = "plain_coarsen_chain",
            .maxOpInComputeSupernode = 2,
            .maxOpInComputeNode = 1,
            .enableCoarsen = true,
        }));

        PassDiagnostics diags;
        const PassManagerResult runResult = manager.run(design, diags);
        if (!runResult.success || diags.hasError())
        {
            return fail("Expected plain coarsen chain schedule to succeed");
        }
        const auto schedule = loadSchedule(session, "plain_coarsen_chain");
        if (const int rc = validateCommonScheduleShape(graph, schedule); rc != 0)
        {
            return rc;
        }
        const uint32_t firstSupernode = (*schedule.opToSupernode)[first.index - 1];
        const uint32_t secondSupernode = (*schedule.opToSupernode)[second.index - 1];
        if (firstSupernode == kInvalidActivitySupernodeId ||
            firstSupernode != secondSupernode)
        {
            return fail("Expected plain coarsen to merge the direct chain into one compute supernode");
        }
    }

    for (const bool fork : {false, true})
    {
        currentCase = fork ? "weighted single-predecessor coarsen" : "weighted single-successor coarsen";
        namespace op = ::wolvrix::lib::dialect::grh::op;
        Design design;
        auto &graph = design.createGraph("weighted_chain");
        design.markAsTop(graph.symbol());
        const auto clk = makeValue(graph, "clk", 1);
        const auto enabled = makeValue(graph, "enabled", 1);
        graph.bindInputPort("clk", clk);
        graph.bindInputPort("enabled", enabled);

        const auto x = makeValue(graph, "x", 1);
        const auto y = makeValue(graph, "y", 1);
        const auto sample = graph.createOperation(op::dpicImport, graph.internSymbol("sample"));
        graph.setAttr(sample, "argsDirection", std::vector<std::string>{"output"});
        graph.setAttr(sample, "argsName", std::vector<std::string>{"y"});
        graph.setAttr(sample, "argsWidth", std::vector<int64_t>{1});
        graph.setAttr(sample, "argsSigned", std::vector<bool>{false});
        graph.setAttr(sample, "argsType", std::vector<std::string>{"logic"});
        graph.setAttr(sample, "hasReturn", true);
        graph.setAttr(sample, "returnWidth", int64_t{1});
        graph.setAttr(sample, "returnSigned", false);
        graph.setAttr(sample, "returnType", std::string("logic"));
        const auto producer = graph.createOperation(op::dpicCall);
        graph.setAttr(producer, "targetImportSymbol", std::string("sample"));
        graph.setAttr(producer, "hasReturn", true);
        graph.setAttr(producer, "inArgName", std::vector<std::string>{});
        graph.setAttr(producer, "outArgName", std::vector<std::string>{"y"});
        graph.setAttr(producer, "eventEdge", std::vector<std::string>{"posedge"});
        graph.addOperand(producer, enabled);
        graph.addOperand(producer, clk);
        graph.addResult(producer, x);
        graph.addResult(producer, y);

        const auto repeat = makeValue(graph, "repeat", fork ? 3 : 1);
        const auto repeatedOp = graph.createOperation(fork ? op::concat : op::bitNot);
        if (fork)
        {
            graph.addOperand(repeatedOp, x);
            graph.addOperand(repeatedOp, x);
            graph.addOperand(repeatedOp, x);
            graph.bindOutputPort("repeat", repeat);
        }
        else
        {
            graph.addOperand(repeatedOp, enabled);
        }
        graph.addResult(repeatedOp, repeat);

        const auto out = makeValue(graph, "out", fork ? 2 : 5);
        const auto consumer = graph.createOperation(op::concat);
        if (!fork)
        {
            graph.addOperand(consumer, repeat);
            graph.addOperand(consumer, repeat);
            graph.addOperand(consumer, repeat);
        }
        graph.addOperand(consumer, x);
        graph.addOperand(consumer, y);
        graph.addResult(consumer, out);
        graph.bindOutputPort("out", out);

        SessionStore session;
        PassManager manager;
        manager.options().session = &session;
        manager.addPass(std::make_unique<ActivitySchedulePass>(ActivityScheduleOptions{
            .path = graph.symbol(),
            .maxOpInComputeSupernode = 2,
            .maxOpInComputeNode = 1,
        }));
        PassDiagnostics diags;
        if (!manager.run(design, diags).success || diags.hasError())
        {
            return fail("Expected fanout-weighted coarsening to succeed");
        }
        const auto schedule = loadSchedule(session, graph.symbol());
        if (const int rc = validateCommonScheduleShape(graph, schedule); rc != 0)
        {
            return rc;
        }

        const uint32_t producerNode = schedule.opToSupernode->at(producer.index - 1);
        const uint32_t consumerNode = schedule.opToSupernode->at(consumer.index - 1);
        const uint32_t repeatedNode = schedule.opToSupernode->at(repeatedOp.index - 1);
        if (producerNode == kInvalidActivitySupernodeId || repeatedNode == kInvalidActivitySupernodeId ||
            producerNode != consumerNode || producerNode == repeatedNode)
        {
            return fail("Expected two distinct values to outweigh three uses of one value");
        }
        const auto crossingValue = fork ? x : repeat;
        const uint32_t from = fork ? producerNode : repeatedNode;
        const uint32_t to = fork ? repeatedNode : consumerNode;
        const auto &succs = schedule.dag->at(from);
        if (!std::binary_search(succs.begin(), succs.end(), to) ||
            !hasFanoutTo(*schedule.valueFanout, crossingValue, to) ||
            std::find(schedule.topoOrder->begin(), schedule.topoOrder->end(), from) >=
                std::find(schedule.topoOrder->begin(), schedule.topoOrder->end(), to))
        {
            return fail("Expected weighted coarsening to preserve crossing fanout and dependency order");
        }
    }

    {
        currentCase = "plain sibling coarsen";
        wolvrix::lib::core::Design design;
        auto &graph = design.createGraph("plain_sibling_coarsen");
        design.markAsTop("plain_sibling_coarsen");

        const auto a = makeValue(graph, "a", 1);
        graph.bindInputPort("a", a);
        const auto b = makeValue(graph, "b", 1);
        graph.bindInputPort("b", b);

        const auto rootValue = makeValue(graph, "root_value", 1);
        const auto root = graph.createOperation(::wolvrix::lib::dialect::grh::op::bitAnd,
                                                graph.internSymbol("root_assign"));
        graph.addOperand(root, a);
        graph.addOperand(root, b);
        graph.addResult(root, rootValue);

        const auto leftValue = makeValue(graph, "left_value", 1);
        const auto left = graph.createOperation(::wolvrix::lib::dialect::grh::op::assign,
                                                graph.internSymbol("left_assign"));
        graph.addOperand(left, rootValue);
        graph.addResult(left, leftValue);
        graph.bindOutputPort("left_out", leftValue);

        const auto rightValue = makeValue(graph, "right_value", 1);
        const auto right = graph.createOperation(::wolvrix::lib::dialect::grh::op::assign,
                                                 graph.internSymbol("right_assign"));
        graph.addOperand(right, rootValue);
        graph.addResult(right, rightValue);
        graph.bindOutputPort("right_out", rightValue);

        SessionStore session;
        PassManager manager;
        manager.options().session = &session;
        manager.addPass(std::make_unique<ActivitySchedulePass>(ActivityScheduleOptions{
            .path = "plain_sibling_coarsen",
            .maxOpInComputeSupernode = 2,
            .maxOpInComputeNode = 1,
            .enableCoarsen = true,
            .enableChainMerge = false,
        }));

        PassDiagnostics diags;
        const PassManagerResult runResult = manager.run(design, diags);
        if (!runResult.success || diags.hasError())
        {
            return fail("Expected plain sibling coarsen schedule to succeed");
        }
        const auto schedule = loadSchedule(session, "plain_sibling_coarsen");
        if (const int rc = validateCommonScheduleShape(graph, schedule); rc != 0)
        {
            return rc;
        }
        const uint32_t rootSupernode = (*schedule.opToSupernode)[root.index - 1];
        const uint32_t leftSupernode = (*schedule.opToSupernode)[left.index - 1];
        const uint32_t rightSupernode = (*schedule.opToSupernode)[right.index - 1];
        if (rootSupernode == kInvalidActivitySupernodeId ||
            leftSupernode == kInvalidActivitySupernodeId ||
            rightSupernode == kInvalidActivitySupernodeId ||
            rootSupernode == leftSupernode ||
            leftSupernode != rightSupernode)
        {
            return fail("Expected plain sibling coarsen to merge sibling consumers only");
        }
    }

    {
        currentCase = "mem_read";
        wolvrix::lib::core::Design design;
        auto &graph = design.createGraph("mem_read");
        design.markAsTop("mem_read");

        const auto addr = makeValue(graph, "addr", 2);
        const auto a = makeValue(graph, "a", 8);
        graph.bindInputPort("addr", addr);
        graph.bindInputPort("a", a);
        const auto memDecl = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl,
                                                   graph.internSymbol("m"));
        graph.setAttr(memDecl, "width", static_cast<int64_t>(32));
        graph.setAttr(memDecl, "isSigned", false);
        graph.setAttr(memDecl, "shape", std::vector<int64_t>{4});
        const auto readValue = makeValue(graph, "r", 8);
        const auto readOp = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerReadArrayPort,
                                                  graph.internSymbol("read"));
        graph.setAttr(readOp, "regSymbol", std::string("m"));
        graph.addOperand(readOp, addr);
        graph.addResult(readOp, readValue);
        const auto y = makeValue(graph, "y", 8);
        const auto xorOp = graph.createOperation(::wolvrix::lib::dialect::grh::op::bitXor,
                                                 graph.internSymbol("xor"));
        graph.addOperand(xorOp, readValue);
        graph.addOperand(xorOp, a);
        graph.addResult(xorOp, y);
        graph.bindOutputPort("y", y);

        SessionStore session;
        PassManager manager;
        manager.options().session = &session;
        manager.addPass(std::make_unique<ActivitySchedulePass>(ActivityScheduleOptions{
            .path = "mem_read",
            .maxOpInComputeSupernode = 2,
        }));
        PassDiagnostics diags;
        const PassManagerResult runResult = manager.run(design, diags);
        if (!runResult.success || diags.hasError())
        {
            return fail("Expected memory-read schedule to succeed");
        }
        const auto schedule = loadSchedule(session, "mem_read");
        if (const int rc = validateCommonScheduleShape(graph, schedule); rc != 0)
        {
            return rc;
        }
        std::size_t memoryReadCount = 0;
        std::size_t scheduledMemoryReadCount = 0;
        for (const auto opId : graph.operations())
        {
            if (graph.opKind(opId) == ::wolvrix::lib::dialect::grh::op::registerReadArrayPort)
            {
                ++memoryReadCount;
                if (opId.index > 0 &&
                    opId.index - 1 < schedule.opToSupernode->size() &&
                    (*schedule.opToSupernode)[opId.index - 1] != kInvalidActivitySupernodeId)
                {
                    ++scheduledMemoryReadCount;
                }
            }
        }
        if (memoryReadCount != 2)
        {
            return fail("Expected memory read to be cloned as source");
        }
        if (scheduledMemoryReadCount == 0)
        {
            return fail("Expected a memory read clone to be scheduled as compute op");
        }
        if (schedule.summaryStats->find("\"memory_read_activation_edges\":0") == std::string::npos)
        {
            return fail("Expected mem_read case to avoid cross-supernode memory-read propagation");
        }
    }

    {
        currentCase = "shaped source clone";
        namespace grh = ::wolvrix::lib::dialect::grh;
        Design design;
        auto &graph = design.createGraph("shaped_source_clone");
        design.markAsTop(graph.symbol());
        const LogicalType arrayType{ValueType::Logic, 48, false, LogicDomain::TwoState, {2, 3}};
        const LogicalType rowType{ValueType::Logic, 24, false, LogicDomain::TwoState, {3}};
        const auto index = graph.createValue(graph.internSymbol("row_index"), 1, false,
                                             ValueType::Logic, {}, LogicDomain::TwoState);
        graph.bindInputPort("row_index", index);
        const auto decl = graph.createOperation(grh::op::registerDecl, graph.internSymbol("state"));
        grh::setStateLogicalType(graph, decl, arrayType);
        const auto read = graph.createOperation(grh::op::registerReadPort);
        const auto array = graph.createValue(arrayType);
        graph.setAttr(read, "regSymbol", std::string("state"));
        graph.addResult(read, array);
        const auto slice = graph.createOperation(grh::op::sliceArray);
        const auto row = graph.createValue(rowType);
        graph.addOperand(slice, array);
        graph.addOperand(slice, index);
        graph.addResult(slice, row);
        graph.bindOutputPort("row", row);

        SessionStore session;
        PassManager manager;
        manager.options().session = &session;
        manager.addPass(std::make_unique<ActivitySchedulePass>(ActivityScheduleOptions{.path = graph.symbol()}));
        std::string error;
        auto verify = makePass("grh.verify", {}, error);
        if (!verify)
        {
            return fail(error);
        }
        manager.addPass(std::move(verify));
        PassDiagnostics diags;
        if (!manager.run(design, diags).success)
        {
            return fail("Expected graph verification after scheduling a shaped source");
        }
        const auto cloned = graph.opOperands(slice).front();
        if (cloned == array || graph.valueLogicalType(cloned) != arrayType)
        {
            return fail("Expected source clone to retain shape and two-state domain");
        }
    }

    {
        currentCase = "common_expr";
        wolvrix::lib::core::Design design;
        auto &graph = design.createGraph("common_expr");
        design.markAsTop("common_expr");

        const auto a = makeValue(graph, "a", 8);
        const auto b = makeValue(graph, "b", 8);
        const auto c = makeValue(graph, "c", 8);
        const auto d = makeValue(graph, "d", 8);
        graph.bindInputPort("a", a);
        graph.bindInputPort("b", b);
        graph.bindInputPort("c", c);
        graph.bindInputPort("d", d);
        const auto shared = makeValue(graph, "shared", 8);
        const auto sharedOp = graph.createOperation(::wolvrix::lib::dialect::grh::op::add,
                                                    graph.internSymbol("shared_op"));
        graph.addOperand(sharedOp, a);
        graph.addOperand(sharedOp, b);
        graph.addResult(sharedOp, shared);
        const auto y0 = makeValue(graph, "y0", 8);
        const auto andOp = graph.createOperation(::wolvrix::lib::dialect::grh::op::bitAnd,
                                                 graph.internSymbol("and"));
        graph.addOperand(andOp, shared);
        graph.addOperand(andOp, c);
        graph.addResult(andOp, y0);
        graph.bindOutputPort("y0", y0);
        const auto y1 = makeValue(graph, "y1", 8);
        const auto xorOp = graph.createOperation(::wolvrix::lib::dialect::grh::op::bitXor,
                                                 graph.internSymbol("xor"));
        graph.addOperand(xorOp, shared);
        graph.addOperand(xorOp, d);
        graph.addResult(xorOp, y1);
        graph.bindOutputPort("y1", y1);

        SessionStore session;
        PassManager manager;
        manager.options().session = &session;
        manager.addPass(std::make_unique<ActivitySchedulePass>(ActivityScheduleOptions{
            .path = "common_expr",
            .maxOpInComputeSupernode = 1,
            .enableCoarsen = false,
        }));
        PassDiagnostics diags;
        const PassManagerResult runResult = manager.run(design, diags);
        if (!runResult.success || diags.hasError())
        {
            return fail("Expected common expr schedule to succeed");
        }
        const auto schedule = loadSchedule(session, "common_expr");
        if (const int rc = validateCommonScheduleShape(graph, schedule); rc != 0)
        {
            return rc;
        }
        const uint32_t sharedSupernode = (*schedule.opToSupernode)[sharedOp.index - 1];
        const uint32_t andSupernode = (*schedule.opToSupernode)[andOp.index - 1];
        const uint32_t xorSupernode = (*schedule.opToSupernode)[xorOp.index - 1];
        if (sharedSupernode != andSupernode)
        {
            return fail("Expected safe shared expression to be owned by its earliest consumer");
        }
        if (!hasFanoutTo(*schedule.valueFanout, shared, xorSupernode))
        {
            return fail("Expected shared expression fanout to later consumer");
        }
        if (schedule.summaryStats->find("\"other_compute_activation_edges\":1") == std::string::npos)
        {
            return fail("Expected common_expr case to report one remaining compute propagation edge");
        }
        if (schedule.summaryStats->find("\"other_compute_multi_target_values\":0") == std::string::npos)
        {
            return fail("Expected common_expr case to avoid multi-target compute value after ownership selection");
        }
    }

    {
        currentCase = "shared_condition_feedback_cycle";
        wolvrix::lib::core::Design design;
        auto &graph = design.createGraph("shared_condition_feedback_cycle");
        design.markAsTop("shared_condition_feedback_cycle");

        const auto clk = makeValue(graph, "clk", 1);
        const auto en = makeValue(graph, "en", 1);
        const auto req = makeValue(graph, "req", 2);
        const auto flag = makeValue(graph, "flag", 1);
        const auto a = makeValue(graph, "a", 27);
        const auto b = makeValue(graph, "b", 27);
        const auto c = makeValue(graph, "c", 27);
        const auto fallback = makeValue(graph, "fallback", 27);
        const auto idx = makeValue(graph, "idx", 2);
        const auto dummy = makeValue(graph, "dummy", 27);
        graph.bindInputPort("clk", clk);
        graph.bindInputPort("en", en);
        graph.bindInputPort("req", req);
        graph.bindInputPort("flag", flag);
        graph.bindInputPort("a", a);
        graph.bindInputPort("b", b);
        graph.bindInputPort("c", c);
        graph.bindInputPort("fallback", fallback);
        graph.bindInputPort("idx", idx);
        graph.bindInputPort("dummy", dummy);

        const auto regDecl = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl,
                                                   graph.internSymbol("q"));
        graph.setAttr(regDecl, "width", static_cast<int64_t>(27));
        graph.setAttr(regDecl, "isSigned", false);

        const auto two = makeValue(graph, "two", 2);
        const auto twoOp = graph.createOperation(::wolvrix::lib::dialect::grh::op::constant,
                                                 graph.internSymbol("two_const"));
        graph.addResult(twoOp, two);
        graph.setAttr(twoOp, "constValue", std::string("2'h2"));

        const auto mask = makeValue(graph, "mask", 27);
        const auto maskOp = graph.createOperation(::wolvrix::lib::dialect::grh::op::constant,
                                                  graph.internSymbol("mask_const"));
        graph.addResult(maskOp, mask);
        graph.setAttr(maskOp, "constValue", std::string("27'h7ffffff"));

        const auto onlyS2 = makeValue(graph, "only_s2", 1);
        const auto onlyS2Op = graph.createOperation(::wolvrix::lib::dialect::grh::op::eq,
                                                    graph.internSymbol("only_s2_eq"));
        graph.addOperand(onlyS2Op, req);
        graph.addOperand(onlyS2Op, two);
        graph.addResult(onlyS2Op, onlyS2);

        const auto cond = makeValue(graph, "write_cond", 1);
        const auto condOp = graph.createOperation(::wolvrix::lib::dialect::grh::op::bitOr,
                                                  graph.internSymbol("write_cond_or"));
        graph.addOperand(condOp, onlyS2);
        graph.addOperand(condOp, flag);
        graph.addResult(condOp, cond);

        const auto gvpn = makeValue(graph, "gvpn", 27);
        const auto gvpnOp = graph.createOperation(::wolvrix::lib::dialect::grh::op::mux,
                                                  graph.internSymbol("gvpn_mux"));
        graph.addOperand(gvpnOp, onlyS2);
        graph.addOperand(gvpnOp, a);
        graph.addOperand(gvpnOp, b);
        graph.addResult(gvpnOp, gvpn);

        const auto earlyUse = makeValue(graph, "early_use", 27);
        const auto earlyUseOp = graph.createOperation(::wolvrix::lib::dialect::grh::op::bitXor,
                                                      graph.internSymbol("early_gvpn_use"));
        graph.addOperand(earlyUseOp, gvpn);
        graph.addOperand(earlyUseOp, dummy);
        graph.addResult(earlyUseOp, earlyUse);
        graph.bindOutputPort("early_use", earlyUse);

        const auto packed = makeValue(graph, "packed", 54);
        const auto packedOp = graph.createOperation(::wolvrix::lib::dialect::grh::op::concat,
                                                    graph.internSymbol("packed_concat"));
        graph.addOperand(packedOp, c);
        graph.addOperand(packedOp, gvpn);
        graph.addResult(packedOp, packed);

        const auto selected = makeValue(graph, "selected", 27);
        const auto selectedOp = graph.createOperation(::wolvrix::lib::dialect::grh::op::sliceDynamic,
                                                      graph.internSymbol("selected_dynamic_slice"));
        graph.addOperand(selectedOp, packed);
        graph.addOperand(selectedOp, idx);
        graph.addResult(selectedOp, selected);
        graph.setAttr(selectedOp, "sliceWidth", static_cast<int64_t>(27));

        const auto rhs = makeValue(graph, "rhs", 27);
        const auto rhsOp = graph.createOperation(::wolvrix::lib::dialect::grh::op::mux,
                                                 graph.internSymbol("rhs_mux"));
        graph.addOperand(rhsOp, cond);
        graph.addOperand(rhsOp, selected);
        graph.addOperand(rhsOp, fallback);
        graph.addResult(rhsOp, rhs);

        const auto writeOp = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerWritePort,
                                                   graph.internSymbol("q_write"));
        graph.addOperand(writeOp, en);
        graph.addOperand(writeOp, rhs);
        graph.addOperand(writeOp, mask);
        graph.addOperand(writeOp, clk);
        graph.setAttr(writeOp, "regSymbol", std::string("q"));
        graph.setAttr(writeOp, "eventEdge", std::vector<std::string>{"posedge"});

        SessionStore session;
        PassManager manager;
        manager.options().session = &session;
        manager.addPass(std::make_unique<ActivitySchedulePass>(ActivityScheduleOptions{
            .path = "shared_condition_feedback_cycle",
            .maxOpInComputeSupernode = 1,
            .enableCoarsen = false,
        }));
        PassDiagnostics diags;
        const PassManagerResult runResult = manager.run(design, diags);
        if (!runResult.success || diags.hasError())
        {
            return fail("Expected shared-condition feedback case to schedule without compute-node cycle");
        }
        const auto schedule = loadSchedule(session, "shared_condition_feedback_cycle");
        if (const int rc = validateCommonScheduleShape(graph, schedule); rc != 0)
        {
            return rc;
        }
        if (!hasFanoutTo(*schedule.valueFanout, onlyS2, (*schedule.opToSupernode)[gvpnOp.index - 1]))
        {
            return fail("Expected shared condition to remain an explicit dependency of gvpn");
        }
        if (!hasFanoutTo(*schedule.valueFanout, gvpn, (*schedule.opToSupernode)[packedOp.index - 1]))
        {
            return fail("Expected gvpn to remain an explicit dependency of packed write path");
        }
    }

    for (const int width : {32, 2048})
    {
        currentCase = "concat_activity_boundary";
        Design design;
        auto &graph = design.createGraph(currentCase);
        design.markAsTop(currentCase);
        const auto a = makeValue(graph, "a", width);
        const auto b = makeValue(graph, "b", width);
        graph.bindInputPort("a", a);
        graph.bindInputPort("b", b);
        const auto field = makeValue(graph, "field", width);
        const auto producer = graph.createOperation(::wolvrix::lib::dialect::grh::op::bitNot,
                                                    graph.internSymbol("producer"));
        graph.addOperand(producer, a);
        graph.addResult(producer, field);
        const auto bus = makeValue(graph, "bus", 2 * width);
        const auto pack = graph.createOperation(::wolvrix::lib::dialect::grh::op::concat,
                                                graph.internSymbol("pack"));
        graph.addOperand(pack, field);
        graph.addOperand(pack, b);
        graph.addResult(pack, bus);
        graph.bindOutputPort("bus", bus);
        SessionStore session;
        PassManager manager;
        manager.options().session = &session;
        // Keep the final segmentation from merging distinct producer and concat nodes.
        manager.addPass(std::make_unique<ActivitySchedulePass>(ActivityScheduleOptions{
            .path = currentCase, .maxOpInComputeSupernode = 1, .enableCoarsen = false}));
        PassDiagnostics diags;
        if (!manager.run(design, diags).success || diags.hasError())
        {
            return fail("Could not schedule concat fields");
        }
        const auto schedule = loadSchedule(session, currentCase);
        if (const int rc = validateCommonScheduleShape(graph, schedule); rc != 0)
        {
            return rc;
        }
        const auto packNode = schedule.opToSupernode->at(pack.index - 1);
        const auto producerNode = schedule.opToSupernode->at(producer.index - 1);
        const bool fanout = hasFanoutTo(*schedule.valueFanout, field, packNode);
        const bool expectBoundary = width == 2048;
        if ((producerNode != packNode) != expectBoundary || fanout != expectBoundary)
        {
            return fail("Unexpected producer activation for concat width " + std::to_string(2 * width) +
                        " producer=" + std::to_string(producerNode) + " concat=" + std::to_string(packNode) +
                        " fanout=" + std::to_string(fanout));
        }
    }

    {
        currentCase = "declared_value_local_compute";
        wolvrix::lib::core::Design design;
        auto &graph = design.createGraph("declared_value_local_compute");
        design.markAsTop("declared_value_local_compute");

        const auto a = makeValue(graph, "a", 8);
        const auto b = makeValue(graph, "b", 8);
        const auto c = makeValue(graph, "c", 8);
        graph.bindInputPort("a", a);
        graph.bindInputPort("b", b);
        graph.bindInputPort("c", c);

        const auto wireSym = graph.internSymbol("declared_wire");
        graph.addDeclaredSymbol(wireSym);
        const auto declaredWire = graph.createValue(wireSym, 8, false);
        const auto declaredProducer = graph.createOperation(::wolvrix::lib::dialect::grh::op::add,
                                                            graph.internSymbol("declared_producer"));
        graph.addOperand(declaredProducer, a);
        graph.addOperand(declaredProducer, b);
        graph.addResult(declaredProducer, declaredWire);

        const auto y = makeValue(graph, "y", 8);
        const auto consumer = graph.createOperation(::wolvrix::lib::dialect::grh::op::bitXor,
                                                    graph.internSymbol("declared_consumer"));
        graph.addOperand(consumer, declaredWire);
        graph.addOperand(consumer, c);
        graph.addResult(consumer, y);
        graph.bindOutputPort("y", y);

        SessionStore session;
        PassManager manager;
        manager.options().session = &session;
        manager.addPass(std::make_unique<ActivitySchedulePass>(ActivityScheduleOptions{
            .path = "declared_value_local_compute",
            .maxOpInComputeSupernode = 2,
            .enableCoarsen = false,
            .enableChainMerge = false,
        }));
        PassDiagnostics diags;
        const PassManagerResult runResult = manager.run(design, diags);
        if (!runResult.success || diags.hasError())
        {
            return fail("Expected declared-value-local-compute schedule to succeed");
        }
        const auto schedule = loadSchedule(session, "declared_value_local_compute");
        if (const int rc = validateCommonScheduleShape(graph, schedule); rc != 0)
        {
            return rc;
        }
        const uint32_t producerSupernode = (*schedule.opToSupernode)[declaredProducer.index - 1];
        const uint32_t consumerSupernode = (*schedule.opToSupernode)[consumer.index - 1];
        if (producerSupernode == kInvalidActivitySupernodeId ||
            consumerSupernode == kInvalidActivitySupernodeId ||
            producerSupernode != consumerSupernode)
        {
            return fail("Expected declared compute value producer and single consumer to stay local");
        }
        if (hasFanoutTo(*schedule.valueFanout, declaredWire, consumerSupernode))
        {
            return fail("Expected local declared compute value to avoid cross-supernode fanout");
        }
        if (schedule.summaryStats->find("\"compute_compute_value_pairs\":0") == std::string::npos)
        {
            return fail("Expected declared_value_local_compute case to report zero compute->compute value pairs");
        }
    }

    {
        currentCase = "declared_value_compute_node_boundary";
        wolvrix::lib::core::Design design;
        auto &graph = design.createGraph("declared_value_compute_node_boundary");
        design.markAsTop("declared_value_compute_node_boundary");

        const auto a = makeValue(graph, "a", 8);
        const auto b = makeValue(graph, "b", 8);
        const auto c = makeValue(graph, "c", 8);
        graph.bindInputPort("a", a);
        graph.bindInputPort("b", b);
        graph.bindInputPort("c", c);

        const auto wireSym = graph.internSymbol("declared_wire");
        graph.addDeclaredSymbol(wireSym);
        const auto declaredWire = graph.createValue(wireSym, 8, false);
        const auto producer = graph.createOperation(::wolvrix::lib::dialect::grh::op::add,
                                                    graph.internSymbol("declared_producer"));
        graph.addOperand(producer, a);
        graph.addOperand(producer, b);
        graph.addResult(producer, declaredWire);

        const auto y = makeValue(graph, "y", 8);
        const auto consumer = graph.createOperation(::wolvrix::lib::dialect::grh::op::bitXor,
                                                    graph.internSymbol("declared_consumer"));
        graph.addOperand(consumer, declaredWire);
        graph.addOperand(consumer, c);
        graph.addResult(consumer, y);
        graph.bindOutputPort("y", y);

        SessionStore session;
        PassManager manager;
        manager.options().session = &session;
        ActivityScheduleOptions options;
        options.path = "declared_value_compute_node_boundary";
        options.maxOpInComputeSupernode = 1;
        options.maxOpInComputeNode = 8;
        options.enableCoarsen = false;
        options.enableChainMerge = false;
        options.declaredValueComputeNodeBoundary = true;
        manager.addPass(std::make_unique<ActivitySchedulePass>(options));

        PassDiagnostics diags;
        const PassManagerResult runResult = manager.run(design, diags);
        if (!runResult.success || diags.hasError())
        {
            return fail("Expected declared-value compute-node boundary schedule to succeed");
        }
        const auto schedule = loadSchedule(session, "declared_value_compute_node_boundary");
        if (const int rc = validateCommonScheduleShape(graph, schedule); rc != 0)
        {
            return rc;
        }
        const uint32_t producerSupernode = (*schedule.opToSupernode)[producer.index - 1];
        const uint32_t consumerSupernode = (*schedule.opToSupernode)[consumer.index - 1];
        if (producerSupernode == kInvalidActivitySupernodeId ||
            consumerSupernode == kInvalidActivitySupernodeId ||
            producerSupernode == consumerSupernode)
        {
            return fail("Expected declared value producer and consumer to be separated when boundary option is enabled");
        }
        if (!hasFanoutTo(*schedule.valueFanout, declaredWire, consumerSupernode))
        {
            return fail("Expected declared value to become a cross-supernode fanout");
        }
        if (parseJsonDoubleField(*schedule.summaryStats, "compute_node_boundary_input_declared") != 1.0 ||
            parseJsonDoubleField(*schedule.summaryStats, "compute_node_boundary_declared_values") != 1.0 ||
            parseJsonDoubleField(*schedule.summaryStats, "compute_node_boundary_declared_edges") != 1.0)
        {
            return fail("Expected declared boundary stats to be recorded: " + *schedule.summaryStats);
        }
    }

    {
        currentCase = "declared_source_clone_boundary";
        wolvrix::lib::core::Design design;
        auto &graph = design.createGraph("declared_source_clone_boundary");
        design.markAsTop("declared_source_clone_boundary");

        const auto reg = graph.createOperation(wolvrix::lib::dialect::grh::op::registerDecl, graph.internSymbol("q"));
        graph.setAttr(reg, "width", int64_t{8});
        graph.setAttr(reg, "isSigned", false);

        const auto readSym = graph.internSymbol("q_read");
        graph.addDeclaredSymbol(readSym);
        const auto qRead = graph.createValue(readSym, 8, false);
        const auto readOp = graph.createOperation(wolvrix::lib::dialect::grh::op::registerReadPort, graph.internSymbol("q_read_op"));
        graph.addResult(readOp, qRead);
        graph.setAttr(readOp, "regSymbol", std::string("q"));

        const auto a = makeValue(graph, "a", 8);
        graph.bindInputPort("a", a);

        const auto y = makeValue(graph, "y", 8);
        const auto consumer = graph.createOperation(wolvrix::lib::dialect::grh::op::bitXor, graph.internSymbol("consumer"));
        graph.addOperand(consumer, qRead);
        graph.addOperand(consumer, a);
        graph.addResult(consumer, y);
        graph.bindOutputPort("y", y);

        SessionStore session;
        PassManager manager;
        manager.options().session = &session;
        ActivityScheduleOptions options;
        options.path = "declared_source_clone_boundary";
        options.maxOpInComputeSupernode = 1;
        options.maxOpInComputeNode = 8;
        options.enableCoarsen = false;
        options.enableChainMerge = false;
        options.declaredValueComputeNodeBoundary = true;
        manager.addPass(std::make_unique<ActivitySchedulePass>(options));

        PassDiagnostics diags;
        const PassManagerResult runResult = manager.run(design, diags);
        if (!runResult.success || diags.hasError())
        {
            return fail("Expected declared source-clone boundary schedule to succeed");
        }
        const auto schedule = loadSchedule(session, "declared_source_clone_boundary");
        if (const int rc = validateCommonScheduleShape(graph, schedule); rc != 0)
        {
            return rc;
        }

        const auto consumerOperands = graph.opOperands(consumer);
        if (consumerOperands.empty() || consumerOperands.front() == qRead)
        {
            return fail("Expected register-read source use to be cloned before compute");
        }
        const auto clonedReadValue = consumerOperands.front();
        const auto clonedReadOp = graph.valueDef(clonedReadValue);
        if (!clonedReadOp.valid() ||
            graph.opKind(clonedReadOp) != wolvrix::lib::dialect::grh::op::registerReadPort)
        {
            return fail("Expected cloned source value to be defined by a register read");
        }
        const uint32_t readSupernode = (*schedule.opToSupernode)[clonedReadOp.index - 1];
        const uint32_t consumerSupernode = (*schedule.opToSupernode)[consumer.index - 1];
        if (readSupernode == kInvalidActivitySupernodeId ||
            consumerSupernode == kInvalidActivitySupernodeId ||
            readSupernode == consumerSupernode)
        {
            return fail("Expected declared canonical source clone to be a compute-node boundary");
        }
        if (!hasFanoutTo(*schedule.valueFanout, clonedReadValue, consumerSupernode))
        {
            return fail("Expected cloned declared source value to fan out to consumer supernode");
        }
        if (parseJsonDoubleField(*schedule.summaryStats, "compute_node_boundary_input_declared") != 1.0)
        {
            return fail("Expected declared source clone boundary stat: " + *schedule.summaryStats);
        }
    }

    {
        currentCase = "coarsen_respects_compute_supernode_op_limit";
        wolvrix::lib::core::Design design;
        auto &graph = design.createGraph("coarsen_respects_compute_supernode_op_limit");
        design.markAsTop("coarsen_respects_compute_supernode_op_limit");

        const auto a = makeValue(graph, "a", 8);
        const auto b = makeValue(graph, "b", 8);
        graph.bindInputPort("a", a);
        graph.bindInputPort("b", b);

        std::vector<wolvrix::lib::core::ValueId> leaves;
        leaves.reserve(10);
        for (int i = 0; i < 10; ++i)
        {
            const auto result = makeValue(graph, "leaf_" + std::to_string(i), 8);
            const auto op = graph.createOperation(::wolvrix::lib::dialect::grh::op::bitXor,
                                                  graph.internSymbol("leaf_op_" + std::to_string(i)));
            graph.addOperand(op, a);
            graph.addOperand(op, b);
            graph.addResult(op, result);
            leaves.push_back(result);
        }

        wolvrix::lib::core::ValueId cursor = leaves.front();
        for (std::size_t i = 1; i < leaves.size(); ++i)
        {
            const auto result = makeValue(graph, "reduce_" + std::to_string(i), 8);
            const auto op = graph.createOperation(::wolvrix::lib::dialect::grh::op::bitOr,
                                                  graph.internSymbol("reduce_op_" + std::to_string(i)));
            graph.addOperand(op, cursor);
            graph.addOperand(op, leaves[i]);
            graph.addResult(op, result);
            cursor = result;
        }
        graph.bindOutputPort("y", cursor);

        SessionStore session;
        PassManager manager;
        manager.options().session = &session;
        manager.addPass(std::make_unique<ActivitySchedulePass>(ActivityScheduleOptions{
            .path = "coarsen_respects_compute_supernode_op_limit",
            .maxOpInComputeSupernode = 3,
            .maxOpInComputeNode = 1,
            .enableCoarsen = true,
            .enableChainMerge = true,
        }));
        PassDiagnostics diags;
        const PassManagerResult runResult = manager.run(design, diags);
        if (!runResult.success || diags.hasError())
        {
            return fail("Expected coarsen op-limit schedule to succeed");
        }
        const auto schedule = loadSchedule(session, "coarsen_respects_compute_supernode_op_limit");
        if (const int rc = validateCommonScheduleShape(graph, schedule); rc != 0)
        {
            return rc;
        }
        for (uint32_t supernodeId = 0; supernodeId < schedule.supernodeToOps->size(); ++supernodeId)
        {
            if ((*schedule.supernodeKinds)[supernodeId] == ActivityScheduleSupernodeKind::Compute &&
                (*schedule.supernodeToOps)[supernodeId].size() > 3)
            {
                return fail("Expected coarsened compute supernodes to obey maxOpInComputeSupernode");
            }
        }
    }

    {
        currentCase = "split_oversize_compute_node";
        wolvrix::lib::core::Design design;
        auto &graph = design.createGraph("split_oversize_compute_node");
        design.markAsTop("split_oversize_compute_node");

        const auto a = makeValue(graph, "a", 8);
        const auto b = makeValue(graph, "b", 8);
        graph.bindInputPort("a", a);
        graph.bindInputPort("b", b);

        std::vector<wolvrix::lib::core::OperationId> ops;
        wolvrix::lib::core::ValueId cursor = a;
        for (int i = 0; i < 5; ++i)
        {
            const auto result = makeValue(graph, "chain_" + std::to_string(i), 8);
            const auto op = graph.createOperation(::wolvrix::lib::dialect::grh::op::bitXor,
                                                  graph.internSymbol("chain_op_" + std::to_string(i)));
            graph.addOperand(op, cursor);
            graph.addOperand(op, b);
            graph.addResult(op, result);
            ops.push_back(op);
            cursor = result;
        }
        graph.bindOutputPort("y", cursor);

        SessionStore session;
        PassManager manager;
        manager.options().session = &session;
        manager.addPass(std::make_unique<ActivitySchedulePass>(ActivityScheduleOptions{
            .path = "split_oversize_compute_node",
            .maxOpInComputeSupernode = 2,
            .maxOpInComputeNode = 16,
            .enableCoarsen = false,
            .splitOversizeComputeNodes = true,
        }));
        PassDiagnostics diags;
        const PassManagerResult runResult = manager.run(design, diags);
        if (!runResult.success || diags.hasError())
        {
            return fail("Expected oversize compute-node split schedule to succeed");
        }
        const auto schedule = loadSchedule(session, "split_oversize_compute_node");
        if (const int rc = validateCommonScheduleShape(graph, schedule); rc != 0)
        {
            return rc;
        }
        const uint32_t firstSupernode = (*schedule.opToSupernode)[ops.front().index - 1];
        const uint32_t lastSupernode = (*schedule.opToSupernode)[ops.back().index - 1];
        if (firstSupernode == kInvalidActivitySupernodeId ||
            lastSupernode == kInvalidActivitySupernodeId ||
            firstSupernode == lastSupernode)
        {
            return fail("Expected oversize compute node to split into multiple final supernodes");
        }
        bool splitReachable = false;
        if (firstSupernode < schedule.dag->size())
        {
            std::vector<uint32_t> stack{firstSupernode};
            std::vector<uint8_t> seen(schedule.dag->size(), 0);
            seen[firstSupernode] = 1;
            while (!stack.empty())
            {
                const uint32_t node = stack.back();
                stack.pop_back();
                if (node == lastSupernode)
                {
                    splitReachable = true;
                    break;
                }
                for (const uint32_t succ : (*schedule.dag)[node])
                {
                    if (succ < seen.size() && seen[succ] == 0)
                    {
                        seen[succ] = 1;
                        stack.push_back(succ);
                    }
                }
            }
        }
        if (!splitReachable)
        {
            return fail("Expected split chunks from the same compute node to stay reachable in DAG");
        }
        for (const auto &supernodeOps : *schedule.supernodeToOps)
        {
            if (supernodeOps.size() > 2)
            {
                return fail("Expected split final compute supernodes to obey maxOpInComputeSupernode");
            }
        }
    }

    {
        currentCase = "commit_chunk";
        wolvrix::lib::core::Design design;
        auto &graph = design.createGraph("commit_chunk");
        design.markAsTop("commit_chunk");

        const auto clk = makeValue(graph, "clk", 1);
        const auto en = makeValue(graph, "en", 1);
        const auto mask = makeValue(graph, "mask", 8);
        const auto d0 = makeValue(graph, "d0", 8);
        const auto d1 = makeValue(graph, "d1", 8);
        graph.bindInputPort("clk", clk);
        graph.bindInputPort("en", en);
        graph.bindInputPort("mask", mask);
        graph.bindInputPort("d0", d0);
        graph.bindInputPort("d1", d1);
        for (const char *name : {"q0", "q1"})
        {
            const auto reg = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl,
                                                   graph.internSymbol(name));
            graph.setAttr(reg, "width", static_cast<int64_t>(8));
            graph.setAttr(reg, "isSigned", false);
        }
        const auto write0 = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerWritePort,
                                                  graph.internSymbol("w0"));
        graph.addOperand(write0, en);
        graph.addOperand(write0, d0);
        graph.addOperand(write0, mask);
        graph.addOperand(write0, clk);
        graph.setAttr(write0, "regSymbol", std::string("q0"));
        graph.setAttr(write0, "eventEdge", std::vector<std::string>{"posedge"});
        const auto write1 = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerWritePort,
                                                  graph.internSymbol("w1"));
        graph.addOperand(write1, en);
        graph.addOperand(write1, d1);
        graph.addOperand(write1, mask);
        graph.addOperand(write1, clk);
        graph.setAttr(write1, "regSymbol", std::string("q1"));
        graph.setAttr(write1, "eventEdge", std::vector<std::string>{"posedge"});

        SessionStore session;
        PassManager manager;
        manager.options().session = &session;
        manager.addPass(std::make_unique<ActivitySchedulePass>(ActivityScheduleOptions{
            .path = "commit_chunk",
            .maxOpInComputeSupernode = 1,
            .maxOpInCommitSupernode = 1,
            .enableCoarsen = false,
            .commitGuardEventBuckets = false,
        }));
        PassDiagnostics diags;
        const PassManagerResult runResult = manager.run(design, diags);
        if (!runResult.success || diags.hasError())
        {
            return fail("Expected commit chunk schedule to succeed");
        }
        const auto schedule = loadSchedule(session, "commit_chunk");
        if (const int rc = validateCommonScheduleShape(graph, schedule); rc != 0)
        {
            return rc;
        }
        if ((*schedule.opToSupernode)[write0.index - 1] == (*schedule.opToSupernode)[write1.index - 1])
        {
            return fail("Expected maxOpInCommitSupernode to split commit supernodes");
        }
    }

    {
        currentCase = "commit_guard_event_bucket";
        wolvrix::lib::core::Design design;
        auto &graph = design.createGraph("commit_guard_event_bucket");
        design.markAsTop("commit_guard_event_bucket");

        const auto clk = makeValue(graph, "clk", 1);
        const auto en = makeValue(graph, "en", 1);
        const auto otherEn = makeValue(graph, "other_en", 1);
        const auto thirdEn = makeValue(graph, "third_en", 1);
        const auto mask = makeValue(graph, "mask", 8);
        const auto d0 = makeValue(graph, "d0", 8);
        const auto d1 = makeValue(graph, "d1", 8);
        const auto d2 = makeValue(graph, "d2", 8);
        const auto d3 = makeValue(graph, "d3", 8);
        graph.bindInputPort("clk", clk);
        graph.bindInputPort("en", en);
        graph.bindInputPort("other_en", otherEn);
        graph.bindInputPort("third_en", thirdEn);
        graph.bindInputPort("mask", mask);
        graph.bindInputPort("d0", d0);
        graph.bindInputPort("d1", d1);
        graph.bindInputPort("d2", d2);
        graph.bindInputPort("d3", d3);
        for (const char *name : {"q0", "q1", "q2", "q3"})
        {
            const auto reg = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl,
                                                   graph.internSymbol(name));
            graph.setAttr(reg, "width", static_cast<int64_t>(8));
            graph.setAttr(reg, "isSigned", false);
        }

        const auto write0 = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerWritePort,
                                                  graph.internSymbol("w0"));
        graph.addOperand(write0, en);
        graph.addOperand(write0, d0);
        graph.addOperand(write0, mask);
        graph.addOperand(write0, clk);
        graph.setAttr(write0, "regSymbol", std::string("q0"));
        graph.setAttr(write0, "eventEdge", std::vector<std::string>{"posedge"});
        const auto write1 = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerWritePort,
                                                  graph.internSymbol("w1"));
        graph.addOperand(write1, otherEn);
        graph.addOperand(write1, d1);
        graph.addOperand(write1, mask);
        graph.addOperand(write1, clk);
        graph.setAttr(write1, "regSymbol", std::string("q1"));
        graph.setAttr(write1, "eventEdge", std::vector<std::string>{"posedge"});
        const auto write2 = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerWritePort,
                                                  graph.internSymbol("w2"));
        graph.addOperand(write2, en);
        graph.addOperand(write2, d2);
        graph.addOperand(write2, mask);
        graph.addOperand(write2, clk);
        graph.setAttr(write2, "regSymbol", std::string("q2"));
        graph.setAttr(write2, "eventEdge", std::vector<std::string>{"posedge"});
        const auto write3 = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerWritePort,
                                                  graph.internSymbol("w3"));
        graph.addOperand(write3, thirdEn);
        graph.addOperand(write3, d3);
        graph.addOperand(write3, mask);
        graph.addOperand(write3, clk);
        graph.setAttr(write3, "regSymbol", std::string("q3"));
        graph.setAttr(write3, "eventEdge", std::vector<std::string>{"posedge"});

        SessionStore session;
        PassManager manager;
        manager.options().session = &session;
        manager.addPass(std::make_unique<ActivitySchedulePass>(ActivityScheduleOptions{
            .path = "commit_guard_event_bucket",
            .maxOpInComputeSupernode = 1,
            .maxOpInCommitSupernode = 3,
            .enableCoarsen = false,
        }));
        PassDiagnostics diags;
        const PassManagerResult runResult = manager.run(design, diags);
        if (!runResult.success || diags.hasError())
        {
            return fail("Expected commit guard event bucket schedule to succeed");
        }
        const auto schedule = loadSchedule(session, "commit_guard_event_bucket");
        if (const int rc = validateCommonScheduleShape(graph, schedule); rc != 0)
        {
            return rc;
        }
        const uint32_t write0Supernode = (*schedule.opToSupernode)[write0.index - 1];
        const uint32_t write1Supernode = (*schedule.opToSupernode)[write1.index - 1];
        const uint32_t write2Supernode = (*schedule.opToSupernode)[write2.index - 1];
        const uint32_t write3Supernode = (*schedule.opToSupernode)[write3.index - 1];
        if (write0Supernode != write1Supernode || write0Supernode != write2Supernode)
        {
            return fail("Expected guard buckets to merge while total commit ops stay under cap");
        }
        if (write0Supernode == write3Supernode)
        {
            return fail("Expected guard bucket packing to split before exceeding commit op cap");
        }
        const auto &commitOps = (*schedule.supernodeToOps)[write0Supernode];
        const auto write0It = std::find(commitOps.begin(), commitOps.end(), write0);
        const auto write1It = std::find(commitOps.begin(), commitOps.end(), write1);
        const auto write2It = std::find(commitOps.begin(), commitOps.end(), write2);
        if (write0It == commitOps.end() || write1It == commitOps.end() || write2It == commitOps.end())
        {
            return fail("Expected commit supernode to contain all test writes");
        }
        const auto write0Pos = std::distance(commitOps.begin(), write0It);
        const auto write1Pos = std::distance(commitOps.begin(), write1It);
        const auto write2Pos = std::distance(commitOps.begin(), write2It);
        if (write2Pos != write0Pos + 1 || write1Pos == write0Pos + 1)
        {
            return fail("Expected same-guard writes to stay adjacent inside the event commit supernode");
        }
    }

    {
        currentCase = "ordered_memory_write_atomic_chunk";
        wolvrix::lib::core::Design design;
        auto &graph = design.createGraph("ordered_memory_write_atomic_chunk");
        design.markAsTop("ordered_memory_write_atomic_chunk");

        const auto clk = makeValue(graph, "clk", 1);
        const auto en = makeValue(graph, "en", 1);
        const auto addr = makeValue(graph, "addr", 2);
        const auto mask = makeValue(graph, "mask", 8);
        const auto highData = makeValue(graph, "high_data", 8);
        const auto lowData = makeValue(graph, "low_data", 8);
        graph.bindInputPort("clk", clk);
        graph.bindInputPort("en", en);
        graph.bindInputPort("addr", addr);
        graph.bindInputPort("mask", mask);
        graph.bindInputPort("high_data", highData);
        graph.bindInputPort("low_data", lowData);

        const auto memory = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl,
                                                  graph.internSymbol("mem"));
        graph.setAttr(memory, "width", int64_t{32});
        graph.setAttr(memory, "isSigned", false);
        graph.setAttr(memory, "shape", std::vector<int64_t>{4});

        const auto addWrite = [&](std::string_view name,
                                  wolvrix::lib::core::ValueId data,
                                  int64_t writerOrder)
        {
            const auto write = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerWriteArrayMaskPort,
                                                     graph.internSymbol(name));
            graph.addOperand(write, en);
            graph.addOperand(write, addr);
            graph.addOperand(write, data);
            graph.addOperand(write, mask);
            graph.addOperand(write, clk);
            graph.setAttr(write, "regSymbol", std::string("mem"));
            graph.setAttr(write, "eventEdge", std::vector<std::string>{"posedge"});
            graph.setAttr(write, "writerOrder", writerOrder);
            return write;
        };
        const auto highWrite = addWrite("high_write", highData, 20);
        const auto lowWrite = addWrite("low_write", lowData, 10);

        SessionStore session;
        PassManager manager;
        manager.options().session = &session;
        manager.addPass(std::make_unique<ActivitySchedulePass>(ActivityScheduleOptions{
            .path = "ordered_memory_write_atomic_chunk",
            .maxOpInComputeSupernode = 1,
            .maxOpInCommitSupernode = 2,
            .enableCoarsen = false,
            .commitGuardEventBuckets = false,
        }));
        PassDiagnostics diags;
        const PassManagerResult runResult = manager.run(design, diags);
        if (!runResult.success || diags.hasError())
        {
            for (const auto &message : diags.messages())
            {
                std::cerr << "[activity-schedule-tests] diag: " << message.message << " | "
                          << message.context << '\n';
            }
            return fail("Expected array write schedule to succeed");
        }
        const auto schedule = loadSchedule(session, "ordered_memory_write_atomic_chunk");
        if (const int rc = validateCommonScheduleShape(graph, schedule); rc != 0)
        {
            return rc;
        }
        const uint32_t highSupernode = (*schedule.opToSupernode)[highWrite.index - 1];
        const uint32_t lowSupernode = (*schedule.opToSupernode)[lowWrite.index - 1];
        if (highSupernode != lowSupernode)
        {
            return fail("Same-register array writes did not share a commit supernode");
        }
        const auto &commitOps = (*schedule.supernodeToOps)[highSupernode];
        const auto lowIt = std::find(commitOps.begin(), commitOps.end(), lowWrite);
        const auto highIt = std::find(commitOps.begin(), commitOps.end(), highWrite);
        if (lowIt == commitOps.end() || highIt == commitOps.end() || lowIt >= highIt)
        {
            return fail("Array writes were not scheduled in ascending writerOrder");
        }
    }

    {
        currentCase = "commit_locality_same_event_merge";
        using namespace ::wolvrix::lib::dialect::grh;
        Design design;
        auto &graph = design.createGraph("commit_locality");
        design.markAsTop(graph.symbol());

        const auto clk = makeValue(graph, "clk", 1);
        const auto otherClock = makeValue(graph, "other_clk", 1);
        const auto enable = makeValue(graph, "enable", 1);
        const auto otherEnable = makeValue(graph, "other_enable", 1);
        const auto data = makeValue(graph, "data", 8);
        graph.bindInputPort("clk", clk);
        graph.bindInputPort("other_clk", otherClock);
        graph.bindInputPort("enable", enable);
        graph.bindInputPort("other_enable", otherEnable);
        graph.bindInputPort("data", data);
        const auto computedData = makeValue(graph, "computed_data", 8);
        const auto compute = graph.createOperation(op::assign);
        graph.addOperand(compute, data);
        graph.addResult(compute, computedData);
        for (const std::string_view name : {"filler", "target"})
        {
            const auto reg = graph.createOperation(op::registerDecl, graph.internSymbol(name));
            graph.setAttr(reg, "width", int64_t{8});
            graph.setAttr(reg, "isSigned", false);
        }

        const auto addWrite = [&](std::string state, ValueId guard, ValueId next, ValueId clock, int64_t order)
        {
            const auto write = graph.createOperation(op::registerWritePort);
            graph.addOperand(write, guard);
            graph.addOperand(write, next);
            graph.addOperand(write, clock);
            graph.setAttr(write, "regSymbol", std::move(state));
            graph.setAttr(write, "eventEdge", std::vector<std::string>{"posedge"});
            graph.setAttr(write, "writerOrder", order);
            return write;
        };
        const auto first = addWrite("filler", enable, computedData, clk, 0);
        for (int64_t order = 1; order < 4095; ++order)
        {
            addWrite("filler", enable, data, clk, order);
        }
        const auto high = addWrite("target", enable, data, clk, 20);
        const auto low = addWrite("target", otherEnable, data, clk, 10);
        const auto otherEvent = addWrite("target", otherEnable, data, otherClock, 30);

        const std::string prefix = graph.symbol() + ".activity_schedule.";
        for (const std::size_t cap : {4096, 8192})
        {
            SessionStore session;
            PassManager manager;
            manager.options().session = &session;
            manager.addPass(std::make_unique<ActivitySchedulePass>(ActivityScheduleOptions{
                .path = graph.symbol(),
                .maxOpInCommitSupernode = cap,
            }));
            PassDiagnostics diags;
            if (!manager.run(design, diags).success || diags.hasError())
            {
                return fail("Expected commit locality schedule to succeed");
            }
            const auto schedule = loadSchedule(session, graph.symbol());
            if (const int rc = validateCommonScheduleShape(graph, schedule); rc != 0)
            {
                return rc;
            }
            const auto *locality = getSessionValue<ActivityScheduleCommitLocalityGroupByOp>(
                session, prefix + "commit_locality_group_by_op");
            const auto *order = getSessionValue<ActivityScheduleCommitLocalityGroupOrder>(
                session, prefix + "commit_locality_group_order");
            if (!locality || locality->size() != schedule.opToSupernode->size() ||
                !order || *order != ActivityScheduleCommitLocalityGroupOrder{1, 2, 0} ||
                locality->at(first.index - 1) != 0 || locality->at(high.index - 1) != 0 ||
                locality->at(low.index - 1) != 1 || locality->at(otherEvent.index - 1) != 2 ||
                locality->at(compute.index - 1) != kInvalidActivitySupernodeId)
            {
                return fail("Expected baseline locality groups to survive both commit caps");
            }
            const auto firstNode = schedule.opToSupernode->at(first.index - 1);
            const auto lowNode = schedule.opToSupernode->at(low.index - 1);
            const auto otherNode = schedule.opToSupernode->at(otherEvent.index - 1);
            if ((firstNode == lowNode) != (cap == 8192) || firstNode == otherNode ||
                lowNode == otherNode || firstNode != schedule.opToSupernode->at(high.index - 1))
            {
                return fail("Expected larger cap to merge same-event commit groups only");
            }
            const auto &commitOps = schedule.supernodeToOps->at(lowNode);
            const auto lowPos = std::find(commitOps.begin(), commitOps.end(), low);
            const auto highPos = std::find(commitOps.begin(), commitOps.end(), high);
            if (cap == 8192 && (commitOps.size() != 4097 || highPos == commitOps.end() || lowPos >= highPos))
            {
                return fail("Expected locality merge to preserve writerOrder within the commit node");
            }
        }
    }

    {
        currentCase = "commit_guard_event_oversize_bucket";
        wolvrix::lib::core::Design design;
        auto &graph = design.createGraph("commit_guard_event_oversize_bucket");
        design.markAsTop("commit_guard_event_oversize_bucket");

        const auto clk = makeValue(graph, "clk", 1);
        const auto en = makeValue(graph, "en", 1);
        const auto otherEn = makeValue(graph, "other_en", 1);
        const auto mask = makeValue(graph, "mask", 8);
        const auto d0 = makeValue(graph, "d0", 8);
        const auto d1 = makeValue(graph, "d1", 8);
        const auto d2 = makeValue(graph, "d2", 8);
        graph.bindInputPort("clk", clk);
        graph.bindInputPort("en", en);
        graph.bindInputPort("other_en", otherEn);
        graph.bindInputPort("mask", mask);
        graph.bindInputPort("d0", d0);
        graph.bindInputPort("d1", d1);
        graph.bindInputPort("d2", d2);
        for (const char *name : {"q0", "q1", "q2"})
        {
            const auto reg = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl,
                                                   graph.internSymbol(name));
            graph.setAttr(reg, "width", static_cast<int64_t>(8));
            graph.setAttr(reg, "isSigned", false);
        }

        const auto write0 = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerWritePort,
                                                  graph.internSymbol("w0"));
        graph.addOperand(write0, en);
        graph.addOperand(write0, d0);
        graph.addOperand(write0, mask);
        graph.addOperand(write0, clk);
        graph.setAttr(write0, "regSymbol", std::string("q0"));
        graph.setAttr(write0, "eventEdge", std::vector<std::string>{"posedge"});
        const auto write1 = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerWritePort,
                                                  graph.internSymbol("w1"));
        graph.addOperand(write1, otherEn);
        graph.addOperand(write1, d1);
        graph.addOperand(write1, mask);
        graph.addOperand(write1, clk);
        graph.setAttr(write1, "regSymbol", std::string("q1"));
        graph.setAttr(write1, "eventEdge", std::vector<std::string>{"posedge"});
        const auto write2 = graph.createOperation(::wolvrix::lib::dialect::grh::op::registerWritePort,
                                                  graph.internSymbol("w2"));
        graph.addOperand(write2, en);
        graph.addOperand(write2, d2);
        graph.addOperand(write2, mask);
        graph.addOperand(write2, clk);
        graph.setAttr(write2, "regSymbol", std::string("q2"));
        graph.setAttr(write2, "eventEdge", std::vector<std::string>{"posedge"});

        SessionStore session;
        PassManager manager;
        manager.options().session = &session;
        manager.addPass(std::make_unique<ActivitySchedulePass>(ActivityScheduleOptions{
            .path = "commit_guard_event_oversize_bucket",
            .maxOpInComputeSupernode = 1,
            .maxOpInCommitSupernode = 1,
            .enableCoarsen = false,
        }));
        PassDiagnostics diags;
        const PassManagerResult runResult = manager.run(design, diags);
        if (!runResult.success || diags.hasError())
        {
            return fail("Expected commit guard event oversized bucket schedule to succeed");
        }
        const auto schedule = loadSchedule(session, "commit_guard_event_oversize_bucket");
        if (const int rc = validateCommonScheduleShape(graph, schedule); rc != 0)
        {
            return rc;
        }
        const uint32_t write0Supernode = (*schedule.opToSupernode)[write0.index - 1];
        const uint32_t write1Supernode = (*schedule.opToSupernode)[write1.index - 1];
        const uint32_t write2Supernode = (*schedule.opToSupernode)[write2.index - 1];
        if (write0Supernode != write2Supernode)
        {
            return fail("Expected oversized guard bucket to remain a single commit supernode");
        }
        if (write0Supernode == write1Supernode)
        {
            return fail("Expected oversized guard bucket not to merge with following guard bucket");
        }
        const auto &commitOps = (*schedule.supernodeToOps)[write0Supernode];
        if (commitOps.size() != 2 ||
            std::find(commitOps.begin(), commitOps.end(), write0) == commitOps.end() ||
            std::find(commitOps.begin(), commitOps.end(), write2) == commitOps.end())
        {
            return fail("Expected oversized guard bucket supernode to contain exactly the same-guard writes");
        }
    }

    {
        currentCase = "final_topo_level_op";
        wolvrix::lib::core::Design design;
        auto &graph = design.createGraph("final_topo_level_op");
        design.markAsTop("final_topo_level_op");

        const auto a = makeValue(graph, "a", 8);
        const auto b = makeValue(graph, "b", 8);
        graph.bindInputPort("a", a);
        graph.bindInputPort("b", b);
        const auto notAValue = makeValue(graph, "not_a_value", 8);
        const auto notA = graph.createOperation(::wolvrix::lib::dialect::grh::op::bitNot,
                                                graph.internSymbol("not_a"));
        graph.addOperand(notA, a);
        graph.addResult(notA, notAValue);
        graph.bindOutputPort("not_a", notAValue);

        const auto notBValue = makeValue(graph, "not_b_value", 8);
        const auto notB = graph.createOperation(::wolvrix::lib::dialect::grh::op::bitNot,
                                                graph.internSymbol("not_b"));
        graph.addOperand(notB, b);
        graph.addResult(notB, notBValue);
        graph.bindOutputPort("not_b", notBValue);

        const auto notCValue = makeValue(graph, "not_c_value", 8);
        const auto notC = graph.createOperation(::wolvrix::lib::dialect::grh::op::bitNot,
                                                graph.internSymbol("not_c"));
        graph.addOperand(notC, notBValue);
        graph.addResult(notC, notCValue);
        graph.bindOutputPort("not_c", notCValue);

        const auto runSchedule = [&](const std::string &policy, SessionStore &session) -> bool
        {
            PassManager manager;
            manager.options().session = &session;
            manager.addPass(std::make_unique<ActivitySchedulePass>(ActivityScheduleOptions{
                .path = "final_topo_level_op",
                .maxOpInComputeSupernode = 1,
                .maxOpInComputeNode = 1,
                .enableCoarsen = false,
                .finalTopoPolicy = policy,
            }));
            PassDiagnostics diags;
            const PassManagerResult runResult = manager.run(design, diags);
            return runResult.success && !diags.hasError();
        };

        SessionStore levelIdSession;
        if (!runSchedule("level-id", levelIdSession))
        {
            return fail("Expected level-id final topo schedule to succeed");
        }
        SessionStore levelOpSession;
        if (!runSchedule("level-op", levelOpSession))
        {
            return fail("Expected level-op final topo schedule to succeed");
        }
        SessionStore readyOpSession;
        if (!runSchedule("ready-op", readyOpSession))
        {
            return fail("Expected ready-op final topo schedule to succeed");
        }
        const auto levelId = loadSchedule(levelIdSession, "final_topo_level_op");
        const auto levelOp = loadSchedule(levelOpSession, "final_topo_level_op");
        const auto readyOp = loadSchedule(readyOpSession, "final_topo_level_op");
        if (const int rc = validateCommonScheduleShape(graph, levelId); rc != 0)
        {
            return rc;
        }
        if (const int rc = validateCommonScheduleShape(graph, levelOp); rc != 0)
        {
            return rc;
        }
        if (const int rc = validateCommonScheduleShape(graph, readyOp); rc != 0)
        {
            return rc;
        }
        if (*levelId.supernodeToOps != *levelOp.supernodeToOps ||
            *levelId.opToSupernode != *levelOp.opToSupernode ||
            *levelId.dag != *levelOp.dag ||
            *levelId.valueFanout != *levelOp.valueFanout ||
            *levelId.supernodeKinds != *levelOp.supernodeKinds ||
            *levelId.computeNodesBySupernode != *levelOp.computeNodesBySupernode ||
            *levelId.summaryStats != *levelOp.summaryStats)
        {
            return fail("Expected final topo policy to leave schedule structure unchanged");
        }
        if (*levelId.supernodeToOps != *readyOp.supernodeToOps ||
            *levelId.opToSupernode != *readyOp.opToSupernode ||
            *levelId.dag != *readyOp.dag ||
            *levelId.valueFanout != *readyOp.valueFanout ||
            *levelId.supernodeKinds != *readyOp.supernodeKinds ||
            *levelId.computeNodesBySupernode != *readyOp.computeNodesBySupernode ||
            *levelId.summaryStats != *readyOp.summaryStats)
        {
            return fail("Expected ready-op final topo policy to leave schedule structure unchanged");
        }
        if (const int rc = validateLevelOpTopoOrder(levelOp); rc != 0)
        {
            return rc;
        }
        if (const int rc = validateReadyOpTopoOrder(readyOp); rc != 0)
        {
            return rc;
        }
        if (*levelOp.topoOrder == *readyOp.topoOrder)
        {
            return fail("Expected ready-op to cross a complete Kahn layer boundary");
        }
    }

    {
        currentCase = "event regions";
        namespace grh = wolvrix::lib::dialect::grh;
        Design design;
        auto &graph = design.createGraph("regions");
        design.markAsTop(graph.symbol());
        const auto clk = makeValue(graph, "clk", 1);
        const auto data = makeValue(graph, "data", 8);
        graph.bindInputPort("clk", clk);
        graph.bindInputPort("data", data);
        const auto one = makeConstant(graph, "one", "enabled", 1, "1'b1");
        const auto unary = [&](OperationKind kind, const char *name, ValueId input) {
            const auto result = makeValue(graph, std::string(name) + "_q", graph.valueWidth(input));
            const auto op = graph.createOperation(kind, graph.internSymbol(name));
            graph.addOperand(op, input);
            graph.addResult(op, result);
            return std::pair{op, result};
        };
        const auto [event, eventValue] = unary(grh::op::logicNot, "event", clk);
        const auto [singleA, singleAValue] = unary(grh::op::bitNot, "single_a", data);
        const auto [singleB, singleBValue] = unary(grh::op::bitNot, "single_b", singleAValue);
        const auto [sharedA, sharedAValue] = unary(grh::op::bitNot, "shared_a", data);
        const auto [sharedB, sharedBValue] = unary(grh::op::bitNot, "shared_b", sharedAValue);
        const auto [outputA, outputAValue] = unary(grh::op::bitNot, "output_a", sharedBValue);
        const auto [outputB, outputBValue] = unary(grh::op::assign, "output_b", sharedBValue);
        graph.bindOutputPort("out_a", outputAValue);
        graph.bindOutputPort("out_b", outputBValue);

        const auto writer = [&](const char *name, ValueId value, ValueId clock, bool masked) {
            const auto decl = graph.createOperation(grh::op::registerDecl, graph.internSymbol(name));
            grh::setStateLogicalType(graph, decl, graph.valueLogicalType(data));
            const auto write = graph.createOperation(
                masked ? grh::op::registerWriteMaskPort : grh::op::registerWritePort,
                graph.internSymbol(std::string("write_") + name));
            graph.addOperand(write, one);
            graph.addOperand(write, value);
            if (masked)
            {
                graph.addOperand(write, makeConstant(graph, "make_mask", "mask", 8, "8'hff"));
            }
            graph.addOperand(write, clock);
            graph.setAttr(write, "regSymbol", std::string(name));
            graph.setAttr(write, "eventEdge", std::vector<std::string>{"posedge"});
            graph.setAttr(write, "writerOrder", int64_t{0});
            return write;
        };
        const auto firstWrite = writer("state_a", singleBValue, eventValue, true);
        const auto secondWrite = writer("state_b", data, clk, false);

        const auto run = [&](std::span<const std::string_view> flags, SessionStore &session) {
            std::vector<std::string_view> args{"-path=regions", "-max-op-in-compute-supernode=1",
                                               "-max-op-in-compute-node=1", "-enable-coarsen=off",
                                               "-declared-value-compute-node-boundary=on"};
            args.insert(args.end(), flags.begin(), flags.end());
            std::string error;
            auto pass = makePass("activity-schedule", args, error);
            if (!pass)
            {
                std::cerr << error << '\n';
                return false;
            }
            PassManager manager;
            manager.options().session = &session;
            manager.addPass(std::move(pass));
            PassDiagnostics diagnostics;
            if (!manager.run(design, diagnostics).success || diagnostics.hasError())
            {
                for (const auto &diagnostic : diagnostics.messages())
                {
                    std::cerr << diagnostic.message << '\n';
                }
                return false;
            }
            return true;
        };
        SessionStore defaultSession, offSession, singleSession, sharedSession, connectedSession, refinedSession;
        if (!run({}, defaultSession) ||
            !run(std::array<std::string_view, 1>{"-event-regions=off"}, offSession) ||
            !run(std::array<std::string_view, 2>{"-event-regions", "true"}, singleSession) ||
            !run(std::array<std::string_view, 2>{"-event-regions=on", "-event-regions-shared=on"}, sharedSession) ||
            !run(std::array<std::string_view, 3>{"-event-regions=on", "-event-regions-shared=on",
                                                "-event-regions-shared-cycle-refinement=on"}, refinedSession) ||
            !run(std::array<std::string_view, 4>{"-event-regions=on", "-event-regions-shared=on",
                                                "-event-regions-shared-connected=on",
                                                "-event-regions-shared-cost-guard=on"}, connectedSession))
        {
            return fail("Expected activity-schedule to accept event-region modes");
        }
        const auto baseline = loadSchedule(defaultSession, graph.symbol());
        const auto disabled = loadSchedule(offSession, graph.symbol());
        const auto single = loadSchedule(singleSession, graph.symbol());
        const auto shared = loadSchedule(sharedSession, graph.symbol());
        const auto refined = loadSchedule(refinedSession, graph.symbol());
        const auto connected = loadSchedule(connectedSession, graph.symbol());
        for (const auto &schedule : {baseline, disabled, single, shared, refined, connected})
        {
            if (const int rc = validateCommonScheduleShape(graph, schedule); rc != 0)
            {
                return rc;
            }
            std::vector<std::size_t> position(schedule.topoOrder->size());
            for (std::size_t i = 0; i < position.size(); ++i)
            {
                position.at(schedule.topoOrder->at(i)) = i;
            }
            for (std::size_t from = 0; from < schedule.dag->size(); ++from)
            {
                for (const auto to : schedule.dag->at(from))
                {
                    if (position.at(from) >= position.at(to))
                    {
                        return fail("Expected event-region DAG edges to follow topological order");
                    }
                }
            }
        }
        if (*baseline.supernodeToOps != *disabled.supernodeToOps ||
            *baseline.valueFanout != *disabled.valueFanout || *baseline.topoOrder != *disabled.topoOrder ||
            *baseline.summaryStats != *disabled.summaryStats)
        {
            return fail("Expected explicitly disabled event regions to match the default");
        }
        const auto group = [](const ScheduleView &schedule, OperationId op) {
            return schedule.opToSupernode->at(op.index - 1);
        };
        const auto commitOps = [](const ScheduleView &schedule) {
            ActivityScheduleSupernodeToOps commits;
            for (const auto id : *schedule.topoOrder)
            {
                if (schedule.supernodeKinds->at(id) == ActivityScheduleSupernodeKind::Commit)
                {
                    commits.push_back(schedule.supernodeToOps->at(id));
                }
            }
            return commits;
        };
        if (group(baseline, singleA) == group(baseline, singleB) ||
            group(single, singleA) != group(single, singleB) ||
            group(single, sharedA) == group(single, sharedB) ||
            group(single, event) == group(single, singleB) ||
            hasFanoutTo(*single.valueFanout, singleAValue, group(single, singleB)) ||
            !hasFanoutTo(*single.valueFanout, singleBValue, group(single, firstWrite)) ||
            !hasFanoutTo(*single.valueFanout, eventValue, group(single, firstWrite)))
        {
            return fail("Expected only the single-commit data cone to form an event region");
        }
        if (commitOps(single) != commitOps(baseline))
        {
            return fail("Expected single-terminal event regions to preserve commit groups and order");
        }
        for (const auto &schedule : {shared, refined, connected})
        {
            const auto sharedGroup = group(schedule, sharedA);
            if (sharedGroup != group(schedule, sharedB) ||
                sharedGroup == group(schedule, singleA) ||
                hasFanoutTo(*schedule.valueFanout, sharedAValue, sharedGroup) ||
                !hasFanoutTo(*schedule.valueFanout, sharedBValue, group(schedule, outputA)) ||
                !hasFanoutTo(*schedule.valueFanout, sharedBValue, group(schedule, outputB)))
            {
                return fail("Expected shared nodes to merge and retain both observable outputs");
            }
            if (group(schedule, firstWrite) == group(schedule, secondWrite) ||
                commitOps(schedule) != commitOps(baseline))
            {
                return fail("Expected shared event regions to preserve commit groups and order");
            }
            const auto &sharedOps = schedule.supernodeToOps->at(sharedGroup);
            if (std::find(sharedOps.begin(), sharedOps.end(), sharedA) >=
                std::find(sharedOps.begin(), sharedOps.end(), sharedB))
            {
                return fail("Expected the shared region to evaluate each producer before its consumers");
            }
        }
    }

    return 0;
    }
    catch (const std::exception &ex)
    {
        return fail(std::string("Unhandled exception in ") + currentCase + ": " + ex.what());
    }
}
