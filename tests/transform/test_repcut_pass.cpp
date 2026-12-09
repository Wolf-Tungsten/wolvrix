#include "core/wolvrix.hpp"
#include "dialect/grh/builders.hpp"
#include "dialect/grh/comb_array_update.hpp"
#include "dialect/grh/ops.hpp"
#include "core/transform.hpp"
#include "transform/activity_schedule.hpp"
#include "transform/repcut.hpp"
#include "transform/verify.hpp"

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

using namespace wolvrix::lib::transform;
using namespace wolvrix::lib::core;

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

    wolvrix::lib::core::ValueId makeValue(wolvrix::lib::core::Graph &graph,
                                         const std::string &name,
                                         int32_t width = 8,
                                         bool isSigned = false)
    {
        return graph.createValue(graph.internSymbol(name), width, isSigned);
    }

    wolvrix::lib::core::OperationId makeBinaryOp(wolvrix::lib::core::Graph &graph,
                                                 wolvrix::lib::core::OperationKind kind,
                                                 const std::string &name,
                                                 wolvrix::lib::core::ValueId lhs,
                                                 wolvrix::lib::core::ValueId rhs,
                                                 wolvrix::lib::core::ValueId out)
    {
        const auto op = graph.createOperation(kind, graph.internSymbol(name));
        graph.addOperand(op, lhs);
        graph.addOperand(op, rhs);
        graph.addResult(op, out);
        return op;
    }

    void populateBasicRepcutDesign(wolvrix::lib::core::Design &design, const std::string &topName)
    {
        wolvrix::lib::core::Graph &graph = design.createGraph(topName);

        const auto inA = makeValue(graph, "a");
        const auto inB = makeValue(graph, "b");
        const auto en = makeValue(graph, "en", 1, false);
        graph.bindInputPort("a", inA);
        graph.bindInputPort("b", inB);
        graph.bindInputPort("en", en);

        const auto shared = makeValue(graph, "shared");
        makeBinaryOp(graph, ::wolvrix::lib::dialect::grh::op::add, "shared_add", inA, inB, shared);

        constexpr int kSinkCount = 6;
        for (int i = 0; i < kSinkCount; ++i)
        {
            const std::string suffix = std::to_string(i);
            const auto datav = makeValue(graph, "wr_data_" + suffix);
            const auto kind = (i % 2 == 0) ? ::wolvrix::lib::dialect::grh::op::add
                                           : ::wolvrix::lib::dialect::grh::op::sub;
            const std::string dataOpName = (i % 2 == 0 ? "sink_add_" : "sink_sub_") + suffix;
            makeBinaryOp(graph, kind, dataOpName, shared, (i % 2 == 0) ? inA : inB, datav);

            const std::string latchName = "lat_" + suffix;
            const auto latchDecl = graph.createOperation(::wolvrix::lib::dialect::grh::op::latch,
                                                         graph.internSymbol(latchName));
            graph.setAttr(latchDecl, "width", static_cast<int64_t>(8));
            graph.setAttr(latchDecl, "isSigned", false);

            const auto writeOp = graph.createOperation(::wolvrix::lib::dialect::grh::op::latchWritePort,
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

    std::optional<std::string> getAttrString(const wolvrix::lib::core::Operation &op,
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

    wolvrix::lib::core::OperationId findInstanceByName(const wolvrix::lib::core::Graph &graph,
                                                      std::string_view instanceName)
    {
        for (const auto opId : graph.operations())
        {
            if (!opId.valid())
            {
                continue;
            }
            const auto op = graph.getOperation(opId);
            if (op.kind() != ::wolvrix::lib::dialect::grh::op::instance)
            {
                continue;
            }
            const auto name = getAttrString(op, "instanceName");
            if (name && *name == instanceName)
            {
                return opId;
            }
        }
        return wolvrix::lib::core::OperationId::invalid();
    }

    bool hasGraphWithPrefix(wolvrix::lib::core::Design &design, std::string_view prefix)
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

    bool graphHasOpKind(const wolvrix::lib::core::Graph &graph, wolvrix::lib::core::OperationKind kind)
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

    bool graphHasOpSymbol(const wolvrix::lib::core::Graph &graph, std::string_view symbol)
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

    wolvrix::lib::core::Graph *findGraphWithPrefixAndOpKind(wolvrix::lib::core::Design &design,
                                                           std::string_view prefix,
                                                           wolvrix::lib::core::OperationKind kind)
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

    wolvrix::lib::core::Graph *findGraphWithPrefixAndOpSymbol(wolvrix::lib::core::Design &design,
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

    int testAssignmentReplay()
    {
        namespace grh = wolvrix::lib::dialect::grh;
        const LogicalType byte{ValueType::Logic, 8, false, LogicDomain::TwoState, {}};
        const LogicalType row{ValueType::Logic, 24, false, LogicDomain::TwoState, {3}};
        const LogicalType array{ValueType::Logic, 48, false, LogicDomain::TwoState, {2, 3}};
        const auto populate = [&](Design &design) {
            auto &graph = design.createGraph("replay");
            design.markAsTop("replay");
            const auto input = [&](const char *name, LogicalType type) {
                const auto value = graph.createValue(type);
                graph.bindInputPort(name, value);
                return value;
            };
            const auto enable = input("enable", {ValueType::Logic, 1, false, LogicDomain::TwoState, {}});
            const auto clock = input("clock", {ValueType::Logic, 1, false, LogicDomain::TwoState, {}});
            const auto index = input("index", {ValueType::Logic, 2, false, LogicDomain::TwoState, {}});
            const auto data = input("data", byte);
            const auto dataRow = grh::createArray(graph, std::array{data, data, data});
            const auto base = grh::createArray(graph, std::array{dataRow, dataRow});
            const std::array indices{index, index};
            const auto values = grh::createCombArrayUpdate(graph, base,
                std::array{grh::CombArrayUpdateEntry{enable, indices, data}});
            auto &tree = graph.getOrCreateSemanticTree("firrtl-fixture", "replay", "replay");
            const auto semantic = tree.addNode(tree.root(), "updated");
            graph.setValueSemanticIds(values, std::array{semantic});
            graph.setOpSemanticIds(graph.valueDef(values), std::array{semantic});
            graph.addSemanticBinding({.semantic = semantic, .role = SemanticBindingRole::Value,
                .value = values, .operation = graph.valueDef(values), .shape = {2, 3}, .sourceWidth = 8});
            const auto decl = graph.createOperation(grh::op::registerDecl, graph.internSymbol("shaped"));
            grh::setStateLogicalType(graph, decl, array);
            grh::setStateInitSpec(graph, decl, {{grh::InitKind::Fill, "8'h42"}});
            const auto write = [&](const char *name, OperationKind kind,
                                   std::initializer_list<ValueId> operands, int64_t order) {
                const auto operation = graph.createOperation(kind, graph.internSymbol(name));
                for (ValueId operand : operands) graph.addOperand(operation, operand);
                graph.setAttr(operation, "regSymbol", std::string("shaped"));
                graph.setAttr(operation, "eventEdge", std::vector<std::string>{"posedge"});
                graph.setAttr(operation, "writerOrder", order);
            };
            write("whole_write", grh::op::registerWritePort, {enable, values, clock}, 10);
            write("index_write", grh::op::registerWriteArrayPort, {enable, index, index, data, clock}, 20);
            write("fill_write", grh::op::registerFillPort, {enable, data, clock}, 30);

            const auto read = [&](const char *name, OperationKind kind,
                                  std::initializer_list<ValueId> indices, const LogicalType &type) {
                const auto operation = name ? graph.createOperation(kind, graph.internSymbol(name))
                                            : graph.createTemporaryOperation(kind);
                for (ValueId value : indices) graph.addOperand(operation, value);
                graph.setAttr(operation, "regSymbol", std::string("shaped"));
                const auto result = graph.createTemporaryValue(type);
                graph.addResult(operation, result);
                return result;
            };
            const auto whole = read(nullptr, grh::op::registerReadPort, {}, array);
            const auto leaf = read("leaf_read", grh::op::registerReadArrayPort, {index, index}, byte);
            graph.bindOutputPort("leaf", leaf);

            const auto import = graph.createOperation(grh::op::dpicImport, graph.internSymbol("select_row"));
            graph.setAttr(import, "argsDirection", std::vector<std::string>{"output"});
            graph.setAttr(import, "argsName", std::vector<std::string>{"row"});
            graph.setAttr(import, "argsWidth", std::vector<int64_t>{8});
            graph.setAttr(import, "argsSigned", std::vector<bool>{false});
            graph.setAttr(import, "argsType", std::vector<std::string>{"logic"});
            graph.setAttr(import, "hasReturn", false);
            const auto call = [&](const char *name) {
                const auto op = graph.createOperation(grh::op::dpicCall, graph.internSymbol(name));
                graph.addOperand(op, enable);
                graph.addOperand(op, clock);
                graph.setAttr(op, "targetImportSymbol", std::string("select_row"));
                graph.setAttr(op, "eventEdge", std::vector<std::string>{"posedge"});
                graph.setAttr(op, "inArgName", std::vector<std::string>{});
                graph.setAttr(op, "outArgName", std::vector<std::string>{"row"});
                graph.setAttr(op, "hasReturn", false);
                const auto result = graph.createValue(byte);
                graph.addResult(op, result);
                return result;
            };
            const auto copiedRow = call("copy_out");
            (void)call("effect_only");
            const auto slice = graph.createOperation(grh::op::sliceArray, graph.internSymbol("remote_slice"));
            const auto sliceValue = graph.createValue(row);
            graph.addOperand(slice, whole);
            graph.addOperand(slice, copiedRow);
            graph.addResult(slice, sliceValue);
            graph.bindOutputPort("slice", sliceValue);
            graph.bindOutputPort("whole", whole);
        };
        const auto replayDir = std::filesystem::path(WOLF_SV_TEST_ARTIFACT_DIR) / "repcut_replay";
        const auto options = [&](bool fast) {
            return RepcutOptions{
                .path = "replay",
                .partitionCount = 2,
                .workDir = (replayDir / (fast ? "fast" : "full")).string(),
                .partitioner = "assignment-replay",
                .maxBoundaryBundleBits = fast ? 17u : 0u,
                .keepIntermediateFiles = true,
                .fastReplayMaterializeOnly = fast,
            };
        };

        for (const bool fast : {true, false})
        {
            Design design;
            populate(design);
            SessionStore session;
            session.emplace("replay.repcut.replay_assignment",
                std::make_unique<SessionSlotValue<RepcutReplayAssignment>>(RepcutReplayAssignment{{0, 1, 1, 0}}));
            PassManager manager;
            manager.options().session = &session;
            manager.addPass(std::make_unique<GrhVerifyPass>());
            manager.addPass(std::make_unique<RepcutPass>(options(fast)));
            manager.addPass(std::make_unique<GrhVerifyPass>());
            PassDiagnostics diagnostics;
            if (!manager.run(design, diagnostics).success)
            {
                for (const auto &message : diagnostics.messages()) std::cerr << message.message << '\n';
                return fail("typed assignment replay did not produce a verified design");
            }
            Graph *owner = design.findGraph("replay_repcut_part0");
            const Graph *reader = design.findGraph("replay_repcut_part1");
            if (owner == nullptr || reader == nullptr ||
                !graphHasOpSymbol(*owner, "whole_write") ||
                !graphHasOpSymbol(*owner, "index_write") ||
                !graphHasOpSymbol(*owner, "fill_write") ||
                !graphHasOpSymbol(*owner, "leaf_read") ||
                !graphHasOpSymbol(*reader, "remote_slice") ||
                !graphHasOpSymbol(*reader, "copy_out") ||
                !graphHasOpSymbol(*reader, "effect_only") ||
                graphHasOpSymbol(*reader, "shaped"))
            {
                return fail("replayed assignment split a state's writers or misplaced the reader");
            }
            if (!owner->semanticTree() || owner->semanticBindings().size() != 1 ||
                !owner->validateSemanticTree().empty() || !owner->validateSemanticBindings().empty())
            {
                return fail("replayed shaped state lost its semantic binding");
            }
            const auto &binding = owner->semanticBindings().front();
            if (owner->opKind(binding.operation) != grh::op::combArrayUpdate ||
                owner->valueDef(binding.value) != binding.operation)
            {
                return fail("semantic binding did not follow the cloned combinational array update");
            }
            PassManager scheduling;
            scheduling.options().session = &session;
            scheduling.addPass(std::make_unique<ActivitySchedulePass>(
                ActivityScheduleOptions{.path = owner->symbol()}));
            if (!scheduling.run(design, diagnostics).success ||
                !owner->validateSemanticTree().empty() || !owner->validateSemanticBindings().empty())
            {
                return fail("activity scheduling changed a partition's semantic endpoint");
            }
            const auto *wrapper = design.findGraph("replay");
            const auto remoteSlice = reader->findOperation("remote_slice");
            const auto remoteArray = reader->opOperands(remoteSlice).front();
            if (wrapper == nullptr || wrapper->outputPorts().size() != 3 ||
                wrapper->valueLogicalType(wrapper->outputPorts()[1].value) != row ||
                wrapper->valueLogicalType(wrapper->outputPorts()[2].value) != array ||
                reader->valueLogicalType(remoteArray) != array)
            {
                return fail("replayed partition boundary changed shape or logic domain");
            }
            if (fast)
            {
                const auto join = reader->valueDef(remoteArray);
                if (!join.valid() || reader->opKind(join) != grh::op::concat)
                {
                    return fail("oversized boundary is missing its receiver-side reassembly");
                }
                const auto fragments = reader->opOperands(join);
                if (fragments.size() != 3 || reader->valueWidth(fragments[0]) != 14 ||
                    reader->valueWidth(fragments[1]) != 17 || reader->valueWidth(fragments[2]) != 17 ||
                    !std::ranges::all_of(fragments, [&](ValueId fragment) {
                        return reader->valueDomain(fragment) == LogicDomain::TwoState && reader->valueIsInput(fragment);
                    }))
                {
                    return fail("oversized boundary has incorrect fragments or bit order");
                }
            }
            else if (!reader->valueIsInput(remoteArray))
            {
                return fail("unlimited boundary did not retain the original shaped input");
            }
            if (std::filesystem::exists(std::filesystem::path(options(fast).workDir) / "replay_repcut_k2.hgr") == fast)
            {
                return fail("fast assignment replay unexpectedly wrote HGR or full replay omitted it");
            }
        }

        for (std::size_t variant = 0; variant < 4; ++variant)
        {
            Design design;
            populate(design);
            SessionStore session;
            if (variant == 1)
            {
                session.emplace("replay.repcut.replay_assignment", std::make_unique<SessionSlotValue<int>>(0));
            }
            else if (variant >= 2)
            {
                session.emplace("replay.repcut.replay_assignment", std::make_unique<SessionSlotValue<RepcutReplayAssignment>>(
                    RepcutReplayAssignment{variant == 2 ? std::vector<uint32_t>{0} : std::vector<uint32_t>{0, 2, 1, 0}}));
            }
            PassManager manager;
            manager.options().session = &session;
            manager.addPass(std::make_unique<RepcutPass>(options(true)));
            PassDiagnostics diagnostics;
            const auto result = manager.run(design, diagnostics);
            if (result.success || result.changed || !diagnostics.hasError() || design.graphs().size() != 1)
            {
                return fail("invalid replay assignment unexpectedly mutated the design");
            }
        }
        return 0;
    }

} // namespace

int main()
{
    if (const int replay = testAssignmentReplay(); replay != 0) return replay;
#if !WOLVRIX_HAVE_MT_KAHYPAR
    std::cout << "[repcut-tests] mt-kahypar backend unavailable, skip test.\n";
    return 0;
#else
    wolvrix::lib::core::Design design;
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

    wolvrix::lib::core::Design deterministicDesign1;
    wolvrix::lib::core::Design deterministicDesign2;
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

    auto runDeterministicCapture = [&](wolvrix::lib::core::Design &currentDesign,
                                       const std::filesystem::path &currentOutDir,
                                       std::vector<std::string> &logs) -> int {
        PassManager currentManager;
        currentManager.options().verbosity = PassVerbosity::Info;
        currentManager.options().logLevel = wolvrix::lib::core::LogLevel::Info;
        currentManager.options().logSink = [&](wolvrix::lib::core::LogLevel, std::string_view, std::string_view message) {
            logs.emplace_back(message);
        };

        RepcutOptions currentOptions = deterministicOptions;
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

    const std::string *stats = findRepcutStatsDiagnostic(diags);
    if (stats == nullptr ||
        stats->find("\"partition_static_features\":[") == std::string::npos ||
        stats->find("\"part_name\":\"part_0\"") == std::string::npos ||
        stats->find("\"op_kind_counts\":{") == std::string::npos ||
        stats->find("\"width_bucket_counts\":{") == std::string::npos)
    {
        return fail("missing repcut partition static features in stats diagnostic");
    }

    if (!result.changed)
    {
        return fail("expected repcut pass to report graph changes");
    }

    wolvrix::lib::core::Graph *newTop = design.findGraph("top");
    if (!newTop)
    {
        return fail("top graph missing after repcut");
    }

    std::size_t instanceCount = 0;
    for (const auto opId : newTop->operations())
    {
        if (newTop->getOperation(opId).kind() == ::wolvrix::lib::dialect::grh::op::instance)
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

    // Regression: a read-only register with an initializer must still
    // get a stable partition owner so reconstructed inputs can be fully mapped.
    wolvrix::lib::core::Design readOnlyDesign;
    wolvrix::lib::core::Graph &readOnlyGraph = readOnlyDesign.createGraph("top_read_only_reg");
    readOnlyDesign.markAsTop("top_read_only_reg");

    const auto roIn = makeValue(readOnlyGraph, "in_data", 32, false);
    const auto roEn = makeValue(readOnlyGraph, "en", 1, false);
    readOnlyGraph.bindInputPort("in_data", roIn);
    readOnlyGraph.bindInputPort("en", roEn);

    const auto roRegDecl =
        readOnlyGraph.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl,
                                      readOnlyGraph.internSymbol("random_bits"));
    readOnlyGraph.setAttr(roRegDecl, "width", static_cast<int64_t>(32));
    readOnlyGraph.setAttr(roRegDecl, "isSigned", false);
    ::wolvrix::lib::dialect::grh::setStateInitSpec(readOnlyGraph, roRegDecl, {{::wolvrix::lib::dialect::grh::InitKind::Random}});

    const auto roRead =
        readOnlyGraph.createOperation(::wolvrix::lib::dialect::grh::op::registerReadPort,
                                      readOnlyGraph.internSymbol("random_bits_rd"));
    const auto roReadValue = makeValue(readOnlyGraph, "random_bits_rd_v", 32, false);
    readOnlyGraph.addResult(roRead, roReadValue);
    readOnlyGraph.setAttr(roRead, "regSymbol", std::string("random_bits"));

    const auto roData = makeValue(readOnlyGraph, "lat_data", 32, false);
    makeBinaryOp(readOnlyGraph, ::wolvrix::lib::dialect::grh::op::add,
                 "lat_data_add", roReadValue, roIn, roData);

    const auto roLatchDecl =
        readOnlyGraph.createOperation(::wolvrix::lib::dialect::grh::op::latch,
                                      readOnlyGraph.internSymbol("ro_lat"));
    readOnlyGraph.setAttr(roLatchDecl, "width", static_cast<int64_t>(32));
    readOnlyGraph.setAttr(roLatchDecl, "isSigned", false);

    const auto roLatchWrite =
        readOnlyGraph.createOperation(::wolvrix::lib::dialect::grh::op::latchWritePort,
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
    wolvrix::lib::core::Design effectDesign;
    wolvrix::lib::core::Graph &effectGraph = effectDesign.createGraph("top_effect_sink");
    effectDesign.markAsTop("top_effect_sink");

    const auto effA = makeValue(effectGraph, "a", 32, false);
    const auto effB = makeValue(effectGraph, "b", 32, false);
    const auto effEn = makeValue(effectGraph, "en", 1, false);
    effectGraph.bindInputPort("a", effA);
    effectGraph.bindInputPort("b", effB);
    effectGraph.bindInputPort("en", effEn);

    const auto dpiImport =
        effectGraph.createOperation(::wolvrix::lib::dialect::grh::op::dpicImport,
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
        effectGraph.createOperation(::wolvrix::lib::dialect::grh::op::dpicImport,
                                    effectGraph.internSymbol("dpi_func_void"));
    effectGraph.setAttr(dpiImportVoid, "argsDirection", std::vector<std::string>{"input"});
    effectGraph.setAttr(dpiImportVoid, "argsWidth", std::vector<int64_t>{32});
    effectGraph.setAttr(dpiImportVoid, "argsName", std::vector<std::string>{"rhs"});
    effectGraph.setAttr(dpiImportVoid, "argsSigned", std::vector<bool>{false});
    effectGraph.setAttr(dpiImportVoid, "argsType", std::vector<std::string>{"logic"});
    effectGraph.setAttr(dpiImportVoid, "hasReturn", false);

    const auto dpiCall =
        effectGraph.createOperation(::wolvrix::lib::dialect::grh::op::dpicCall,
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
        effectGraph.createOperation(::wolvrix::lib::dialect::grh::op::dpicCall,
                                    effectGraph.internSymbol("dpi_call_void"));
    effectGraph.addOperand(dpiCallVoid, effEn);
    effectGraph.addOperand(dpiCallVoid, effB);
    effectGraph.addOperand(dpiCallVoid, effEn);
    effectGraph.setAttr(dpiCallVoid, "targetImportSymbol", std::string("dpi_func_void"));
    effectGraph.setAttr(dpiCallVoid, "eventEdge", std::vector<std::string>{"posedge"});
    effectGraph.setAttr(dpiCallVoid, "inArgName", std::vector<std::string>{"rhs"});
    effectGraph.setAttr(dpiCallVoid, "outArgName", std::vector<std::string>{});
    effectGraph.setAttr(dpiCallVoid, "hasReturn", false);

    const auto sysTask =
        effectGraph.createOperation(::wolvrix::lib::dialect::grh::op::systemTask,
                                    effectGraph.internSymbol("sys_task"));
    effectGraph.addOperand(sysTask, dpiRes);
    effectGraph.setAttr(sysTask, "name", std::string("$display"));
    effectGraph.setAttr(sysTask, "hasReturn", false);

    const auto sysTaskRet =
        effectGraph.createOperation(::wolvrix::lib::dialect::grh::op::systemTask,
                                    effectGraph.internSymbol("sys_task_ret"));
    effectGraph.addOperand(sysTaskRet, effEn);
    effectGraph.addOperand(sysTaskRet, effB);
    effectGraph.setAttr(sysTaskRet, "name", std::string("$ret_task"));
    effectGraph.setAttr(sysTaskRet, "hasReturn", true);
    const auto sysTaskRetRes = makeValue(effectGraph, "sys_task_ret_res", 32, false);
    effectGraph.addResult(sysTaskRet, sysTaskRetRes);

    const auto effData0 = makeValue(effectGraph, "lat_data0", 32, false);
    makeBinaryOp(effectGraph, ::wolvrix::lib::dialect::grh::op::add,
                 "lat_add0", dpiRes, effA, effData0);

    const auto effLatch0 =
        effectGraph.createOperation(::wolvrix::lib::dialect::grh::op::latch,
                                    effectGraph.internSymbol("lat0"));
    effectGraph.setAttr(effLatch0, "width", static_cast<int64_t>(32));
    effectGraph.setAttr(effLatch0, "isSigned", false);

    const auto effLatchWr0 =
        effectGraph.createOperation(::wolvrix::lib::dialect::grh::op::latchWritePort,
                                    effectGraph.internSymbol("lat0_wr"));
    effectGraph.addOperand(effLatchWr0, effEn);
    effectGraph.addOperand(effLatchWr0, effData0);
    effectGraph.setAttr(effLatchWr0, "latchSymbol", std::string("lat0"));

    const auto effData1 = makeValue(effectGraph, "lat_data1", 32, false);
    makeBinaryOp(effectGraph, ::wolvrix::lib::dialect::grh::op::sub,
                 "lat_sub1", effB, effA, effData1);

    const auto effLatch1 =
        effectGraph.createOperation(::wolvrix::lib::dialect::grh::op::latch,
                                    effectGraph.internSymbol("lat1"));
    effectGraph.setAttr(effLatch1, "width", static_cast<int64_t>(32));
    effectGraph.setAttr(effLatch1, "isSigned", false);

    const auto effLatchWr1 =
        effectGraph.createOperation(::wolvrix::lib::dialect::grh::op::latchWritePort,
                                    effectGraph.internSymbol("lat1_wr"));
    effectGraph.addOperand(effLatchWr1, effEn);
    effectGraph.addOperand(effLatchWr1, effData1);
    effectGraph.setAttr(effLatchWr1, "latchSymbol", std::string("lat1"));

    const auto effData2 = makeValue(effectGraph, "lat_data2", 32, false);
    makeBinaryOp(effectGraph, ::wolvrix::lib::dialect::grh::op::add,
                 "lat_add2", sysTaskRetRes, effA, effData2);

    const auto effLatch2 =
        effectGraph.createOperation(::wolvrix::lib::dialect::grh::op::latch,
                                    effectGraph.internSymbol("lat2"));
    effectGraph.setAttr(effLatch2, "width", static_cast<int64_t>(32));
    effectGraph.setAttr(effLatch2, "isSigned", false);

    const auto effLatchWr2 =
        effectGraph.createOperation(::wolvrix::lib::dialect::grh::op::latchWritePort,
                                    effectGraph.internSymbol("lat2_wr"));
    effectGraph.addOperand(effLatchWr2, effEn);
    effectGraph.addOperand(effLatchWr2, effData2);
    effectGraph.setAttr(effLatchWr2, "latchSymbol", std::string("lat2"));

    const auto effData3 = makeValue(effectGraph, "lat_data3", 32, false);
    makeBinaryOp(effectGraph, ::wolvrix::lib::dialect::grh::op::sub,
                 "lat_sub3", sysTaskRetRes, effB, effData3);

    const auto effLatch3 =
        effectGraph.createOperation(::wolvrix::lib::dialect::grh::op::latch,
                                    effectGraph.internSymbol("lat3"));
    effectGraph.setAttr(effLatch3, "width", static_cast<int64_t>(32));
    effectGraph.setAttr(effLatch3, "isSigned", false);

    const auto effLatchWr3 =
        effectGraph.createOperation(::wolvrix::lib::dialect::grh::op::latchWritePort,
                                    effectGraph.internSymbol("lat3_wr"));
    effectGraph.addOperand(effLatchWr3, effEn);
    effectGraph.addOperand(effLatchWr3, effData3);
    effectGraph.setAttr(effLatchWr3, "latchSymbol", std::string("lat3"));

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
        return fail("expected partition graph containing returned grh.dpicCall after effect-sink repcut");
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
        return fail("returned grh.dpicCall and its dependent sinks should be merged into one ASC/partition");
    }
    if (!graphHasOpSymbol(*returnedCallPart, "dpi_func"))
    {
        return fail("returned grh.dpicCall partition missing matching grh.dpicImport after repcut");
    }
    auto *voidCallPart =
        findGraphWithPrefixAndOpSymbol(effectDesign, "top_effect_sink_repcut_part", "dpi_call_void");
    if (voidCallPart == nullptr)
    {
        return fail("expected partition graph containing no-return grh.dpicCall sink after effect-sink repcut");
    }
    if (!graphHasOpSymbol(*voidCallPart, "dpi_func_void"))
    {
        return fail("no-return grh.dpicCall partition missing matching grh.dpicImport after repcut");
    }
    auto *returnedSysTaskPart =
        findGraphWithPrefixAndOpSymbol(effectDesign, "top_effect_sink_repcut_part", "sys_task_ret");
    if (returnedSysTaskPart == nullptr)
    {
        return fail("expected partition graph containing returned grh.systemTask after effect-sink repcut");
    }
    auto *lat2Part = findGraphWithPrefixAndOpSymbol(effectDesign, "top_effect_sink_repcut_part", "lat2_wr");
    if (lat2Part == nullptr)
    {
        return fail("expected partition graph containing first sink depending on returned grh.systemTask");
    }
    auto *lat3Part = findGraphWithPrefixAndOpSymbol(effectDesign, "top_effect_sink_repcut_part", "lat3_wr");
    if (lat3Part == nullptr)
    {
        return fail("expected partition graph containing second sink depending on returned grh.systemTask");
    }
    if (returnedSysTaskPart != lat2Part || returnedSysTaskPart != lat3Part)
    {
        return fail("returned grh.systemTask and its dependent sinks should be merged into one ASC/partition");
    }

    wolvrix::lib::core::Design hierGuardDesign;
    wolvrix::lib::core::Graph &hierGraph = hierGuardDesign.createGraph("top_hier_guard");
    hierGuardDesign.markAsTop("top_hier_guard");

    const auto hierIn = makeValue(hierGraph, "a", 8, false);
    hierGraph.bindInputPort("a", hierIn);

    const auto badInst =
        hierGraph.createOperation(::wolvrix::lib::dialect::grh::op::instance,
                                  hierGraph.internSymbol("u_child"));
    hierGraph.addOperand(badInst, hierIn);
    hierGraph.setAttr(badInst, "moduleName", std::string("child"));
    hierGraph.setAttr(badInst, "instanceName", std::string("u_child"));
    hierGraph.setAttr(badInst, "inputPortName", std::vector<std::string>{"a"});
    hierGraph.setAttr(badInst, "outputPortName", std::vector<std::string>{});

    const auto badBlackbox =
        hierGraph.createOperation(::wolvrix::lib::dialect::grh::op::blackbox,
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
        return fail("hier-guard repcut should fail on grh.instance/grh.blackbox");
    }
    if (!diagnosticsContain(hierGuardDiags, "kind=grh.instance"))
    {
        return fail("hier-guard repcut missing grh.instance diagnostic");
    }
    if (!diagnosticsContain(hierGuardDiags, "kind=grh.blackbox"))
    {
        return fail("hier-guard repcut missing grh.blackbox diagnostic");
    }

    // Path-mode regression: resolving "top.u_child" should partition the child module graph
    // rather than the top wrapper graph.
    wolvrix::lib::core::Design pathDesign;
    wolvrix::lib::core::Graph &pathChild = pathDesign.createGraph("child");
    wolvrix::lib::core::Graph &pathTop = pathDesign.createGraph("top");
    pathDesign.markAsTop("top");

    const auto childIn = makeValue(pathChild, "in_data", 32, false);
    const auto childEn = makeValue(pathChild, "en", 1, false);
    pathChild.bindInputPort("in_data", childIn);
    pathChild.bindInputPort("en", childEn);

    const auto childRegDecl =
        pathChild.createOperation(::wolvrix::lib::dialect::grh::op::registerDecl,
                                  pathChild.internSymbol("random_bits"));
    pathChild.setAttr(childRegDecl, "width", static_cast<int64_t>(32));
    pathChild.setAttr(childRegDecl, "isSigned", false);
    ::wolvrix::lib::dialect::grh::setStateInitSpec(pathChild, childRegDecl, {{::wolvrix::lib::dialect::grh::InitKind::Random}});

    const auto childRead =
        pathChild.createOperation(::wolvrix::lib::dialect::grh::op::registerReadPort,
                                  pathChild.internSymbol("random_bits_rd"));
    const auto childReadValue = makeValue(pathChild, "random_bits_rd_v", 32, false);
    pathChild.addResult(childRead, childReadValue);
    pathChild.setAttr(childRead, "regSymbol", std::string("random_bits"));

    const auto childData = makeValue(pathChild, "lat_data", 32, false);
    makeBinaryOp(pathChild, ::wolvrix::lib::dialect::grh::op::add,
                 "lat_data_add", childReadValue, childIn, childData);

    const auto childLatchDecl =
        pathChild.createOperation(::wolvrix::lib::dialect::grh::op::latch,
                                  pathChild.internSymbol("ro_lat"));
    pathChild.setAttr(childLatchDecl, "width", static_cast<int64_t>(32));
    pathChild.setAttr(childLatchDecl, "isSigned", false);

    const auto childLatchWrite =
        pathChild.createOperation(::wolvrix::lib::dialect::grh::op::latchWritePort,
                                  pathChild.internSymbol("ro_lat_wr"));
    pathChild.addOperand(childLatchWrite, childEn);
    pathChild.addOperand(childLatchWrite, childData);
    pathChild.setAttr(childLatchWrite, "latchSymbol", std::string("ro_lat"));

    const auto topIn = makeValue(pathTop, "in_data", 32, false);
    const auto topEn = makeValue(pathTop, "en", 1, false);
    pathTop.bindInputPort("in_data", topIn);
    pathTop.bindInputPort("en", topEn);

    const auto childInst =
        pathTop.createOperation(::wolvrix::lib::dialect::grh::op::instance, pathTop.makeInternalOpSym());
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
    wolvrix::lib::core::Graph *rebuiltChild = pathDesign.findGraph("child");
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
        if (rebuiltChild->getOperation(opId).kind() == ::wolvrix::lib::dialect::grh::op::instance)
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

    return 0;
#endif
}
