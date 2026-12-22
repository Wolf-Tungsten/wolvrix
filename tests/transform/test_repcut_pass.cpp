#include "core/grh.hpp"
#include "core/transform.hpp"
#include "transform/clock_gate_fold.hpp"
#include "transform/repcut.hpp"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

using namespace wolvrix::lib::transform;

namespace
{

    int fail(const std::string &message)
    {
        std::cerr << "[repcut-tests] " << message << '\n';
        return 1;
    }

    std::string readFile(const std::filesystem::path &path)
    {
        std::ifstream stream(path);
        if (!stream.is_open())
        {
            return {};
        }
        return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
    }

    wolvrix::lib::grh::ValueId makeValue(wolvrix::lib::grh::Graph &graph,
                                         const std::string &name,
                                         int32_t width = 8,
                                         bool isSigned = false)
    {
        return graph.createValue(graph.internSymbol(name), width, isSigned);
    }

    wolvrix::lib::grh::OperationId makeBinaryOp(wolvrix::lib::grh::Graph &graph,
                                                 wolvrix::lib::grh::OperationKind kind,
                                                 const std::string &name,
                                                 wolvrix::lib::grh::ValueId lhs,
                                                 wolvrix::lib::grh::ValueId rhs,
                                                 wolvrix::lib::grh::ValueId out)
    {
        const auto op = graph.createOperation(kind, graph.internSymbol(name));
        graph.addOperand(op, lhs);
        graph.addOperand(op, rhs);
        graph.addResult(op, out);
        return op;
    }

    void populateBasicRepcutDesign(wolvrix::lib::grh::Design &design, const std::string &topName,
                                   int32_t width = 8, int sinkCount = 6, int sharedDepth = 1)
    {
        wolvrix::lib::grh::Graph &graph = design.createGraph(topName);

        const auto inA = makeValue(graph, "a", width);
        const auto inB = makeValue(graph, "b", width);
        const auto en = makeValue(graph, "en", 1, false);
        graph.bindInputPort("a", inA);
        graph.bindInputPort("b", inB);
        graph.bindInputPort("en", en);

        auto shared = makeValue(graph, "shared", width);
        makeBinaryOp(graph, wolvrix::lib::grh::OperationKind::kAdd, "shared_add", inA, inB, shared);
        for (int i = 1; i < sharedDepth; ++i)
        {
            const auto next = makeValue(graph, "shared_" + std::to_string(i), width);
            makeBinaryOp(graph, wolvrix::lib::grh::OperationKind::kAdd,
                         "shared_add_" + std::to_string(i), shared, inB, next);
            shared = next;
        }

        for (int i = 0; i < sinkCount; ++i)
        {
            const std::string suffix = std::to_string(i);
            const auto datav = makeValue(graph, "wr_data_" + suffix, width);
            const auto kind = (i % 2 == 0) ? wolvrix::lib::grh::OperationKind::kAdd
                                           : wolvrix::lib::grh::OperationKind::kSub;
            const std::string dataOpName = (i % 2 == 0 ? "sink_add_" : "sink_sub_") + suffix;
            makeBinaryOp(graph, kind, dataOpName, shared, (i % 2 == 0) ? inA : inB, datav);

            const std::string latchName = "lat_" + suffix;
            const auto latchDecl = graph.createOperation(wolvrix::lib::grh::OperationKind::kLatch,
                                                         graph.internSymbol(latchName));
            graph.setAttr(latchDecl, "width", static_cast<int64_t>(width));
            graph.setAttr(latchDecl, "isSigned", false);

            const auto writeOp = graph.createOperation(wolvrix::lib::grh::OperationKind::kLatchWritePort,
                                                       graph.internSymbol(latchName + "_wr"));
            graph.addOperand(writeOp, en);
            graph.addOperand(writeOp, datav);
            graph.setAttr(writeOp, "latchSymbol", latchName);
        }

        design.markAsTop(topName);
    }

    std::filesystem::path findNativePartitionFile(const std::filesystem::path &outDir, std::string_view prefix)
    {
        std::error_code ec;
        for (const auto &entry : std::filesystem::directory_iterator(outDir, ec))
        {
            if (ec || !entry.is_regular_file())
            {
                continue;
            }
            const std::string name = entry.path().filename().string();
            if (name.rfind(prefix, 0) == 0)
            {
                return entry.path();
            }
        }
        return {};
    }

    const std::string *findRepcutStatsDiagnostic(const PassDiagnostics &diags)
    {
        for (const auto &diag : diags.messages())
        {
            if (diag.passName == "repcut" &&
                diag.kind == PassDiagnosticKind::Info &&
                diag.message.find("\"pass\":\"repcut\"") != std::string::npos)
            {
                return &diag.message;
            }
        }
        return nullptr;
    }

    bool diagnosticsContain(const PassDiagnostics &diags, std::string_view pattern)
    {
        for (const auto &diag : diags.messages())
        {
            if (diag.message.find(pattern) != std::string::npos)
            {
                return true;
            }
        }
        return false;
    }

    std::optional<std::string> getAttrString(const wolvrix::lib::grh::Operation &op,
                                             std::string_view key)
    {
        auto attr = op.attr(key);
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

    wolvrix::lib::grh::OperationId findInstanceByName(const wolvrix::lib::grh::Graph &graph,
                                                      std::string_view instanceName)
    {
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
            if (name && *name == instanceName)
            {
                return opId;
            }
        }
        return wolvrix::lib::grh::OperationId::invalid();
    }

    bool hasGraphWithPrefix(wolvrix::lib::grh::Design &design, std::string_view prefix)
    {
        if (design.findGraph(std::string(prefix)) != nullptr)
        {
            return true;
        }
        for (int suffix = 1; suffix <= 8; ++suffix)
        {
            if (design.findGraph(std::string(prefix) + "_" + std::to_string(suffix)) != nullptr)
            {
                return true;
            }
        }
        return false;
    }

    bool graphHasOpKind(const wolvrix::lib::grh::Graph &graph, wolvrix::lib::grh::OperationKind kind)
    {
        for (const auto opId : graph.operations())
        {
            if (graph.opKind(opId) == kind)
            {
                return true;
            }
        }
        return false;
    }

    bool graphHasOpSymbol(const wolvrix::lib::grh::Graph &graph, std::string_view symbol)
    {
        for (const auto opId : graph.operations())
        {
            if (!opId.valid())
            {
                continue;
            }
            const auto op = graph.getOperation(opId);
            if (op.symbolText() == symbol)
            {
                return true;
            }
        }
        return false;
    }

    wolvrix::lib::grh::Graph *findGraphWithPrefixAndOpKind(wolvrix::lib::grh::Design &design,
                                                           std::string_view prefix,
                                                           wolvrix::lib::grh::OperationKind kind)
    {
        for (const auto &graphName : design.graphOrder())
        {
            if (graphName.rfind(prefix, 0) != 0)
            {
                continue;
            }
            auto *graph = design.findGraph(graphName);
            if (graph != nullptr && graphHasOpKind(*graph, kind))
            {
                return graph;
            }
        }
        return nullptr;
    }

    wolvrix::lib::grh::Graph *findGraphWithPrefixAndOpSymbol(wolvrix::lib::grh::Design &design,
                                                             std::string_view prefix,
                                                             std::string_view symbol)
    {
        for (const auto &graphName : design.graphOrder())
        {
            if (graphName.rfind(prefix, 0) != 0)
            {
                continue;
            }
            auto *graph = design.findGraph(graphName);
            if (graph != nullptr && graphHasOpSymbol(*graph, symbol))
            {
                return graph;
            }
        }
        return nullptr;
    }

    std::size_t countOpSymbolInGraphsWithPrefix(wolvrix::lib::grh::Design &design,
                                                 std::string_view prefix,
                                                 std::string_view symbol)
    {
        std::size_t count = 0;
        for (const auto &graphName : design.graphOrder())
        {
            if (graphName.rfind(prefix, 0) != 0)
            {
                continue;
            }
            auto *graph = design.findGraph(graphName);
            if (graph == nullptr)
            {
                continue;
            }
            for (const auto opId : graph->operations())
            {
                if (opId.valid() && graph->getOperation(opId).symbolText() == symbol)
                {
                    ++count;
                }
            }
        }
        return count;
    }

} // namespace

int main()
{
    // Exercise the parallel inversion and the phase-B consistency checks.
    // All sinks share the whole chain and each has one private data op.
    for (const uint32_t parts : {1u, 4u})
    {
        constexpr uint32_t sinkCount = 512, depth = 512;
        wolvrix::lib::grh::Design design;
        populateBasicRepcutDesign(design, "fanout", 8, sinkCount, depth);
        RepcutReplayAssignment replay;
        for (uint32_t i = 0; i < sinkCount; ++i) replay.atomPartitions.push_back(i % parts);
        SessionStore session;
        session.emplace("fanout.repcut.replay_assignment",
                        std::make_unique<SessionSlotValue<RepcutReplayAssignment>>(std::move(replay)));
        RepcutOptions opts;
        opts.path = "fanout";
        opts.partitionCount = parts;
        opts.partitioner = "assignment-replay";
        opts.fastReplayMaterializeOnly = false;
        PassManager mgr;
        mgr.options().session = &session;
        mgr.addPass(std::make_unique<RepcutPass>(opts));
        PassDiagnostics diags;
        if (!mgr.run(design, diags).success || diags.hasError())
            return fail("fanout cone indexing failed");
        const std::string prefix = "fanout_repcut_part";
        if (countOpSymbolInGraphsWithPrefix(design, prefix, "shared_add") != parts ||
            countOpSymbolInGraphsWithPrefix(design, prefix, "shared_add_" + std::to_string(depth - 1)) != parts ||
            countOpSymbolInGraphsWithPrefix(design, prefix, "sink_add_0") != 1)
            return fail("incorrect shared or private ownership after cone indexing");
    }
    // Each pair of sinks revisits one shared cone. Exercise both the high
    // bit of the replay mask and the wider PartitionSet path.
    for (const uint32_t parts : {64u, 65u})
    {
        wolvrix::lib::grh::Design sharedDesign;
        populateBasicRepcutDesign(sharedDesign, "shared_cone");
        RepcutReplayAssignment replay;
        const uint32_t last = parts - 1;
        replay.atomPartitions = {last, 0, last, 1, 0, 1};
        SessionStore session;
        session.emplace("shared_cone.repcut.replay_assignment",
                        std::make_unique<SessionSlotValue<RepcutReplayAssignment>>(std::move(replay)));
        RepcutOptions opts;
        opts.path = "shared_cone";
        opts.partitionCount = parts;
        opts.partitioner = "assignment-replay";
        opts.fastReplayMaterializeOnly = true;
        PassManager mgr;
        mgr.options().session = &session;
        mgr.addPass(std::make_unique<RepcutPass>(opts));
        PassDiagnostics diags;
        if (!mgr.run(sharedDesign, diags).success || diags.hasError())
            return fail("shared cone replay failed for " + std::to_string(parts) + " partitions");
        const std::string prefix = "shared_cone_repcut_part";
        if (countOpSymbolInGraphsWithPrefix(sharedDesign, prefix, "shared_add") != 3)
            return fail("shared cone must be cloned exactly once per consuming partition");
        for (const auto id : {0u, 1u, last})
        {
            const auto *part = sharedDesign.findGraph(prefix + std::to_string(id));
            if (!part || !graphHasOpSymbol(*part, "shared_add"))
                return fail("missing shared cone in consuming partition");
        }
    }
#if !WOLVRIX_HAVE_MT_KAHYPAR
    std::cout << "[repcut-tests] mt-kahypar backend unavailable, skip test.\n";
    return 0;
#else
    wolvrix::lib::grh::Design design;
    populateBasicRepcutDesign(design, "top");

    const std::filesystem::path outDir = std::filesystem::path(WOLF_SV_TEST_ARTIFACT_DIR) / "repcut_test";
    std::error_code ec;
    std::filesystem::create_directories(outDir, ec);
    if (ec)
    {
        return fail("failed to create output directory: " + outDir.string());
    }

    PassManager manager;
    manager.options().verbosity = PassVerbosity::Info;
    RepcutOptions options;
    options.path = "top";
    options.partitionCount = 2;
    options.imbalanceFactor = 1.0;
    options.workDir = outDir.string();
    options.partitioner = "mt-kahypar";
    options.mtKaHyParPreset = "quality";
    options.mtKaHyParThreads = 0;
    options.keepIntermediateFiles = true;
    manager.addPass(std::make_unique<RepcutPass>(options));

    wolvrix::lib::grh::Design deterministicDesign1;
    wolvrix::lib::grh::Design deterministicDesign2;
    populateBasicRepcutDesign(deterministicDesign1, "top_repeat");
    populateBasicRepcutDesign(deterministicDesign2, "top_repeat");

    const std::filesystem::path deterministicOutDir1 = outDir / "deterministic_run1";
    const std::filesystem::path deterministicOutDir2 = outDir / "deterministic_run2";
    std::filesystem::create_directories(deterministicOutDir1, ec);
    std::filesystem::create_directories(deterministicOutDir2, ec);
    if (ec)
    {
        return fail("failed to create deterministic output directories under: " + outDir.string());
    }

    RepcutOptions deterministicOptions;
    deterministicOptions.path = "top_repeat";
    deterministicOptions.partitionCount = 2;
    deterministicOptions.imbalanceFactor = 1.0;
    deterministicOptions.partitioner = "mt-kahypar";
    deterministicOptions.mtKaHyParPreset = "quality";
    deterministicOptions.mtKaHyParThreads = 0;
    deterministicOptions.keepIntermediateFiles = true;

    auto runDeterministicCapture = [&](wolvrix::lib::grh::Design &currentDesign,
                                       const std::filesystem::path &currentOutDir,
                                       std::vector<std::string> &logs) -> int {
        PassManager currentManager;
        currentManager.options().verbosity = PassVerbosity::Info;
        currentManager.options().logLevel = wolvrix::lib::LogLevel::Info;
        currentManager.options().logSink = [&](wolvrix::lib::LogLevel, std::string_view, std::string_view message) {
            logs.emplace_back(message);
        };

        RepcutOptions currentOptions = deterministicOptions;
        if (currentOutDir == deterministicOutDir2)
        {
            currentOptions.costModel = RepcutCostModel::kLegacy;
        }
        currentOptions.workDir = currentOutDir.string();
        currentManager.addPass(std::make_unique<RepcutPass>(currentOptions));

        PassDiagnostics currentDiags;
        PassManagerResult currentResult{};
        try
        {
            currentResult = currentManager.run(currentDesign, currentDiags);
        }
        catch (const std::exception &ex)
        {
            return fail(std::string("deterministic repcut exception: ") + ex.what());
        }
        if (!currentResult.success && !currentDiags.hasError())
        {
            return fail("deterministic repcut reported failure without diagnostics");
        }
        return 0;
    };

    std::vector<std::string> deterministicLogs1;
    std::vector<std::string> deterministicLogs2;
    if (const int rc = runDeterministicCapture(deterministicDesign1, deterministicOutDir1, deterministicLogs1); rc != 0)
    {
        return rc;
    }
    if (const int rc = runDeterministicCapture(deterministicDesign2, deterministicOutDir2, deterministicLogs2); rc != 0)
    {
        return rc;
    }

    bool sawDeterministicOverride = false;
    for (const auto &message : deterministicLogs1)
    {
        if (message.find("effective_preset_token=deterministic-quality") != std::string::npos &&
            message.find("overridden=true") != std::string::npos)
        {
            sawDeterministicOverride = true;
            break;
        }
    }
    if (!sawDeterministicOverride)
    {
        return fail("expected quality preset to be resolved to deterministic-quality");
    }

    const std::filesystem::path deterministicPart1 =
        findNativePartitionFile(deterministicOutDir1, "top_repeat_repcut_k2.hgr.part");
    const std::filesystem::path deterministicPart2 =
        findNativePartitionFile(deterministicOutDir2, "top_repeat_repcut_k2.hgr.part");
    if (deterministicPart1.empty() || deterministicPart2.empty())
    {
        return fail("expected deterministic repcut runs to emit native partition files");
    }
    if (readFile(deterministicPart1) != readFile(deterministicPart2))
    {
        return fail("expected repeated repcut runs to emit identical mt-kahypar partition files");
    }
    const auto defaultHgr = readFile(deterministicOutDir1 / "top_repeat_repcut_k2.hgr");
    if (defaultHgr.empty() || defaultHgr != readFile(deterministicOutDir2 / "top_repeat_repcut_k2.hgr"))
    {
        return fail("default and explicit legacy must emit identical HGR weights");
    }

    for (const auto weightMode : {RepcutWeightMode::kBaseline, RepcutWeightMode::kClosureAware})
    {
        std::string legacyHgr;
        for (const auto costModel : {RepcutCostModel::kLegacy,
                                    RepcutCostModel::kVerilatorV1,
                                    RepcutCostModel::kVerilatorLoweredV1,
                                    RepcutCostModel::kGrhsimV1})
        {
            wolvrix::lib::grh::Design costDesign;
            populateBasicRepcutDesign(costDesign, "top_wide", 256);
            RepcutOptions costOptions = deterministicOptions;
            costOptions.path = "top_wide";
            costOptions.weightMode = weightMode;
            costOptions.costModel = costModel;
            const auto costOutDir = outDir / (weightMode == RepcutWeightMode::kBaseline ?
                                                 "cost_baseline" : "cost_closure") /
                                    std::string(repcutCostModelName(costModel));
            std::filesystem::create_directories(costOutDir);
            costOptions.workDir = costOutDir.string();
            PassManager costManager;
            costManager.options().verbosity = PassVerbosity::Info;
            costManager.addPass(std::make_unique<RepcutPass>(costOptions));
            PassDiagnostics costDiags;
            const auto costResult = costManager.run(costDesign, costDiags);
            const auto *costStats = findRepcutStatsDiagnostic(costDiags);
            const auto modelField = "\"cost_model\":\"" + std::string(repcutCostModelName(costModel)) + "\"";
            if (!costResult.success || !costResult.changed || costDiags.hasError() || costStats == nullptr ||
                costStats->find(modelField) == std::string::npos ||
                costStats->find("\"cost_model_legacy_fallback_op_count\":") == std::string::npos)
            {
                return fail("cost-model integration or diagnostics failed");
            }
            if (weightMode == RepcutWeightMode::kClosureAware &&
                costStats->find("\"exact_referenced_closure_weight\":") == std::string::npos)
            {
                return fail("cost model did not reach closure-aware diagnostics");
            }
            const auto hgr = readFile(costOutDir / "top_wide_repcut_k2.hgr");
            if (hgr.empty())
                return fail("cost-model integration missing HGR");
            if (costModel == RepcutCostModel::kLegacy)
                legacyHgr = hgr;
            else if (hgr == legacyHgr)
                return fail("wide fixture must exercise backend-specific solver weights");
        }
    }

    wolvrix::lib::grh::Design closureAwareDesign;
    populateBasicRepcutDesign(closureAwareDesign, "top_closure_aware");
    const std::filesystem::path closureAwareOutDir = outDir / "closure_aware";
    std::filesystem::create_directories(closureAwareOutDir, ec);
    if (ec)
    {
        return fail("failed to create closure-aware output directory");
    }

    PassManager closureAwareManager;
    closureAwareManager.options().verbosity = PassVerbosity::Info;
    RepcutOptions closureAwareOptions = deterministicOptions;
    closureAwareOptions.path = "top_closure_aware";
    closureAwareOptions.workDir = closureAwareOutDir.string();
    closureAwareOptions.weightMode = RepcutWeightMode::kClosureAware;
    closureAwareManager.addPass(std::make_unique<RepcutPass>(closureAwareOptions));

    PassDiagnostics closureAwareDiags;
    PassManagerResult closureAwareResult{};
    try
    {
        closureAwareResult = closureAwareManager.run(closureAwareDesign, closureAwareDiags);
    }
    catch (const std::exception &ex)
    {
        return fail(std::string("closure-aware repcut exception: ") + ex.what());
    }
    if (!closureAwareResult.success || closureAwareDiags.hasError() || !closureAwareResult.changed)
    {
        return fail("closure-aware repcut failed unexpectedly");
    }
    const std::string *closureAwareStats = findRepcutStatsDiagnostic(closureAwareDiags);
    if (closureAwareStats == nullptr ||
        closureAwareStats->find("\"weight_mode\":\"closure-aware\"") == std::string::npos ||
        closureAwareStats->find("\"closure_weight_stats\":{") == std::string::npos ||
        closureAwareStats->find("\"partition_refine_stats\":{") == std::string::npos ||
        closureAwareStats->find("\"round_count\":") == std::string::npos ||
        closureAwareStats->find("\"partition_loads\":[") == std::string::npos ||
        closureAwareStats->find("\"exact_referenced_closure_weight\":") == std::string::npos)
    {
        return fail("closure-aware repcut stats schema is incomplete");
    }
    const std::filesystem::path closureAwarePartition =
        closureAwareOutDir / "top_closure_aware_repcut_k2.hgr.closure-aware.part2";
    if (!std::filesystem::is_regular_file(closureAwarePartition))
    {
        return fail("closure-aware repcut missing effective partition file");
    }

    // A wide stored value feeding a cheap terminal slice must be accounted at
    // its final destination. Replay supplies an independent statistics oracle.
    const auto populateInitialDesign = [](wolvrix::lib::grh::Design &target) {
        populateBasicRepcutDesign(target, "top_initial", 8192);
        auto &graph = *target.findGraph("top_initial");
        for (int i = 0; i < 6; ++i)
        {
            const auto suffix = std::to_string(i);
            const auto read = graph.createOperation(wolvrix::lib::grh::OperationKind::kLatchReadPort,
                                                     graph.internSymbol("read_" + suffix));
            graph.setAttr(read, "latchSymbol", "lat_" + suffix);
            const auto stored = makeValue(graph, "stored_" + suffix, 8192);
            graph.addResult(read, stored);
            const auto slice = graph.createOperation(wolvrix::lib::grh::OperationKind::kSliceStatic,
                                                      graph.internSymbol("slice_" + suffix));
            graph.addOperand(slice, stored);
            graph.setAttr(slice, "sliceStart", static_cast<int64_t>(0));
            graph.setAttr(slice, "sliceEnd", static_cast<int64_t>(7));
            const auto output = makeValue(graph, "out_" + suffix, 8);
            graph.addResult(slice, output);
            graph.bindOutputPort("out_" + suffix, output);
        }
    };
    wolvrix::lib::grh::Design initialDesign;
    populateInitialDesign(initialDesign);
    RepcutOptions initialOptions = closureAwareOptions;
    initialOptions.path = "top_initial";
    initialOptions.workDir = (outDir / "initial").string();
    initialOptions.imbalanceFactor = 0.05;
    initialOptions.costModel = RepcutCostModel::kGrhsimV1;
    initialOptions.initialAssignment = "grhsim-terminal-v1";
    PassManager initialManager;
    initialManager.options().verbosity = PassVerbosity::Info;
    initialManager.addPass(std::make_unique<RepcutPass>(initialOptions));
    PassDiagnostics initialDiags;
    if (!initialManager.run(initialDesign, initialDiags).success ||
        !diagnosticsContain(initialDiags, "\"strategy\":\"grhsim-terminal-v1\",\"applied\":true") ||
        !diagnosticsContain(initialDiags, "\"deferred_atoms\":6"))
    {
        for (const auto &diag : initialDiags.messages()) std::cerr << diag.message << '\n';
        return fail("initial assignment production integration did not place terminal readers");
    }
    const auto *initialStats = findRepcutStatsDiagnostic(initialDiags);
    if (!initialStats || initialStats->find("\"assignment_scope\":\"solver_reference\"") == std::string::npos)
        return fail("initial assignment must distinguish reference refinement from final statistics");

    const auto replayDir = outDir / "initial_replay";
    std::filesystem::create_directories(replayDir);
    std::ifstream labels(std::filesystem::path(initialOptions.workDir) /
                         "top_initial_repcut_k2.hgr.closure-aware.part2");
    RepcutReplayAssignment replay;
    uint32_t label;
    while (labels >> label) replay.atomPartitions.push_back(label);
    SessionStore replaySession;
    replaySession.emplace("top_initial.repcut.replay_assignment",
        std::make_unique<SessionSlotValue<RepcutReplayAssignment>>(std::move(replay)));
    wolvrix::lib::grh::Design replayDesign;
    populateInitialDesign(replayDesign);
    auto replayOptions = initialOptions;
    replayOptions.initialAssignment = "solver";
    replayOptions.partitioner = "assignment-replay";
    replayOptions.workDir = replayDir.string();
    PassManager replayManager;
    replayManager.options().verbosity = PassVerbosity::Info;
    replayManager.options().session = &replaySession;
    replayManager.addPass(std::make_unique<RepcutPass>(replayOptions));
    PassDiagnostics replayDiags;
    if (!replayManager.run(replayDesign, replayDiags).success)
        return fail("initial assignment statistics replay failed");
    const auto *replayStats = findRepcutStatsDiagnostic(replayDiags);
    const auto unsignedFields = [](const std::string &json, std::string_view field) {
        std::vector<uint64_t> values;
        const std::string key = "\"" + std::string(field) + "\":";
        std::size_t offset = 0;
        while ((offset = json.find(key, offset)) != std::string::npos)
        {
            offset += key.size();
            values.push_back(std::stoull(json.substr(offset)));
        }
        return values;
    };
    if (!replayStats) return fail("initial assignment statistics replay has no report");
    for (const auto field : {"exact_partition_load_sum", "exact_partition_load_max",
                             "exact_referenced_closure_weight"})
        if (unsignedFields(*initialStats, field).empty() ||
            unsignedFields(*initialStats, field) != unsignedFields(*replayStats, field))
            return fail("initial assignment final closure statistics disagree with independent replay");

    PassDiagnostics diags;
    PassManagerResult result{};
    try
    {
        result = manager.run(design, diags);
    }
    catch (const std::exception &ex)
    {
        return fail(std::string("exception during repcut run: ") + ex.what());
    }

    const std::filesystem::path nativePartFile = findNativePartitionFile(outDir, "top_repcut_k2.hgr.part");
    if (nativePartFile.empty())
    {
        return fail("expected native mt-kahypar partition output file");
    }
    if (!result.success || diags.hasError())
    {
        bool hasExpectedDiagnostic = false;
        for (const auto &diag : diags.messages())
        {
            if (diag.message.find("repcut phase-e: detected forbidden cross-partition values") != std::string::npos ||
                diag.message.find("repcut phase-e: detected memory-read cross-partition usage") != std::string::npos)
            {
                hasExpectedDiagnostic = true;
                break;
            }
        }
        if (!hasExpectedDiagnostic)
        {
            return fail("repcut failed without explicit phase-e cross-partition diagnostic");
        }
        return 0;
    }

    if (!result.changed)
    {
        return fail("expected repcut pass to report graph changes");
    }

    const std::string *stats = findRepcutStatsDiagnostic(diags);
    if (stats == nullptr ||
        stats->find("\"cost_model\":\"legacy\"") == std::string::npos ||
        stats->find("\"partition_static_features\":[") == std::string::npos ||
        stats->find("\"part_name\":\"part_0\"") == std::string::npos ||
        stats->find("\"op_kind_counts\":{") == std::string::npos ||
        stats->find("\"width_bucket_counts\":{") == std::string::npos)
    {
        return fail("repcut stats missing canonical partition static feature fields");
    }

    wolvrix::lib::grh::Graph *newTop = design.findGraph("top");
    if (!newTop)
    {
        return fail("top graph missing after repcut");
    }

    std::size_t instanceCount = 0;
    for (const auto opId : newTop->operations())
    {
        if (newTop->getOperation(opId).kind() == wolvrix::lib::grh::OperationKind::kInstance)
        {
            ++instanceCount;
        }
    }
    if (instanceCount < 1)
    {
        return fail("expected at least one partition instance in reconstructed top");
    }

    if (!hasGraphWithPrefix(design, "top_repcut_part0"))
    {
        return fail("expected partition graph with top_repcut_part0 prefix");
    }

    // Regression: read-only register (initValue-only, no write port) must still
    // get a stable partition owner so reconstructed inputs can be fully mapped.
    wolvrix::lib::grh::Design readOnlyDesign;
    wolvrix::lib::grh::Graph &readOnlyGraph = readOnlyDesign.createGraph("top_read_only_reg");
    readOnlyDesign.markAsTop("top_read_only_reg");

    const auto roIn = makeValue(readOnlyGraph, "in_data", 32, false);
    const auto roEn = makeValue(readOnlyGraph, "en", 1, false);
    readOnlyGraph.bindInputPort("in_data", roIn);
    readOnlyGraph.bindInputPort("en", roEn);

    const auto roRegDecl =
        readOnlyGraph.createOperation(wolvrix::lib::grh::OperationKind::kRegister,
                                      readOnlyGraph.internSymbol("random_bits"));
    readOnlyGraph.setAttr(roRegDecl, "width", static_cast<int64_t>(32));
    readOnlyGraph.setAttr(roRegDecl, "isSigned", false);
    readOnlyGraph.setAttr(roRegDecl, "initValue", std::string("$random"));

    const auto roRead =
        readOnlyGraph.createOperation(wolvrix::lib::grh::OperationKind::kRegisterReadPort,
                                      readOnlyGraph.internSymbol("random_bits_rd"));
    const auto roReadValue = makeValue(readOnlyGraph, "random_bits_rd_v", 32, false);
    readOnlyGraph.addResult(roRead, roReadValue);
    readOnlyGraph.setAttr(roRead, "regSymbol", std::string("random_bits"));

    const auto roData = makeValue(readOnlyGraph, "lat_data", 32, false);
    makeBinaryOp(readOnlyGraph, wolvrix::lib::grh::OperationKind::kAdd,
                 "lat_data_add", roReadValue, roIn, roData);

    const auto roLatchDecl =
        readOnlyGraph.createOperation(wolvrix::lib::grh::OperationKind::kLatch,
                                      readOnlyGraph.internSymbol("ro_lat"));
    readOnlyGraph.setAttr(roLatchDecl, "width", static_cast<int64_t>(32));
    readOnlyGraph.setAttr(roLatchDecl, "isSigned", false);

    const auto roLatchWrite =
        readOnlyGraph.createOperation(wolvrix::lib::grh::OperationKind::kLatchWritePort,
                                      readOnlyGraph.internSymbol("ro_lat_wr"));
    readOnlyGraph.addOperand(roLatchWrite, roEn);
    readOnlyGraph.addOperand(roLatchWrite, roData);
    readOnlyGraph.setAttr(roLatchWrite, "latchSymbol", std::string("ro_lat"));

    const std::filesystem::path roOutDir =
        std::filesystem::path(WOLF_SV_TEST_ARTIFACT_DIR) / "repcut_test_read_only_reg";
    std::filesystem::create_directories(roOutDir, ec);
    if (ec)
    {
        return fail("failed to create output directory: " + roOutDir.string());
    }

    PassManager roManager;
    roManager.options().verbosity = PassVerbosity::Info;
    RepcutOptions roOptions;
    roOptions.path = "top_read_only_reg";
    roOptions.partitionCount = 2;
    roOptions.imbalanceFactor = 1.0;
    roOptions.workDir = roOutDir.string();
    roOptions.partitioner = "mt-kahypar";
    roOptions.mtKaHyParPreset = "quality";
    roOptions.mtKaHyParThreads = 0;
    roOptions.keepIntermediateFiles = true;
    roManager.addPass(std::make_unique<RepcutPass>(roOptions));

    PassDiagnostics roDiags;
    PassManagerResult roResult{};
    try
    {
        roResult = roManager.run(readOnlyDesign, roDiags);
    }
    catch (const std::exception &ex)
    {
        return fail(std::string("read-only register repcut exception: ") + ex.what());
    }

    if (!roResult.success || roDiags.hasError())
    {
        return fail("read-only register repcut failed unexpectedly");
    }
    if (!roResult.changed)
    {
        return fail("read-only register repcut expected graph changes");
    }
    if (readOnlyDesign.findGraph("top_read_only_reg") == nullptr)
    {
        return fail("read-only register top graph missing after repcut");
    }

    const std::string *roStats = findRepcutStatsDiagnostic(roDiags);
    if (roStats == nullptr)
    {
        return fail("read-only register repcut missing stats artifact");
    }
    if (roStats->find("\"weight_partition_stats\":{") == std::string::npos)
    {
        return fail("read-only register repcut missing weight_partition_stats");
    }
    if (roStats->find("\"original_total_weight\":") == std::string::npos)
    {
        return fail("read-only register repcut missing original_total_weight");
    }
    if (roStats->find("\"max_partition_weight\":") == std::string::npos)
    {
        return fail("read-only register repcut missing max_partition_weight");
    }
    if (roStats->find("\"avg_partition_weight\":") == std::string::npos)
    {
        return fail("read-only register repcut missing avg_partition_weight");
    }
    if (roStats->find("\"original_over_max_weight_ratio\":") == std::string::npos)
    {
        return fail("read-only register repcut missing original_over_max_weight_ratio");
    }
    if (roStats->find("\"original_over_avg_weight_ratio\":") == std::string::npos)
    {
        return fail("read-only register repcut missing original_over_avg_weight_ratio");
    }
    if (roStats->find("\"max_partition_weight_fraction_of_original\":") == std::string::npos)
    {
        return fail("read-only register repcut missing max_partition_weight_fraction_of_original");
    }
    if (roStats->find("\"avg_partition_weight_fraction_of_original\":") == std::string::npos)
    {
        return fail("read-only register repcut missing avg_partition_weight_fraction_of_original");
    }
    if (roStats->find("\"partition_static_features\":[") == std::string::npos)
    {
        return fail("read-only register repcut missing partition_static_features");
    }
    if (roStats->find("\"weight\":") == std::string::npos)
    {
        return fail("read-only register repcut missing per-partition weight entries");
    }

    // Regression: effect sinks should be handled directly by repcut without
    // strip-debug pre-processing, and hierarchical ops should still be
    // rejected by repcut guard.
    wolvrix::lib::grh::Design effectDesign;
    wolvrix::lib::grh::Graph &effectGraph = effectDesign.createGraph("top_effect_sink");
    effectDesign.markAsTop("top_effect_sink");

    const auto effA = makeValue(effectGraph, "a", 32, false);
    const auto effB = makeValue(effectGraph, "b", 32, false);
    const auto effEn = makeValue(effectGraph, "en", 1, false);
    effectGraph.bindInputPort("a", effA);
    effectGraph.bindInputPort("b", effB);
    effectGraph.bindInputPort("en", effEn);

    const auto dpiImport =
        effectGraph.createOperation(wolvrix::lib::grh::OperationKind::kDpicImport,
                                    effectGraph.internSymbol("dpi_func"));
    effectGraph.setAttr(dpiImport, "argsDirection", std::vector<std::string>{"input"});
    effectGraph.setAttr(dpiImport, "argsWidth", std::vector<int64_t>{32});
    effectGraph.setAttr(dpiImport, "argsName", std::vector<std::string>{"lhs"});
    effectGraph.setAttr(dpiImport, "argsSigned", std::vector<bool>{false});
    effectGraph.setAttr(dpiImport, "argsType", std::vector<std::string>{"logic"});
    effectGraph.setAttr(dpiImport, "hasReturn", true);
    effectGraph.setAttr(dpiImport, "returnWidth", static_cast<int64_t>(32));
    effectGraph.setAttr(dpiImport, "returnSigned", false);
    effectGraph.setAttr(dpiImport, "returnType", std::string("logic"));

    const auto dpiImportVoid =
        effectGraph.createOperation(wolvrix::lib::grh::OperationKind::kDpicImport,
                                    effectGraph.internSymbol("dpi_func_void"));
    effectGraph.setAttr(dpiImportVoid, "argsDirection", std::vector<std::string>{"input"});
    effectGraph.setAttr(dpiImportVoid, "argsWidth", std::vector<int64_t>{32});
    effectGraph.setAttr(dpiImportVoid, "argsName", std::vector<std::string>{"rhs"});
    effectGraph.setAttr(dpiImportVoid, "argsSigned", std::vector<bool>{false});
    effectGraph.setAttr(dpiImportVoid, "argsType", std::vector<std::string>{"logic"});
    effectGraph.setAttr(dpiImportVoid, "hasReturn", false);

    const auto dpiImportVoidOutput =
        effectGraph.createOperation(wolvrix::lib::grh::OperationKind::kDpicImport,
                                    effectGraph.internSymbol("dpi_func_void_output"));
    effectGraph.setAttr(dpiImportVoidOutput, "argsDirection", std::vector<std::string>{"input", "output"});
    effectGraph.setAttr(dpiImportVoidOutput, "argsWidth", std::vector<int64_t>{32, 32});
    effectGraph.setAttr(dpiImportVoidOutput, "argsName", std::vector<std::string>{"lhs", "data"});
    effectGraph.setAttr(dpiImportVoidOutput, "argsSigned", std::vector<bool>{false, false});
    effectGraph.setAttr(dpiImportVoidOutput, "argsType", std::vector<std::string>{"logic", "logic"});
    effectGraph.setAttr(dpiImportVoidOutput, "hasReturn", false);

    const auto dpiImportVoidInout =
        effectGraph.createOperation(wolvrix::lib::grh::OperationKind::kDpicImport,
                                    effectGraph.internSymbol("dpi_func_void_inout"));
    effectGraph.setAttr(dpiImportVoidInout, "argsDirection", std::vector<std::string>{"inout"});
    effectGraph.setAttr(dpiImportVoidInout, "argsWidth", std::vector<int64_t>{32});
    effectGraph.setAttr(dpiImportVoidInout, "argsName", std::vector<std::string>{"state"});
    effectGraph.setAttr(dpiImportVoidInout, "argsSigned", std::vector<bool>{false});
    effectGraph.setAttr(dpiImportVoidInout, "argsType", std::vector<std::string>{"logic"});
    effectGraph.setAttr(dpiImportVoidInout, "hasReturn", false);

    const auto dpiImportVoidOutputUnused =
        effectGraph.createOperation(wolvrix::lib::grh::OperationKind::kDpicImport,
                                    effectGraph.internSymbol("dpi_func_void_output_unused"));
    effectGraph.setAttr(dpiImportVoidOutputUnused, "argsDirection", std::vector<std::string>{"input", "output"});
    effectGraph.setAttr(dpiImportVoidOutputUnused, "argsWidth", std::vector<int64_t>{32, 32});
    effectGraph.setAttr(dpiImportVoidOutputUnused, "argsName", std::vector<std::string>{"lhs", "data"});
    effectGraph.setAttr(dpiImportVoidOutputUnused, "argsSigned", std::vector<bool>{false, false});
    effectGraph.setAttr(dpiImportVoidOutputUnused, "argsType", std::vector<std::string>{"logic", "logic"});
    effectGraph.setAttr(dpiImportVoidOutputUnused, "hasReturn", false);

    const auto dpiImportVoidInoutUnused =
        effectGraph.createOperation(wolvrix::lib::grh::OperationKind::kDpicImport,
                                    effectGraph.internSymbol("dpi_func_void_inout_unused"));
    effectGraph.setAttr(dpiImportVoidInoutUnused, "argsDirection", std::vector<std::string>{"inout"});
    effectGraph.setAttr(dpiImportVoidInoutUnused, "argsWidth", std::vector<int64_t>{32});
    effectGraph.setAttr(dpiImportVoidInoutUnused, "argsName", std::vector<std::string>{"state"});
    effectGraph.setAttr(dpiImportVoidInoutUnused, "argsSigned", std::vector<bool>{false});
    effectGraph.setAttr(dpiImportVoidInoutUnused, "argsType", std::vector<std::string>{"logic"});
    effectGraph.setAttr(dpiImportVoidInoutUnused, "hasReturn", false);

    const auto dpiCall =
        effectGraph.createOperation(wolvrix::lib::grh::OperationKind::kDpicCall,
                                    effectGraph.internSymbol("dpi_call"));
    effectGraph.addOperand(dpiCall, effEn);
    effectGraph.addOperand(dpiCall, effA);
    effectGraph.addOperand(dpiCall, effEn);
    effectGraph.setAttr(dpiCall, "targetImportSymbol", std::string("dpi_func"));
    effectGraph.setAttr(dpiCall, "eventEdge", std::vector<std::string>{"posedge"});
    effectGraph.setAttr(dpiCall, "inArgName", std::vector<std::string>{"lhs"});
    effectGraph.setAttr(dpiCall, "outArgName", std::vector<std::string>{});
    effectGraph.setAttr(dpiCall, "hasReturn", true);
    const auto dpiRes = makeValue(effectGraph, "dpi_res", 32, false);
    effectGraph.addResult(dpiCall, dpiRes);

    const auto dpiCallVoid =
        effectGraph.createOperation(wolvrix::lib::grh::OperationKind::kDpicCall,
                                    effectGraph.internSymbol("dpi_call_void"));
    effectGraph.addOperand(dpiCallVoid, effEn);
    effectGraph.addOperand(dpiCallVoid, effB);
    effectGraph.addOperand(dpiCallVoid, effEn);
    effectGraph.setAttr(dpiCallVoid, "targetImportSymbol", std::string("dpi_func_void"));
    effectGraph.setAttr(dpiCallVoid, "eventEdge", std::vector<std::string>{"posedge"});
    effectGraph.setAttr(dpiCallVoid, "inArgName", std::vector<std::string>{"rhs"});
    effectGraph.setAttr(dpiCallVoid, "outArgName", std::vector<std::string>{});
    effectGraph.setAttr(dpiCallVoid, "hasReturn", false);

    const auto dpiCallVoidOutput =
        effectGraph.createOperation(wolvrix::lib::grh::OperationKind::kDpicCall,
                                    effectGraph.internSymbol("dpi_call_void_output"));
    effectGraph.addOperand(dpiCallVoidOutput, effEn);
    effectGraph.addOperand(dpiCallVoidOutput, effA);
    effectGraph.addOperand(dpiCallVoidOutput, effEn);
    effectGraph.setAttr(dpiCallVoidOutput, "targetImportSymbol", std::string("dpi_func_void_output"));
    effectGraph.setAttr(dpiCallVoidOutput, "eventEdge", std::vector<std::string>{"posedge"});
    effectGraph.setAttr(dpiCallVoidOutput, "inArgName", std::vector<std::string>{"lhs"});
    effectGraph.setAttr(dpiCallVoidOutput, "outArgName", std::vector<std::string>{"data"});
    effectGraph.setAttr(dpiCallVoidOutput, "hasReturn", false);
    const auto dpiVoidOutputRes = makeValue(effectGraph, "dpi_void_output_res", 32, false);
    effectGraph.addResult(dpiCallVoidOutput, dpiVoidOutputRes);

    const auto dpiCallVoidInout =
        effectGraph.createOperation(wolvrix::lib::grh::OperationKind::kDpicCall,
                                    effectGraph.internSymbol("dpi_call_void_inout"));
    effectGraph.addOperand(dpiCallVoidInout, effEn);
    effectGraph.addOperand(dpiCallVoidInout, effB);
    effectGraph.addOperand(dpiCallVoidInout, effEn);
    effectGraph.setAttr(dpiCallVoidInout, "targetImportSymbol", std::string("dpi_func_void_inout"));
    effectGraph.setAttr(dpiCallVoidInout, "eventEdge", std::vector<std::string>{"posedge"});
    effectGraph.setAttr(dpiCallVoidInout, "inArgName", std::vector<std::string>{});
    effectGraph.setAttr(dpiCallVoidInout, "outArgName", std::vector<std::string>{});
    effectGraph.setAttr(dpiCallVoidInout, "inoutArgName", std::vector<std::string>{"state"});
    effectGraph.setAttr(dpiCallVoidInout, "hasReturn", false);
    const auto dpiVoidInoutRes = makeValue(effectGraph, "dpi_void_inout_res", 32, false);
    effectGraph.addResult(dpiCallVoidInout, dpiVoidInoutRes);

    const auto dpiCallVoidOutputUnused =
        effectGraph.createOperation(wolvrix::lib::grh::OperationKind::kDpicCall,
                                    effectGraph.internSymbol("dpi_call_void_output_unused"));
    effectGraph.addOperand(dpiCallVoidOutputUnused, effEn);
    effectGraph.addOperand(dpiCallVoidOutputUnused, effA);
    effectGraph.addOperand(dpiCallVoidOutputUnused, effEn);
    effectGraph.setAttr(dpiCallVoidOutputUnused,
                        "targetImportSymbol",
                        std::string("dpi_func_void_output_unused"));
    effectGraph.setAttr(dpiCallVoidOutputUnused, "eventEdge", std::vector<std::string>{"posedge"});
    effectGraph.setAttr(dpiCallVoidOutputUnused, "inArgName", std::vector<std::string>{"lhs"});
    effectGraph.setAttr(dpiCallVoidOutputUnused, "outArgName", std::vector<std::string>{"data"});
    effectGraph.setAttr(dpiCallVoidOutputUnused, "hasReturn", false);
    const auto dpiVoidOutputUnusedRes = makeValue(effectGraph, "dpi_void_output_unused_res", 32, false);
    effectGraph.addResult(dpiCallVoidOutputUnused, dpiVoidOutputUnusedRes);

    const auto dpiCallVoidInoutUnused =
        effectGraph.createOperation(wolvrix::lib::grh::OperationKind::kDpicCall,
                                    effectGraph.internSymbol("dpi_call_void_inout_unused"));
    effectGraph.addOperand(dpiCallVoidInoutUnused, effEn);
    effectGraph.addOperand(dpiCallVoidInoutUnused, effB);
    effectGraph.addOperand(dpiCallVoidInoutUnused, effEn);
    effectGraph.setAttr(dpiCallVoidInoutUnused,
                        "targetImportSymbol",
                        std::string("dpi_func_void_inout_unused"));
    effectGraph.setAttr(dpiCallVoidInoutUnused, "eventEdge", std::vector<std::string>{"posedge"});
    effectGraph.setAttr(dpiCallVoidInoutUnused, "inArgName", std::vector<std::string>{});
    effectGraph.setAttr(dpiCallVoidInoutUnused, "outArgName", std::vector<std::string>{});
    effectGraph.setAttr(dpiCallVoidInoutUnused, "inoutArgName", std::vector<std::string>{"state"});
    effectGraph.setAttr(dpiCallVoidInoutUnused, "hasReturn", false);
    const auto dpiVoidInoutUnusedRes = makeValue(effectGraph, "dpi_void_inout_unused_res", 32, false);
    effectGraph.addResult(dpiCallVoidInoutUnused, dpiVoidInoutUnusedRes);

    const auto sysTask =
        effectGraph.createOperation(wolvrix::lib::grh::OperationKind::kSystemTask,
                                    effectGraph.internSymbol("sys_task"));
    effectGraph.addOperand(sysTask, dpiRes);
    effectGraph.setAttr(sysTask, "name", std::string("$display"));
    effectGraph.setAttr(sysTask, "hasReturn", false);

    const auto sysTaskRet =
        effectGraph.createOperation(wolvrix::lib::grh::OperationKind::kSystemTask,
                                    effectGraph.internSymbol("sys_task_ret"));
    effectGraph.addOperand(sysTaskRet, effEn);
    effectGraph.addOperand(sysTaskRet, effB);
    effectGraph.setAttr(sysTaskRet, "name", std::string("$ret_task"));
    effectGraph.setAttr(sysTaskRet, "hasReturn", true);
    const auto sysTaskRetRes = makeValue(effectGraph, "sys_task_ret_res", 32, false);
    effectGraph.addResult(sysTaskRet, sysTaskRetRes);

    const auto effData0 = makeValue(effectGraph, "lat_data0", 32, false);
    makeBinaryOp(effectGraph, wolvrix::lib::grh::OperationKind::kAdd,
                 "lat_add0", dpiRes, effA, effData0);

    const auto effLatch0 =
        effectGraph.createOperation(wolvrix::lib::grh::OperationKind::kLatch,
                                    effectGraph.internSymbol("lat0"));
    effectGraph.setAttr(effLatch0, "width", static_cast<int64_t>(32));
    effectGraph.setAttr(effLatch0, "isSigned", false);

    const auto effLatchWr0 =
        effectGraph.createOperation(wolvrix::lib::grh::OperationKind::kLatchWritePort,
                                    effectGraph.internSymbol("lat0_wr"));
    effectGraph.addOperand(effLatchWr0, effEn);
    effectGraph.addOperand(effLatchWr0, effData0);
    effectGraph.setAttr(effLatchWr0, "latchSymbol", std::string("lat0"));

    const auto effData1 = makeValue(effectGraph, "lat_data1", 32, false);
    makeBinaryOp(effectGraph, wolvrix::lib::grh::OperationKind::kSub,
                 "lat_sub1", effB, effA, effData1);

    const auto effLatch1 =
        effectGraph.createOperation(wolvrix::lib::grh::OperationKind::kLatch,
                                    effectGraph.internSymbol("lat1"));
    effectGraph.setAttr(effLatch1, "width", static_cast<int64_t>(32));
    effectGraph.setAttr(effLatch1, "isSigned", false);

    const auto effLatchWr1 =
        effectGraph.createOperation(wolvrix::lib::grh::OperationKind::kLatchWritePort,
                                    effectGraph.internSymbol("lat1_wr"));
    effectGraph.addOperand(effLatchWr1, effEn);
    effectGraph.addOperand(effLatchWr1, effData1);
    effectGraph.setAttr(effLatchWr1, "latchSymbol", std::string("lat1"));

    const auto effData2 = makeValue(effectGraph, "lat_data2", 32, false);
    makeBinaryOp(effectGraph, wolvrix::lib::grh::OperationKind::kAdd,
                 "lat_add2", sysTaskRetRes, effA, effData2);

    const auto effLatch2 =
        effectGraph.createOperation(wolvrix::lib::grh::OperationKind::kLatch,
                                    effectGraph.internSymbol("lat2"));
    effectGraph.setAttr(effLatch2, "width", static_cast<int64_t>(32));
    effectGraph.setAttr(effLatch2, "isSigned", false);

    const auto effLatchWr2 =
        effectGraph.createOperation(wolvrix::lib::grh::OperationKind::kLatchWritePort,
                                    effectGraph.internSymbol("lat2_wr"));
    effectGraph.addOperand(effLatchWr2, effEn);
    effectGraph.addOperand(effLatchWr2, effData2);
    effectGraph.setAttr(effLatchWr2, "latchSymbol", std::string("lat2"));

    const auto effData3 = makeValue(effectGraph, "lat_data3", 32, false);
    makeBinaryOp(effectGraph, wolvrix::lib::grh::OperationKind::kSub,
                 "lat_sub3", sysTaskRetRes, effB, effData3);

    const auto effLatch3 =
        effectGraph.createOperation(wolvrix::lib::grh::OperationKind::kLatch,
                                    effectGraph.internSymbol("lat3"));
    effectGraph.setAttr(effLatch3, "width", static_cast<int64_t>(32));
    effectGraph.setAttr(effLatch3, "isSigned", false);

    const auto effLatchWr3 =
        effectGraph.createOperation(wolvrix::lib::grh::OperationKind::kLatchWritePort,
                                    effectGraph.internSymbol("lat3_wr"));
    effectGraph.addOperand(effLatchWr3, effEn);
    effectGraph.addOperand(effLatchWr3, effData3);
    effectGraph.setAttr(effLatchWr3, "latchSymbol", std::string("lat3"));

    auto addEffectLatchSink = [&](int index,
                                  wolvrix::lib::grh::OperationKind kind,
                                  wolvrix::lib::grh::ValueId lhs,
                                  wolvrix::lib::grh::ValueId rhs) {
        const std::string suffix = std::to_string(index);
        const auto data = makeValue(effectGraph, "lat_data" + suffix, 32, false);
        makeBinaryOp(effectGraph, kind, "lat_data_op" + suffix, lhs, rhs, data);

        const std::string latchSymbol = "lat" + suffix;
        const auto latch = effectGraph.createOperation(wolvrix::lib::grh::OperationKind::kLatch,
                                                       effectGraph.internSymbol(latchSymbol));
        effectGraph.setAttr(latch, "width", static_cast<int64_t>(32));
        effectGraph.setAttr(latch, "isSigned", false);

        const auto write = effectGraph.createOperation(wolvrix::lib::grh::OperationKind::kLatchWritePort,
                                                       effectGraph.internSymbol(latchSymbol + "_wr"));
        effectGraph.addOperand(write, effEn);
        effectGraph.addOperand(write, data);
        effectGraph.setAttr(write, "latchSymbol", latchSymbol);
    };

    addEffectLatchSink(4, wolvrix::lib::grh::OperationKind::kAdd, dpiVoidOutputRes, effA);
    addEffectLatchSink(5, wolvrix::lib::grh::OperationKind::kSub, dpiVoidOutputRes, effB);
    addEffectLatchSink(6, wolvrix::lib::grh::OperationKind::kAdd, dpiVoidInoutRes, effA);
    addEffectLatchSink(7, wolvrix::lib::grh::OperationKind::kSub, dpiVoidInoutRes, effB);

    const std::filesystem::path effectOutDir =
        std::filesystem::path(WOLF_SV_TEST_ARTIFACT_DIR) / "repcut_test_effect_sink";
    std::filesystem::create_directories(effectOutDir, ec);
    if (ec)
    {
        return fail("failed to create output directory: " + effectOutDir.string());
    }

    PassManager effectManager;
    effectManager.options().verbosity = PassVerbosity::Info;
    RepcutOptions effectOptions;
    effectOptions.path = "top_effect_sink";
    effectOptions.partitionCount = 2;
    effectOptions.imbalanceFactor = 1.0;
    effectOptions.workDir = effectOutDir.string();
    effectOptions.partitioner = "mt-kahypar";
    effectOptions.mtKaHyParPreset = "quality";
    effectOptions.mtKaHyParThreads = 0;
    effectOptions.keepIntermediateFiles = true;
    effectOptions.scopeGeneratedOps = true;
    effectManager.addPass(std::make_unique<RepcutPass>(effectOptions));

    PassDiagnostics effectDiags;
    PassManagerResult effectResult{};
    try
    {
        effectResult = effectManager.run(effectDesign, effectDiags);
    }
    catch (const std::exception &ex)
    {
        return fail(std::string("effect-sink repcut exception: ") + ex.what());
    }

    if (!effectResult.success || effectDiags.hasError())
    {
        return fail("effect-sink repcut failed unexpectedly");
    }
    if (!effectResult.changed)
    {
        return fail("effect-sink repcut expected graph changes");
    }
    if (effectDesign.findGraph("top_effect_sink") == nullptr)
    {
        return fail("effect-sink top graph missing after repcut");
    }
    if (!hasGraphWithPrefix(effectDesign, "top_effect_sink_repcut_part0"))
    {
        return fail("expected partition graph for effect-sink repcut");
    }

    auto *returnedCallPart = findGraphWithPrefixAndOpSymbol(effectDesign, "top_effect_sink_repcut_part", "dpi_call");
    if (returnedCallPart == nullptr)
    {
        return fail("expected partition graph containing returned kDpicCall after effect-sink repcut");
    }
    // The source call is still addressable by its original symbol. New local operations
    // must not alias an anonymous source op in a different partition's PGO ledger.
    const auto helperSym = returnedCallPart->makeInternalOpSym();
    if (!returnedCallPart->symbolText(helperSym).starts_with("repcut_local_"))
    {
        return fail("post-cut helper is not scoped separately from the PGO source");
    }
    auto *sysTaskPart = findGraphWithPrefixAndOpSymbol(effectDesign, "top_effect_sink_repcut_part", "sys_task");
    if (sysTaskPart == nullptr)
    {
        return fail("expected partition graph containing dependent system task after effect-sink repcut");
    }
    auto *lat0Part = findGraphWithPrefixAndOpSymbol(effectDesign, "top_effect_sink_repcut_part", "lat0_wr");
    if (lat0Part == nullptr)
    {
        return fail("expected partition graph containing dependent latch sink after effect-sink repcut");
    }
    if (returnedCallPart != sysTaskPart || returnedCallPart != lat0Part)
    {
        return fail("returned kDpicCall and its dependent sinks should be merged into one ASC/partition");
    }
    if (!graphHasOpSymbol(*returnedCallPart, "dpi_func"))
    {
        return fail("returned kDpicCall partition missing matching kDpicImport after repcut");
    }
    auto *voidCallPart =
        findGraphWithPrefixAndOpSymbol(effectDesign, "top_effect_sink_repcut_part", "dpi_call_void");
    if (voidCallPart == nullptr)
    {
        return fail("expected partition graph containing no-return kDpicCall sink after effect-sink repcut");
    }
    if (!graphHasOpSymbol(*voidCallPart, "dpi_func_void"))
    {
        return fail("no-return kDpicCall partition missing matching kDpicImport after repcut");
    }

    auto *voidOutputCallPart =
        findGraphWithPrefixAndOpSymbol(effectDesign, "top_effect_sink_repcut_part", "dpi_call_void_output");
    auto *lat4Part = findGraphWithPrefixAndOpSymbol(effectDesign, "top_effect_sink_repcut_part", "lat4_wr");
    auto *lat5Part = findGraphWithPrefixAndOpSymbol(effectDesign, "top_effect_sink_repcut_part", "lat5_wr");
    if (voidOutputCallPart == nullptr || lat4Part == nullptr || lat5Part == nullptr)
    {
        return fail("expected void DPI output call and dependent latch sinks after effect-sink repcut");
    }
    if (voidOutputCallPart != lat4Part || voidOutputCallPart != lat5Part)
    {
        return fail("void DPI output call and its dependent sinks should be merged into one ASC/partition");
    }
    if (!graphHasOpSymbol(*voidOutputCallPart, "dpi_func_void_output"))
    {
        return fail("void DPI output call partition missing matching kDpicImport after repcut");
    }

    auto *voidInoutCallPart =
        findGraphWithPrefixAndOpSymbol(effectDesign, "top_effect_sink_repcut_part", "dpi_call_void_inout");
    auto *lat6Part = findGraphWithPrefixAndOpSymbol(effectDesign, "top_effect_sink_repcut_part", "lat6_wr");
    auto *lat7Part = findGraphWithPrefixAndOpSymbol(effectDesign, "top_effect_sink_repcut_part", "lat7_wr");
    if (voidInoutCallPart == nullptr || lat6Part == nullptr || lat7Part == nullptr)
    {
        return fail("expected void DPI inout call and dependent latch sinks after effect-sink repcut");
    }
    if (voidInoutCallPart != lat6Part || voidInoutCallPart != lat7Part)
    {
        return fail("void DPI inout call and its dependent sinks should be merged into one ASC/partition");
    }
    if (!graphHasOpSymbol(*voidInoutCallPart, "dpi_func_void_inout"))
    {
        return fail("void DPI inout call partition missing matching kDpicImport after repcut");
    }
    if (countOpSymbolInGraphsWithPrefix(effectDesign,
                                        "top_effect_sink_repcut_part",
                                        "dpi_call_void_output") != 1 ||
        countOpSymbolInGraphsWithPrefix(effectDesign,
                                        "top_effect_sink_repcut_part",
                                        "dpi_func_void_output") != 1 ||
        countOpSymbolInGraphsWithPrefix(effectDesign,
                                        "top_effect_sink_repcut_part",
                                        "dpi_call_void_inout") != 1 ||
        countOpSymbolInGraphsWithPrefix(effectDesign,
                                        "top_effect_sink_repcut_part",
                                        "dpi_func_void_inout") != 1)
    {
        return fail("consumed void DPI result producer/import should each be kept exactly once after repcut");
    }
    if (countOpSymbolInGraphsWithPrefix(effectDesign,
                                        "top_effect_sink_repcut_part",
                                        "dpi_call_void_output_unused") != 1 ||
        countOpSymbolInGraphsWithPrefix(effectDesign,
                                        "top_effect_sink_repcut_part",
                                        "dpi_func_void_output_unused") != 1 ||
        countOpSymbolInGraphsWithPrefix(effectDesign,
                                        "top_effect_sink_repcut_part",
                                        "dpi_call_void_inout_unused") != 1 ||
        countOpSymbolInGraphsWithPrefix(effectDesign,
                                        "top_effect_sink_repcut_part",
                                        "dpi_func_void_inout_unused") != 1)
    {
        return fail("unused void DPI result producer/import should each be kept exactly once after repcut");
    }

    auto *returnedSysTaskPart =
        findGraphWithPrefixAndOpSymbol(effectDesign, "top_effect_sink_repcut_part", "sys_task_ret");
    if (returnedSysTaskPart == nullptr)
    {
        return fail("expected partition graph containing returned kSystemTask after effect-sink repcut");
    }
    auto *lat2Part = findGraphWithPrefixAndOpSymbol(effectDesign, "top_effect_sink_repcut_part", "lat2_wr");
    if (lat2Part == nullptr)
    {
        return fail("expected partition graph containing first sink depending on returned kSystemTask");
    }
    auto *lat3Part = findGraphWithPrefixAndOpSymbol(effectDesign, "top_effect_sink_repcut_part", "lat3_wr");
    if (lat3Part == nullptr)
    {
        return fail("expected partition graph containing second sink depending on returned kSystemTask");
    }
    if (returnedSysTaskPart != lat2Part || returnedSysTaskPart != lat3Part)
    {
        return fail("returned kSystemTask and its dependent sinks should be merged into one ASC/partition");
    }

    wolvrix::lib::grh::Design hierGuardDesign;
    wolvrix::lib::grh::Graph &hierGraph = hierGuardDesign.createGraph("top_hier_guard");
    hierGuardDesign.markAsTop("top_hier_guard");

    const auto hierIn = makeValue(hierGraph, "a", 8, false);
    hierGraph.bindInputPort("a", hierIn);

    const auto badInst =
        hierGraph.createOperation(wolvrix::lib::grh::OperationKind::kInstance,
                                  hierGraph.internSymbol("u_child"));
    hierGraph.addOperand(badInst, hierIn);
    hierGraph.setAttr(badInst, "moduleName", std::string("child"));
    hierGraph.setAttr(badInst, "instanceName", std::string("u_child"));
    hierGraph.setAttr(badInst, "inputPortName", std::vector<std::string>{"a"});
    hierGraph.setAttr(badInst, "outputPortName", std::vector<std::string>{});

    const auto badBlackbox =
        hierGraph.createOperation(wolvrix::lib::grh::OperationKind::kBlackbox,
                                  hierGraph.internSymbol("u_bb"));
    hierGraph.addOperand(badBlackbox, hierIn);

    const std::filesystem::path hierGuardOutDir =
        std::filesystem::path(WOLF_SV_TEST_ARTIFACT_DIR) / "repcut_test_hier_guard";
    std::filesystem::create_directories(hierGuardOutDir, ec);
    if (ec)
    {
        return fail("failed to create output directory: " + hierGuardOutDir.string());
    }

    PassManager hierGuardManager;
    hierGuardManager.options().verbosity = PassVerbosity::Info;
    RepcutOptions hierGuardOptions;
    hierGuardOptions.path = "top_hier_guard";
    hierGuardOptions.partitionCount = 2;
    hierGuardOptions.imbalanceFactor = 1.0;
    hierGuardOptions.workDir = hierGuardOutDir.string();
    hierGuardOptions.partitioner = "mt-kahypar";
    hierGuardOptions.mtKaHyParPreset = "quality";
    hierGuardOptions.mtKaHyParThreads = 0;
    hierGuardOptions.keepIntermediateFiles = true;
    hierGuardManager.addPass(std::make_unique<RepcutPass>(hierGuardOptions));

    PassDiagnostics hierGuardDiags;
    PassManagerResult hierGuardResult{};
    try
    {
        hierGuardResult = hierGuardManager.run(hierGuardDesign, hierGuardDiags);
    }
    catch (const std::exception &ex)
    {
        return fail(std::string("hier-guard repcut exception: ") + ex.what());
    }

    if (hierGuardResult.success || !hierGuardDiags.hasError())
    {
        return fail("hier-guard repcut should fail on kInstance/kBlackbox");
    }
    if (!diagnosticsContain(hierGuardDiags, "kind=kInstance"))
    {
        return fail("hier-guard repcut missing kInstance diagnostic");
    }
    if (!diagnosticsContain(hierGuardDiags, "kind=kBlackbox"))
    {
        return fail("hier-guard repcut missing kBlackbox diagnostic");
    }

    // Path-mode regression: resolving "top.u_child" should partition the child module graph
    // rather than the top wrapper graph.
    wolvrix::lib::grh::Design pathDesign;
    wolvrix::lib::grh::Graph &pathChild = pathDesign.createGraph("child");
    wolvrix::lib::grh::Graph &pathTop = pathDesign.createGraph("top");
    pathDesign.markAsTop("top");

    const auto childIn = makeValue(pathChild, "in_data", 32, false);
    const auto childEn = makeValue(pathChild, "en", 1, false);
    pathChild.bindInputPort("in_data", childIn);
    pathChild.bindInputPort("en", childEn);

    const auto childRegDecl =
        pathChild.createOperation(wolvrix::lib::grh::OperationKind::kRegister,
                                  pathChild.internSymbol("random_bits"));
    pathChild.setAttr(childRegDecl, "width", static_cast<int64_t>(32));
    pathChild.setAttr(childRegDecl, "isSigned", false);
    pathChild.setAttr(childRegDecl, "initValue", std::string("$random"));

    const auto childRead =
        pathChild.createOperation(wolvrix::lib::grh::OperationKind::kRegisterReadPort,
                                  pathChild.internSymbol("random_bits_rd"));
    const auto childReadValue = makeValue(pathChild, "random_bits_rd_v", 32, false);
    pathChild.addResult(childRead, childReadValue);
    pathChild.setAttr(childRead, "regSymbol", std::string("random_bits"));

    const auto childData = makeValue(pathChild, "lat_data", 32, false);
    makeBinaryOp(pathChild, wolvrix::lib::grh::OperationKind::kAdd,
                 "lat_data_add", childReadValue, childIn, childData);

    const auto childLatchDecl =
        pathChild.createOperation(wolvrix::lib::grh::OperationKind::kLatch,
                                  pathChild.internSymbol("ro_lat"));
    pathChild.setAttr(childLatchDecl, "width", static_cast<int64_t>(32));
    pathChild.setAttr(childLatchDecl, "isSigned", false);

    const auto childLatchWrite =
        pathChild.createOperation(wolvrix::lib::grh::OperationKind::kLatchWritePort,
                                  pathChild.internSymbol("ro_lat_wr"));
    pathChild.addOperand(childLatchWrite, childEn);
    pathChild.addOperand(childLatchWrite, childData);
    pathChild.setAttr(childLatchWrite, "latchSymbol", std::string("ro_lat"));

    const auto topIn = makeValue(pathTop, "in_data", 32, false);
    const auto topEn = makeValue(pathTop, "en", 1, false);
    pathTop.bindInputPort("in_data", topIn);
    pathTop.bindInputPort("en", topEn);

    const auto childInst =
        pathTop.createOperation(wolvrix::lib::grh::OperationKind::kInstance, pathTop.makeInternalOpSym());
    pathTop.addOperand(childInst, topIn);
    pathTop.addOperand(childInst, topEn);
    pathTop.setAttr(childInst, "moduleName", std::string("child"));
    pathTop.setAttr(childInst, "instanceName", std::string("u_child"));
    pathTop.setAttr(childInst, "inputPortName", std::vector<std::string>{"in_data", "en"});
    pathTop.setAttr(childInst, "outputPortName", std::vector<std::string>{});

    const std::filesystem::path pathOutDir =
        std::filesystem::path(WOLF_SV_TEST_ARTIFACT_DIR) / "repcut_test_path_mode";
    std::filesystem::create_directories(pathOutDir, ec);
    if (ec)
    {
        return fail("failed to create output directory: " + pathOutDir.string());
    }

    PassManager pathManager;
    pathManager.options().verbosity = PassVerbosity::Info;
    RepcutOptions pathOptions;
    pathOptions.path = "top.u_child";
    pathOptions.partitionCount = 2;
    pathOptions.imbalanceFactor = 1.0;
    pathOptions.workDir = pathOutDir.string();
    pathOptions.partitioner = "mt-kahypar";
    pathOptions.mtKaHyParPreset = "quality";
    pathOptions.mtKaHyParThreads = 0;
    pathOptions.keepIntermediateFiles = true;
    pathManager.addPass(std::make_unique<RepcutPass>(pathOptions));

    PassDiagnostics pathDiags;
    PassManagerResult pathResult{};
    try
    {
        pathResult = pathManager.run(pathDesign, pathDiags);
    }
    catch (const std::exception &ex)
    {
        return fail(std::string("path-mode repcut exception: ") + ex.what());
    }

    if (!pathResult.success || pathDiags.hasError())
    {
        return fail("path-mode repcut failed unexpectedly");
    }
    if (!pathResult.changed)
    {
        return fail("path-mode repcut expected graph changes");
    }
    if (pathDesign.findGraph("top") == nullptr)
    {
        return fail("path-mode top graph missing after repcut");
    }
    wolvrix::lib::grh::Graph *rebuiltChild = pathDesign.findGraph("child");
    if (rebuiltChild == nullptr)
    {
        return fail("path-mode child graph missing after repcut");
    }
    if (!findInstanceByName(pathTop, "u_child").valid())
    {
        return fail("path-mode top instance should remain after child repcut");
    }
    std::size_t childInstanceCount = 0;
    for (const auto opId : rebuiltChild->operations())
    {
        if (rebuiltChild->getOperation(opId).kind() == wolvrix::lib::grh::OperationKind::kInstance)
        {
            ++childInstanceCount;
        }
    }
    if (childInstanceCount < 1)
    {
        return fail("path-mode rebuilt child should contain partition instances");
    }
    if (!hasGraphWithPrefix(pathDesign, "child_repcut_part0"))
    {
        return fail("expected child_repcut_part0 graph after path-mode repcut");
    }

    // Verify 1-bit ClockGate latch replication (including cascaded outer->inner clock gates)
    // eliminates cross-partition latch cuts while routing posedge enable registers cleanly.
    {
        using Kind = wolvrix::lib::grh::OperationKind;
        wolvrix::lib::grh::Design cgDesign;
        auto &cgTop = cgDesign.createGraph("cg_top");
        cgDesign.markAsTop("cg_top");

        const auto clk = makeValue(cgTop, "clock", 1);
        const auto inD = makeValue(cgTop, "in_d", 8);
        cgTop.bindInputPort("clock", clk);
        cgTop.bindInputPort("in_d", inD);

        const auto one1 = makeValue(cgTop, "one1", 1);
        {
            const auto cOp = cgTop.createOperation(Kind::kConstant, cgTop.internSymbol("c_one1"));
            cgTop.setAttr(cOp, "constValue", std::string("1'b1"));
            cgTop.addResult(cOp, one1);
        }

        auto makePosedgeReg = [&](const std::string &name, int32_t w,
                                  wolvrix::lib::grh::ValueId clockVal,
                                  wolvrix::lib::grh::ValueId enVal,
                                  wolvrix::lib::grh::ValueId dVal) {
            const auto rDecl = cgTop.createOperation(Kind::kRegister, cgTop.internSymbol(name));
            cgTop.setAttr(rDecl, "width", static_cast<int64_t>(w));
            cgTop.setAttr(rDecl, "isSigned", false);
            const auto maskVal = (w == 1) ? one1 : [&]() {
                const auto mv = makeValue(cgTop, name + "_mask", w);
                const auto mop = cgTop.createOperation(Kind::kConstant, cgTop.internSymbol(name + "_mask_op"));
                cgTop.setAttr(mop, "constValue", std::to_string(w) + "'hff");
                cgTop.addResult(mop, mv);
                return mv;
            }();
            const auto rWr = cgTop.createOperation(Kind::kRegisterWritePort, cgTop.internSymbol(name + "_wr"));
            cgTop.setAttr(rWr, "regSymbol", name);
            cgTop.setAttr(rWr, "eventEdge", std::vector<std::string>{"posedge"});
            cgTop.addOperand(rWr, enVal);
            cgTop.addOperand(rWr, dVal);
            cgTop.addOperand(rWr, maskVal);
            cgTop.addOperand(rWr, clockVal);
            const auto qVal = makeValue(cgTop, name + "_q", w);
            const auto rRd = cgTop.createOperation(Kind::kRegisterReadPort, cgTop.internSymbol(name + "_rd"));
            cgTop.setAttr(rRd, "regSymbol", name);
            cgTop.addResult(rRd, qVal);
            return qVal;
        };

        // Sink 0 (Part 0): posedge enable register en_reg0
        const auto en0Slice = makeValue(cgTop, "in_d_bit0", 1);
        {
            const auto sl = cgTop.createOperation(Kind::kSliceStatic, cgTop.internSymbol("sl_bit0"));
            cgTop.setAttr(sl, "sliceStart", int64_t{0});
            cgTop.setAttr(sl, "sliceEnd", int64_t{0});
            cgTop.addOperand(sl, inD);
            cgTop.addResult(sl, en0Slice);
        }
        const auto enReg0Q = makePosedgeReg("en_reg0", 1, clk, one1, en0Slice);

        // Sink 1 (Part 0): outer 1-bit ClockGate latch cg_outer (if (!clk) cg_outer = en_reg0)
        const auto notClk0 = makeValue(cgTop, "not_clk0", 1);
        {
            const auto nOp = cgTop.createOperation(Kind::kNot, cgTop.internSymbol("not_clk0_op"));
            cgTop.addOperand(nOp, clk);
            cgTop.addResult(nOp, notClk0);
        }
        {
            const auto lDecl = cgTop.createOperation(Kind::kLatch, cgTop.internSymbol("cg_outer"));
            cgTop.setAttr(lDecl, "width", int64_t{1});
            cgTop.setAttr(lDecl, "isSigned", false);
            const auto lWr = cgTop.createOperation(Kind::kLatchWritePort, cgTop.internSymbol("cg_outer_wr"));
            cgTop.setAttr(lWr, "latchSymbol", std::string("cg_outer"));
            cgTop.addOperand(lWr, notClk0);
            cgTop.addOperand(lWr, enReg0Q);
            cgTop.addOperand(lWr, one1);
        }
        const auto cgOuterEn = makeValue(cgTop, "cg_outer_en", 1);
        {
            const auto lRd = cgTop.createOperation(Kind::kLatchReadPort, cgTop.internSymbol("cg_outer_rd"));
            cgTop.setAttr(lRd, "latchSymbol", std::string("cg_outer"));
            cgTop.addResult(lRd, cgOuterEn);
        }
        const auto gclkOuter = makeValue(cgTop, "gclk_outer", 1);
        makeBinaryOp(cgTop, Kind::kAnd, "and_gclk_outer", clk, cgOuterEn, gclkOuter);

        // Sink 2 (Part 1): inner cascaded 1-bit ClockGate latch cg_inner (if (!gclk_outer) cg_inner = en_reg0)
        const auto notGclkOuter = makeValue(cgTop, "not_gclk_outer", 1);
        {
            const auto nOp = cgTop.createOperation(Kind::kNot, cgTop.internSymbol("not_gclk_outer_op"));
            cgTop.addOperand(nOp, gclkOuter);
            cgTop.addResult(nOp, notGclkOuter);
        }
        {
            const auto lDecl = cgTop.createOperation(Kind::kLatch, cgTop.internSymbol("cg_inner"));
            cgTop.setAttr(lDecl, "width", int64_t{1});
            cgTop.setAttr(lDecl, "isSigned", false);
            const auto lWr = cgTop.createOperation(Kind::kLatchWritePort, cgTop.internSymbol("cg_inner_wr"));
            cgTop.setAttr(lWr, "latchSymbol", std::string("cg_inner"));
            cgTop.addOperand(lWr, notGclkOuter);
            cgTop.addOperand(lWr, enReg0Q);
            cgTop.addOperand(lWr, one1);
        }
        const auto cgInnerEn = makeValue(cgTop, "cg_inner_en", 1);
        {
            const auto lRd = cgTop.createOperation(Kind::kLatchReadPort, cgTop.internSymbol("cg_inner_rd"));
            cgTop.setAttr(lRd, "latchSymbol", std::string("cg_inner"));
            cgTop.addResult(lRd, cgInnerEn);
        }
        const auto gclkInner = makeValue(cgTop, "gclk_inner", 1);
        makeBinaryOp(cgTop, Kind::kAnd, "and_gclk_inner", gclkOuter, cgInnerEn, gclkInner);

        // Sink 3 (Part 2): payload register clocked by cascaded gclk_inner!
        const auto payloadQ = makePosedgeReg("payload_reg", 8, gclkInner, one1, inD);
        // Sink 4 (output): top output
        cgTop.bindOutputPort("out_q", payloadQ);

        SessionStore cgSession;
        RepcutReplayAssignment cgReplay;
        // 5 sinks in order: en_reg0_wr (0), cg_outer_wr (0), cg_inner_wr (1), payload_reg_wr (2), out_q (2)
        cgReplay.atomPartitions = {0, 0, 1, 2, 2};
        cgSession.emplace("cg_top.repcut.replay_assignment",
                          std::make_unique<SessionSlotValue<RepcutReplayAssignment>>(std::move(cgReplay)));

        PassManager cgMgr;
        cgMgr.options().session = &cgSession;
        cgMgr.options().verbosity = PassVerbosity::Debug;
        RepcutOptions cgOpts;
        cgOpts.path = "cg_top";
        cgOpts.partitionCount = 3;
        cgOpts.partitioner = "assignment-replay";
        cgOpts.fastReplayMaterializeOnly = true;
        cgOpts.replicateClockGateLatches = true;
        cgOpts.workDir = (pathOutDir / "cg_rep").string();
        cgMgr.addPass(std::make_unique<RepcutPass>(cgOpts));

        PassDiagnostics cgDiags;
        const auto cgRes = cgMgr.run(cgDesign, cgDiags);
        if (!cgRes.success || cgDiags.hasError())
        {
            return fail("cascaded clock-gate replication repcut failed");
        }
        if (!diagnosticsContain(cgDiags, "clock_gate_latch_replication eligible=2 replicated_symbols=2"))
        {
            return fail("expected clock_gate_latch_replication diagnostic for both outer and inner latches");
        }
        // Part 1 should now have zero outgoing cross-partition ports (cg_inner was replicated locally into Part 2),
        // and Part 2 must contain local clones of BOTH cg_outer and cg_inner!
        wolvrix::lib::grh::Graph *cgPart1 = cgDesign.findGraph("cg_top_repcut_part1");
        wolvrix::lib::grh::Graph *cgPart2 = cgDesign.findGraph("cg_top_repcut_part2");
        if (cgPart1 == nullptr || cgPart2 == nullptr)
        {
            return fail("missing cg_top_repcut_part1 or cg_top_repcut_part2 graph");
        }
        if (!cgPart1->outputPorts().empty())
        {
            return fail("expected cg_top_repcut_part1 to have 0 output ports after latch replication");
        }
        std::size_t part2LatchCount = 0;
        for (const auto opId : cgPart2->operations())
        {
            if (cgPart2->opKind(opId) == Kind::kLatch)
            {
                ++part2LatchCount;
            }
        }
        if (part2LatchCount != 2)
        {
            return fail("expected Part 2 to contain local clones of both cascaded clock-gate latches, got " +
                        std::to_string(part2LatchCount));
        }

        // Folding replicated gates should also remove orphaned latches in
        // partitions that no longer have any local consumers.
        PassManager foldMgr;
        foldMgr.addPass(std::make_unique<ClockGateFoldPass>());
        PassDiagnostics foldDiags;
        if (!foldMgr.run(cgDesign, foldDiags).success || foldDiags.hasError())
        {
            return fail("post-repcut ClockGateFoldPass failed on cascaded replicated clock-gate design");
        }
        for (const auto &[pName, pg] : cgDesign.graphs())
        {
            if (pName == cgDesign.topGraphs().front()) continue;
            for (const auto opId : pg->operations())
            {
                const auto k = pg->opKind(opId);
                if (k == Kind::kLatch || k == Kind::kLatchReadPort || k == Kind::kLatchWritePort ||
                    k == Kind::kNot || k == Kind::kLogicNot)
                {
                    return fail(std::string("orphaned clock-gate latch or !CK op survived ClockGateFoldPass in ") +
                                pName);
                }
            }
        }
    }

    // Verify cutRegisteredMemoryReads: constant-addr and written-register-addr kMemoryReadPort
    // ops become cuttable state-read sources (co-locating address register with memory writer),
    // while combinational-addr (kMux) kMemoryReadPort ops remain co-located via mem_cone_union.
    {
        auto buildMemCutDesign = [&](wolvrix::lib::grh::Design &designOut) {
            using Kind = wolvrix::lib::grh::OperationKind;
            auto &top = designOut.createGraph("mem_cut_top");
            designOut.markAsTop("mem_cut_top");

            const auto clk = makeValue(top, "clk", 1);
            const auto we = makeValue(top, "we", 1);
            const auto waddr = makeValue(top, "waddr", 4);
            const auto wdata = makeValue(top, "wdata", 32);
            const auto raddrIn = makeValue(top, "raddr_in", 4);
            const auto muxSel = makeValue(top, "mux_sel", 1);
            top.bindInputPort("clk", clk);
            top.bindInputPort("we", we);
            top.bindInputPort("waddr", waddr);
            top.bindInputPort("wdata", wdata);
            top.bindInputPort("raddr_in", raddrIn);
            top.bindInputPort("mux_sel", muxSel);

            auto makeConst = [&](wolvrix::lib::grh::Graph &g, const std::string &name,
                                 int32_t w, const std::string &lit) {
                const auto v = makeValue(g, name, w);
                const auto op = g.createOperation(Kind::kConstant, g.internSymbol(name + "_op"));
                g.setAttr(op, "constValue", lit);
                g.addResult(op, v);
                return v;
            };
            const auto one1 = makeConst(top, "one1", 1, "1'b1");
            const auto allOnes32 = makeConst(top, "ones32", 32, "32'hffffffff");
            const auto allOnes4 = makeConst(top, "ones4", 4, "4'hf");
            const auto constRow3 = makeConst(top, "row3", 4, "4'd3");
            const auto constRow5 = makeConst(top, "row5", 4, "4'd5");

            auto makePosedgeReg = [&](const std::string &name, int32_t w,
                                      wolvrix::lib::grh::ValueId enVal,
                                      wolvrix::lib::grh::ValueId dVal,
                                      wolvrix::lib::grh::ValueId maskVal) -> wolvrix::lib::grh::ValueId {
                const auto rDecl = top.createOperation(Kind::kRegister, top.internSymbol(name));
                top.setAttr(rDecl, "width", int64_t{w});
                top.setAttr(rDecl, "isSigned", false);
                const auto rWr = top.createOperation(Kind::kRegisterWritePort, top.internSymbol(name + "_wr"));
                top.setAttr(rWr, "regSymbol", name);
                top.setAttr(rWr, "eventEdge", std::vector<std::string>{"posedge"});
                top.addOperand(rWr, enVal);
                top.addOperand(rWr, dVal);
                top.addOperand(rWr, maskVal);
                top.addOperand(rWr, clk);
                const auto qVal = makeValue(top, name + "_q", w);
                const auto rRd = top.createOperation(Kind::kRegisterReadPort, top.internSymbol(name + "_rd"));
                top.setAttr(rRd, "regSymbol", name);
                top.addResult(rRd, qVal);
                return qVal;
            };

            // Sink 0: address register r_addr
            const auto rAddrQ = makePosedgeReg("r_addr", 4, one1, raddrIn, allOnes4);

            // Sink 1: memory sram (16x32)
            {
                const auto mDecl = top.createOperation(Kind::kMemory, top.internSymbol("sram"));
                top.setAttr(mDecl, "width", int64_t{32});
                top.setAttr(mDecl, "row", int64_t{16});
                top.setAttr(mDecl, "isSigned", false);
                const auto mWr = top.createOperation(Kind::kMemoryWritePort, top.internSymbol("sram_wr"));
                top.setAttr(mWr, "memSymbol", std::string("sram"));
                top.setAttr(mWr, "eventEdge", std::vector<std::string>{"posedge"});
                top.addOperand(mWr, we);
                top.addOperand(mWr, waddr);
                top.addOperand(mWr, wdata);
                top.addOperand(mWr, allOnes32);
                top.addOperand(mWr, clk);
            }

            // Cuttable read 1: registered address
            const auto rdRegVal = makeValue(top, "sram_rd_reg_val", 32);
            {
                const auto mRd = top.createOperation(Kind::kMemoryReadPort, top.internSymbol("sram_rd_reg"));
                top.setAttr(mRd, "memSymbol", std::string("sram"));
                top.addOperand(mRd, rAddrQ);
                top.addResult(mRd, rdRegVal);
            }
            // Cuttable read 2: constant address
            const auto rdConstVal = makeValue(top, "sram_rd_const_val", 32);
            {
                const auto mRd = top.createOperation(Kind::kMemoryReadPort, top.internSymbol("sram_rd_const"));
                top.setAttr(mRd, "memSymbol", std::string("sram"));
                top.addOperand(mRd, constRow3);
                top.addResult(mRd, rdConstVal);
            }
            // Non-cuttable read 3: combinational mux address
            const auto muxAddr = makeValue(top, "mux_addr", 4);
            {
                const auto muxOp = top.createOperation(Kind::kMux, top.internSymbol("mux_addr_op"));
                top.addOperand(muxOp, muxSel);
                top.addOperand(muxOp, rAddrQ);
                top.addOperand(muxOp, constRow5);
                top.addResult(muxOp, muxAddr);
            }
            const auto rdMuxVal = makeValue(top, "sram_rd_mux_val", 32);
            {
                const auto mRd = top.createOperation(Kind::kMemoryReadPort, top.internSymbol("sram_rd_mux"));
                top.setAttr(mRd, "memSymbol", std::string("sram"));
                top.addOperand(mRd, muxAddr);
                top.addResult(mRd, rdMuxVal);
            }

            // Sink 2: consumer_a reads rdRegVal -> should split into its own ASC when cut enabled
            const auto consAQ = makePosedgeReg("cons_a", 32, one1, rdRegVal, allOnes32);
            // Sink 3: consumer_b reads rdRegVal ^ rdConstVal -> independent ASC when cut enabled
            const auto xorAB = makeValue(top, "xor_ab", 32);
            makeBinaryOp(top, Kind::kXor, "xor_ab_op", rdRegVal, rdConstVal, xorAB);
            const auto consBQ = makePosedgeReg("cons_b", 32, one1, xorAB, allOnes32);
            // Sink 4: consumer_local reads rdMuxVal -> MUST remain united with sram
            const auto consLocalQ = makePosedgeReg("cons_local", 32, one1, rdMuxVal, allOnes32);

            // Sinks 5, 6, 7: top outputs
            top.bindOutputPort("out_a", consAQ);
            top.bindOutputPort("out_b", consBQ);
            top.bindOutputPort("out_local", consLocalQ);
        };

        // Case A: baseline (cutRegisteredMemoryReads=false) merges sram + cons_a + cons_b + cons_local into 1 ASC.
        // Total ASCs: r_addr (0), {sram, cons_a, cons_b, cons_local} (1), out_a (2), out_b (3), out_local (4) -> 5 ASCs.
        {
            wolvrix::lib::grh::Design baseDesign;
            buildMemCutDesign(baseDesign);
            SessionStore baseSession;
            RepcutReplayAssignment baseReplay;
            baseReplay.atomPartitions = {0, 0, 1, 1, 0};
            baseSession.emplace("mem_cut_top.repcut.replay_assignment",
                                std::make_unique<SessionSlotValue<RepcutReplayAssignment>>(std::move(baseReplay)));
            PassManager mgr;
            mgr.options().session = &baseSession;
            RepcutOptions opts;
            opts.path = "mem_cut_top";
            opts.partitionCount = 2;
            opts.partitioner = "assignment-replay";
            opts.fastReplayMaterializeOnly = true;
            opts.cutRegisteredMemoryReads = false;
            opts.workDir = (pathOutDir / "mem_cut_base").string();
            mgr.addPass(std::make_unique<RepcutPass>(opts));
            PassDiagnostics diags;
            const auto res = mgr.run(baseDesign, diags);
            if (!res.success || diags.hasError())
            {
                return fail("baseline (non-cut) memory read repcut failed unexpectedly");
            }
            const std::string *st = findRepcutStatsDiagnostic(diags);
            if (!st || st->find("\"asc_count\":5") == std::string::npos ||
                st->find("\"cut_registered_memory_reads\":false") == std::string::npos)
            {
                return fail("expected baseline asc_count=5 and cut_registered_memory_reads=false");
            }
        }

        // Case B: cutRegisteredMemoryReads=true splits cons_a and cons_b out of sram's ASC while
        // co-locating r_addr and cons_local with sram!
        // Total ASCs: {r_addr, sram, cons_local} (0), cons_a (1), cons_b (2), out_a (3), out_b (4), out_local (5) -> 6 ASCs.
        {
            wolvrix::lib::grh::Design cutDesign;
            buildMemCutDesign(cutDesign);
            SessionStore cutSession;
            RepcutReplayAssignment cutReplay;
            // Place {r_addr, sram, cons_local} in Part 0, cons_a in Part 1, cons_b in Part 2!
            cutReplay.atomPartitions = {0, 1, 2, 1, 2, 0};
            cutSession.emplace("mem_cut_top.repcut.replay_assignment",
                               std::make_unique<SessionSlotValue<RepcutReplayAssignment>>(std::move(cutReplay)));
            PassManager mgr;
            mgr.options().session = &cutSession;
            RepcutOptions opts;
            opts.path = "mem_cut_top";
            opts.partitionCount = 3;
            opts.partitioner = "assignment-replay";
            opts.fastReplayMaterializeOnly = true;
            opts.cutRegisteredMemoryReads = true;
            opts.workDir = (pathOutDir / "mem_cut_enabled").string();
            mgr.addPass(std::make_unique<RepcutPass>(opts));
            PassDiagnostics diags;
            const auto res = mgr.run(cutDesign, diags);
            if (!res.success || diags.hasError())
            {
                return fail("cutRegisteredMemoryReads=true repcut failed");
            }
            const std::string *st = findRepcutStatsDiagnostic(diags);
            if (!st || st->find("\"asc_count\":6") == std::string::npos ||
                st->find("\"cut_registered_memory_reads\":true") == std::string::npos ||
                st->find("\"cuttable_mem_read_count\":2") == std::string::npos)
            {
                return fail("expected asc_count=6, cut_registered_memory_reads=true, cuttable_mem_read_count=2, got: " +
                            (st ? *st : std::string("<none>")));
            }
            // Verify sram + all 3 read ports live ONLY in Part 0, while Part 1 and Part 2 have 0 memories
            // and receive cross-partition boundary inputs from Part 0!
            auto *p0 = cutDesign.findGraph("mem_cut_top_repcut_part0");
            auto *p1 = cutDesign.findGraph("mem_cut_top_repcut_part1");
            auto *p2 = cutDesign.findGraph("mem_cut_top_repcut_part2");
            if (!p0 || !p1 || !p2)
            {
                return fail("missing partition graphs in cutRegisteredMemoryReads test");
            }
            auto countKind = [](const wolvrix::lib::grh::Graph &g, wolvrix::lib::grh::OperationKind k) {
                std::size_t n = 0;
                for (auto opId : g.operations()) if (g.opKind(opId) == k) ++n;
                return n;
            };
            if (countKind(*p0, wolvrix::lib::grh::OperationKind::kMemory) != 1 ||
                countKind(*p0, wolvrix::lib::grh::OperationKind::kMemoryReadPort) != 3 ||
                countKind(*p1, wolvrix::lib::grh::OperationKind::kMemory) != 0 ||
                countKind(*p1, wolvrix::lib::grh::OperationKind::kMemoryReadPort) != 0 ||
                countKind(*p2, wolvrix::lib::grh::OperationKind::kMemory) != 0 ||
                countKind(*p2, wolvrix::lib::grh::OperationKind::kMemoryReadPort) != 0)
            {
                return fail("unexpected kMemory / kMemoryReadPort placement across partitions");
            }
            if (p0->outputPorts().size() < 2u || p1->inputPorts().empty() || p2->inputPorts().empty())
            {
                return fail("expected boundary ports exporting cut memory reads from Part 0 to Part 1 and Part 2");
            }
        }

        // Case C: full-array constant-address dumps (> 4 const_addr reads per memory) are excluded from
        // cuttable_mem_reads so reg-to-mem table dumps stay co-located with their consumer ASC, while
        // a small-count const_addr memory (<= 4 const reads) in the same design remains cuttable.
        {
            using Kind = wolvrix::lib::grh::OperationKind;
            wolvrix::lib::grh::Design fullArrDesign;
            auto &top = fullArrDesign.createGraph("mem_full_arr_top");
            fullArrDesign.markAsTop("mem_full_arr_top");

            const auto clk = makeValue(top, "clk", 1);
            const auto we = makeValue(top, "we", 1);
            const auto waddr = makeValue(top, "waddr", 4);
            const auto wdata = makeValue(top, "wdata", 32);
            top.bindInputPort("clk", clk);
            top.bindInputPort("we", we);
            top.bindInputPort("waddr", waddr);
            top.bindInputPort("wdata", wdata);

            auto makeConstC = [&](const std::string &name, int32_t w, const std::string &lit) {
                const auto v = makeValue(top, name, w);
                const auto op = top.createOperation(Kind::kConstant, top.internSymbol(name + "_op"));
                top.setAttr(op, "constValue", lit);
                top.addResult(op, v);
                return v;
            };
            const auto one1 = makeConstC("one1", 1, "1'b1");
            const auto allOnes32 = makeConstC("ones32", 32, "32'hffffffff");

            auto makeMemC = [&](const std::string &name) {
                const auto mDecl = top.createOperation(Kind::kMemory, top.internSymbol(name));
                top.setAttr(mDecl, "width", int64_t{32});
                top.setAttr(mDecl, "row", int64_t{16});
                top.setAttr(mDecl, "isSigned", false);
                const auto mWr = top.createOperation(Kind::kMemoryWritePort, top.internSymbol(name + "_wr"));
                top.setAttr(mWr, "memSymbol", name);
                top.setAttr(mWr, "eventEdge", std::vector<std::string>{"posedge"});
                top.addOperand(mWr, we);
                top.addOperand(mWr, waddr);
                top.addOperand(mWr, wdata);
                top.addOperand(mWr, allOnes32);
                top.addOperand(mWr, clk);
            };
            auto makeRegC = [&](const std::string &name, wolvrix::lib::grh::ValueId dVal) {
                const auto rDecl = top.createOperation(Kind::kRegister, top.internSymbol(name));
                top.setAttr(rDecl, "width", int64_t{32});
                top.setAttr(rDecl, "isSigned", false);
                const auto rWr = top.createOperation(Kind::kRegisterWritePort, top.internSymbol(name + "_wr"));
                top.setAttr(rWr, "regSymbol", name);
                top.setAttr(rWr, "eventEdge", std::vector<std::string>{"posedge"});
                top.addOperand(rWr, one1);
                top.addOperand(rWr, dVal);
                top.addOperand(rWr, allOnes32);
                top.addOperand(rWr, clk);
                const auto qVal = makeValue(top, name + "_q", 32);
                const auto rRd = top.createOperation(Kind::kRegisterReadPort, top.internSymbol(name + "_rd"));
                top.setAttr(rRd, "regSymbol", name);
                top.addResult(rRd, qVal);
                return qVal;
            };

            // Memory 1: full_arr with 8 const-addr reads (> 4) -> MUST stay co-located with cons_full
            makeMemC("full_arr");
            wolvrix::lib::grh::ValueId fullAcc;
            for (int r = 0; r < 8; ++r)
            {
                const auto cAddr = makeConstC("fa_idx_" + std::to_string(r), 4, "4'd" + std::to_string(r));
                const auto rdVal = makeValue(top, "fa_rd_" + std::to_string(r) + "_val", 32);
                const auto mRd = top.createOperation(Kind::kMemoryReadPort, top.internSymbol("fa_rd_" + std::to_string(r)));
                top.setAttr(mRd, "memSymbol", std::string("full_arr"));
                top.addOperand(mRd, cAddr);
                top.addResult(mRd, rdVal);
                if (r == 0)
                {
                    fullAcc = rdVal;
                }
                else
                {
                    const auto nxt = makeValue(top, "fa_xor_" + std::to_string(r), 32);
                    makeBinaryOp(top, Kind::kXor, "fa_xor_op_" + std::to_string(r), fullAcc, rdVal, nxt);
                    fullAcc = nxt;
                }
            }
            const auto consFullQ = makeRegC("cons_full", fullAcc);

            // Memory 2: small_arr with 2 const-addr reads (<= 4) -> MUST be cuttable from cons_small
            makeMemC("small_arr");
            const auto c0 = makeConstC("sa_idx_0", 4, "4'd0");
            const auto c1 = makeConstC("sa_idx_1", 4, "4'd1");
            const auto sr0 = makeValue(top, "sa_rd_0_val", 32);
            const auto sr1 = makeValue(top, "sa_rd_1_val", 32);
            {
                const auto mRd0 = top.createOperation(Kind::kMemoryReadPort, top.internSymbol("sa_rd_0"));
                top.setAttr(mRd0, "memSymbol", std::string("small_arr"));
                top.addOperand(mRd0, c0);
                top.addResult(mRd0, sr0);
                const auto mRd1 = top.createOperation(Kind::kMemoryReadPort, top.internSymbol("sa_rd_1"));
                top.setAttr(mRd1, "memSymbol", std::string("small_arr"));
                top.addOperand(mRd1, c1);
                top.addResult(mRd1, sr1);
            }
            const auto saXor = makeValue(top, "sa_xor", 32);
            makeBinaryOp(top, Kind::kXor, "sa_xor_op", sr0, sr1, saXor);
            const auto consSmallQ = makeRegC("cons_small", saXor);

            top.bindOutputPort("out_full", consFullQ);
            top.bindOutputPort("out_small", consSmallQ);

            // Expected ASCs with cutRegisteredMemoryReads=true:
            // {full_arr, cons_full} (0), {small_arr} (1), {cons_small} (2), out_full (3), out_small (4) -> 5 ASCs,
            // with cuttable_mem_read_count=2 (only small_arr's 2 reads; full_arr's 8 const_addr reads skipped).
            SessionStore fullArrSession;
            RepcutReplayAssignment fullArrReplay;
            fullArrReplay.atomPartitions = {0, 0, 1, 0, 1};
            fullArrSession.emplace("mem_full_arr_top.repcut.replay_assignment",
                                   std::make_unique<SessionSlotValue<RepcutReplayAssignment>>(std::move(fullArrReplay)));
            PassManager mgr;
            mgr.options().session = &fullArrSession;
            RepcutOptions opts;
            opts.path = "mem_full_arr_top";
            opts.partitionCount = 2;
            opts.partitioner = "assignment-replay";
            opts.fastReplayMaterializeOnly = true;
            opts.cutRegisteredMemoryReads = true;
            opts.workDir = (pathOutDir / "mem_cut_full_arr").string();
            mgr.addPass(std::make_unique<RepcutPass>(opts));
            PassDiagnostics diags;
            const auto res = mgr.run(fullArrDesign, diags);
            if (!res.success || diags.hasError())
            {
                return fail("full-array const_addr exclusion repcut failed");
            }
            const std::string *st = findRepcutStatsDiagnostic(diags);
            if (!st || st->find("\"asc_count\":5") == std::string::npos ||
                st->find("\"cuttable_mem_read_count\":2") == std::string::npos)
            {
                return fail("expected asc_count=5 and cuttable_mem_read_count=2 for full_arr exclusion test, got: " +
                            (st ? *st : std::string("<none>")));
            }
        }
    }

    return 0;
#endif
}
